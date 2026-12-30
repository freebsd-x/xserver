#include "xserver/drm_device.h"
#include "xserver/aside.h"
#include "xserver/refresh_rates.h"
#include <poll.h>
#include "xserver/console_screen.h"
#include "xserver/edid_name.h"
#include "xserver/cursor_glyphs.h"
#include "xserver/seat_manager.h"
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <functional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <array>
#include <libdrm/drm_fourcc.h>
#include <libdrm/drm_mode.h>

namespace fbx::xserver {

std::expected<std::unique_ptr<DrmDevice>, std::error_code> DrmDevice::create(ISeatManager& seat_manager) noexcept {
    const std::vector<std::string> nodes = {"/dev/dri/card0", "/dev/dri/card1", "/dev/drm/0"};
    
    for (const auto& path : nodes) {
        if (access(path.c_str(), F_OK) != 0) continue;

        auto result = seat_manager.openDevice(path);
        if (!result) continue;

        int fd = result->fd_.get();
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISCHR(st.st_mode)) {
            std::cout << "[xserver] Hardware Found: " << path << " (Master lock acquired)\n";
            auto device = std::make_unique<DrmDevice>(std::move(result->fd_), &seat_manager, result->device_id_);
            auto enable_res = device->enableAtomic();
            if (enable_res) return device;
        }
    }

    return std::unexpected(std::make_error_code(std::errc::no_such_device));
}

DrmDevice::DrmDevice(UniqueFd fd, ISeatManager* seat_manager, int device_id) noexcept
    : fd_(std::move(fd)), seat_manager_(seat_manager), device_id_(device_id)
{
}

DrmDevice::~DrmDevice() noexcept {
    // The last frame stays, and master with it: xsessiond, holding the device, hands
    // that to the next one as it opens the device (let go of here, the driver would
    // go back to the console's picture in between).
    if (left_) return;
    // Release cursor dumb buffer
    if (cursor_.mapped && cursor_.mapped != MAP_FAILED) {
        munmap(cursor_.mapped, kCursorSize * cursor_.pitch);
        cursor_.mapped = nullptr;
    }
    if (cursor_.gem_handle) {
        struct drm_mode_destroy_dumb dreq{};
        dreq.handle = cursor_.gem_handle;
        drmIoctl(fd_.get(), DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        cursor_.gem_handle = 0;
    }

    // Reinstate the console scanout BEFORE dropping master — the ioctls require
    // being DRM master, and it leaves the seat usable instead of showing our now
    // freed last frame.
    restoreSavedCrtcs();

    for (auto& t : copy_targets_)
        for (auto& f : t.frames) destroyDumbFrame(f);
    destroyDumbFrame(dark_frame_);

    if (seat_manager_ && device_id_ >= 0) {
        (void)drmDropMaster(fd_.get());
        int raw_fd = fd_.release();
        auto res = seat_manager_->closeDevice(device_id_);
        if (!res) {
            std::cerr << "[xserver] seat close failed: " << res.error().message() << "\n";
            ::close(raw_fd);
        }
    }
}

std::string DrmDevice::consoleScreens() const {
    static_assert(sizeof(drmModeModeInfo) == ConsoleScreen::kModeBytes);
    std::vector<ConsoleScreen> all;
    for (const auto& s : saved_crtcs_) {
        if (!s.crtc) continue;
        ConsoleScreen c{s.crtc_id, s.connector_id, s.crtc->buffer_id, s.crtc->x, s.crtc->y, s.crtc->mode_valid != 0, {}};
        if (c.on) std::memcpy(c.mode.data(), &s.crtc->mode, c.mode.size());
        all.push_back(c);
    }
    return formatConsoleScreens(all);
}

void DrmDevice::leaveOnScreen() noexcept {
    clearColour();
    for (auto& s : saved_crtcs_)
        if (s.crtc) drmModeFreeCrtc(s.crtc);
    saved_crtcs_.clear();
    left_ = true;
}

void DrmDevice::clearColour() noexcept {
    // Reset any colour transform we applied (NightLight warm tint / ColorFilter)
    // before handing the seat back — drmModeSetCrtc restores the scanout mode and
    // framebuffer but NOT the CRTC's CTM, so without this the text console is left
    // tinted after the compositor exits. Setting the CTM property to blob 0 selects
    // the identity/bypass transform. Non-modeset; we are still DRM master here
    // (called before drmDropMaster). No-op on CRTCs without a CTM property.
    for (const auto& crtc : crtcs_) {
        uint32_t ctm_prop = getPropertyId(crtc, "CTM");
        if (ctm_prop == 0) continue;
        if (drmModeAtomicReqPtr req = drmModeAtomicAlloc()) {
            drmModeAtomicAddProperty(req, crtc.id_, ctm_prop, 0);
            (void)drmModeAtomicCommit(fd_.get(), req, 0, nullptr);
            drmModeAtomicFree(req);
        }
    }
}

void DrmDevice::restoreSavedCrtcs() noexcept {
    clearColour();
    for (auto& s : saved_crtcs_) {
        if (!s.crtc) continue;
        // drmModeSetCrtc reprograms the CRTC with the saved mode + framebuffer
        // (the fbcon buffer, still owned by the kernel). A zero buffer_id means
        // the CRTC was disabled before us; pass it through to disable cleanly.
        //
        // This must work: the kernel does NOT put the console back on screen
        // when we close the device (seen live: the last desktop frame stayed
        // until a VT switch or the console's debug key). A page flip still in
        // flight makes it fail with -EBUSY, so read flip completions and retry
        // for up to ~200 ms, and say so if it still fails.
        uint32_t conn = s.connector_id;
        int rc = -1, err = 0;
        for (int attempt = 0; attempt < 10; ++attempt) {
            rc = drmModeSetCrtc(fd_.get(), s.crtc_id, s.crtc->buffer_id,
                                s.crtc->x, s.crtc->y,
                                s.crtc->mode_valid ? &conn : nullptr,
                                s.crtc->mode_valid ? 1 : 0,
                                s.crtc->mode_valid ? &s.crtc->mode : nullptr);
            err = errno;
            if (rc == 0 || err != EBUSY) break;
            struct pollfd pfd{fd_.get(), POLLIN, 0};
            if (poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN)) handleEvent();
        }
        if (rc == 0)
            std::cout << "[drm] console scanout restored on CRTC " << s.crtc_id << "\n";
        else
            std::cerr << "[drm] console scanout restore FAILED on CRTC " << s.crtc_id
                      << ": " << strerror(err) << "\n";
        drmModeFreeCrtc(s.crtc);
        s.crtc = nullptr;
    }
    saved_crtcs_.clear();
}

std::expected<void, std::error_code> DrmDevice::enableAtomic() noexcept {
    if (drmSetClientCap(fd_.get(), DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    if (drmSetClientCap(fd_.get(), DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    std::cout << "[xserver] Atomic KMS capabilities enabled successfully.\n";
    return {};
}

void DrmDevice::fetchObjectProperties(DrmObject& obj) noexcept {
    drmModeObjectProperties* props = drmModeObjectGetProperties(fd_.get(), obj.id_, obj.type_);
    if (!props) return;
    for (uint32_t i = 0; i < props->count_props; ++i) {
        drmModePropertyRes* prop_info = drmModeGetProperty(fd_.get(), props->props[i]);
        if (prop_info) {
            DrmProperty prop; prop.id_ = prop_info->prop_id; prop.value_ = props->prop_values[i];
            obj.props_[prop_info->name] = prop;
            drmModeFreeProperty(prop_info);
        }
    }
    drmModeFreeObjectProperties(props);
}

uint32_t DrmDevice::getPropertyId(const DrmObject& obj, const std::string& prop_name) const noexcept {
    auto it = obj.props_.find(prop_name);
    if (it != obj.props_.end()) return it->second.id_;
    return 0;
}

static std::vector<uint8_t> edidOf(int fd, const DrmObject& connector) {
    const auto edid = connector.props_.find("EDID");
    if (edid == connector.props_.end() || edid->second.value_ == 0) return {};
    drmModePropertyBlobPtr blob = drmModeGetPropertyBlob(fd, static_cast<uint32_t>(edid->second.value_));
    if (!blob) return {};
    const auto* data = static_cast<const uint8_t*>(blob->data);
    std::vector<uint8_t> bytes(data, data + blob->length);
    drmModeFreePropertyBlob(blob);
    return bytes;
}
static uint64_t keyOf(const DrmObject& connector, const std::vector<uint8_t>& edid) {
    if (edid.empty()) return uint64_t{1} << 63 | connector.id_;
    uint64_t key = 14695981039346656037ull;                  // FNV-1a
    for (const uint8_t b : edid) key = (key ^ b) * 1099511628211ull;
    return key ? key : 1;
}

// The connector's modes, as refresh_rates.h takes them.
static std::vector<refresh::Mode> modesOf(const drmModeConnector& conn) {
    std::vector<refresh::Mode> v;
    for (int i = 0; i < conn.count_modes; ++i) {
        const auto& m = conn.modes[i];
        v.push_back({m.hdisplay, m.vdisplay, m.vrefresh, (m.flags & DRM_MODE_FLAG_INTERLACE) != 0});
    }
    return v;
}

std::expected<void, std::error_code> DrmDevice::discoverResources() noexcept {
    drmModeRes* res = drmModeGetResources(fd_.get());
    if (!res) return std::unexpected(std::error_code(errno, std::generic_category()));
    std::vector<uint32_t> own;   // the laptop's own screen(s)
    monitor_ = false;
    for (int i = 0; i < res->count_connectors; ++i) {
        drmModeConnector* conn = drmModeGetConnector(fd_.get(), res->connectors[i]);
        if (conn) {
            if (conn->connection == DRM_MODE_CONNECTED) {
                if (conn->connector_type == DRM_MODE_CONNECTOR_eDP || conn->connector_type == DRM_MODE_CONNECTOR_LVDS || conn->connector_type == DRM_MODE_CONNECTOR_DSI)
                    own.push_back(conn->connector_id);
                else
                    monitor_ = true;
                DrmObject obj; obj.id_ = conn->connector_id; obj.type_ = DRM_MODE_OBJECT_CONNECTOR;
                fetchObjectProperties(obj); connectors_.push_back(std::move(obj));
            }
            drmModeFreeConnector(conn);
        }
    }
    const auto is_own = [&](const DrmObject& c) { return std::ranges::find(own, c.id_) != own.end(); };
    the_monitor_ = {};
    panel_size_ = {0, 0};
    for (const DrmObject& c : connectors_) {
        drmModeConnector* conn = drmModeGetConnector(fd_.get(), c.id_);
        if (!conn) continue;
        if (is_own(c) && conn->count_modes > 0) panel_size_ = {conn->modes[0].hdisplay, conn->modes[0].vdisplay};
        if (!is_own(c) && !the_monitor_.connector) {
            const auto edid = edidOf(fd_.get(), c);
            the_monitor_ = {.connector = c.id_, .key = keyOf(c, edid), .name = edidName(edid)};
            if (conn->count_modes > 0) {
                const int at = std::max(0, chosenMode(*conn));      // (as it would be lit)
                the_monitor_.width = conn->modes[at].hdisplay; the_monitor_.height = conn->modes[at].vdisplay;
            }
        }
        drmModeFreeConnector(conn);
    }
    if (the_monitor_.connector)
        if (drmModeConnector* conn = drmModeGetConnectorCurrent(fd_.get(), the_monitor_.connector)) {
            the_monitor_.has_panels_size = !refresh::offered(modesOf(*conn), panel_size_.first, panel_size_.second).empty();
            drmModeFreeConnector(conn);
        }
    if (!use_panel_ && monitor_) std::erase_if(connectors_, is_own);
    else if (!use_.monitor && !own.empty()) std::erase_if(connectors_, [&](const DrmObject& c) { return !is_own(c); });
    for (int i = 0; i < res->count_crtcs; ++i) {
        DrmObject obj; obj.id_ = res->crtcs[i]; obj.type_ = DRM_MODE_OBJECT_CRTC;
        fetchObjectProperties(obj); crtcs_.push_back(std::move(obj));
    }
    drmModePlaneRes* plane_res = drmModeGetPlaneResources(fd_.get());
    if (plane_res) {
        for (uint32_t i = 0; i < plane_res->count_planes; ++i) {
            drmModePlane* p = drmModeGetPlane(fd_.get(), plane_res->planes[i]);
            if (p) {
                DrmObject obj; obj.id_ = p->plane_id; obj.type_ = DRM_MODE_OBJECT_PLANE;
                fetchObjectProperties(obj);
                if (obj.props_.count("type") && obj.props_["type"].value_ == DRM_PLANE_TYPE_PRIMARY) planes_.push_back(std::move(obj));
                drmModeFreePlane(p);
            }
        }
        drmModeFreePlaneResources(plane_res);
    }
    std::cout << "[xserver] Hardware Probed: " << connectors_.size() << " Monitors, " << crtcs_.size() << " CRTCs, " << planes_.size() << " Primary Planes.\n";
    buildOutputAssignments(res);
    // (After each has its CRTC: which one that is doesn't change with the order.)
    if (use_.monitor_first)
        std::ranges::stable_partition(outputs_, [&](const Output& o) { return o.connector_id == the_monitor_.connector; });
    drmModeFreeResources(res);
    return {};
}

void DrmDevice::buildOutputAssignments(drmModeRes* res) noexcept {
    outputs_.clear();

    // Track which CRTC indices are already claimed by an earlier output.
    std::vector<bool> crtc_used(crtcs_.size(), false);

    for (const auto& conn_obj : connectors_) {
        drmModeConnector* conn = drmModeGetConnector(fd_.get(), conn_obj.id_);
        if (!conn) continue;

        // Find a compatible, unclaimed CRTC via the encoder possible_crtcs bitmask.
        uint32_t chosen_crtc_id    = 0;
        uint32_t chosen_crtc_index = 0;
        bool found_crtc = false;

        for (int ei = 0; ei < conn->count_encoders && !found_crtc; ++ei) {
            drmModeEncoder* enc = drmModeGetEncoder(fd_.get(), conn->encoders[ei]);
            if (!enc) continue;

            uint32_t possible = enc->possible_crtcs;
            drmModeFreeEncoder(enc);

            for (uint32_t ci = 0; ci < static_cast<uint32_t>(res->count_crtcs); ++ci) {
                if (ci < crtcs_.size() && !crtc_used[ci] && (possible & (1u << ci))) {
                    chosen_crtc_id    = crtcs_[ci].id_;
                    chosen_crtc_index = ci;
                    crtc_used[ci]     = true;
                    found_crtc        = true;
                    break;
                }
            }
        }

        drmModeFreeConnector(conn);
        if (!found_crtc) continue; // No available CRTC for this connector

        // Find a primary plane compatible with the chosen CRTC.
        uint32_t chosen_plane_id    = 0;
        uint32_t chosen_plane_index = 0;
        bool found_plane = false;

        for (uint32_t pi = 0; pi < planes_.size(); ++pi) {
            drmModePlane* p = drmModeGetPlane(fd_.get(), planes_[pi].id_);
            if (!p) continue;
            uint32_t possible = p->possible_crtcs;
            drmModeFreePlane(p);
            if (possible & (1u << chosen_crtc_index)) {
                chosen_plane_id    = planes_[pi].id_;
                chosen_plane_index = pi;
                found_plane        = true;
                break;
            }
        }

        // Fallback: use same-index plane if nothing matched the bitmask
        if (!found_plane && chosen_crtc_index < planes_.size()) {
            chosen_plane_id    = planes_[chosen_crtc_index].id_;
            chosen_plane_index = chosen_crtc_index;
            found_plane        = true;
        }

        if (!found_plane) continue;

        Output out{};
        out.connector_id  = conn_obj.id_;
        out.crtc_id       = chosen_crtc_id;
        out.plane_id      = chosen_plane_id;
        out.crtc_index    = chosen_crtc_index;
        out.plane_index   = chosen_plane_index;
        out.mode          = getNativeResolution(conn_obj.id_);
        out.active        = false;
        outputs_.push_back(out);

        // Capture the CRTC's pre-takeover scanout state (the text console) once,
        // before we ever modeset it, so restoreSavedCrtcs() can hand the seat
        // back cleanly on shutdown. Skip on a rescan() after takeover, when
        // drmModeGetCrtc would just return our own framebuffer.
        bool already_saved = false;
        for (const auto& s : saved_crtcs_)
            if (s.crtc_id == chosen_crtc_id) { already_saved = true; break; }
        if (!already_saved) {
            if (drmModeCrtc* prev = drmModeGetCrtc(fd_.get(), chosen_crtc_id)) {
                uint32_t conn = conn_obj.id_;
                // Handed the screen by another compositor: its frame is up, not
                // the console's, which came with it.
                const char* passed = std::getenv(kConsoleScreenEnv);
                if (const auto console = parseConsoleScreens(passed ? passed : ""))
                    for (const auto& c : *console) {
                        if (c.crtc != chosen_crtc_id) continue;
                        if (prev->mode_valid && prev->buffer_id != 0 && prev->buffer_id != c.fb)
                            handed_[chosen_crtc_id] = prev->buffer_id;
                        conn = c.connector;
                        prev->buffer_id = c.fb;
                        prev->x = c.x;
                        prev->y = c.y;
                        prev->mode_valid = c.on ? 1 : 0;
                        if (c.on) std::memcpy(&prev->mode, c.mode.data(), c.mode.size());
                    }
                saved_crtcs_.push_back({chosen_crtc_id, conn, prev});
            }
        }

        std::cout << "[xserver] Output " << (outputs_.size() - 1)
                  << ": connector=" << conn_obj.id_
                  << " crtc=" << chosen_crtc_id
                  << " plane=" << chosen_plane_id
                  << " (" << out.mode.width_ << "x" << out.mode.height_ << ")\n";
    }
}

std::expected<void, std::error_code> DrmDevice::rescan() noexcept {
    const std::vector<Output> before = std::move(outputs_);
    connectors_.clear(); crtcs_.clear(); planes_.clear(); outputs_.clear();
    auto found = discoverResources();
    if (!found) return found;
    // The laptop's own screen back in use: it's woken first.
    if (dark_panel_ != 0 && std::ranges::any_of(connectors_, [&](const DrmObject& c) { return c.id_ == dark_panel_; }))
        (void)setConnectorDpms(std::exchange(dark_panel_, 0), true);
    // A monitor that was pulled out goes dark: nobody else turns its half of the
    // hardware off, and with it on the display can't sleep deeply.
    for (const Output& was : before) {
        const bool used = std::any_of(outputs_.begin(), outputs_.end(), [&](const Output& o) { return o.crtc_id == was.crtc_id; });
        if (!was.active || used) continue;
        drmModeConnector* conn = drmModeGetConnectorCurrent(fd_.get(), was.connector_id);
        const bool there = conn && conn->connection == DRM_MODE_CONNECTED;
        if (conn) drmModeFreeConnector(conn);
        if (there && was.connector_id != the_monitor_.connector && leaveDark(was)) continue;
        if (drmModeSetCrtc(fd_.get(), was.crtc_id, 0, 0, 0, nullptr, 0, nullptr) != 0)
            std::cerr << "[drm] CRTC " << was.crtc_id << " not turned off: " << std::strerror(errno) << "\n";
    }
    // Each screen's buffers go with it, whichever number it has now: it's showing them.
    std::vector<CopyTarget> targets(outputs_.size());
    for (size_t i = 0; i < copy_targets_.size(); ++i) {
        const auto now = std::ranges::find_if(outputs_, [&](const Output& o) { return i < before.size() && o.crtc_id == before[i].crtc_id; });
        if (now != outputs_.end()) targets[static_cast<size_t>(now - outputs_.begin())] = std::exchange(copy_targets_[i], CopyTarget{});
        else for (auto& f : copy_targets_[i].frames) destroyDumbFrame(f);
    }
    copy_targets_ = std::move(targets);
    return found;
}

// The preferred mode; at the rate chosen for this connector, if its screen has that. A
// monitor that shows what the laptop's screen does is as large as that one.
int DrmDevice::startMode(const drmModeConnector& conn) const noexcept {
    if (use_.same && use_panel_ && conn.connector_id == the_monitor_.connector) {
        const auto modes = modesOf(conn);
        const auto rates = refresh::offered(modes, panel_size_.first, panel_size_.second);
        if (!rates.empty())
            return std::max(0, refresh::find(modes, panel_size_.first, panel_size_.second, std::ranges::contains(rates, 60u) ? 60u : rates.back()));
    }
    if (const int at = chosenMode(conn); at >= 0) return at;
    const auto chosen = chosen_hz_.find(conn.connector_id);
    if (chosen == chosen_hz_.end() || conn.count_modes == 0) return 0;
    return std::max(0, refresh::find(modesOf(conn), conn.modes[0].hdisplay, conn.modes[0].vdisplay, chosen->second));
}

// The monitor's, with one chosen for it (Settings > Display) that it still offers.
int DrmDevice::chosenMode(const drmModeConnector& conn) const noexcept {
    if (!chooser_ || !the_monitor_.connector || conn.connector_id != the_monitor_.connector) return -1;
    const auto m = chooser_(the_monitor_.key);
    return m ? refresh::find(modesOf(conn), m->width, m->height, m->hz) : -1;
}

std::vector<refresh::Mode> DrmDevice::monitorModes() const noexcept {
    if (!the_monitor_.connector) return {};
    drmModeConnector* conn = drmModeGetConnectorCurrent(fd_.get(), the_monitor_.connector);
    if (!conn) return {};
    auto all = refresh::sizes(modesOf(*conn));
    drmModeFreeConnector(conn);
    return all;
}

refresh::Mode DrmDevice::monitorPreferred() const noexcept {
    if (!the_monitor_.connector) return {};
    drmModeConnector* conn = drmModeGetConnectorCurrent(fd_.get(), the_monitor_.connector);
    if (!conn) return {};
    refresh::Mode m{};
    for (int i = 0; i < conn->count_modes; ++i)
        if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED || (i == conn->count_modes - 1 && !m.width)) {
            const auto& p = (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) ? conn->modes[i] : conn->modes[0];
            m = {p.hdisplay, p.vdisplay, p.vrefresh};
            break;
        }
    drmModeFreeConnector(conn);
    return m;
}

ConnectorInfo DrmDevice::getNativeResolution(uint32_t connector_id) noexcept {
    ConnectorInfo info{1920, 1080, 60, false};
    drmModeConnector* conn = drmModeGetConnector(fd_.get(), connector_id);
    if (!conn) return info;
    if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0) {
        info.connected_ = true;
        const auto& mode = conn->modes[startMode(*conn)];
        info.width_ = mode.hdisplay; info.height_ = mode.vdisplay; info.refresh_rate_ = mode.vrefresh;
        std::cout << "[xserver] Monitor Detected: " << info.width_ << "x" << info.height_ << "@" << info.refresh_rate_ << "Hz\n";
    }
    drmModeFreeConnector(conn);
    return info;
}

drmModeAtomicReqPtr DrmDevice::allocateAtomicReq() const noexcept { return drmModeAtomicAlloc(); }

bool DrmDevice::commitAtomic(drmModeAtomicReqPtr req, uint32_t flags, void* user_data) noexcept {
    if (!req) return false;
    int ret = drmModeAtomicCommit(fd_.get(), req, flags, user_data);
    drmModeAtomicFree(req);
    if (ret != 0) {
        std::cerr << "[xserver] Atomic commit failed (errno=" << errno << "): " << strerror(errno) << "\n";
        return false;
    }
    return true;
}

std::expected<uint32_t, std::error_code> DrmDevice::createDumbBuffer(uint32_t width, uint32_t height, uint32_t bpp, uint32_t& pitch, uint64_t& size, uint32_t& handle) noexcept {
    drm_mode_create_dumb create_req = {};
    create_req.width = width; create_req.height = height; create_req.bpp = bpp;
    if (drmIoctl(fd_.get(), DRM_IOCTL_MODE_CREATE_DUMB, &create_req) < 0) return std::unexpected(std::error_code(errno, std::generic_category()));
    pitch = create_req.pitch; size = create_req.size; handle = create_req.handle;
    return handle;
}

std::expected<uint32_t, std::error_code> DrmDevice::addFramebuffer(uint32_t width, uint32_t height, uint32_t pixel_format, uint32_t handle, uint32_t pitch) noexcept {
    uint32_t fb_id = 0;
    uint32_t handles[4] = { handle, 0, 0, 0 }, pitches[4] = { pitch, 0, 0, 0 }, offsets[4] = { 0, 0, 0, 0 };
    if (drmModeAddFB2(fd_.get(), width, height, pixel_format, handles, pitches, offsets, &fb_id, 0) != 0) return std::unexpected(std::error_code(errno, std::generic_category()));
    return fb_id;
}

std::expected<uint32_t, std::error_code> DrmDevice::importFdAndAddFb(int client_fd, uint32_t width, uint32_t height, uint32_t pixel_format, uint32_t pitch, uint64_t modifier) noexcept {
    uint32_t bo_handle;
    if (drmPrimeFDToHandle(fd_.get(), client_fd, &bo_handle) != 0) return std::unexpected(std::error_code(errno, std::generic_category()));
    std::expected<uint32_t, std::error_code> fb;
    if (modifier == DRM_FORMAT_MOD_LINEAR) {
        fb = addFramebuffer(width, height, pixel_format, bo_handle, pitch);
    } else {
        uint32_t fb_id = 0;
        const uint32_t handles[4] = {bo_handle}, pitches[4] = {pitch}, offsets[4] = {};
        const uint64_t mods[4] = {modifier};
        if (drmModeAddFB2WithModifiers(fd_.get(), width, height, pixel_format, handles, pitches, offsets, mods,
                                       &fb_id, DRM_MODE_FB_MODIFIERS) != 0)
            fb = std::unexpected(std::error_code(errno, std::generic_category()));
        else
            fb = fb_id;
    }
    // The framebuffer keeps the buffer; with our handle too it would never be freed.
    (void)drmCloseBufferHandle(fd_.get(), bo_handle);
    return fb;
}

std::vector<uint64_t> DrmDevice::scanoutModifiers(size_t output_idx, uint32_t format) const noexcept {
    std::vector<uint64_t> out;
    if (output_idx >= outputs_.size()) return out;
    const Output& o = outputs_[output_idx];
    if (o.plane_index >= planes_.size()) return out;
    const auto it = planes_[o.plane_index].props_.find("IN_FORMATS");
    if (it == planes_[o.plane_index].props_.end() || it->second.value_ == 0) return out;
    drmModePropertyBlobRes* blob = drmModeGetPropertyBlob(fd_.get(), static_cast<uint32_t>(it->second.value_));
    if (!blob) return out;
    drmModeFormatModifierIterator iter{};
    while (drmModeFormatModifierBlobIterNext(blob, &iter))
        if (iter.fmt == format && iter.mod != DRM_FORMAT_MOD_LINEAR && iter.mod != DRM_FORMAT_MOD_INVALID)
            out.push_back(iter.mod);
    drmModeFreePropertyBlob(blob);
    return out;
}

bool DrmDevice::canShow(size_t output_idx, uint32_t fb_id) noexcept {
    if (output_idx >= outputs_.size() || !outputs_[output_idx].active) return false;
    drmModeAtomicReqPtr req = allocateAtomicReq();
    if (!req) return false;
    addPlaneProps(req, outputs_[output_idx], fb_id);
    return commitAtomic(req, DRM_MODE_ATOMIC_TEST_ONLY, nullptr);
}

void DrmDevice::handleEvent() noexcept {
    drmEventContext ev{}; ev.version = 3;
    ev.page_flip_handler2 = [](int /*fd*/, unsigned int sequence, unsigned int tv_sec,
                                unsigned int tv_usec, unsigned int crtc_id, void* user_data) {
        auto* ctx = static_cast<FlipCtx*>(user_data);
        if (!ctx) return;
        if (ctx->pending_flag) *ctx->pending_flag = false;
        if (ctx->self && ctx->self->flip_callback_)
            ctx->self->flip_callback_(crtc_id, sequence, tv_sec, tv_usec);
    };
    drmHandleEvent(fd_.get(), &ev);
}

// ───────────────────────────── Copy scanout ───────────────────────────────

bool DrmDevice::canImportBuffers() const noexcept {
    uint64_t prime = 0;
    return drmGetCap(fd_.get(), DRM_CAP_PRIME, &prime) == 0 && (prime & DRM_PRIME_CAP_IMPORT);
}

std::expected<void, std::error_code> DrmDevice::createDumbFrame(uint32_t w, uint32_t h, DumbFrame& f) noexcept {
    auto fail = [&]() {
        std::error_code ec(errno, std::generic_category());
        destroyDumbFrame(f);
        return std::unexpected(ec);
    };
    if (!createDumbBuffer(w, h, 32, f.pitch, f.size, f.handle)) return fail();
    drm_mode_map_dumb map{};
    map.handle = f.handle;
    if (drmIoctl(fd_.get(), DRM_IOCTL_MODE_MAP_DUMB, &map) < 0) return fail();
    void* p = mmap(nullptr, f.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_.get(),
                   static_cast<off_t>(map.offset));
    if (p == MAP_FAILED) return fail();
    f.pixels = static_cast<uint8_t*>(p);
    std::memset(f.pixels, 0, f.size);
    auto fb = addFramebuffer(w, h, DRM_FORMAT_XRGB8888, f.handle, f.pitch);
    if (!fb) return fail();
    f.fb_id = *fb;
    return {};
}

void DrmDevice::destroyDumbFrame(DumbFrame& f) noexcept {
    if (f.fb_id) (void)drmModeRmFB(fd_.get(), f.fb_id);
    if (f.pixels) munmap(f.pixels, f.size);
    if (f.handle) {
        drm_mode_destroy_dumb d{};
        d.handle = f.handle;
        drmIoctl(fd_.get(), DRM_IOCTL_MODE_DESTROY_DUMB, &d);
    }
    f = {};
}

std::expected<DrmDevice::CopyTarget*, std::error_code> DrmDevice::copyTarget(size_t output_idx) noexcept {
    if (output_idx >= outputs_.size())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const ConnectorInfo& mode = outputs_[output_idx].mode;
    if (copy_targets_.size() <= output_idx) copy_targets_.resize(output_idx + 1);
    CopyTarget& t = copy_targets_[output_idx];
    if (t.frames[0].fb_id && t.width == mode.width_ && t.height == mode.height_) return &t;

    for (auto& f : t.frames) destroyDumbFrame(f);
    t = CopyTarget{};
    for (auto& f : t.frames) {
        if (auto r = createDumbFrame(mode.width_, mode.height_, f); !r) {
            for (auto& made : t.frames) destroyDumbFrame(made);
            return std::unexpected(r.error());
        }
    }
    t.width = mode.width_;
    t.height = mode.height_;
    return &t;
}

std::expected<void, std::error_code> DrmDevice::presentPixels(
    size_t output_idx, const uint8_t* pixels, uint32_t stride, void* user_data,
    const std::vector<PixelRect>* changed) noexcept {
    auto target = copyTarget(output_idx);
    if (!target) return std::unexpected(target.error());
    CopyTarget& t = **target;
    DumbFrame& f = t.frames[t.next];
    const size_t line = static_cast<size_t>(t.width) * 4;
    if (stride < line) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    // Each buffer is a frame or more behind: what changed since is copied, not just what
    // changed now.
    const auto width = static_cast<int32_t>(t.width), height = static_cast<int32_t>(t.height);
    for (DumbFrame& each : t.frames) {
        if (!changed) each.all_stale = true;
        else for (const PixelRect& r : *changed) each.stale.add(r.clipped(width, height));
    }
    const std::vector<PixelRect> all{{0, 0, width, height}};
    for (const PixelRect& r : f.all_stale ? all : f.stale.rects())
        for (int32_t y = r.y0; y < r.y1; ++y)
            std::memcpy(f.pixels + static_cast<size_t>(y) * f.pitch + static_cast<size_t>(r.x0) * 4,
                        pixels + static_cast<size_t>(y) * stride + static_cast<size_t>(r.x0) * 4,
                        static_cast<size_t>(r.x1 - r.x0) * 4);
    f.all_stale = false;
    f.stale.clear();
    // What the buffer on the screen lacks is what the display has to fetch.
    const DumbFrame& shown = t.frames[t.next ^ 1];
    if (auto r = flipOutput(output_idx, f.fb_id, user_data, shown.all_stale ? nullptr : &shown.stale.rects());
        !r) return r;   // not shown: copied over next time
    t.next ^= 1;
    return {};
}

void DrmDevice::addPlaneProps(drmModeAtomicReqPtr req, const Output& out, uint32_t fb_id) noexcept {
    const DrmObject& plane_obj = planes_[out.plane_index];
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "FB_ID"),    fb_id);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "CRTC_ID"),  out.crtc_id);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "SRC_X"),    0);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "SRC_Y"),    0);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "SRC_W"),    out.mode.width_  << 16);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "SRC_H"),    out.mode.height_ << 16);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "CRTC_X"),   0);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "CRTC_Y"),   0);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "CRTC_W"),   out.mode.width_);
    drmModeAtomicAddProperty(req, out.plane_id, getPropertyId(plane_obj, "CRTC_H"),   out.mode.height_);
}

std::expected<void, std::error_code> DrmDevice::forceEnableDisplay() noexcept {
    if (outputs_.empty()) return std::unexpected(std::make_error_code(std::errc::no_such_device));

    int enabled = 0;
    for (size_t oi = 0; oi < outputs_.size(); ++oi) {
        auto& out = outputs_[oi];
        // There may be no picture on the plane yet (no console framebuffer to keep
        // showing), and a plane can't be put on a CRTC without one. Show our own from
        // the start (black, or the last copied frame).
        uint32_t first_fb = 0;
        if (auto t = copyTarget(oi)) first_fb = (*t)->frames[(*t)->next ^ 1].fb_id;
        else std::cerr << "[xserver] Output " << oi << ": no buffers for a first picture: "
                       << t.error().message() << "\n";
        // Handed the screen: what's on it stays till we have drawn (once; if it
        // won't do, another size say, ours then).
        uint32_t kept_fb = 0;
        if (auto h = handed_.find(out.crtc_id); h != handed_.end()) { kept_fb = h->second; handed_.erase(h); }
        // Create mode blob from the connector's preferred mode, at the rate chosen for it.
        uint32_t mode_blob_id = 0;
        drmModeConnector* conn = drmModeGetConnector(fd_.get(), out.connector_id);
        if (conn && conn->count_modes > 0) {
            if (drmModeCreatePropertyBlob(fd_.get(), &conn->modes[startMode(*conn)],
                                          sizeof(drmModeModeInfo), &mode_blob_id) != 0) {
                std::cerr << "[xserver] Failed to create Mode Blob for connector "
                          << out.connector_id << "\n";
            }
            drmModeFreeConnector(conn);
        }

        // Retry loop — allocate a fresh req on every attempt to avoid use-after-free.
        bool success = false;
        for (int attempt = 0; attempt < 10; ++attempt) {
            drmModeAtomicReqPtr req = allocateAtomicReq();
            if (!req) break;

            drmModeAtomicAddProperty(req, out.crtc_id,
                getPropertyId(crtcs_[out.crtc_index], "ACTIVE"), 1);
            if (mode_blob_id != 0)
                drmModeAtomicAddProperty(req, out.crtc_id,
                    getPropertyId(crtcs_[out.crtc_index], "MODE_ID"), mode_blob_id);
            // Find the DrmObject for this connector by ID
            const DrmObject* conn_obj_ptr = nullptr;
            for (const auto& c : connectors_) { if (c.id_ == out.connector_id) { conn_obj_ptr = &c; break; } }
            if (conn_obj_ptr)
                drmModeAtomicAddProperty(req, out.connector_id,
                    getPropertyId(*conn_obj_ptr, "CRTC_ID"), out.crtc_id);
            const uint32_t show = kept_fb != 0 ? kept_fb : first_fb;
            if (show != 0)
                addPlaneProps(req, out, show);
            else
                drmModeAtomicAddProperty(req, out.plane_id,
                    getPropertyId(planes_[out.plane_index], "CRTC_ID"), out.crtc_id);

            // commitAtomic frees req internally — safe because we reallocate each loop
            success = commitAtomic(req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
            if (success) break;
            if (kept_fb != 0 && errno != EBUSY) { kept_fb = 0; continue; }
            if (errno == EBUSY || errno == EINVAL) {
                std::cerr << "[xserver] Output " << enabled
                          << " sync backoff attempt " << (attempt + 1) << "...\n";
                usleep(250000);
            } else {
                break;
            }
        }

        if (mode_blob_id) drmModeDestroyPropertyBlob(fd_.get(), mode_blob_id);

        if (success) {
            out.active = true;
            ++enabled;
            std::cout << "[xserver] Output " << enabled - 1
                      << " (connector=" << out.connector_id << ") IGNITED.\n";
        } else {
            std::cerr << "[xserver] Failed to enable output (connector="
                      << out.connector_id << ")\n";
        }
    }

    if (enabled == 0)
        return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
    if (dark_panel_ == 0) destroyDumbFrame(dark_frame_);   // (another is on it now)

    std::cout << "[xserver] " << enabled << "/" << outputs_.size()
              << " output(s) enabled.\n";
    return {};
}

std::vector<uint32_t> DrmDevice::refreshRates(size_t output_idx) noexcept {
    if (output_idx >= outputs_.size()) return {};
    const auto& out = outputs_[output_idx];
    drmModeConnector* conn = drmModeGetConnector(fd_.get(), out.connector_id);
    if (!conn) return {};
    auto rates = refresh::offered(modesOf(*conn), out.mode.width_, out.mode.height_);
    drmModeFreeConnector(conn);
    return rates;
}

std::expected<void, std::error_code> DrmDevice::setRefreshRate(size_t output_idx, uint32_t hz) noexcept {
    if (output_idx >= outputs_.size())
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
    auto& out = outputs_[output_idx];

    drmModeConnector* conn = drmModeGetConnector(fd_.get(), out.connector_id);
    if (!conn) return std::unexpected(std::make_error_code(std::errc::io_error));

    const int found = refresh::find(modesOf(*conn), out.mode.width_, out.mode.height_, hz);
    if (found < 0) {
        drmModeFreeConnector(conn);
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    uint32_t blob = 0;
    if (drmModeCreatePropertyBlob(fd_.get(), &conn->modes[found],
                                  sizeof(drmModeModeInfo), &blob) != 0) {
        drmModeFreeConnector(conn);
        return std::unexpected(std::make_error_code(std::errc::io_error));
    }
    uint32_t chosen_hz = conn->modes[found].vrefresh;
    drmModeFreeConnector(conn);

    bool success = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        drmModeAtomicReqPtr req = allocateAtomicReq();
        if (!req) break;
        drmModeAtomicAddProperty(req, out.crtc_id,
            getPropertyId(crtcs_[out.crtc_index], "ACTIVE"), 1);
        drmModeAtomicAddProperty(req, out.crtc_id,
            getPropertyId(crtcs_[out.crtc_index], "MODE_ID"), blob);
        const DrmObject* conn_obj_ptr = nullptr;
        for (const auto& c : connectors_) if (c.id_ == out.connector_id) { conn_obj_ptr = &c; break; }
        if (conn_obj_ptr)
            drmModeAtomicAddProperty(req, out.connector_id,
                getPropertyId(*conn_obj_ptr, "CRTC_ID"), out.crtc_id);
        drmModeAtomicAddProperty(req, out.plane_id,
            getPropertyId(planes_[out.plane_index], "CRTC_ID"), out.crtc_id);
        success = commitAtomic(req, DRM_MODE_ATOMIC_ALLOW_MODESET, nullptr);
        if (success) break;
        if (errno == EBUSY) usleep(100000); else break;
    }
    drmModeDestroyPropertyBlob(fd_.get(), blob);
    if (!success) return std::unexpected(std::make_error_code(std::errc::io_error));
    out.mode.refresh_rate_ = chosen_hz;
    chosen_hz_[out.connector_id] = chosen_hz;            // (when the outputs are enabled again, too)
    return {};
}

std::expected<void, std::error_code> DrmDevice::setColorMatrix(size_t output_idx,
                                                               const std::array<double, 9>& m) noexcept {
    if (output_idx >= outputs_.size())
        return std::unexpected(std::make_error_code(std::errc::no_such_device));
    auto& out = outputs_[output_idx];

    uint32_t ctm_prop = getPropertyId(crtcs_[out.crtc_index], "CTM");
    if (ctm_prop == 0)   // CRTC has no colour-transform-matrix property
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    // DRM CTM is S31.32 sign-magnitude; our coefficients are non-negative, so the
    // sign bit stays 0 and the value is coeff × 2^32.
    struct drm_color_ctm ctm{};
    for (int i = 0; i < 9; ++i) {
        double v = m[i] < 0.0 ? 0.0 : m[i];
        ctm.matrix[i] = static_cast<uint64_t>(v * 4294967296.0);
    }
    uint32_t blob = 0;
    if (drmModeCreatePropertyBlob(fd_.get(), &ctm, sizeof(ctm), &blob) != 0)
        return std::unexpected(std::make_error_code(std::errc::io_error));

    bool success = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        drmModeAtomicReqPtr req = allocateAtomicReq();
        if (!req) break;
        drmModeAtomicAddProperty(req, out.crtc_id, ctm_prop, blob);
        success = commitAtomic(req, 0, nullptr);   // non-modeset: takes effect next vblank
        if (success) break;
        if (errno == EBUSY) usleep(50000); else break;
    }
    drmModeDestroyPropertyBlob(fd_.get(), blob);
    return success ? std::expected<void, std::error_code>{}
                   : std::unexpected(std::make_error_code(std::errc::io_error));
}

std::expected<void, std::error_code> DrmDevice::flipOutput(size_t output_idx, uint32_t fb_id, void* user_data,
                                                             const std::vector<PixelRect>* changed) noexcept {
    if (output_idx >= outputs_.size()) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    const Output& out = outputs_[output_idx];
    if (!out.active) return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));

    // Ensure the flip_contexts_ vector is large enough and populate for this output.
    if (flip_contexts_.size() <= output_idx)
        flip_contexts_.resize(output_idx + 1);
    if (!flip_contexts_[output_idx])
        flip_contexts_[output_idx] = std::make_unique<FlipCtx>();

    FlipCtx* ctx = flip_contexts_[output_idx].get();
    ctx->self         = this;
    ctx->pending_flag = static_cast<bool*>(user_data);

    drmModeAtomicReqPtr req = allocateAtomicReq();
    if (!req) return std::unexpected(std::make_error_code(std::errc::not_enough_memory));
    addPlaneProps(req, out, fb_id);
    // (A driver that copies, as xdrm's do, then copies no more than that.)
    uint32_t clips_blob = 0;
    const uint32_t clips_prop = getPropertyId(planes_[out.plane_index], "FB_DAMAGE_CLIPS");
    if (changed && !changed->empty() && clips_prop != 0) {
        std::vector<drm_mode_rect> clips;
        clips.reserve(changed->size());
        for (const PixelRect& r : *changed) clips.push_back({r.x0, r.y0, r.x1, r.y1});
        if (drmModeCreatePropertyBlob(fd_.get(), clips.data(), clips.size() * sizeof(clips[0]), &clips_blob) == 0)
            drmModeAtomicAddProperty(req, out.plane_id, clips_prop, clips_blob);
        else
            clips_blob = 0;   // (all of it, then)
    }

    const bool flipped = commitAtomic(req, DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT, ctx);
    if (clips_blob) drmModeDestroyPropertyBlob(fd_.get(), clips_blob);   // (the commit keeps its own hold)
    if (!flipped)
        return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
    return {};
}

std::expected<void, std::error_code> DrmDevice::flip(uint32_t fb_id, void* user_data) noexcept {
    return flipOutput(0, fb_id, user_data);
}

// ─────────────────────────── Hardware Cursor ──────────────────────────────
// All cursor glyphs (including the anti-aliased arrow) live in cursor_glyphs.cc
// so they can be unit-previewed without a display; see freebsdx-cursor-preview.

std::expected<void, std::error_code> DrmDevice::initCursor(float scale) noexcept {
    // Free any previous cursor buffer before re-initialising (called on hot-plug).
    if (cursor_.mapped && cursor_.mapped != MAP_FAILED) {
        munmap(cursor_.mapped, kCursorSize * cursor_.pitch);
        cursor_.mapped = nullptr;
    }
    if (cursor_.gem_handle) {
        struct drm_mode_destroy_dumb dreq{};
        dreq.handle = cursor_.gem_handle;
        drmIoctl(fd_.get(), DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
        cursor_.gem_handle = 0;
    }

    // Allocate 64×64 ARGB8888 dumb buffer (hardware cursors must be power-of-two).
    struct drm_mode_create_dumb creq{};
    creq.width = kCursorSize; creq.height = kCursorSize; creq.bpp = 32;
    if (drmIoctl(fd_.get(), DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
        return std::unexpected(std::error_code(errno, std::generic_category()));

    cursor_.gem_handle = creq.handle;
    cursor_.pitch      = creq.pitch;

    // Map for CPU writes.
    struct drm_mode_map_dumb mreq{};
    mreq.handle = cursor_.gem_handle;
    if (drmIoctl(fd_.get(), DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
        return std::unexpected(std::error_code(errno, std::generic_category()));

    cursor_.mapped = mmap(nullptr, kCursorSize * cursor_.pitch,
                          PROT_READ | PROT_WRITE, MAP_SHARED, fd_.get(), mreq.offset);
    if (cursor_.mapped == MAP_FAILED) {
        cursor_.mapped = nullptr;
        return std::unexpected(std::error_code(errno, std::generic_category()));
    }

    // Render the anti-aliased pointer arrow, scaled to the display's logical→
    // physical pixel ratio (base ~27px tall at 1×; clamp so it fits 64×64).
    scale = std::clamp(scale, 0.5f, 2.0f);

    auto* pixels = static_cast<uint32_t*>(cursor_.mapped);
    std::memset(pixels, 0, kCursorSize * cursor_.pitch);
    const uint32_t stride = cursor_.pitch / sizeof(uint32_t);

    int32_t hot_px = 0, hot_py = 0;
    DrawArrow(pixels, stride, kCursorSize, scale, hot_px, hot_py);

    cursor_.hot_x = hot_px;
    cursor_.hot_y = hot_py;

    // Upload cursor image to every active CRTC.
    for (const auto& out : outputs_) {
        if (!out.active) continue;
        if (drmModeSetCursor2(fd_.get(), out.crtc_id,
                              cursor_.gem_handle, kCursorSize, kCursorSize,
                              hot_px, hot_py) != 0) {
            std::cerr << "[drm] drmModeSetCursor2 failed on crtc "
                      << out.crtc_id << ": " << strerror(errno) << "\n";
        }
    }
    std::cout << "[drm] Hardware cursor initialized (" << kCursorSize
              << "×" << kCursorSize << " dumb buffer, scale=" << scale << ").\n";
    return {};
}

void DrmDevice::moveCursor(size_t output_idx, int32_t x, int32_t y) noexcept {
    if (output_idx >= outputs_.size() || !outputs_[output_idx].active) return;
    cursor_at_[outputs_[output_idx].crtc_id] = {x, y};
    // (The kernel puts the picture's corner there, not its hot spot.)
    drmModeMoveCursor(fd_.get(), outputs_[output_idx].crtc_id, x - cursor_.hot_x, y - cursor_.hot_y);
}

void DrmDevice::hideCursor(size_t output_idx) noexcept {
    if (output_idx >= outputs_.size()) return;
    drmModeSetCursor2(fd_.get(), outputs_[output_idx].crtc_id, 0, 0, 0, 0, 0);
}

void DrmDevice::showCursor(size_t output_idx) noexcept {
    cursor_hidden_ = false;
    if (output_idx >= outputs_.size() || !outputs_[output_idx].active) return;
    if (!cursor_.gem_handle) return;
    drmModeSetCursor2(fd_.get(), outputs_[output_idx].crtc_id,
                      cursor_.gem_handle, kCursorSize, kCursorSize,
                      cursor_.hot_x, cursor_.hot_y);
}

// ─────────────────────────── VRR / Adaptive Sync ─────────────────────────────

uint64_t DrmDevice::monitorKey(size_t output_idx) const noexcept {
    if (output_idx >= outputs_.size()) return 1;
    for (const DrmObject& c : connectors_)
        if (c.id_ == outputs_[output_idx].connector_id) return keyOf(c, edidOf(fd_.get(), c));
    return 1;
}

bool DrmDevice::isVrrCapable(size_t output_idx) const noexcept {
    if (output_idx >= outputs_.size()) return false;
    const Output& out = outputs_[output_idx];
    if (out.crtc_index >= crtcs_.size()) return false;
    // The kernel exposes VRR_ENABLED as a CRTC property only when the
    // connector and encoder support adaptive sync.
    return crtcs_[out.crtc_index].props_.count("VRR_ENABLED") > 0;
}

std::expected<void, std::error_code> DrmDevice::setVrrEnabled(size_t output_idx, bool enable) noexcept {
    if (output_idx >= outputs_.size())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    Output& out = outputs_[output_idx];
    if (!out.active)
        return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));
    if (out.crtc_index >= crtcs_.size())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    uint32_t vrr_prop = getPropertyId(crtcs_[out.crtc_index], "VRR_ENABLED");
    if (vrr_prop == 0) {
        std::cerr << "[drm] VRR_ENABLED property not found on CRTC "
                  << out.crtc_id << " — output does not support VRR\n";
        return std::unexpected(std::make_error_code(std::errc::not_supported));
    }

    drmModeAtomicReqPtr req = allocateAtomicReq();
    if (!req) return std::unexpected(std::make_error_code(std::errc::not_enough_memory));

    drmModeAtomicAddProperty(req, out.crtc_id, vrr_prop, enable ? 1 : 0);

    // Non-modeset commit — no screen blank, takes effect at next vblank.
    if (!commitAtomic(req, DRM_MODE_ATOMIC_NONBLOCK, nullptr))
        return std::unexpected(std::error_code(errno, std::generic_category()));

    out.vrr_enabled = enable;
    std::cout << "[drm] VRR " << (enable ? "enabled" : "disabled")
              << " on output " << output_idx
              << " (CRTC " << out.crtc_id << ")\n";
    return {};
}

// ─────────────────────────────────── HDR Output ──────────────────────────────

bool DrmDevice::isHdrCapable(size_t output_idx) const noexcept {
    if (output_idx >= outputs_.size()) return false;
    const Output& out = outputs_[output_idx];
    // HDR_OUTPUT_METADATA is a CONNECTOR property (not CRTC like VRR_ENABLED).
    for (const auto& conn : connectors_) {
        if (conn.id_ == out.connector_id)
            return conn.props_.count("HDR_OUTPUT_METADATA") > 0;
    }
    return false;
}

std::expected<void, std::error_code>
DrmDevice::setHdrEnabled(size_t output_idx, bool enable, uint32_t max_luminance_nits) noexcept {
    if (output_idx >= outputs_.size())
        return std::unexpected(std::make_error_code(std::errc::invalid_argument));

    Output& out = outputs_[output_idx];
    if (!out.active)
        return std::unexpected(std::make_error_code(std::errc::device_or_resource_busy));

    // Find the connector DrmObject for this output.
    DrmObject* conn_obj = nullptr;
    for (auto& conn : connectors_) {
        if (conn.id_ == out.connector_id) { conn_obj = &conn; break; }
    }
    if (!conn_obj)
        return std::unexpected(std::make_error_code(std::errc::no_such_device));

    uint32_t hdr_prop = getPropertyId(*conn_obj, "HDR_OUTPUT_METADATA");
    if (hdr_prop == 0) {
        std::cerr << "[drm] HDR_OUTPUT_METADATA property not found on connector "
                  << out.connector_id << " — output does not support HDR\n";
        return std::unexpected(std::make_error_code(std::errc::not_supported));
    }

    // Destroy any existing metadata blob before creating a new one.
    if (out.hdr_metadata_blob_id != 0) {
        drmModeDestroyPropertyBlob(fd_.get(), out.hdr_metadata_blob_id);
        out.hdr_metadata_blob_id = 0;
    }

    drmModeAtomicReqPtr req = allocateAtomicReq();
    if (!req) return std::unexpected(std::make_error_code(std::errc::not_enough_memory));

    if (enable) {
        uint32_t nits = (max_luminance_nits == 0) ? 1000u : max_luminance_nits;

        // Build HDR10 static metadata (SMPTE ST 2084 / PQ, BT.2020 primaries, D65 white).
        hdr_output_metadata meta{};
        meta.metadata_type = 1; // HDR_STATIC_METADATA_TYPE1
        auto& info = meta.hdmi_metadata_type1;
        info.eotf          = 2; // SMPTE ST 2084 (Perceptual Quantiser)
        info.metadata_type = 0; // Static Metadata Descriptor Type 1

        // BT.2020 color primaries in units of 0.00002 (1.0 = 50000).
        info.display_primaries[0] = { 35400, 14600 }; // Red
        info.display_primaries[1] = {  8500, 39850 }; // Green
        info.display_primaries[2] = {  6550,  2300 }; // Blue
        info.white_point          = { 15635, 16450 }; // D65

        // Luminance values.  max in cd/m², min in 0.0001 cd/m² units.
        info.max_display_mastering_luminance =
            static_cast<uint16_t>(std::min<uint32_t>(nits, 65535u));
        info.min_display_mastering_luminance = 50;  // 0.005 cd/m²
        info.max_cll  = static_cast<uint16_t>(std::min<uint32_t>(nits, 65535u));
        info.max_fall = static_cast<uint16_t>(std::min<uint32_t>(nits / 4, 65535u));

        uint32_t blob_id = 0;
        if (drmModeCreatePropertyBlob(fd_.get(), &meta, sizeof(meta), &blob_id) != 0) {
            drmModeAtomicFree(req);
            return std::unexpected(std::error_code(errno, std::generic_category()));
        }
        out.hdr_metadata_blob_id = blob_id;
        drmModeAtomicAddProperty(req, out.connector_id, hdr_prop, blob_id);
    } else {
        // Disable: clear the property (pass 0).
        drmModeAtomicAddProperty(req, out.connector_id, hdr_prop, 0);
    }

    // Non-modeset commit — connector property update takes effect at next vblank.
    if (!commitAtomic(req, DRM_MODE_ATOMIC_NONBLOCK, nullptr))
        return std::unexpected(std::error_code(errno, std::generic_category()));

    out.hdr_enabled = enable;
    std::cout << "[drm] HDR " << (enable ? "enabled" : "disabled")
              << " on output " << output_idx
              << " (connector " << out.connector_id << ", " << max_luminance_nits << " nits)\n";
    return {};
}

void DrmDevice::hideCursorAll() noexcept {
    cursor_hidden_ = true;
    for (size_t i = 0; i < outputs_.size(); ++i) hideCursor(i);
}

void DrmDevice::showCursorAll() noexcept {
    for (size_t i = 0; i < outputs_.size(); ++i) showCursor(i);
}

// The laptop's own screen, its lid shut: asleep, on a picture of its own. (Turned off
// altogether, it shows the text console; and that happens too when the picture it's on is
// thrown away, as all of ours are after a rescan.)
bool DrmDevice::leaveDark(const Output& panel) noexcept {
    destroyDumbFrame(dark_frame_);
    if (!createDumbFrame(panel.mode.width_, panel.mode.height_, dark_frame_)) return false;
    drmModeAtomicReqPtr req = allocateAtomicReq();
    if (!req) return false;
    addPlaneProps(req, panel, dark_frame_.fb_id);
    if (!commitAtomic(req, 0, nullptr) || !setConnectorDpms(panel.connector_id, false)) return false;
    dark_panel_ = panel.connector_id;
    return true;
}

bool DrmDevice::setConnectorDpms(uint32_t connector_id, bool on) noexcept {
    DrmObject conn; conn.id_ = connector_id; conn.type_ = DRM_MODE_OBJECT_CONNECTOR;
    fetchObjectProperties(conn);
    const uint32_t prop = getPropertyId(conn, "DPMS");
    const std::lock_guard<std::mutex> lock(going_off_->busy);
    if (prop && drmModeConnectorSetProperty(fd_.get(), connector_id, prop, on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF) == 0) return true;
    std::cerr << "[xserver] DPMS " << (on ? "on" : "off") << " failed on connector " << connector_id << ": " << std::strerror(errno) << "\n";
    return false;
}

void DrmDevice::displaysOff() noexcept {
    // Which, and by which property: asked here, so that the thread has only to switch them
    // off. A descriptor of its own: this device may be gone before it's done.
    std::vector<std::pair<uint32_t, uint32_t>> off;
    for (const auto& out : outputs_) {
        if (isTelevision(out.connector_id)) {
            std::cout << "[xserver] connector " << out.connector_id << " is a television: kept on, black\n";
            continue;
        }
        DrmObject conn; conn.id_ = out.connector_id; conn.type_ = DRM_MODE_OBJECT_CONNECTOR;
        fetchObjectProperties(conn);
        if (const uint32_t prop = getPropertyId(conn, "DPMS")) off.emplace_back(out.connector_id, prop);
    }
    if (off.empty()) return;
    auto fd = std::make_shared<UniqueFd>(::fcntl(fd_.get(), F_DUPFD_CLOEXEC, 0));
    if (!*fd) {
        (void)setDpms(false);
        return;
    }
    going_off_->wanted = true;
    aside([st = going_off_, fd, off = std::move(off)] {
        const std::lock_guard<std::mutex> lock(st->busy);
        for (const auto& [connector, prop] : off)
            if (st->wanted && drmModeConnectorSetProperty(fd->get(), connector, prop, DRM_MODE_DPMS_OFF) != 0)
                std::cerr << "[xserver] DPMS off failed on connector " << connector << ": " << std::strerror(errno) << "\n";
    });
}

bool DrmDevice::setDpms(bool on) noexcept {
    if (on) going_off_->wanted = false;   // (one still to go off doesn't)
    bool all = true;
    for (const auto& out : outputs_) {
        // A television keeps its (black) picture: switched off, it may switch
        // itself off for good (edid_name.h).
        if (!on && isTelevision(out.connector_id)) {
            std::cout << "[xserver] connector " << out.connector_id << " is a television: kept on, black\n";
            continue;
        }
        all = setConnectorDpms(out.connector_id, on) && all;
    }
    return all;
}

bool DrmDevice::isTelevision(uint32_t connector_id) const noexcept {
    const auto c = std::ranges::find_if(connectors_, [&](const DrmObject& o) { return o.id_ == connector_id; });
    return c != connectors_.end() && fbx::xserver::isTelevision(edidOf(fd_.get(), *c));
}

std::optional<DrmDevice::HandedPointer> DrmDevice::handedPointer() const noexcept {
    drmModePlaneRes* res = drmModeGetPlaneResources(fd_.get());
    if (!res) return std::nullopt;
    std::optional<HandedPointer> found;
    for (uint32_t i = 0; i < res->count_planes && !found; ++i) {
        drmModeObjectProperties* props = drmModeObjectGetProperties(fd_.get(), res->planes[i], DRM_MODE_OBJECT_PLANE);
        if (!props) continue;
        uint64_t type = ~0ull, crtc = 0, fb = 0;
        int64_t x = 0, y = 0;
        for (uint32_t k = 0; k < props->count_props; ++k) {
            drmModePropertyRes* p = drmModeGetProperty(fd_.get(), props->props[k]);
            if (!p) continue;
            const std::string_view name = p->name;
            const uint64_t v = props->prop_values[k];
            if (name == "type") type = v;
            else if (name == "CRTC_ID") crtc = v;
            else if (name == "FB_ID") fb = v;
            else if (name == "CRTC_X") x = static_cast<int64_t>(v);
            else if (name == "CRTC_Y") y = static_cast<int64_t>(v);
            drmModeFreeProperty(p);
        }
        drmModeFreeObjectProperties(props);
        if (type != DRM_PLANE_TYPE_CURSOR || !crtc || !fb) continue;
        // (It's on every screen, each at its own place: off the others' edges.)
        for (size_t o = 0; o < outputs_.size(); ++o) {
            const auto& m = outputs_[o].mode;
            const int64_t tip_x = x + kArrowTip, tip_y = y + kArrowTip;
            if (outputs_[o].crtc_id != crtc || tip_x < 0 || tip_y < 0 || tip_x >= m.width_ || tip_y >= m.height_) continue;
            found = HandedPointer{o, static_cast<int32_t>(x), static_cast<int32_t>(y)};
            break;
        }
    }
    drmModeFreePlaneResources(res);
    return found;
}

std::optional<DrmDevice::CursorPicture> DrmDevice::cursorPicture() const noexcept {
    if (!cursor_.mapped || cursor_.mapped == MAP_FAILED) return std::nullopt;
    return CursorPicture{static_cast<const uint32_t*>(cursor_.mapped), cursor_.pitch / 4, kCursorSize, cursor_.hot_x, cursor_.hot_y};
}

void DrmDevice::setCursorShape(uint32_t shape, float scale) noexcept {
    if (!cursor_.mapped || cursor_.mapped == MAP_FAILED) return;

    scale = std::clamp(scale, 0.5f, 2.0f);

    // Drawn beside the one that's on the screen, and then put in its place: cleared and drawn
    // there, it blinked, or showed in part, whenever the screen was refreshed meanwhile.
    static std::array<uint32_t, size_t{kCursorSize} * kCursorSize> drawn;
    drawn.fill(0);
    int32_t hot_x = 0, hot_y = 0;
    DrawCursorShape(shape, scale, drawn.data(), kCursorSize, kCursorSize, hot_x, hot_y);
    for (uint32_t y = 0; y < kCursorSize; ++y)
        std::memcpy(static_cast<uint8_t*>(cursor_.mapped) + size_t{y} * cursor_.pitch, drawn.data() + size_t{y} * kCursorSize, kCursorSize * sizeof(uint32_t));

    cursor_.hot_x = hot_x;
    cursor_.hot_y = hot_y;
    if (cursor_hidden_) return;        // (shown as this when it's back)

    for (const auto& out : outputs_) {
        if (!out.active) continue;
        drmModeSetCursor2(fd_.get(), out.crtc_id,
                          cursor_.gem_handle, kCursorSize, kCursorSize,
                          hot_x, hot_y);
        if (const auto at = cursor_at_.find(out.crtc_id); at != cursor_at_.end())
            drmModeMoveCursor(fd_.get(), out.crtc_id, at->second.first - hot_x, at->second.second - hot_y);
    }
}

} // namespace fbx::xserver
