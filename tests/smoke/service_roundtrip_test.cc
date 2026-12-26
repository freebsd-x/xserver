// Integration smoke test for XBus service handlers.
//
// Unit tests cover each service's pure logic (parsers/formatters); this test
// covers the seam they can't: a real request sent over a socket, dispatched to a
// service's handleMessage(), producing a correctly *framed* reply — full 300-byte
// XBusMessage, echoed transaction_id_, right service_name_/opcode_, decodable
// payload. That framing seam is exactly where the historical bugs lived (payload-
// only replies, missing transaction_id echo). No compositor, Vulkan, or DRM —
// just a socketpair(), like ipc_pipeline_test.
//
// Services are driven directly (not through the dispatcher, which pulls in the
// whole compositor); the dispatcher's strcmp routing is validated by its compile.

#include "xserver/refused.h"
#include "xserver/ipc_socket.h"
#include "xkit/translator.h"
#include "xserver/words.h"
#include "xserver/netconn_service.h"
#include "xserver/proxy_service.h"
#include "xserver/wol_service.h"
#include "xserver/sysinfo_service.h"
#include "xserver/mounted_vol_service.h"
#include "xserver/process_service.h"
#include "xserver/syslog_service.h"
#include "xserver/usb_service.h"
#include "xserver/smart_service.h"
#include "xserver/kmod_service.h"
#include "xserver/sysadmin_services.h"
#include "xserver/user_services.h"
#include "xserver/device_services.h"
#include "xserver/infra_services.h"
#include "xserver/personal_services.h"
#include "xserver/notif_services.h"
#include "xserver/notification_service.h"
#include "xserver/desktop_services.h"
#include "xserver/extras_services.h"
#include "shared/ime_text.h"
#include "xserver/ime_service.h"
#include "xserver/login_items_service.h"
#include "xserver/shortcuts.h"
#include "xserver/mime_service.h"
#include "xserver/opt_storage_service.h"
#include "xserver/trusted_devices_service.h"
#include "xserver/default_apps_service.h"
#include "xserver/keyboard_shortcuts_service.h"
#include "xserver/lock_service.h"
#include "xserver/battery_health_service.h"
#include "xserver/gpu_monitor_service.h"
#include "xserver/frame_perf_service.h"
#include "xserver/battery_drain_service.h"
#include "xserver/keymap_service.h"
#include "xserver/adblock_service.h"
#include "xserver/adblock_apply.h"
#include "xserver/consent_broker.h"
#include "xserver/speech.h"
#include "xserver/location_service.h"
#include "xserver/kbd_backlight_service.h"
#include "xserver/energy_service.h"
#include "xserver/color_profile_service.h"
#include "xserver/dns_config_service.h"
#include "xserver/firewall_service.h"
#include "xserver/backlight_service.h"
#include "xserver/display_arrange_service.h"
#include "xserver/datasaver_service.h"
#include "xserver/dnd_service.h"
#include "xserver/micmute_service.h"
#include "xserver/rotation_lock_service.h"
#include "xserver/wakelock_service.h"
#include "xserver/accessibility_service.h"
#include "xserver/scrolldir_service.h"
#include "xserver/micmute_service.h"
#include "xserver/gps_service.h"
#include "xserver/clipboard_service.h"
#include "xserver/clipboard_history_service.h"
#include "xserver/gamemode_service.h"
#include "xserver/timezone_service.h"
#include "xserver/disk_usage_service.h"
#include "xserver/thermal_service.h"
#include "xserver/mem_pressure_service.h"
#include "xserver/cursor_size_service.h"
#include "xserver/text_size_service.h"
#include "xserver/screen_timeout_service.h"
#include "xserver/pointer_service.h"
#include "xserver/color_filter_service.h"
#include "xserver/night_shift_service.h"
#include "xserver/proc_enum.h"
#include "xserver/nightlight_service.h"
#include "xserver/touchpad_service.h"
#include "xserver/display_scale_service.h"
#include "xserver/system_sounds_service.h"
#include "xserver/privacy_service.h"
#include "xserver/camera_service.h"
#include "xserver/focus_mode_service.h"
#include "xserver/auto_brightness_service.h"
#include "xserver/refresh_rate_service.h"
#include "xserver/dock_service.h"
#include "xserver/gesture_service.h"
#include "xserver/a11y_settings_service.h"
#include "xserver/update_channel_service.h"
#include "xserver/spatial_audio_service.h"
#include "xserver/stylus_service.h"
#include "xserver/config_service.h"
#include <fstream>
#include <filesystem>
#include "xserver/unique_fd.h"
#include "shared/protocol.h"
#include <gtest/gtest.h>
#include <algorithm>
#include <ctime>
#include <csignal>
#include <sys/wait.h>

#include <sys/socket.h>
#include <poll.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sstream>
#include <climits>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include "xserver/app_sandbox_service.h"
#include "xserver/async_shell.h"
#include <chrono>
#include <atomic>
#include <thread>
#include <span>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <array>

namespace fbx::xserver {
// What the shell alone is told (the input method's list of choices).
std::vector<shared::XBusMessage> g_to_shell;
bool SendToShell(const shared::XBusMessage& m) { g_to_shell.push_back(m); return true; }
void tellClipboardChanged(const IpcSocket*, bool) {}
}  // namespace fbx::xserver

// Counts LockService::lock() calls (lock_service_stub.cc).
namespace fbx::xserver { extern std::atomic<int> g_stub_lock_calls; }
// (The real one puts notices on a screen; the calendar posts its reminders with it.)
uint32_t fbx::xserver::NotificationService::post(fbx::shared::NotificationPayload, const std::string&, const std::string&) noexcept { return 1; }

using namespace fbx::xserver;
using namespace fbx::shared;

namespace {

// peer = the end the test reads the reply from; svc = the end the service writes
// to (handed to handleMessage as the "client").
struct Pipe {
    IpcSocket peer;
    std::shared_ptr<IpcSocket> svc;
};
Pipe makePipe() {
    int sv[2];
    EXPECT_EQ(socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, sv), 0)
        << strerror(errno);
    return Pipe{IpcSocket{UniqueFd{sv[0]}},
                std::make_shared<IpcSocket>(IpcSocket{UniqueFd{sv[1]}})};
}

XBusMessage makeReq(const char* service, uint32_t opcode, uint32_t tid,
                    const void* payload = nullptr, size_t len = 0) {
    XBusMessage m{};
    m.magic_          = XBUS_MAGIC;
    m.transaction_id_ = tid;
    m.opcode_         = opcode;
    std::strncpy(m.service_name_, service, sizeof(m.service_name_) - 1);
    if (payload && len) std::memcpy(m.payload_, payload, std::min(len, sizeof(m.payload_)));
    return m;
}

// Read one reply datagram and validate the common framing invariants.
XBusMessage recvReply(IpcSocket& s, const char* service, uint32_t opcode, uint32_t tid) {
    auto r = s.receiveMessage();
    EXPECT_TRUE(r.has_value()) << (r ? "" : r.error().message());
    XBusMessage m{};
    if (r.has_value()) {
        EXPECT_EQ(r->first.size(), sizeof(XBusMessage))     // full frame, not payload-only
            << "reply must be a full 300-byte XBusMessage";
        std::memcpy(&m, r->first.data(), std::min(sizeof(m), r->first.size()));
        EXPECT_EQ(m.transaction_id_, tid) << "transaction_id_ must be echoed";
        EXPECT_STREQ(m.service_name_, service);
        EXPECT_EQ(m.opcode_, opcode);
    }
    return m;
}

// Isolate persisted config (~/.freebsdx-*) into a throwaway HOME.
class ServiceRoundtrip : public ::testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/fbxsvc.XXXXXX";
        char* dir = mkdtemp(tmpl);
        ASSERT_NE(dir, nullptr) << strerror(errno);
        home_ = dir;
        setenv("HOME", home_.c_str(), 1);
    }
    void TearDown() override {
        // best-effort cleanup of everything the services wrote under HOME
        std::error_code ec;
        std::filesystem::remove_all(home_, ec);
    }
    std::string home_;
};

// ── NetConns: read-list framing ───────────────────────────────────────────────
// Content depends on the host's sockets (may be empty if sockstat is absent) —
// what we lock down is that the reply is a well-framed ConnPage for the request.

TEST_F(ServiceRoundtrip, NetConnsListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.NetConns",
                              static_cast<uint32_t>(NetConnOpcode::ListConns),
                              0x11110001, &page, sizeof(page));
    NetConnService::handleMessage(req, p.svc);

    XBusMessage rep = recvReply(p.peer, "com.freebsdx.NetConns",
                                static_cast<uint32_t>(NetConnOpcode::ListConns), 0x11110001);
    ConnPage cp{};
    std::memcpy(&cp, rep.payload_, sizeof(cp));
    EXPECT_EQ(cp.page_, 0u);
    EXPECT_LE(cp.count_, 3u);
    if (cp.total_ <= 3) EXPECT_EQ(cp.has_more_, 0u);  // single page ⇒ no more
}

// ── Proxy: SetConfig → GetConfig round-trip (handler + framing + persistence) ──

TEST_F(ServiceRoundtrip, ProxySetThenGet) {
    ProxyConfig set{};
    set.mode_       = 2;  // Manual
    std::strcpy(set.http_host_, "proxy.test");
    set.http_port_  = 8080;
    set.https_port_ = 8443;
    std::strcpy(set.no_proxy_, "localhost,10.0.0.0/8");

    {
        auto p = makePipe();
        XBusMessage req = makeReq("com.freebsdx.Proxy",
                                  static_cast<uint32_t>(ProxyOpcode::SetConfig),
                                  0x22220001, &set, sizeof(set));
        ProxyService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.Proxy",
                  static_cast<uint32_t>(ProxyOpcode::SetConfig), 0x22220001);
    }
    {
        auto p = makePipe();
        XBusMessage req = makeReq("com.freebsdx.Proxy",
                                  static_cast<uint32_t>(ProxyOpcode::GetConfig),
                                  0x22220002);
        ProxyService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Proxy",
                                    static_cast<uint32_t>(ProxyOpcode::GetConfig), 0x22220002);
        ProxyConfig got{};
        std::memcpy(&got, rep.payload_, sizeof(got));
        EXPECT_EQ(got.mode_, 2u);
        EXPECT_STREQ(got.http_host_, "proxy.test");   // survived persist round-trip
        EXPECT_EQ(got.http_port_, 8080);
        EXPECT_EQ(got.https_port_, 8443);
        EXPECT_STREQ(got.no_proxy_, "localhost,10.0.0.0/8");
    }
}

// ── WakeOnLan: AddTarget → ListTargets round-trip ─────────────────────────────

TEST_F(ServiceRoundtrip, WolAddThenList) {
    WakeOnLanTarget tgt{};
    std::strcpy(tgt.name_, "nas");
    std::strcpy(tgt.mac_, "AA:BB:CC:DD:EE:FF");
    {
        auto p = makePipe();
        XBusMessage req = makeReq("com.freebsdx.WakeOnLan",
                                  static_cast<uint32_t>(WakeOnLanOpcode::AddTarget),
                                  0x33330001, &tgt, sizeof(tgt));
        WakeOnLanService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.WakeOnLan",
                  static_cast<uint32_t>(WakeOnLanOpcode::AddTarget), 0x33330001);
    }
    {
        auto p = makePipe();
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.WakeOnLan",
                                  static_cast<uint32_t>(WakeOnLanOpcode::ListTargets),
                                  0x33330002, &page, sizeof(page));
        WakeOnLanService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.WakeOnLan",
                                    static_cast<uint32_t>(WakeOnLanOpcode::ListTargets), 0x33330002);
        WakeOnLanPage wp{};
        std::memcpy(&wp, rep.payload_, sizeof(wp));
        EXPECT_GE(wp.total_, 1u);
        EXPECT_EQ(wp.valid_, 1u);
        EXPECT_STREQ(wp.name_, "nas");
        EXPECT_STREQ(wp.mac_, "AA:BB:CC:DD:EE:FF");
    }
}

// ── SysInfo: GetInfo returns a well-framed SysInfoState ───────────────────────

TEST_F(ServiceRoundtrip, SysInfoGetInfo) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.SysInfo",
                              static_cast<uint32_t>(SysInfoOpcode::GetInfo), 0x55550001);
    SysInfoService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.SysInfo",
                                static_cast<uint32_t>(SysInfoOpcode::GetInfo), 0x55550001);
    SysInfoState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    // On the build host these are populated; assert the frame is sane + read.
    EXPECT_GT(st.cpu_cores_, 0u);
    EXPECT_NE(st.os_version_[0], '\0');   // e.g. "FreeBSD 15.0-…"
}

// ── MountedVolumes: ListVolumes returns a well-framed VolumePage ──────────────

TEST_F(ServiceRoundtrip, MountedVolumesList) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.MountedVolumes",
                              static_cast<uint32_t>(MountedVolOpcode::ListVolumes),
                              0x66660001, &page, sizeof(page));
    MountedVolService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.MountedVolumes",
                                static_cast<uint32_t>(MountedVolOpcode::ListVolumes), 0x66660001);
    VolumePage vp{};
    std::memcpy(&vp, rep.payload_, sizeof(vp));
    EXPECT_EQ(vp.page_, 0u);
    EXPECT_LE(vp.count_, 3u);
    EXPECT_GT(vp.total_, 0u);             // at least the root filesystem is mounted
}

// ── Process: ListTop returns a well-framed ProcessPage ────────────────────────

TEST_F(ServiceRoundtrip, ProcessListTop) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Process",
                              static_cast<uint32_t>(ProcessOpcode::ListTop),
                              0x77770001, &page, sizeof(page));
    ProcessService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Process",
                                static_cast<uint32_t>(ProcessOpcode::ListTop), 0x77770001);
    ProcessPage pp{};
    std::memcpy(&pp, rep.payload_, sizeof(pp));
    EXPECT_GT(pp.total_, 0u);              // this test process at least
    EXPECT_LE(pp.count_, 3u);
    if (pp.count_ >= 2)                    // sorted by CPU descending
        EXPECT_GE(pp.entries_[0].cpu_pct10_, pp.entries_[1].cpu_pct10_);
}

TEST_F(ServiceRoundtrip, ProcessNamesOwnerAndState) {
    const auto all = fbx::xserver::proc::enumerateProcesses();
    const auto me = std::find_if(all.begin(), all.end(), [](const auto& e) { return e.pid_ == static_cast<uint32_t>(::getpid()); });
    ASSERT_NE(me, all.end());
    EXPECT_NE(me->user_[0], '\0');
    EXPECT_NE(me->state_, 0u);
    for (const auto& e : all) EXPECT_STRNE(e.name_, "idle");
}

TEST_F(ServiceRoundtrip, LoadCountsUp) {
    const auto a = ProcessService::load();
    volatile uint64_t sum = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
    while (std::chrono::steady_clock::now() < until) sum = sum + 1;
    const auto b = ProcessService::load();
    EXPECT_GE(b.at_ms_, a.at_ms_ + 140);
    EXPECT_GT(b.cpu_busy_, a.cpu_busy_);
    EXPECT_GE(b.cpu_all_ - a.cpu_all_, b.cpu_busy_ - a.cpu_busy_);
    EXPECT_GT(a.mem_used_, 0u);
    EXPECT_LT(a.mem_used_, a.mem_all_);
    EXPECT_GE(b.disk_read_, a.disk_read_);
    EXPECT_GE(b.net_in_, a.net_in_);
    const auto all = fbx::xserver::proc::enumerateProcesses();
    for (const auto& e : all) if (e.pid_ == static_cast<uint32_t>(::getpid())) EXPECT_EQ(e.mine_, 1);
    for (const auto& e : all) if (e.pid_ == 1 && ::getuid() != 0) EXPECT_EQ(e.mine_, 0);
}

TEST_F(ServiceRoundtrip, ProcessesAreListedOnceNotPerThread) {
    std::atomic<bool> stop{false};
    std::thread other([&] { while (!stop) ::usleep(1000); });
    const auto all = fbx::xserver::proc::enumerateProcesses();
    stop = true;
    other.join();
    EXPECT_EQ(std::count_if(all.begin(), all.end(), [](const auto& e) { return e.pid_ == static_cast<uint32_t>(::getpid()); }), 1);
}

TEST_F(ServiceRoundtrip, ProcessKillSaysHowItWent) {
    auto kill = [&](uint32_t pid) {
        auto p = makePipe();
        ProcessKillRequest kr{}; kr.pid_ = pid; kr.signal_ = 15;
        XBusMessage req = makeReq("com.freebsdx.Process", static_cast<uint32_t>(ProcessOpcode::Kill), 0x77770002, &kr, sizeof(kr));
        ProcessService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Process", static_cast<uint32_t>(ProcessOpcode::Kill), 0x77770002);
        ProcessKillResult res{};
        std::memcpy(&res, rep.payload_, sizeof(res));
        return res;
    };
    const pid_t child = ::fork();
    if (child == 0) { for (;;) ::pause(); }
    ASSERT_GT(child, 0);
    EXPECT_EQ(kill(static_cast<uint32_t>(child)).ok_, 1u);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_TRUE(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    EXPECT_EQ(kill(static_cast<uint32_t>(child)).ok_, 0u);          // gone
    EXPECT_EQ(kill(static_cast<uint32_t>(::getpid())).ok_, 0u);     // the desktop itself
    // init, and what kill(2) would take for a group or for everyone.
    for (uint32_t pid : {0u, 1u, 0xFFFFFFFFu, 0x80000001u}) {
        const auto res = kill(pid);
        EXPECT_EQ(res.ok_, 0u) << pid;
        EXPECT_NE(res.message_[0], '\0') << pid;
    }
}

// ── USB: all three enumeration services return well-framed pages ──────────────
// Drives real usbconfig(8) on the build host; asserts framing + page invariants
// rather than a device count (CI/containers may have none).

TEST_F(ServiceRoundtrip, UsbListDevicesFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Usb",
                              static_cast<uint32_t>(UsbOpcode::ListDevices),
                              0x5b000001, &page, sizeof(page));
    UsbService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Usb",
                                static_cast<uint32_t>(UsbOpcode::ListDevices), 0x5b000001);
    UsbDevicePage dp{};
    std::memcpy(&dp, rep.payload_, sizeof(dp));
    EXPECT_EQ(dp.page_, 0u);
    EXPECT_LE(dp.count_, 1u);                             // one device per page
    EXPECT_EQ(dp.count_, dp.total_ > 0 ? 1u : 0u);
    if (dp.total_ > 1) EXPECT_EQ(dp.has_more_, 1u);
}

TEST_F(ServiceRoundtrip, UsbDevicesPageOfThree) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.UsbDevices",
                              static_cast<uint32_t>(UsbDevOpcode::ListDevices),
                              0x5b000002, &page, sizeof(page));
    UsbDevicesService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.UsbDevices",
                                static_cast<uint32_t>(UsbDevOpcode::ListDevices), 0x5b000002);
    UsbDevPage dp{};
    std::memcpy(&dp, rep.payload_, sizeof(dp));
    EXPECT_EQ(dp.page_, 0u);
    EXPECT_LE(dp.count_, 3u);                             // up to three entries per page
    EXPECT_EQ(dp.count_, std::min<uint32_t>(dp.total_, 3u));
}

TEST_F(ServiceRoundtrip, UsbDeviceDetailFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.UsbDevice",
                              static_cast<uint32_t>(UsbDeviceOpcode::ListDevices),
                              0x5b000003, &page, sizeof(page));
    UsbDeviceService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.UsbDevice",
                                static_cast<uint32_t>(UsbDeviceOpcode::ListDevices), 0x5b000003);
    UsbDeviceDetailPage dp{};
    std::memcpy(&dp, rep.payload_, sizeof(dp));
    EXPECT_EQ(dp.page_, 0u);
    EXPECT_EQ(dp.valid_, dp.total_ > 0 ? 1u : 0u);        // valid iff a device exists at page 0
}

// ── DisplayArrange: GetLayout framing + a provider feeds real outputs ─────────

TEST_F(ServiceRoundtrip, DisplayArrangeGetLayout) {
    // No provider wired in the test harness → empty layout (valid_=0).
    DisplayArrangeService::init(nullptr);
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.DisplayArrange",
                              static_cast<uint32_t>(DisplayArrangeOpcode::GetLayout),
                              0x77000001, &page, sizeof(page));
    DisplayArrangeService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.DisplayArrange",
                                static_cast<uint32_t>(DisplayArrangeOpcode::GetLayout), 0x77000001);
    DisplayOutputPage dp{};
    std::memcpy(&dp, rep.payload_, sizeof(dp));
    EXPECT_EQ(dp.total_, 0u);
    EXPECT_EQ(dp.valid_, 0u);

    // With a provider, GetLayout reports its outputs.
    DisplayArrangeService::init([]() {
        disparrange::ArrangeOutput o; o.width = 1920; o.height = 1080;
        o.primary = true; o.name = "output-0";
        return std::vector<disparrange::ArrangeOutput>{o};
    });
    DisplayArrangeService::handleMessage(req, p.svc);
    XBusMessage rep2 = recvReply(p.peer, "com.freebsdx.DisplayArrange",
                                 static_cast<uint32_t>(DisplayArrangeOpcode::GetLayout), 0x77000001);
    std::memcpy(&dp, rep2.payload_, sizeof(dp));
    EXPECT_EQ(dp.total_, 1u);
    EXPECT_EQ(dp.valid_, 1u);
    EXPECT_EQ(dp.is_primary_, 1u);
    EXPECT_STREQ(dp.name_, "output-0");
    DisplayArrangeService::init(nullptr);   // reset the static for other tests
}

TEST_F(ServiceRoundtrip, DisplayArrangeSetPrimaryAcks) {
    auto p = makePipe();
    DisplayOutputRequest req{}; req.output_id_ = 0;
    XBusMessage set = makeReq("com.freebsdx.DisplayArrange",
                              static_cast<uint32_t>(DisplayArrangeOpcode::SetPrimary),
                              0x77000002, &req, sizeof(req));
    DisplayArrangeService::handleMessage(set, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.DisplayArrange",
                                static_cast<uint32_t>(DisplayArrangeOpcode::SetPrimary), 0x77000002);
    EXPECT_EQ(rep.transaction_id_, 0x77000002u);
}

// ── Backlight: GetBrightness returns a real 0–100 level ───────────────────────

TEST_F(ServiceRoundtrip, BacklightGetBrightness) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.Backlight",
                              static_cast<uint32_t>(BacklightOpcode::GetBrightness), 0x76000001);
    BacklightService::ProcessMessage(p.svc, req);   // older-style (client, msg) signature
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Backlight",
                                static_cast<uint32_t>(BacklightOpcode::GetBrightness), 0x76000001);
    BacklightState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_LE(st.level_, 100u);     // real backlight(8) level, or the 80% fallback
}

// ── Firewall: GetStatus framing + SetEnabled acks via broker-wired path ───────

// What the user was told since it was last asked: "title why|" of each.
static std::string told() {
    std::lock_guard lk(svc::g_told_mu);
    std::string all;
    for (const auto& t : std::exchange(svc::g_told, {})) all += t.title.text + " " + t.why.text + t.why.a + "|";
    return all;
}

TEST(Refused, SaysWhyOnceAndNothingWhenItWorked) {
    const auto why = [](int rc) { const auto w = whyRefused(rc, "It's in use."); return w ? w->text : std::string("nothing"); };
    EXPECT_EQ(why(0), "nothing");
    EXPECT_EQ(why(kNeedsAdministrator), "nothing");          // (that has a notice of its own)
    EXPECT_EQ(why(kBrokerUnreachable), kNoRootHelper);
    EXPECT_EQ(why(-EIO), "It's in use.");
}

TEST(Words, AreInTheDesktopsLanguageWithTheirValuesAsTheyAre) {
    auto& words = fbx::xkit::Translator::global();
    words.loadFromText("Couldn't join {0}={0} 연결 실패\nOnly: {0}.=관리자만: {0}.\ninstall updates=업데이트 설치\nHome=홈\n");
    EXPECT_EQ(Words("Couldn't join {0}", "Home").said(), "Home 연결 실패");                 // (a network's name)
    EXPECT_EQ(Words("Only: {0}.", Words::kSay + std::string("install updates")).said(), "관리자만: 업데이트 설치.");
    EXPECT_EQ(Words("Home").said(), "홈");
    words.loadFromText("");
    EXPECT_EQ(Words("Couldn't join {0}", "Home").said(), "Couldn't join Home");
    EXPECT_EQ(Words("{0}", "lp: {1} said so").said(), "lp: {1} said so");
    EXPECT_EQ(Words("Couldn't print “{0}”", "").said(), "Couldn't print “”");              // (a document with no name)
}

TEST_F(ServiceRoundtrip, FirewallGetStatusFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.Firewall",
                              static_cast<uint32_t>(FirewallOpcode::GetStatus), 0x75000001);
    FirewallService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Firewall",
                                static_cast<uint32_t>(FirewallOpcode::GetStatus), 0x75000001);
    FirewallStatus st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_LE(st.enabled_, 1u);          // 0 unprivileged, 1 if pf readable+enabled
    EXPECT_LE(st.block_all_, 1u);
}

TEST_F(ServiceRoundtrip, FirewallSetEnabledAcks) {
    // Broker stub is unreachable → handler falls back (pfctl needs root → no-op)
    // and still acks with a FirewallStatus. Exercises the broker-wired path.
    auto p = makePipe();
    FirewallEnableRequest on{}; on.enabled_ = 1;
    XBusMessage set = makeReq("com.freebsdx.Firewall",
                              static_cast<uint32_t>(FirewallOpcode::SetEnabled),
                              0x75000002, &on, sizeof(on));
    FirewallService::handleMessage(set, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Firewall",
                                static_cast<uint32_t>(FirewallOpcode::SetEnabled), 0x75000002);
    EXPECT_EQ(rep.transaction_id_, 0x75000002u);
}

// ── DnsConfig: SetConfig persists resolver; rejects an injection attempt ──────

TEST_F(ServiceRoundtrip, DnsConfigSetThenGet) {
    auto p = makePipe();
    DnsResolverConfig cfg{};
    std::strncpy(cfg.primary_,   "1.1.1.1", sizeof(cfg.primary_) - 1);
    std::strncpy(cfg.secondary_, "8.8.8.8", sizeof(cfg.secondary_) - 1);
    cfg.doh_enabled_ = 1;
    std::strncpy(cfg.doh_url_, "https://1.1.1.1/dns-query", sizeof(cfg.doh_url_) - 1);
    XBusMessage set = makeReq("com.freebsdx.DnsConfig",
                              static_cast<uint32_t>(DnsConfigOpcode::SetConfig),
                              0x74000001, &cfg, sizeof(cfg));
    DnsConfigService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.DnsConfig",
                    static_cast<uint32_t>(DnsConfigOpcode::SetConfig), 0x74000001);  // ack

    XBusMessage get = makeReq("com.freebsdx.DnsConfig",
                              static_cast<uint32_t>(DnsConfigOpcode::GetConfig), 0x74000002);
    DnsConfigService::handleMessage(get, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.DnsConfig",
                                static_cast<uint32_t>(DnsConfigOpcode::GetConfig), 0x74000002);
    DnsResolverConfig got{};
    std::memcpy(&got, rep.payload_, sizeof(got));
    EXPECT_STREQ(got.primary_, "1.1.1.1");
    EXPECT_STREQ(got.secondary_, "8.8.8.8");
    EXPECT_EQ(got.doh_enabled_, 1u);
}

TEST_F(ServiceRoundtrip, DnsConfigRejectsInjection) {
    auto p = makePipe();
    // Establish a known-good primary first (ConfigService is process-global).
    DnsResolverConfig good{}; std::strncpy(good.primary_, "9.9.9.9", sizeof(good.primary_) - 1);
    XBusMessage s1 = makeReq("com.freebsdx.DnsConfig",
                             static_cast<uint32_t>(DnsConfigOpcode::SetConfig),
                             0x74000003, &good, sizeof(good));
    DnsConfigService::handleMessage(s1, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.DnsConfig",
                    static_cast<uint32_t>(DnsConfigOpcode::SetConfig), 0x74000003);

    // A newline-injecting primary is acked but NOT persisted.
    DnsResolverConfig bad{};
    std::strncpy(bad.primary_, "1.1.1.1\nnameserver 6.6.6.6", sizeof(bad.primary_) - 1);
    XBusMessage s2 = makeReq("com.freebsdx.DnsConfig",
                             static_cast<uint32_t>(DnsConfigOpcode::SetConfig),
                             0x74000004, &bad, sizeof(bad));
    DnsConfigService::handleMessage(s2, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.DnsConfig",
                    static_cast<uint32_t>(DnsConfigOpcode::SetConfig), 0x74000004);
    EXPECT_EQ(ConfigService::get("dnsconfig.primary", ""), "9.9.9.9");   // unchanged
}

// ── ColorProfile: SetProfile persists + GetProfile reflects name; clamps ──────

TEST_F(ServiceRoundtrip, ColorProfileSetThenGet) {
    auto p = makePipe();
    ColorProfileRequest req{}; req.profile_ = 1;   // Display P3
    XBusMessage set = makeReq("com.freebsdx.ColorProfile",
                              static_cast<uint32_t>(ColorProfileOpcode::SetProfile),
                              0x73000001, &req, sizeof(req));
    ColorProfileService::handleMessage(set, p.svc);   // no reply (broadcast only)

    XBusMessage get = makeReq("com.freebsdx.ColorProfile",
                              static_cast<uint32_t>(ColorProfileOpcode::GetProfile), 0x73000002);
    ColorProfileService::handleMessage(get, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.ColorProfile",
                                static_cast<uint32_t>(ColorProfileOpcode::GetProfile), 0x73000002);
    ColorProfileState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.profile_, 1u);
    EXPECT_STREQ(st.profile_name_, "Display P3");
}

TEST_F(ServiceRoundtrip, ColorProfileClampsOutOfRange) {
    auto p = makePipe();
    ColorProfileRequest req{}; req.profile_ = 99;   // invalid → sRGB
    XBusMessage set = makeReq("com.freebsdx.ColorProfile",
                              static_cast<uint32_t>(ColorProfileOpcode::SetProfile),
                              0x73000003, &req, sizeof(req));
    ColorProfileService::handleMessage(set, p.svc);

    XBusMessage get = makeReq("com.freebsdx.ColorProfile",
                              static_cast<uint32_t>(ColorProfileOpcode::GetProfile), 0x73000004);
    ColorProfileService::handleMessage(get, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.ColorProfile",
                                static_cast<uint32_t>(ColorProfileOpcode::GetProfile), 0x73000004);
    ColorProfileState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.profile_, 0u);
    EXPECT_STREQ(st.profile_name_, "sRGB");
}

// ── Energy: ListUsage ranks real processes by CPU% ────────────────────────────

TEST_F(ServiceRoundtrip, EnergyListUsageFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Energy",
                              static_cast<uint32_t>(EnergyOpcode::ListUsage),
                              0x72000001, &page, sizeof(page));
    EnergyService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Energy",
                                static_cast<uint32_t>(EnergyOpcode::ListUsage), 0x72000001);
    EnergyPage ep{};
    std::memcpy(&ep, rep.payload_, sizeof(ep));
    EXPECT_EQ(ep.page_, 0u);
    EXPECT_LE(ep.count_, 3u);
    for (uint32_t i = 0; i < ep.count_; ++i) {
        EXPECT_NE(ep.entries_[i].app_name_[0], '\0');
        EXPECT_LE(ep.entries_[i].cpu_avg_pct_, 100u);
        EXPECT_LE(ep.entries_[i].impact_, 3u);
    }
    if (ep.count_ >= 2)                                   // ranked by CPU desc
        EXPECT_GE(ep.entries_[0].cpu_avg_pct_, ep.entries_[1].cpu_avg_pct_);
}

// ── KeyboardBacklight: enabled + brightness toggle, clamps 0–100 ──────────────

TEST_F(ServiceRoundtrip, KbdBacklightEnableAndBrightnessClamp) {
    KbdBacklightService::setSilent();   // not this computer's own keyboard
    auto p = makePipe();
    KeyboardBacklightEnableRequest on{}; on.enabled_ = 1;
    XBusMessage se = makeReq("com.freebsdx.KeyboardBacklight",
                             static_cast<uint32_t>(KeyboardBacklightOpcode::SetEnabled),
                             0x71000001, &on, sizeof(on));
    KbdBacklightService::handleMessage(se, p.svc);
    XBusMessage er = recvReply(p.peer, "com.freebsdx.KeyboardBacklight",
                               static_cast<uint32_t>(KeyboardBacklightOpcode::SetEnabled), 0x71000001);
    KeyboardBacklightState st{};
    std::memcpy(&st, er.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);

    // Over-range brightness clamps to 100.
    KeyboardBacklightBrightnessRequest br{}; br.brightness_ = 150;
    XBusMessage sb = makeReq("com.freebsdx.KeyboardBacklight",
                             static_cast<uint32_t>(KeyboardBacklightOpcode::SetBrightness),
                             0x71000002, &br, sizeof(br));
    KbdBacklightService::handleMessage(sb, p.svc);
    XBusMessage brp = recvReply(p.peer, "com.freebsdx.KeyboardBacklight",
                                static_cast<uint32_t>(KeyboardBacklightOpcode::SetBrightness), 0x71000002);
    std::memcpy(&st, brp.payload_, sizeof(st));
    EXPECT_EQ(st.brightness_, 100u);

    // GetState reflects both persisted values.
    XBusMessage g = makeReq("com.freebsdx.KeyboardBacklight",
                            static_cast<uint32_t>(KeyboardBacklightOpcode::GetState), 0x71000003);
    KbdBacklightService::handleMessage(g, p.svc);
    XBusMessage gr = recvReply(p.peer, "com.freebsdx.KeyboardBacklight",
                               static_cast<uint32_t>(KeyboardBacklightOpcode::GetState), 0x71000003);
    std::memcpy(&st, gr.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_EQ(st.brightness_, 100u);
    EXPECT_EQ(st.available_, 0u) << "no light: the shell doesn't offer it";
}

// ── Location: master toggle (LocationServices) + per-app list (Location) ──────

TEST_F(ServiceRoundtrip, LocationToggleAndAppList) {
    auto p = makePipe();
    // Master toggle on via LocationServices → ack reflects + persists.
    LocationEnableRequest on{}; on.enabled_ = 1;
    XBusMessage set = makeReq("com.freebsdx.LocationServices",
                              static_cast<uint32_t>(LocationOpcode::SetEnabled),
                              0x70000001, &on, sizeof(on));
    LocationService::handleMessage(set, p.svc);
    XBusMessage sr = recvReply(p.peer, "com.freebsdx.LocationServices",
                               static_cast<uint32_t>(LocationOpcode::SetEnabled), 0x70000001);
    LocationState st{};
    std::memcpy(&st, sr.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_EQ(st.requesting_count_, 0u);

    // GetState on LocationServices reflects the persisted toggle.
    XBusMessage get = makeReq("com.freebsdx.LocationServices",
                              static_cast<uint32_t>(LocationOpcode::GetState), 0x70000002);
    LocationService::handleMessage(get, p.svc);
    XBusMessage gr = recvReply(p.peer, "com.freebsdx.LocationServices",
                               static_cast<uint32_t>(LocationOpcode::GetState), 0x70000002);
    std::memcpy(&st, gr.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);

    // ListApps on Location → empty page (no app registry), reply echoes "Location".
    uint32_t page = 0;
    XBusMessage la = makeReq("com.freebsdx.Location",
                             static_cast<uint32_t>(LocationOpcode::ListApps),
                             0x70000003, &page, sizeof(page));
    LocationService::handleMessage(la, p.svc);
    XBusMessage lr = recvReply(p.peer, "com.freebsdx.Location",
                               static_cast<uint32_t>(LocationOpcode::ListApps), 0x70000003);
    LocationAppPage ap{};
    std::memcpy(&ap, lr.payload_, sizeof(ap));
    EXPECT_EQ(ap.total_, 0u);
    EXPECT_EQ(ap.valid_, 0u);
}

TEST_F(ServiceRoundtrip, LocationSetAppPolicyPersistsClamped) {
    auto p = makePipe();
    LocationAppPolicyRequest req{};
    std::strncpy(req.identifier_, "com.example.maps", sizeof(req.identifier_) - 1);
    req.precision_ = 99;   // out of range → clamps to 0 (off)
    XBusMessage sp = makeReq("com.freebsdx.Location",
                             static_cast<uint32_t>(LocationOpcode::SetAppPolicy),
                             0x70000004, &req, sizeof(req));
    LocationService::handleMessage(sp, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.Location",
                    static_cast<uint32_t>(LocationOpcode::SetAppPolicy), 0x70000004);  // ack
    EXPECT_EQ(ConfigService::get("location.app.com.example.maps", ""), "0");

    req.precision_ = 2;    // precise
    XBusMessage sp2 = makeReq("com.freebsdx.Location",
                              static_cast<uint32_t>(LocationOpcode::SetAppPolicy),
                              0x70000005, &req, sizeof(req));
    LocationService::handleMessage(sp2, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.Location",
                    static_cast<uint32_t>(LocationOpcode::SetAppPolicy), 0x70000005);
    EXPECT_EQ(ConfigService::get("location.app.com.example.maps", ""), "2");
}

// ── AdBlock: download → normalized list → /etc/hosts block, and back ──────────
// The backend is faked only at the edges: "download" writes a fixture list and
// "the broker" runs the real root-side applyToHosts on a temp hosts file.

void writeHomeFile(const std::string& path, const std::string& body);   // defined below
std::string readHomeFile(const std::string& path);

TEST_F(ServiceRoundtrip, AdBlockDownloadsAppliesAndRemoves) {
    const std::string hosts = home_ + "/hosts";
    writeHomeFile(hosts, "127.0.0.1 localhost\n");
    std::string next_list = "0.0.0.0 ads.example.com\n0.0.0.0 tracker.net\n1.2.3.4 bank.com\n";
    int downloads = 0;
    bool download_ok = true;
    AdBlockService::Backend be;
    be.download = [&](const std::string&, const std::string& dest) {
        ++downloads;
        if (!download_ok) return false;
        writeHomeFile(dest, next_list);
        return true;
    };
    be.apply = [&](bool on) { return fbx::xserver::adblock::applyToHosts(on, ::getuid(), home_, hosts); };
    be.hosts_path = hosts;
    AdBlockService::setBackend(be);

    auto p = makePipe();
    uint32_t tid = 0x6f000001;
    auto status = [&] {
        XBusMessage get = makeReq("com.freebsdx.AdBlock", static_cast<uint32_t>(AdBlockOpcode::GetStatus), tid);
        AdBlockService::handleMessage(get, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.AdBlock", static_cast<uint32_t>(AdBlockOpcode::GetStatus), tid++);
        AdBlockStatus st{};
        std::memcpy(&st, rep.payload_, sizeof(st));
        return st;
    };
    auto send = [&](AdBlockOpcode op, uint32_t enabled) {
        AdBlockEnableRequest r{}; r.enabled_ = enabled;
        XBusMessage m = makeReq("com.freebsdx.AdBlock", static_cast<uint32_t>(op), tid++, &r, sizeof(r));
        AdBlockService::handleMessage(m, p.svc);   // no direct reply
    };

    AdBlockStatus st = status();
    EXPECT_EQ(st.enabled_, 0u);
    EXPECT_STREQ(st.list_updated_, "");              // never fetched: no made-up date

    send(AdBlockOpcode::SetEnabled, 1);              // no list yet → download, then apply
    EXPECT_EQ(downloads, 1);
    st = status();
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_EQ(st.domain_count_, 2u);                 // the redirect line never made it
    EXPECT_NE(st.list_updated_[0], '\0');
    EXPECT_EQ(st.updating_, 0u);
    auto written = readHomeFile(hosts);
    EXPECT_NE(written.find("0.0.0.0 tracker.net"), std::string::npos);
    EXPECT_EQ(written.find("bank.com"), std::string::npos);

    // A newer list goes live straight away while AdBlock is on.
    next_list = "ads.example.com\nthird.example.org\nfourth.example.org\n";
    send(AdBlockOpcode::UpdateList, 0);
    EXPECT_EQ(status().domain_count_, 3u);

    // A failed download keeps the current list and block.
    download_ok = false;
    send(AdBlockOpcode::UpdateList, 0);
    EXPECT_EQ(status().domain_count_, 3u);

    send(AdBlockOpcode::SetEnabled, 0);
    st = status();
    EXPECT_EQ(st.enabled_, 0u);
    EXPECT_EQ(readHomeFile(hosts), "127.0.0.1 localhost\n");

    AdBlockService::setBackend({});
}

// ── First-use consent: held requests are replayed once, in order ────────────

TEST_F(ServiceRoundtrip, ConsentHoldsRequestsAndReplaysThemOnTheAnswer) {
    std::vector<uint32_t> replayed;
    fbx::xserver::consent::setReplay([&](std::shared_ptr<IpcSocket>, const XBusMessage& m) {
        replayed.push_back(m.transaction_id_);
    });
    auto p = makePipe();
    XBusMessage a = makeReq("com.freebsdx.Camera", 0x01, 0x7c000001);
    XBusMessage b = makeReq("com.freebsdx.Camera", 0x01, 0x7c000002);
    fbx::xserver::consent::hold("com.freebsdx.camera", "Camera", 1, p.svc, a);
    fbx::xserver::consent::hold("com.freebsdx.camera", "Camera", 1, p.svc, b);
    fbx::xserver::consent::hold("com.freebsdx.camera", "Camera", 2, p.svc, a);   // another question
    EXPECT_EQ(fbx::xserver::consent::pending("com.freebsdx.camera", 1), 2u);

    fbx::xserver::consent::resolve("com.freebsdx.camera", 1);
    EXPECT_EQ(replayed, (std::vector<uint32_t>{0x7c000001, 0x7c000002}));
    EXPECT_EQ(fbx::xserver::consent::pending("com.freebsdx.camera", 1), 0u);
    EXPECT_EQ(fbx::xserver::consent::pending("com.freebsdx.camera", 2), 1u);   // still waiting

    fbx::xserver::consent::resolve("com.freebsdx.camera", 1);                   // nothing left: no replay
    EXPECT_EQ(replayed.size(), 2u);
    fbx::xserver::consent::resolve("com.freebsdx.camera", 2);
    fbx::xserver::consent::setReplay(nullptr);
}

// The shell has one card: a second question waits for the first one's answer.
TEST_F(ServiceRoundtrip, ConsentAsksOneQuestionAfterTheOther) {
    namespace consent = fbx::xserver::consent;
    using Question = std::pair<std::string, uint32_t>;
    auto p = makePipe();
    auto gone = makePipe();
    const XBusMessage m = makeReq("com.freebsdx.Camera", 0x01, 0x7c000001);
    consent::hold("one", "One", 1, p.svc, m);
    consent::hold("gone", "Gone", 1, gone.svc, m);
    consent::hold("one", "One", 2, p.svc, m);
    EXPECT_EQ(consent::shown(), (Question{"one", 1}));
    gone.svc.reset();                                // that app has ended meanwhile
    consent::askAgain();                             // the shell started again: the same one
    EXPECT_EQ(consent::shown(), (Question{"one", 1}));
    consent::resolve("one", 1);
    EXPECT_EQ(consent::shown(), (Question{"one", 2}));
    EXPECT_EQ(consent::pending("gone", 1), 0u);
    consent::resolve("one", 2);
    EXPECT_EQ(consent::shown(), Question{});
}

// ── Screen reader speech: only while on; text cleaned ─────────────────────────

TEST_F(ServiceRoundtrip, SpeechSpeaksOnlyWhileTheReaderIsOn) {
    using fbx::xserver::speech::clean;
    EXPECT_EQ(clean("  Save,\tbutton\n\x07 "), "Save, button");
    EXPECT_EQ(clean(std::string(500, 'a')).size(), 300u);

    const std::string log = home_ + "/spoken.log";
    ::setenv("FBX_READER_LOG", log.c_str(), 1);
    ConfigService::set("a11y.screen_reader", "0");
    fbx::xserver::speech::say("not spoken");
    fbx::xserver::speech::say("Screen reader off", /*even_if_off=*/true);
    ConfigService::set("a11y.screen_reader", "1");
    fbx::xserver::speech::say("Dark Mode, switch, on");
    EXPECT_EQ(readHomeFile(log), "Screen reader off\nDark Mode, switch, on\n");
    ::unsetenv("FBX_READER_LOG");
    ConfigService::set("a11y.screen_reader", "0");
}

// ── Keymap: SetLayout persists a valid layout, rejects a bogus one ────────────
// SetLayout has no direct reply (confirmation is the LayoutChanged broadcast,
// swallowed by broadcast_stub here) — so assert the persisted ConfigService value.

TEST_F(ServiceRoundtrip, KeymapSetLayoutPersists) {
    auto p = makePipe();
    KeymapRequest kr{};
    std::strncpy(kr.layout_, "fr", sizeof(kr.layout_) - 1);
    std::strncpy(kr.variant_, "dvorak", sizeof(kr.variant_) - 1);
    XBusMessage req = makeReq("com.freebsdx.Keymap",
                              static_cast<uint32_t>(KeymapOpcode::SetLayout),
                              0x6b100001, &kr, sizeof(kr));
    KeymapService::handleMessage(req, p.svc);
    EXPECT_EQ(ConfigService::get("keymap.layout", "us"), "fr");
    EXPECT_EQ(ConfigService::get("keymap.variant", "x"), "dvorak");
}

TEST_F(ServiceRoundtrip, KeymapRejectsBogusLayout) {
    auto p = makePipe();
    // Establish a known-good layout first (ConfigService state is process-global).
    KeymapRequest good{}; std::strncpy(good.layout_, "de", sizeof(good.layout_) - 1);
    XBusMessage r1 = makeReq("com.freebsdx.Keymap",
                             static_cast<uint32_t>(KeymapOpcode::SetLayout),
                             0x6b100002, &good, sizeof(good));
    KeymapService::handleMessage(r1, p.svc);
    ASSERT_EQ(ConfigService::get("keymap.layout", ""), "de");

    // A bogus layout must be rejected and must NOT overwrite the good one.
    KeymapRequest bad{}; std::strncpy(bad.layout_, "us;rm", sizeof(bad.layout_) - 1);
    XBusMessage r2 = makeReq("com.freebsdx.Keymap",
                             static_cast<uint32_t>(KeymapOpcode::SetLayout),
                             0x6b100003, &bad, sizeof(bad));
    KeymapService::handleMessage(r2, p.svc);
    EXPECT_EQ(ConfigService::get("keymap.layout", ""), "de");   // unchanged
}

// ── BatteryDrain: ListDrain returns a CPU-share-ranked page from real procs ───

TEST_F(ServiceRoundtrip, BatteryDrainListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.BatteryDrain",
                              static_cast<uint32_t>(BatteryDrainOpcode::ListDrain),
                              0x6e000001, &page, sizeof(page));
    BatteryDrainService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.BatteryDrain",
                                static_cast<uint32_t>(BatteryDrainOpcode::ListDrain), 0x6e000001);
    BatteryDrainPage dp{};
    std::memcpy(&dp, rep.payload_, sizeof(dp));
    EXPECT_EQ(dp.page_, 0u);
    EXPECT_LE(dp.count_, 3u);
    for (uint32_t i = 0; i < dp.count_; ++i) {
        EXPECT_NE(dp.entries_[i].app_name_[0], '\0');   // every drainer is named
        EXPECT_LE(dp.entries_[i].energy_pct_, 100u);
        EXPECT_LE(dp.entries_[i].impact_, 2u);          // Low/Medium/High
    }
    if (dp.count_ >= 2)                                  // ranked by energy desc
        EXPECT_GE(dp.entries_[0].energy_pct_, dp.entries_[1].energy_pct_);
}

// ── FramePerf: publish()ed frames surface through GetStats ────────────────────

TEST_F(ServiceRoundtrip, FramePerfReflectsPublishedFrames) {
    FramePerfService::reset();
    // Simulate the compositor feeding frames: mostly 10 ms, two janky.
    for (int i = 0; i < 10; ++i) FramePerfService::publish(10.0f, static_cast<uint64_t>(i + 1));
    FramePerfService::publish(20.0f, 11);   // jank
    FramePerfService::publish(33.0f, 12);   // jank

    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.FramePerf",
                              static_cast<uint32_t>(FramePerfOpcode::GetStats), 0x66000001);
    FramePerfService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.FramePerf",
                                static_cast<uint32_t>(FramePerfOpcode::GetStats), 0x66000001);
    FramePerfState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.total_frames_, 12u);
    EXPECT_EQ(st.jank_count_, 2u);          // the 20 ms + 33 ms frames
    EXPECT_EQ(st.gpu_submit_us_, 33000u);   // last published frame
    EXPECT_EQ(st.recent_[15], 33);          // newest in the sparkline
    EXPECT_GT(st.avg_frame_us_, 0u);
}

TEST_F(ServiceRoundtrip, FramePerfZeroWhenNoFrames) {
    FramePerfService::reset();
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.FramePerf",
                              static_cast<uint32_t>(FramePerfOpcode::GetStats), 0x66000002);
    FramePerfService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.FramePerf",
                                static_cast<uint32_t>(FramePerfOpcode::GetStats), 0x66000002);
    FramePerfState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.total_frames_, 0u);        // headless / no compositor
    EXPECT_EQ(st.avg_frame_us_, 0u);
}

// ── GpuMonitor: GetStats returns a well-framed GpuStatsDetail with a GPU name ─

TEST_F(ServiceRoundtrip, GpuMonitorGetStatsFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.GpuMonitor",
                              static_cast<uint32_t>(GpuMonitorOpcode::GetStats), 0x67000001);
    GpuMonitorService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.GpuMonitor",
                                static_cast<uint32_t>(GpuMonitorOpcode::GetStats), 0x67000001);
    GpuStatsDetail st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_NE(st.name_[0], '\0');       // always a name (real via pciconf, or "Unknown GPU")
    EXPECT_LE(st.util_pct_, 100u);
}

// ── BatteryHealth: real wear data + persisted optimized-charging toggle ───────

TEST_F(ServiceRoundtrip, BatteryHealthGetFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.BatteryHealth",
                              static_cast<uint32_t>(BatteryHealthOpcode::GetState), 0x6d000001);
    BatteryHealthService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.BatteryHealth",
                                static_cast<uint32_t>(BatteryHealthOpcode::GetState), 0x6d000001);
    BatteryHealthState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_LE(st.health_pct_, 100u);       // 0 if no battery; real % on a laptop
}

TEST_F(ServiceRoundtrip, BatteryHealthOptimizedChargingPersists) {
    auto p = makePipe();
    BatteryHealthRequest on{}; on.optimized_charging_ = 1;
    XBusMessage set = makeReq("com.freebsdx.BatteryHealth",
                              static_cast<uint32_t>(BatteryHealthOpcode::SetState),
                              0x6d000002, &on, sizeof(on));
    BatteryHealthService::handleMessage(set, p.svc);
    XBusMessage sr = recvReply(p.peer, "com.freebsdx.BatteryHealth",
                               static_cast<uint32_t>(BatteryHealthOpcode::SetState), 0x6d000002);
    BatteryHealthState st{};
    std::memcpy(&st, sr.payload_, sizeof(st));
    EXPECT_EQ(st.optimized_charging_, 1u);

    // Fresh GetState reflects the persisted toggle.
    XBusMessage get = makeReq("com.freebsdx.BatteryHealth",
                              static_cast<uint32_t>(BatteryHealthOpcode::GetState), 0x6d000003);
    BatteryHealthService::handleMessage(get, p.svc);
    XBusMessage gr = recvReply(p.peer, "com.freebsdx.BatteryHealth",
                               static_cast<uint32_t>(BatteryHealthOpcode::GetState), 0x6d000003);
    std::memcpy(&st, gr.payload_, sizeof(st));
    EXPECT_EQ(st.optimized_charging_, 1u);
}

// ── KernelModules: ListModules returns a well-framed KmodPage ─────────────────
// kldstat is unprivileged, so this box always has loaded modules (the kernel at
// minimum) — assert framing + that the first page carries real entries.

TEST_F(ServiceRoundtrip, KernelModulesListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.KernelModules",
                              static_cast<uint32_t>(KmodOpcode::ListModules),
                              0x6b000001, &page, sizeof(page));
    KmodService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.KernelModules",
                                static_cast<uint32_t>(KmodOpcode::ListModules), 0x6b000001);
    KmodPage kp{};
    std::memcpy(&kp, rep.payload_, sizeof(kp));
    EXPECT_EQ(kp.page_, 0u);
    EXPECT_GT(kp.total_, 0u);                              // kldstat always lists ≥1 module
    EXPECT_EQ(kp.count_, std::min<uint32_t>(kp.total_, 3u));
    EXPECT_NE(kp.entries_[0].name_[0], '\0');              // first module is named
    EXPECT_GT(kp.entries_[0].size_kb_, 0u);                // and has a size
}

// ── System-admin services (Services/Jails/ZfsPools/BootEnv/NTP) ──────────────
// Lists come from real base-system tools, so contents depend on the box; assert
// framing + per-page invariants. Mutations use the stub broker (always
// unreachable), so they must still ack on the same transaction and never act.

template <typename Page>
void expectPageInvariants(const Page& pg, uint32_t page) {
    EXPECT_EQ(pg.page_, page);
    uint32_t start = page * 3;
    uint32_t want = pg.total_ > start ? std::min<uint32_t>(pg.total_ - start, 3u) : 0u;
    EXPECT_EQ(pg.count_, want);
    EXPECT_EQ(pg.has_more_, (start + pg.count_ < pg.total_) ? 1u : 0u);
}

TEST_F(ServiceRoundtrip, ServicesListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Services",
                              static_cast<uint32_t>(ServiceOpcode::ListServices),
                              0x73000001, &page, sizeof(page));
    RcServicesService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Services",
                                static_cast<uint32_t>(ServiceOpcode::ListServices), 0x73000001);
    ServicePage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 0);
    for (uint32_t i = 0; i < pg.count_; ++i) {
        std::string state(pg.entries_[i].state_);
        EXPECT_NE(pg.entries_[i].name_[0], '\0');
        EXPECT_TRUE(state == "running" || state == "stopped") << state;
        EXPECT_EQ(state == "running", pg.entries_[i].pid_ != 0);
    }
}

TEST_F(ServiceRoundtrip, ServicesStopSessionCriticalIsAckedNotActed) {
    auto p = makePipe();
    ServiceRequest r{};
    std::strncpy(r.name_, "seatd", sizeof(r.name_) - 1);
    XBusMessage req = makeReq("com.freebsdx.Services",
                              static_cast<uint32_t>(ServiceOpcode::StopService),
                              0x73000002, &r, sizeof(r));
    RcServicesService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.Services",
              static_cast<uint32_t>(ServiceOpcode::StopService), 0x73000002);
}

TEST_F(ServiceRoundtrip, JailsListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Jails",
                              static_cast<uint32_t>(JailOpcode::ListJails),
                              0x6a000001, &page, sizeof(page));
    JailsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Jails",
                                static_cast<uint32_t>(JailOpcode::ListJails), 0x6a000001);
    JailPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 0);
}

TEST_F(ServiceRoundtrip, ZfsPoolsListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.ZfsPools",
                              static_cast<uint32_t>(ZfsOpcode::ListPools),
                              0x7a000001, &page, sizeof(page));
    ZfsPoolsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.ZfsPools",
                                static_cast<uint32_t>(ZfsOpcode::ListPools), 0x7a000001);
    ZfsPoolPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 0);
    for (uint32_t i = 0; i < pg.count_; ++i) {
        EXPECT_NE(pg.entries_[i].name_[0], '\0');
        EXPECT_NE(pg.entries_[i].health_[0], '\0');
        EXPECT_LE(pg.entries_[i].used_bytes_, pg.entries_[i].total_bytes_);
    }
}

TEST_F(ServiceRoundtrip, BootEnvListWalksAllPages) {
    // Walk every page the way the shell does; exactly one BE is booted when any
    // are listed.
    auto p = makePipe();
    uint32_t walked = 0, booted = 0, total = 0;
    for (uint32_t page = 0;; ++page) {
        uint32_t tid = 0x62000000 + page;
        XBusMessage req = makeReq("com.freebsdx.BootEnv",
                                  static_cast<uint32_t>(BeOpcode::ListBE), tid, &page, sizeof(page));
        BootEnvService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.BootEnv",
                                    static_cast<uint32_t>(BeOpcode::ListBE), tid);
        BePage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        expectPageInvariants(pg, page);
        total = pg.total_;
        for (uint32_t i = 0; i < pg.count_; ++i) {
            EXPECT_NE(pg.entries_[i].name_[0], '\0');
            booted += pg.entries_[i].active_;
        }
        walked += pg.count_;
        if (!pg.has_more_) break;
        ASSERT_LT(page, 1000u);
    }
    EXPECT_EQ(walked, total);
    if (total > 0) EXPECT_EQ(booted, 1u);
}

TEST_F(ServiceRoundtrip, NtpGetStateFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.NTP",
                              static_cast<uint32_t>(NtpOpcode::GetState), 0x6e000001, nullptr, 0);
    NtpService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.NTP",
                                static_cast<uint32_t>(NtpOpcode::GetState), 0x6e000001);
    NtpState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_LE(st.enabled_, 1u);
    EXPECT_LE(st.synced_, st.enabled_);           // can't be synced with ntpd down
    EXPECT_EQ(st.server_[sizeof(st.server_) - 1], '\0');
}

// ── Smart: ListDrives returns a well-framed SmartPage ─────────────────────────
// Drive list from real kern.disks (readable); SMART fields need smartctl+root so
// may be N/A. Asserts framing + per-page invariants, and that any listed drive
// carries a non-empty name.

TEST_F(ServiceRoundtrip, SmartListDrivesFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Smart",
                              static_cast<uint32_t>(SmartOpcode::ListDrives),
                              0x5a000001, &page, sizeof(page));
    SmartService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Smart",
                                static_cast<uint32_t>(SmartOpcode::ListDrives), 0x5a000001);
    SmartPage sp{};
    std::memcpy(&sp, rep.payload_, sizeof(sp));
    EXPECT_EQ(sp.page_, 0u);
    EXPECT_LE(sp.count_, 3u);
    EXPECT_EQ(sp.count_, std::min<uint32_t>(sp.total_, 3u));
    for (uint32_t i = 0; i < sp.count_; ++i) {
        EXPECT_NE(sp.entries_[i].name_[0], '\0');          // every listed drive is named
        EXPECT_NE(sp.entries_[i].health_[0], '\0');        // health populated ("N/A" at worst)
    }
}

// ── SysLog: GetEntries returns a well-framed page (may be empty if unreadable) ─

TEST_F(ServiceRoundtrip, SysLogGetEntries) {
    auto p = makePipe();
    SysLogRequest req_body{};
    req_body.page_ = 0;
    XBusMessage req = makeReq("com.freebsdx.SysLog",
                              static_cast<uint32_t>(SysLogOpcode::GetEntries),
                              0x88880001, &req_body, sizeof(req_body));
    SysLogService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.SysLog",
                                static_cast<uint32_t>(SysLogOpcode::GetEntries), 0x88880001);
    SysLogPageFlat pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.page_, 0u);
    // valid_ is 1 when /var/log/messages is readable, else a well-framed empty page.
    EXPECT_TRUE(pg.valid_ == 0u || pg.valid_ == 1u);
}

// ── DataSaver: SetState → GetState persists the toggle ────────────────────────

TEST_F(ServiceRoundtrip, DataSaverSetThenGet) {
    {
        auto p = makePipe();
        DataSaverRequest req{}; req.enabled_ = 1;
        XBusMessage m = makeReq("com.freebsdx.DataSaver",
                                static_cast<uint32_t>(DataSaverOpcode::SetState),
                                0x99990001, &req, sizeof(req));
        DataSaverService::handleMessage(m, p.svc);
        recvReply(p.peer, "com.freebsdx.DataSaver",
                  static_cast<uint32_t>(DataSaverOpcode::SetState), 0x99990001);
    }
    {
        auto p = makePipe();
        XBusMessage m = makeReq("com.freebsdx.DataSaver",
                                static_cast<uint32_t>(DataSaverOpcode::GetState), 0x99990002);
        DataSaverService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.DataSaver",
                                    static_cast<uint32_t>(DataSaverOpcode::GetState), 0x99990002);
        DataSaverState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.enabled_, 1u);   // survived the persist round-trip
    }
}

// ── DoNotDisturb: SetState computes a future expiry + persists ────────────────

TEST_F(ServiceRoundtrip, DndSetTimedThenGet) {
    {
        auto p = makePipe();
        DoNotDisturbRequest req{}; req.enabled_ = 1; req.duration_ = 1;  // 1 hour
        XBusMessage m = makeReq("com.freebsdx.DoNotDisturb",
                                static_cast<uint32_t>(DoNotDisturbOpcode::SetState),
                                0xAAAA0001, &req, sizeof(req));
        DoNotDisturbService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.DoNotDisturb",
                                    static_cast<uint32_t>(DoNotDisturbOpcode::SetState), 0xAAAA0001);
        DoNotDisturbState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.enabled_, 1u);
        EXPECT_EQ(st.duration_, 1u);
        EXPECT_GT(st.ends_at_ts_, 0u);      // timed DND has a real expiry
    }
    {
        auto p = makePipe();
        XBusMessage m = makeReq("com.freebsdx.DoNotDisturb",
                                static_cast<uint32_t>(DoNotDisturbOpcode::GetState), 0xAAAA0002);
        DoNotDisturbService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.DoNotDisturb",
                                    static_cast<uint32_t>(DoNotDisturbOpcode::GetState), 0xAAAA0002);
        DoNotDisturbState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.enabled_, 1u);         // persisted, not yet expired
    }
}

// ── MicMute: SetMuted acks + persists ─────────────────────────────────────────

TEST_F(ServiceRoundtrip, MicMuteSetThenGet) {
    {
        auto p = makePipe();
        MicMuteRequest req{}; req.muted_ = 1;
        XBusMessage m = makeReq("com.freebsdx.MicMute",
                                static_cast<uint32_t>(MicMuteOpcode::SetMuted),
                                0xBBBB0001, &req, sizeof(req));
        MicMuteService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.MicMute",
                                    static_cast<uint32_t>(MicMuteOpcode::SetMuted), 0xBBBB0001);
        MicMuteState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.muted_, 1u);
    }
    {
        auto p = makePipe();
        XBusMessage m = makeReq("com.freebsdx.MicMute",
                                static_cast<uint32_t>(MicMuteOpcode::GetState), 0xBBBB0002);
        MicMuteService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.MicMute",
                                    static_cast<uint32_t>(MicMuteOpcode::GetState), 0xBBBB0002);
        MicMuteState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.muted_, 1u);   // persisted
    }
}

// ── RotationLock: SetOrientation persists both fields ─────────────────────────

TEST_F(ServiceRoundtrip, RotationLockOrientation) {
    {
        auto p = makePipe();
        RotationOrientationRequest req{}; req.orientation_ = 2;
        XBusMessage m = makeReq("com.freebsdx.RotationLock",
                                static_cast<uint32_t>(RotationLockOpcode::SetOrientation),
                                0xCCCC0001, &req, sizeof(req));
        RotationLockService::handleMessage(m, p.svc);
        recvReply(p.peer, "com.freebsdx.RotationLock",
                  static_cast<uint32_t>(RotationLockOpcode::SetOrientation), 0xCCCC0001);
    }
    {
        auto p = makePipe();
        XBusMessage m = makeReq("com.freebsdx.RotationLock",
                                static_cast<uint32_t>(RotationLockOpcode::GetState), 0xCCCC0002);
        RotationLockService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.RotationLock",
                                    static_cast<uint32_t>(RotationLockOpcode::GetState), 0xCCCC0002);
        RotationLockState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.orientation_, 2u);
    }
}

// ── WakeLock: timed lock reports a positive remaining ─────────────────────────

TEST_F(ServiceRoundtrip, WakeLockTimedGet) {
    {
        auto p = makePipe();
        WakeLockRequest req{}; req.active_ = 1; req.duration_secs_ = 3600;
        XBusMessage m = makeReq("com.freebsdx.WakeLock",
                                static_cast<uint32_t>(WakeLockOpcode::SetLock),
                                0xDDDD0001, &req, sizeof(req));
        WakeLockService::handleMessage(m, p.svc);   // no ack (broadcast-only)
    }
    {
        auto p = makePipe();
        XBusMessage m = makeReq("com.freebsdx.WakeLock",
                                static_cast<uint32_t>(WakeLockOpcode::GetState), 0xDDDD0002);
        WakeLockService::handleMessage(m, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.WakeLock",
                                    static_cast<uint32_t>(WakeLockOpcode::GetState), 0xDDDD0002);
        WakeLockState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
        EXPECT_EQ(st.active_, 1u);
        EXPECT_GT(st.remaining_secs_, 0u);
        EXPECT_LE(st.remaining_secs_, 3600u);
    }
}

// ── Accessibility: a malicious tree page must not crash/OOM (regression) ──────

TEST_F(ServiceRoundtrip, AccessibilityRejectsOversizedTree) {
    auto p = makePipe();
    // Pre-fix: total_nodes_ huge → resize ~256GB (bad_alloc in a noexcept handler
    // → terminate); node_count_ > 3 → OOB read of nodes_[]. The clamp must reject.
    AccessibilityTreePage bad{};
    bad.surface_id_  = 1;
    bad.total_nodes_ = 0xFFFFFFFFu;
    bad.page_index_  = 0;
    bad.node_count_  = 100;                 // nodes_[] is only 3
    XBusMessage m = makeReq("com.freebsdx.Accessibility",
                            static_cast<uint32_t>(AccessibilityOpcode::UpdateTree),
                            0xEEEE0001, &bad, sizeof(bad));
    AccessibilityService::ProcessMessage(p.svc, m);   // returns fast, no alloc
    SUCCEED();                                          // reaching here = no crash

    // A well-formed small tree is still accepted.
    AccessibilityTreePage ok{};
    ok.surface_id_ = 2; ok.total_nodes_ = 2; ok.page_index_ = 0; ok.node_count_ = 2;
    XBusMessage m2 = makeReq("com.freebsdx.Accessibility",
                             static_cast<uint32_t>(AccessibilityOpcode::UpdateTree),
                             0xEEEE0002, &ok, sizeof(ok));
    AccessibilityService::ProcessMessage(p.svc, m2);
    SUCCEED();
}

// ── ScrollDir drives its apply hook (init + SetNatural) ───────────────────────
// The libinput leg isn't testable headless, but the service→hook contract is:
// init() applies the persisted value once, and SetNatural() invokes it live.

TEST_F(ServiceRoundtrip, ScrollDirDrivesApplyHook) {
    auto applied = std::make_shared<std::vector<bool>>();
    ScrollDirService::init([applied](bool n) { applied->push_back(n); });
    ASSERT_EQ(applied->size(), 1u);      // startup apply of the persisted value
    EXPECT_FALSE((*applied)[0]);         // default (fresh temp HOME)

    auto p = makePipe();
    ScrollDirRequest req{}; req.natural_ = 1;
    XBusMessage m = makeReq("com.freebsdx.ScrollDir",
                            static_cast<uint32_t>(ScrollDirOpcode::SetNatural),
                            0xF0000001, &req, sizeof(req));
    ScrollDirService::handleMessage(m, p.svc);
    recvReply(p.peer, "com.freebsdx.ScrollDir",
              static_cast<uint32_t>(ScrollDirOpcode::SetNatural), 0xF0000001);   // ack
    ASSERT_EQ(applied->size(), 2u);
    EXPECT_TRUE((*applied)[1]);           // SetNatural(1) → hook(true)

    ScrollDirService::init(nullptr);      // clear the static hook for other tests
}

// ── MicMute drives its apply hook (init + SetMuted) ───────────────────────────

TEST_F(ServiceRoundtrip, MicMuteDrivesApplyHook) {
    auto applied = std::make_shared<std::vector<bool>>();
    MicMuteService::init([applied](bool m) { applied->push_back(m); });
    ASSERT_EQ(applied->size(), 1u);
    EXPECT_FALSE((*applied)[0]);

    auto p = makePipe();
    MicMuteRequest req{}; req.muted_ = 1;
    XBusMessage m = makeReq("com.freebsdx.MicMute",
                            static_cast<uint32_t>(MicMuteOpcode::SetMuted),
                            0xF1000001, &req, sizeof(req));
    MicMuteService::handleMessage(m, p.svc);
    recvReply(p.peer, "com.freebsdx.MicMute",
              static_cast<uint32_t>(MicMuteOpcode::SetMuted), 0xF1000001);
    ASSERT_EQ(applied->size(), 2u);
    EXPECT_TRUE((*applied)[1]);

    MicMuteService::init(nullptr);        // clear the static hook
}

// ── WakeLock::isActive reflects state + timed expiry (drives idle-inhibit) ─────

TEST_F(ServiceRoundtrip, WakeLockIsActiveAndExpiry) {
    EXPECT_FALSE(WakeLockService::isActive());   // nothing persisted

    auto p = makePipe();
    WakeLockRequest on{}; on.active_ = 1; on.duration_secs_ = 0;   // indefinite
    WakeLockService::handleMessage(
        makeReq("com.freebsdx.WakeLock", static_cast<uint32_t>(WakeLockOpcode::SetLock),
                0xF2000001, &on, sizeof(on)), p.svc);
    EXPECT_TRUE(WakeLockService::isActive());

    WakeLockRequest off{}; off.active_ = 0;
    WakeLockService::handleMessage(
        makeReq("com.freebsdx.WakeLock", static_cast<uint32_t>(WakeLockOpcode::SetLock),
                0xF2000002, &off, sizeof(off)), p.svc);
    EXPECT_FALSE(WakeLockService::isActive());

    // A timed lock whose end is in the past reads as inactive (auto-expiry).
    const char* home = std::getenv("HOME");
    std::ofstream(std::string(home ? home : "/tmp") + "/.freebsdx-wakelock")
        << "1 " << 1u << "\n";   // active=1, ends_ts=1 (long past)
    EXPECT_FALSE(WakeLockService::isActive());
}

// ── Unknown opcode must not reply (no crash, no spurious frame) ────────────────

TEST_F(ServiceRoundtrip, UnknownOpcodeIsSilent) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.Proxy", 0xEEEE, 0x44440001);
    ProxyService::handleMessage(req, p.svc);
    // Nothing should have been written; a non-blocking read should find no data.
    int fd = p.peer.fd();
    char buf[8];
    ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    EXPECT_TRUE(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        << "unexpected reply to an unknown opcode (n=" << n << ")";
}

// ── GPS: manual-config location path + framing (no device, no network) ─────────
// The reader thread (init()) is never started here, so bestFix() falls through to
// the manually-configured gps.lat/gps.lon, which the fixture isolates into a
// throwaway HOME. Each case sets exactly the config it needs.

TEST_F(ServiceRoundtrip, GpsNoFixWhenUnconfigured) {
    ConfigService::set("gps.lat", "");
    ConfigService::set("gps.lon", "");
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.GPS", GpsService::RequestLocation, 0xABCD0001);
    GpsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.GPS",
                                GpsService::RequestLocation, 0xABCD0001);
    GpsFixReply r{};
    std::memcpy(&r, rep.payload_, sizeof(r));
    EXPECT_EQ(r.has_fix_, 0) << "no device + no manual config ⇒ no fix";
}

TEST_F(ServiceRoundtrip, GpsManualLocationReported) {
    ConfigService::set("gps.lat", "48.1173");
    ConfigService::set("gps.lon", "11.5167");
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.GPS", GpsService::GetLocation, 0xABCD0002);
    GpsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.GPS",
                                GpsService::GetLocation, 0xABCD0002);
    GpsFixReply r{};
    std::memcpy(&r, rep.payload_, sizeof(r));
    ASSERT_EQ(r.has_fix_, 1);
    EXPECT_EQ(r.source_, GpsService::Manual);
    EXPECT_NEAR(r.lat_, 48.1173, 1e-4);
    EXPECT_NEAR(r.lon_, 11.5167, 1e-4);
}

TEST_F(ServiceRoundtrip, LocationOffMeansNoAppIsTold) {
    ConfigService::set("gps.lat", "48.1173");
    ConfigService::set("gps.lon", "11.5167");
    for (bool on : {false, true}) {
        auto p = makePipe();
        LocationEnableRequest sw{}; sw.enabled_ = on;
        XBusMessage set = makeReq("com.freebsdx.LocationServices",
                                  static_cast<uint32_t>(LocationOpcode::SetEnabled), 0xABCD0011, &sw, sizeof(sw));
        LocationService::handleMessage(set, p.svc);
        (void)recvReply(p.peer, "com.freebsdx.LocationServices",
                        static_cast<uint32_t>(LocationOpcode::SetEnabled), 0xABCD0011);
        for (auto op : {GpsService::GetLocation, GpsService::RequestLocation}) {
            XBusMessage req = makeReq("com.freebsdx.GPS", op, 0xABCD0012);
            GpsService::handleMessage(req, p.svc);
            XBusMessage rep = recvReply(p.peer, "com.freebsdx.GPS", op, 0xABCD0012);
            GpsFixReply r{};
            std::memcpy(&r, rep.payload_, sizeof(r));
            EXPECT_EQ(r.has_fix_, on ? 1 : 0);
            if (!on) EXPECT_EQ(r.lat_, 0.0);
        }
    }
}

TEST_F(ServiceRoundtrip, GpsRejectsOutOfRangeManual) {
    ConfigService::set("gps.lat", "999");   // impossible latitude
    ConfigService::set("gps.lon", "11.5");
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.GPS", GpsService::GetLocation, 0xABCD0003);
    GpsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.GPS",
                                GpsService::GetLocation, 0xABCD0003);
    GpsFixReply r{};
    std::memcpy(&r, rep.payload_, sizeof(r));
    EXPECT_EQ(r.has_fix_, 0) << "out-of-range latitude must be rejected";
}

// ── Timezone: GetTZ framing + SetTZ→GetTZ round-trip ──────────────────────────

TEST_F(ServiceRoundtrip, TimezoneGetFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.Timezone",
                              static_cast<uint32_t>(TimezoneOpcode::GetTZ), 0x7A000001);
    TimezoneService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Timezone",
                                static_cast<uint32_t>(TimezoneOpcode::GetTZ), 0x7A000001);
    TimezoneState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_NE(st.tz_name_[0], '\0') << "a zone name is always reported";
    EXPECT_EQ(std::strlen(st.local_time_), 8u) << "local time is HH:MM:SS";
    EXPECT_EQ(st.local_time_[2], ':');
    EXPECT_EQ(st.local_time_[5], ':');
}

TEST_F(ServiceRoundtrip, TimezoneSetUtcThenReflected) {
    if (::access("/usr/share/zoneinfo/UTC", R_OK) != 0)
        GTEST_SKIP() << "no /usr/share/zoneinfo/UTC on this host";
    TimezoneSetRequest req{};
    std::strncpy(req.tz_name_, "UTC", sizeof(req.tz_name_) - 1);
    auto p = makePipe();
    XBusMessage m = makeReq("com.freebsdx.Timezone",
                            static_cast<uint32_t>(TimezoneOpcode::SetTZ), 0x7A000002,
                            &req, sizeof(req));
    TimezoneService::handleMessage(m, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Timezone",
                                static_cast<uint32_t>(TimezoneOpcode::SetTZ), 0x7A000002);
    TimezoneState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_STREQ(st.tz_name_, "UTC");
    EXPECT_EQ(st.utc_offset_sec_, 0) << "UTC has a zero offset";
}

TEST_F(ServiceRoundtrip, TimezoneRejectsBogusZone) {
    TimezoneSetRequest req{};
    std::strncpy(req.tz_name_, "../etc/passwd", sizeof(req.tz_name_) - 1);
    auto p = makePipe();
    XBusMessage m = makeReq("com.freebsdx.Timezone",
                            static_cast<uint32_t>(TimezoneOpcode::SetTZ), 0x7A000003,
                            &req, sizeof(req));
    TimezoneService::handleMessage(m, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Timezone",
                                static_cast<uint32_t>(TimezoneOpcode::SetTZ), 0x7A000003);
    TimezoneState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_STRNE(st.tz_name_, "../etc/passwd") << "path-traversal zone must be rejected";
}

// ── DiskUsage: scan a temp tree, then page the results ────────────────────────

TEST_F(ServiceRoundtrip, DiskUsageScanSortsBySizeAndPages) {
    namespace fs = std::filesystem;
    fs::path root = fs::temp_directory_path() / ("fbxdu_" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root / "sub");
    std::ofstream(root / "big")       << std::string(4000, 'x');   // 4000-byte file
    std::ofstream(root / "sub" / "s") << std::string(100,  'y');   // 100 bytes under sub/

    DiskUsageService::scanNow(root.string());
    EXPECT_EQ(DiskUsageService::resultCount(), 2u) << "immediate children: file 'big' + dir 'sub'";

    uint32_t page = 0;
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.DiskUsage",
                              static_cast<uint32_t>(DiskUsageOpcode::GetResults), 0xD5000001,
                              &page, sizeof(page));
    DiskUsageService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.DiskUsage",
                                static_cast<uint32_t>(DiskUsageOpcode::GetResults), 0xD5000001);
    DiskUsagePage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.total_, 2u);
    EXPECT_EQ(pg.count_, 2u);
    EXPECT_EQ(pg.has_more_, 0u);
    ASSERT_GE(pg.count_, 2u);
    EXPECT_GT(pg.entries_[0].size_bytes_, pg.entries_[1].size_bytes_) << "sorted largest-first";
    EXPECT_GE(pg.entries_[0].size_bytes_, 4000u);
    EXPECT_EQ(pg.entries_[0].pct_of_total_, 97u);   // 4000 / 4100 = 97%

    fs::remove_all(root);
}

// ── Thermal: zone framing (real sysctl sensors when present) ──────────────────

TEST_F(ServiceRoundtrip, ThermalGetZonesFraming) {
    auto zones = ThermalService::readZones();   // whatever this host exposes
    uint32_t page = 0;
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.Thermal",
                              static_cast<uint32_t>(ThermalOpcode::GetZones), 0x74000001,
                              &page, sizeof(page));
    ThermalService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Thermal",
                                static_cast<uint32_t>(ThermalOpcode::GetZones), 0x74000001);
    ThermalZonePage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.total_, zones.size());
    if (!zones.empty()) {
        EXPECT_EQ(pg.valid_, 1u);
        EXPECT_NE(pg.label_[0], '\0');
        EXPECT_LT(pg.temp_c_, 150u) << "a sane temperature reading";
    } else {
        EXPECT_EQ(pg.valid_, 0u) << "no sensors on this host — framed but empty";
    }
}

// ── MemPressure: live vm-sysctl memory state ──────────────────────────────────

TEST_F(ServiceRoundtrip, MemPressureReportsRealMemory) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.MemPressure",
                              static_cast<uint32_t>(MemPressureOpcode::GetPressure), 0x4D000001);
    MemPressureService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.MemPressure",
                                static_cast<uint32_t>(MemPressureOpcode::GetPressure), 0x4D000001);
    MemPressureState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_GT(st.total_kb_, 0u) << "any host has physical RAM";
    EXPECT_LE(st.free_kb_, st.total_kb_) << "free cannot exceed total";
    EXPECT_LE(st.pressure_level_, 2u);
}

// ── CursorSize / TextSize: config-backed value round-trips ────────────────────

TEST_F(ServiceRoundtrip, CursorSizeSetThenGet) {
    CursorSizeRequest req{}; req.size_ = 2;   // Large
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.CursorSize",
                              static_cast<uint32_t>(CursorSizeOpcode::SetSize), 0xC5000001,
                              &req, sizeof(req));
    CursorSizeService::handleMessage(set, p.svc);   // SetSize broadcasts, no reply

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.CursorSize",
                              static_cast<uint32_t>(CursorSizeOpcode::GetSize), 0xC5000002);
    CursorSizeService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.CursorSize",
                                static_cast<uint32_t>(CursorSizeOpcode::GetSize), 0xC5000002);
    CursorSizeState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.size_, 2u);
}

TEST_F(ServiceRoundtrip, CursorSizeAppliesThroughHook) {
    int applied = -1;
    CursorSizeService::init([&applied](uint32_t s) { applied = static_cast<int>(s); });
    EXPECT_NE(applied, -1) << "init pushes the persisted size to the hook";

    applied = -1;
    CursorSizeRequest req{}; req.size_ = 2;   // Large
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.CursorSize",
                              static_cast<uint32_t>(CursorSizeOpcode::SetSize), 0xC5000401,
                              &req, sizeof(req));
    CursorSizeService::handleMessage(set, p.svc);
    EXPECT_EQ(applied, 2) << "SetSize drives the apply hook";

    CursorSizeService::init(nullptr);   // detach (lambda captures a local by ref)
}

TEST_F(ServiceRoundtrip, CursorSizeClampsOutOfRange) {
    CursorSizeRequest req{}; req.size_ = 99;   // invalid → clamps to default (1)
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.CursorSize",
                              static_cast<uint32_t>(CursorSizeOpcode::SetSize), 0xC5000003,
                              &req, sizeof(req));
    CursorSizeService::handleMessage(set, p.svc);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.CursorSize",
                              static_cast<uint32_t>(CursorSizeOpcode::GetSize), 0xC5000004);
    CursorSizeService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.CursorSize",
                                static_cast<uint32_t>(CursorSizeOpcode::GetSize), 0xC5000004);
    CursorSizeState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_LE(st.size_, 2u) << "out-of-range size must be clamped";
}

TEST_F(ServiceRoundtrip, TextSizeSetThenGet) {
    TextSizeRequest req{}; req.size_ = 2;   // Large
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.TextSize",
                              static_cast<uint32_t>(TextSizeOpcode::SetSize), 0x75000001,
                              &req, sizeof(req));
    TextSizeService::handleMessage(set, p.svc);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.TextSize",
                              static_cast<uint32_t>(TextSizeOpcode::GetSize), 0x75000002);
    TextSizeService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.TextSize",
                                static_cast<uint32_t>(TextSizeOpcode::GetSize), 0x75000002);
    TextSizeState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.size_, 2u);
}

// ── ScreenTimeout / Pointer / ColorFilter: config-backed round-trips ──────────

TEST_F(ServiceRoundtrip, ScreenTimeoutSetThenGet) {
    ScreenTimeoutRequest req{}; req.timeout_secs_ = 600;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.ScreenTimeout",
                              static_cast<uint32_t>(ScreenTimeoutOpcode::SetTimeout), 0x53000001,
                              &req, sizeof(req));
    ScreenTimeoutService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.ScreenTimeout",
                    static_cast<uint32_t>(ScreenTimeoutOpcode::SetTimeout), 0x53000001);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.ScreenTimeout",
                              static_cast<uint32_t>(ScreenTimeoutOpcode::GetTimeout), 0x53000002);
    ScreenTimeoutService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.ScreenTimeout",
                                static_cast<uint32_t>(ScreenTimeoutOpcode::GetTimeout), 0x53000002);
    ScreenTimeoutState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.timeout_secs_, 600u);
}

TEST_F(ServiceRoundtrip, PointerSetConfigThenGet) {
    PointerConfig cfg{}; cfg.speed_ = 8; cfg.natural_scroll_ = 1; cfg.acceleration_ = 0;
    cfg.tap_to_click_ = 1;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Pointer",
                              static_cast<uint32_t>(PointerOpcode::SetConfig), 0x50000001,
                              &cfg, sizeof(cfg));
    PointerService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.Pointer",
                    static_cast<uint32_t>(PointerOpcode::SetConfig), 0x50000001);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.Pointer",
                              static_cast<uint32_t>(PointerOpcode::GetConfig), 0x50000002);
    PointerService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.Pointer",
                                static_cast<uint32_t>(PointerOpcode::GetConfig), 0x50000002);
    PointerConfig got{};
    std::memcpy(&got, rep.payload_, sizeof(got));
    EXPECT_EQ(got.speed_, 8u);
    EXPECT_EQ(got.natural_scroll_, 1u);
    EXPECT_EQ(got.acceleration_, 0u);
    EXPECT_EQ(got.tap_to_click_, 1u);
}

TEST_F(ServiceRoundtrip, PointerAppliesThroughHook) {
    uint32_t got_speed = 0; int got_accel = -1, got_tap = -1;
    PointerService::init([&](uint32_t s, bool a, bool t) {
        got_speed = s; got_accel = a ? 1 : 0; got_tap = t ? 1 : 0;
    });
    EXPECT_NE(got_accel, -1) << "init pushes the persisted config to the hook";

    got_speed = 0;
    PointerConfig cfg{}; cfg.speed_ = 7; cfg.acceleration_ = 0; cfg.tap_to_click_ = 1;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Pointer",
                              static_cast<uint32_t>(PointerOpcode::SetConfig), 0x50000401,
                              &cfg, sizeof(cfg));
    PointerService::handleMessage(set, p.svc);
    EXPECT_EQ(got_speed, 7u) << "SetConfig drives the apply hook";
    EXPECT_EQ(got_accel, 0);
    EXPECT_EQ(got_tap, 1);

    PointerService::init(nullptr);   // detach (lambda captures locals by ref)
}

TEST_F(ServiceRoundtrip, PointerClampsSpeed) {
    PointerConfig cfg{}; cfg.speed_ = 99;   // out of 1..10
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Pointer",
                              static_cast<uint32_t>(PointerOpcode::SetConfig), 0x50000003,
                              &cfg, sizeof(cfg));
    PointerService::handleMessage(set, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Pointer",
                                static_cast<uint32_t>(PointerOpcode::SetConfig), 0x50000003);
    PointerConfig got{};
    std::memcpy(&got, rep.payload_, sizeof(got));
    EXPECT_LE(got.speed_, 10u);
    EXPECT_GE(got.speed_, 1u);
}

TEST_F(ServiceRoundtrip, ColorFilterComputeMatrix) {
    // Disabled → identity.
    ColorFilterState off{}; off.enabled_ = 0; off.type_ = 1; off.intensity_ = 100;
    auto mI = ColorFilterService::computeMatrix(off);
    EXPECT_DOUBLE_EQ(mI[0], 1.0); EXPECT_DOUBLE_EQ(mI[4], 1.0); EXPECT_DOUBLE_EQ(mI[8], 1.0);
    EXPECT_DOUBLE_EQ(mI[1], 0.0);

    // Enabled but 0% intensity → still identity (lerp t=0).
    ColorFilterState zero{}; zero.enabled_ = 1; zero.type_ = 2; zero.intensity_ = 0;
    auto mZ = ColorFilterService::computeMatrix(zero);
    EXPECT_DOUBLE_EQ(mZ[0], 1.0); EXPECT_DOUBLE_EQ(mZ[1], 0.0);

    // Monochrome at 100% → every row is the Rec.601 luma triple.
    ColorFilterState mono{}; mono.enabled_ = 1; mono.monochrome_ = 1; mono.intensity_ = 100;
    auto mM = ColorFilterService::computeMatrix(mono);
    for (int row = 0; row < 3; ++row) {
        EXPECT_NEAR(mM[row*3+0], 0.299, 1e-9);
        EXPECT_NEAR(mM[row*3+1], 0.587, 1e-9);
        EXPECT_NEAR(mM[row*3+2], 0.114, 1e-9);
    }

    // Deuteranopia at 50% → halfway between identity and the filter.
    ColorFilterState deut{}; deut.enabled_ = 1; deut.type_ = 1; deut.intensity_ = 50;
    auto mD = ColorFilterService::computeMatrix(deut);
    EXPECT_NEAR(mD[0], 1.0 * 0.5 + 0.625 * 0.5, 1e-9);   // 0.8125
    EXPECT_NEAR(mD[1], 0.0 * 0.5 + 0.375 * 0.5, 1e-9);   // 0.1875
}

TEST_F(ServiceRoundtrip, ColorFilterAppliesMatrixThroughHook) {
    std::array<double, 9> got{};
    bool fired = false;
    ColorFilterService::init([&](const std::array<double, 9>& m) { got = m; fired = true; });
    EXPECT_TRUE(fired) << "init pushes the current matrix";

    // Enable + monochrome → hook receives a non-identity (luma) matrix.
    fired = false;
    ColorFilterEnableRequest er{}; er.enabled_ = 1;
    auto p = makePipe();
    XBusMessage en = makeReq("com.freebsdx.ColorFilter",
                             static_cast<uint32_t>(ColorFilterOpcode::SetEnabled), 0xCF000401,
                             &er, sizeof(er));
    ColorFilterService::handleMessage(en, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.ColorFilter",
                    static_cast<uint32_t>(ColorFilterOpcode::SetEnabled), 0xCF000401);
    ColorFilterToggleRequest mr{}; mr.enabled_ = 1;
    auto p2 = makePipe();
    XBusMessage mo = makeReq("com.freebsdx.ColorFilter",
                             static_cast<uint32_t>(ColorFilterOpcode::SetMonochrome), 0xCF000402,
                             &mr, sizeof(mr));
    ColorFilterService::handleMessage(mo, p2.svc);
    (void)recvReply(p2.peer, "com.freebsdx.ColorFilter",
                    static_cast<uint32_t>(ColorFilterOpcode::SetMonochrome), 0xCF000402);
    EXPECT_TRUE(fired) << "a setter drives the apply hook";
    EXPECT_NEAR(got[0], 0.299, 1e-9) << "monochrome matrix reached the hook";

    ColorFilterService::init(nullptr);   // detach (lambda captures locals by ref)
}

TEST_F(ServiceRoundtrip, NightLightComputeMatrix) {
    // Disabled → identity regardless of temperature.
    NightLightState off{}; off.enabled_ = 0; off.temperature_k_ = 2700;
    auto mI = NightLightService::computeMatrix(off);
    EXPECT_DOUBLE_EQ(mI[0], 1.0); EXPECT_DOUBLE_EQ(mI[4], 1.0); EXPECT_DOUBLE_EQ(mI[8], 1.0);
    EXPECT_DOUBLE_EQ(mI[1], 0.0);

    // Enabled at 6500K (neutral) → ≈ identity.
    NightLightState neutral{}; neutral.enabled_ = 1; neutral.temperature_k_ = 6500;
    auto mN = NightLightService::computeMatrix(neutral);
    EXPECT_NEAR(mN[0], 1.0, 1e-9);
    EXPECT_NEAR(mN[4], 1.0, 1e-9);
    EXPECT_NEAR(mN[8], 1.0, 1e-9);

    // Enabled at 2700K (warmest) → red full, green/blue pulled down.
    NightLightState warm{}; warm.enabled_ = 1; warm.temperature_k_ = 2700;
    auto mW = NightLightService::computeMatrix(warm);
    EXPECT_NEAR(mW[0], 1.0,  1e-9);   // red untouched
    EXPECT_NEAR(mW[4], 0.78, 1e-9);   // green reduced
    EXPECT_NEAR(mW[8], 0.54, 1e-9);   // blue reduced most
    // Diagonal only (no cross-channel bleed).
    EXPECT_DOUBLE_EQ(mW[1], 0.0); EXPECT_DOUBLE_EQ(mW[2], 0.0);

    // Midpoint (4600K) → blue strictly between its 2700K and 6500K values.
    NightLightState mid{}; mid.enabled_ = 1; mid.temperature_k_ = 4600;
    auto mM = NightLightService::computeMatrix(mid);
    EXPECT_GT(mM[8], 0.54);
    EXPECT_LT(mM[8], 1.0);
    EXPECT_GT(mM[8], mW[8]) << "warmer temp = less blue";
}

TEST_F(ServiceRoundtrip, NightLightAppliesTintThroughHook) {
    std::array<double, 9> got{};
    bool fired = false;
    NightLightService::init([&](const std::array<double, 9>& m) { got = m; fired = true; });
    EXPECT_TRUE(fired) << "init pushes the current matrix";

    // Enable → hook fires; then set a warm temperature → blue drops below 1.0.
    fired = false;
    NightLightEnableRequest er{}; er.enabled_ = 1;
    auto p = makePipe();
    XBusMessage en = makeReq("com.freebsdx.NightLight",
                             static_cast<uint32_t>(NightLightOpcode::SetEnabled), 0x4E000401,
                             &er, sizeof(er));
    NightLightService::handleMessage(en, p.svc);
    EXPECT_TRUE(fired) << "enabling drives the apply hook";

    fired = false;
    NightLightTempRequest tr{}; tr.temperature_k_ = 2700;
    auto p2 = makePipe();
    XBusMessage tm = makeReq("com.freebsdx.NightLight",
                             static_cast<uint32_t>(NightLightOpcode::SetTemperature), 0x4E000402,
                             &tr, sizeof(tr));
    NightLightService::handleMessage(tm, p2.svc);
    EXPECT_TRUE(fired) << "a temperature change drives the apply hook";
    EXPECT_NEAR(got[0], 1.0,  1e-9) << "red stays full";
    EXPECT_NEAR(got[8], 0.54, 1e-9) << "warm tint reached the hook (blue reduced)";

    NightLightService::init(nullptr);   // detach (lambda captures locals by ref)
}

TEST_F(ServiceRoundtrip, NightShiftIsNightLight) {
    std::array<double, 9> got{};
    NightLightService::init([&](const std::array<double, 9>& m) { got = m; });
    NightShiftConfig cfg{}; cfg.enabled_ = 1; cfg.intensity_ = 100;
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.NightShift", static_cast<uint32_t>(NightShiftOpcode::SetConfig), 0x4E000501, &cfg, sizeof(cfg));
    EXPECT_TRUE(NightShiftService::ProcessMessage(p.svc, req));
    EXPECT_NEAR(got[8], 0.54, 1e-9) << "the screen is tinted";
    EXPECT_EQ(NightLightService::state().temperature_k_, 2700u);
    cfg.enabled_ = 0; cfg.intensity_ = 0;                  // how the shell's schedule ends
    req = makeReq("com.freebsdx.NightShift", static_cast<uint32_t>(NightShiftOpcode::SetConfig), 0x4E000502, &cfg, sizeof(cfg));
    EXPECT_TRUE(NightShiftService::ProcessMessage(p.svc, req));
    EXPECT_NEAR(got[8], 1.0, 1e-9);
    EXPECT_EQ(NightLightService::state().temperature_k_, 2700u) << "how warm it was is kept";
    for (uint32_t i = 0; i <= 100; ++i) {
        NightLightState l{}; l.temperature_k_ = nightshift::kelvin(i);
        EXPECT_EQ(nightshift::fromLight(l).intensity_, i);
    }
    NightLightService::init(nullptr);
}

TEST_F(ServiceRoundtrip, NightLightScheduleTimes) {
    auto in = [](const char* a, const char* b, int h, int m) { return NightLightService::within(a, b, h * 60 + m); };
    EXPECT_TRUE(in("22:00", "06:00", 22, 0));
    EXPECT_TRUE(in("22:00", "06:00", 3, 30));
    EXPECT_FALSE(in("22:00", "06:00", 6, 0));
    EXPECT_FALSE(in("22:00", "06:00", 21, 59));
    EXPECT_TRUE(in("09:00", "17:00", 12, 0));
    EXPECT_FALSE(in("09:00", "17:00", 17, 0));
    for (const char* bad : {"", "25:00", "12:60", "noon", "12", "12:30x"}) EXPECT_FALSE(in(bad, "06:00", 1, 0)) << bad;
    EXPECT_FALSE(in("08:00", "08:00", 8, 0));
}

TEST_F(ServiceRoundtrip, NightLightScheduleSwitchesIt) {
    const std::time_t now = std::time(nullptr);
    auto hm = [](std::time_t t) { std::tm l{}; ::localtime_r(&t, &l); char b[6]; std::strftime(b, sizeof(b), "%H:%M", &l); return std::string(b); };
    auto schedule = [&](std::time_t from, std::time_t to) {
        NightLightScheduleRequest sr{}; sr.enabled_ = 1;
        std::strncpy(sr.from_time_, hm(from).c_str(), sizeof(sr.from_time_) - 1);
        std::strncpy(sr.to_time_, hm(to).c_str(), sizeof(sr.to_time_) - 1);
        auto p = makePipe();
        NightLightService::handleMessage(makeReq("com.freebsdx.NightLight", static_cast<uint32_t>(NightLightOpcode::SetSchedule), 0x4E000503, &sr, sizeof(sr)), p.svc);
    };
    schedule(now - 3600, now + 3600);
    EXPECT_EQ(NightLightService::state().enabled_, 1u);
    auto st = NightLightService::state();
    st.enabled_ = 0;                                       // by hand, in between
    NightLightService::set(st);
    NightLightService::tick();
    EXPECT_EQ(NightLightService::state().enabled_, 0u) << "it stays as the user put it";
    st.enabled_ = 1;
    NightLightService::set(st);
    schedule(now + 3600, now + 7200);
    EXPECT_EQ(NightLightService::state().enabled_, 0u);
    st = NightLightService::state();
    st.schedule_enabled_ = 0;
    NightLightService::set(st);
    NightLightService::tick();
}

TEST_F(ServiceRoundtrip, ColorFilterSetTypeReflectedInState) {
    ColorFilterTypeRequest tr{}; tr.type_ = 1;   // Deuteranopia
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.ColorFilter",
                              static_cast<uint32_t>(ColorFilterOpcode::SetType), 0xCF000001,
                              &tr, sizeof(tr));
    ColorFilterService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.ColorFilter",
                    static_cast<uint32_t>(ColorFilterOpcode::SetType), 0xCF000001);

    ColorFilterEnableRequest er{}; er.enabled_ = 1;
    auto p2 = makePipe();
    XBusMessage en = makeReq("com.freebsdx.ColorFilter",
                             static_cast<uint32_t>(ColorFilterOpcode::SetEnabled), 0xCF000002,
                             &er, sizeof(er));
    ColorFilterService::handleMessage(en, p2.svc);
    (void)recvReply(p2.peer, "com.freebsdx.ColorFilter",
                    static_cast<uint32_t>(ColorFilterOpcode::SetEnabled), 0xCF000002);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.ColorFilter",
                              static_cast<uint32_t>(ColorFilterOpcode::GetState), 0xCF000003);
    ColorFilterService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.ColorFilter",
                                static_cast<uint32_t>(ColorFilterOpcode::GetState), 0xCF000003);
    ColorFilterState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_EQ(st.type_, 1u);
}

// ── Touchpad / DisplayScale / SystemSounds / Privacy: config-backed ───────────

TEST_F(ServiceRoundtrip, TouchpadToggleRoundTrip) {
    TouchpadRequest req{}; req.enabled_ = 0;   // disable
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Touchpad",
                              static_cast<uint32_t>(TouchpadOpcode::SetEnabled), 0x54000001,
                              &req, sizeof(req));
    TouchpadService::handleMessage(set, p.svc);   // no reply (broadcast only)

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.Touchpad",
                              static_cast<uint32_t>(TouchpadOpcode::GetState), 0x54000002);
    TouchpadService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.Touchpad",
                                static_cast<uint32_t>(TouchpadOpcode::GetState), 0x54000002);
    TouchpadState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 0u);
}

TEST_F(ServiceRoundtrip, TouchpadAppliesThroughHook) {
    // init() pushes the persisted state immediately; SetEnabled re-applies live.
    int applied = -1;
    TouchpadService::init([&applied](bool en) { applied = en ? 1 : 0; });
    EXPECT_NE(applied, -1) << "init pushes the current persisted value to the hook";

    applied = -1;
    TouchpadRequest req{}; req.enabled_ = 1;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Touchpad",
                              static_cast<uint32_t>(TouchpadOpcode::SetEnabled), 0x54000201,
                              &req, sizeof(req));
    TouchpadService::handleMessage(set, p.svc);
    EXPECT_EQ(applied, 1) << "SetEnabled drives the apply hook";

    TouchpadService::init(nullptr);   // detach: the lambda captures a local by ref
}

TEST_F(ServiceRoundtrip, DisplayScaleAppliesThroughHook) {
    int applied = -1;
    DisplayScaleService::init([&applied](uint32_t pct) { applied = static_cast<int>(pct); });
    EXPECT_NE(applied, -1) << "init pushes the persisted scale to the hook";

    applied = -1;
    DisplayScalePctRequest req{}; req.scale_pct_ = 200;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.DisplayScale",
                              static_cast<uint32_t>(DisplayScaleOpcode::SetScale), 0x44000401,
                              &req, sizeof(req));
    DisplayScaleService::handleMessage(set, p.svc);
    EXPECT_EQ(applied, 200) << "SetScale drives the apply hook";

    // Invalid value is clamped before the hook sees it.
    applied = -1;
    DisplayScalePctRequest bad{}; bad.scale_pct_ = 137;
    auto p2 = makePipe();
    XBusMessage set2 = makeReq("com.freebsdx.DisplayScale",
                               static_cast<uint32_t>(DisplayScaleOpcode::SetScale), 0x44000402,
                               &bad, sizeof(bad));
    DisplayScaleService::handleMessage(set2, p2.svc);
    EXPECT_EQ(applied, 100) << "invalid scale clamps to 100 before applying";

    DisplayScaleService::init(nullptr);   // detach (lambda captures a local by ref)
}

TEST_F(ServiceRoundtrip, DisplayScaleValidatesAllowedValues) {
    DisplayScalePctRequest bad{}; bad.scale_pct_ = 137;   // not an allowed step
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.DisplayScale",
                              static_cast<uint32_t>(DisplayScaleOpcode::SetScale), 0x44000001,
                              &bad, sizeof(bad));
    DisplayScaleService::handleMessage(set, p.svc);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.DisplayScale",
                              static_cast<uint32_t>(DisplayScaleOpcode::GetScale), 0x44000002);
    DisplayScaleService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.DisplayScale",
                                static_cast<uint32_t>(DisplayScaleOpcode::GetScale), 0x44000002);
    DisplayScaleState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.scale_pct_, 100u) << "invalid scale falls back to 100%";

    DisplayScalePctRequest ok{}; ok.scale_pct_ = 200;
    auto p2 = makePipe();
    XBusMessage set2 = makeReq("com.freebsdx.DisplayScale",
                               static_cast<uint32_t>(DisplayScaleOpcode::SetScale), 0x44000003,
                               &ok, sizeof(ok));
    DisplayScaleService::handleMessage(set2, p2.svc);
    auto q2 = makePipe();
    XBusMessage g2 = makeReq("com.freebsdx.DisplayScale",
                             static_cast<uint32_t>(DisplayScaleOpcode::GetScale), 0x44000004);
    DisplayScaleService::handleMessage(g2, q2.svc);
    XBusMessage r2 = recvReply(q2.peer, "com.freebsdx.DisplayScale",
                               static_cast<uint32_t>(DisplayScaleOpcode::GetScale), 0x44000004);
    std::memcpy(&st, r2.payload_, sizeof(st));
    EXPECT_EQ(st.scale_pct_, 200u);
}

TEST_F(ServiceRoundtrip, SystemSoundsSetThenGet) {
    SystemSoundsRequest req{}; req.enabled_ = 1; req.volume_pct_ = 55;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.SystemSounds",
                              static_cast<uint32_t>(SystemSoundsOpcode::SetState), 0x55000001,
                              &req, sizeof(req));
    SystemSoundsService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.SystemSounds",
                    static_cast<uint32_t>(SystemSoundsOpcode::SetState), 0x55000001);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.SystemSounds",
                              static_cast<uint32_t>(SystemSoundsOpcode::GetState), 0x55000002);
    SystemSoundsService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.SystemSounds",
                                static_cast<uint32_t>(SystemSoundsOpcode::GetState), 0x55000002);
    SystemSoundsState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_EQ(st.volume_pct_, 55u);
}

TEST_F(ServiceRoundtrip, PrivacyBlockCameraReflected) {
    PrivacyDeviceRequest req{}; req.blocked_ = 1;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Privacy",
                              static_cast<uint32_t>(PrivacyOpcode::SetCameraBlocked), 0x50000011,
                              &req, sizeof(req));
    PrivacyService::handleMessage(set, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Privacy",
                                static_cast<uint32_t>(PrivacyOpcode::SetCameraBlocked), 0x50000011);
    PrivacyStatus st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.camera_blocked_, 1u);
    EXPECT_TRUE(PrivacyService::cameraBlocked());
}

// Enforcement: a privacy camera block must deny CameraService::openDevice.
TEST_F(ServiceRoundtrip, PrivacyBlockDeniesCameraOpen) {
    CameraOpenRequest req{};
    std::strncpy(req.path_, "/dev/video0", sizeof(req.path_) - 1);

    ConfigService::set("privacy.camera_blocked", "1");
    EXPECT_EQ(CameraService::openDevice(req).open_, 0u) << "blocked → camera denied";

    ConfigService::set("privacy.camera_blocked", "0");
    EXPECT_EQ(CameraService::openDevice(req).open_, 1u) << "unblocked → camera opens";
    CameraService::closeDevice();
}

// ── FocusMode / AutoBrightness / RefreshRate ──────────────────────────────────

TEST_F(ServiceRoundtrip, FocusModeStartStopRoundTrip) {
    FocusStartRequest req{}; req.duration_secs_ = 1500; req.category_ = 0;   // 25 min, Work
    auto p = makePipe();
    XBusMessage start = makeReq("com.freebsdx.FocusMode",
                                static_cast<uint32_t>(FocusModeOpcode::Start), 0x46000001,
                                &req, sizeof(req));
    FocusModeService::handleMessage(start, p.svc);   // no reply

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.FocusMode",
                              static_cast<uint32_t>(FocusModeOpcode::GetState), 0x46000002);
    FocusModeService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.FocusMode",
                                static_cast<uint32_t>(FocusModeOpcode::GetState), 0x46000002);
    FocusModeState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.active_, 1u);
    EXPECT_EQ(st.category_, 0u);
    EXPECT_GT(st.remaining_secs_, 0u);
    EXPECT_LE(st.remaining_secs_, 1500u);

    auto r = makePipe();
    XBusMessage stop = makeReq("com.freebsdx.FocusMode",
                               static_cast<uint32_t>(FocusModeOpcode::Stop), 0x46000003);
    FocusModeService::handleMessage(stop, r.svc);
    auto s = makePipe();
    XBusMessage get2 = makeReq("com.freebsdx.FocusMode",
                               static_cast<uint32_t>(FocusModeOpcode::GetState), 0x46000004);
    FocusModeService::handleMessage(get2, s.svc);
    XBusMessage rep2 = recvReply(s.peer, "com.freebsdx.FocusMode",
                                 static_cast<uint32_t>(FocusModeOpcode::GetState), 0x46000004);
    std::memcpy(&st, rep2.payload_, sizeof(st));
    EXPECT_EQ(st.active_, 0u) << "Stop ends the session";
}

TEST_F(ServiceRoundtrip, FocusModeExpiredSessionAutoClears) {
    // Simulate a session that already ended (end_ts in the past).
    ConfigService::set("focus.active", "1");
    ConfigService::set("focus.end_ts", "1");   // 1970 — long past
    auto st = FocusModeService::currentState();
    EXPECT_EQ(st.active_, 0u) << "a timed session past its end auto-expires";
}

TEST_F(ServiceRoundtrip, AutoBrightnessToggleAndNoSensor) {
    AutoBrightnessRequest req{}; req.enabled_ = 1;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.AutoBrightness",
                              static_cast<uint32_t>(AutoBrightnessOpcode::SetEnabled), 0x41000001,
                              &req, sizeof(req));
    AutoBrightnessService::handleMessage(set, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.AutoBrightness",
                                static_cast<uint32_t>(AutoBrightnessOpcode::SetEnabled), 0x41000001);
    AutoBrightnessState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_EQ(st.lux_, UINT32_MAX) << "no ambient-light sensor";
}

TEST_F(ServiceRoundtrip, RefreshRateReportsSupportedAndRejectsUnsupported) {
    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.RefreshRate",
                              static_cast<uint32_t>(RefreshRateOpcode::GetRate), 0x52000001);
    RefreshRateService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.RefreshRate",
                                static_cast<uint32_t>(RefreshRateOpcode::GetRate), 0x52000001);
    RefreshRateState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_NE(st.supported_mask_ & 0x1u, 0u) << "60 Hz is always supported";
    EXPECT_EQ(st.current_hz_, 60u);

    // Attempt an unsupported rate → stays at a supported one.
    RefreshRateRequest req{}; req.hz_ = 240;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.RefreshRate",
                              static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000002,
                              &req, sizeof(req));
    RefreshRateService::handleMessage(set, p.svc);
    XBusMessage sr = recvReply(p.peer, "com.freebsdx.RefreshRate",
                               static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000002);
    std::memcpy(&st, sr.payload_, sizeof(st));
    EXPECT_EQ(st.current_hz_, 60u) << "unsupported 240 Hz rejected, stays 60";
}

TEST_F(ServiceRoundtrip, RefreshRateAppliesSupportedViaHook) {
    // Advertise 60+120 and record the modeset hook.
    int applied_hz = 0;
    RefreshRateService::init(0b0011u, [&applied_hz](uint32_t hz) { applied_hz = hz; return true; });

    // 120 is supported → hook fires, state reflects it.
    RefreshRateRequest req{}; req.hz_ = 120;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.RefreshRate",
                              static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000101,
                              &req, sizeof(req));
    RefreshRateService::handleMessage(set, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.RefreshRate",
                                static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000101);
    RefreshRateState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(applied_hz, 120) << "supported rate drives the modeset hook";
    EXPECT_EQ(st.current_hz_, 120u);

    // 240 not in the mask → hook not called, stays 120.
    applied_hz = 0;
    RefreshRateRequest bad{}; bad.hz_ = 240;
    auto p2 = makePipe();
    XBusMessage set2 = makeReq("com.freebsdx.RefreshRate",
                               static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000102,
                               &bad, sizeof(bad));
    RefreshRateService::handleMessage(set2, p2.svc);
    (void)recvReply(p2.peer, "com.freebsdx.RefreshRate",
                    static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000102);
    EXPECT_EQ(applied_hz, 0) << "unsupported rate never reaches the hook";

    // A failing modeset (hook returns false) must not persist the change.
    RefreshRateService::init(0b0011u, [](uint32_t) { return false; });
    RefreshRateRequest r3{}; r3.hz_ = 60;
    auto p3 = makePipe();
    XBusMessage set3 = makeReq("com.freebsdx.RefreshRate",
                               static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000103,
                               &r3, sizeof(r3));
    RefreshRateService::handleMessage(set3, p3.svc);
    XBusMessage rep3 = recvReply(p3.peer, "com.freebsdx.RefreshRate",
                                 static_cast<uint32_t>(RefreshRateOpcode::SetRate), 0x52000103);
    std::memcpy(&st, rep3.payload_, sizeof(st));
    EXPECT_EQ(st.current_hz_, 120u) << "failed modeset keeps the previous rate";

    RefreshRateService::init(0x1u, nullptr);   // reset to default for other tests
}

// ── Dock / Gesture / AccessibilitySettings ────────────────────────────────────

TEST_F(ServiceRoundtrip, DockSetThenGetValidates) {
    DockSettings s{}; s.position_ = 1; s.autohide_ = 1; s.icon_size_ = 100;  // 100 invalid
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Dock",
                              static_cast<uint32_t>(DockOpcode::SetSettings), 0x44000101, &s, sizeof(s));
    DockService::handleMessage(set, p.svc);   // no reply (broadcast only)

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.Dock",
                              static_cast<uint32_t>(DockOpcode::GetSettings), 0x44000102);
    DockService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.Dock",
                                static_cast<uint32_t>(DockOpcode::GetSettings), 0x44000102);
    DockSettings got{}; std::memcpy(&got, rep.payload_, sizeof(got));
    EXPECT_EQ(got.position_, 1u);
    EXPECT_EQ(got.autohide_, 1u);
    EXPECT_EQ(got.icon_size_, 48u) << "invalid icon size falls back to 48";
}

// The clipboard history's panel used numbers of its own: Paste was Clear here.
TEST_F(ServiceRoundtrip, ClipboardHistoryCopyPutsTheWholeTextBack) {
    const std::string lng(1000, 'x');
    ClipboardHistoryService::record(lng);
    ClipboardHistoryService::record("later");
    auto p = makePipe();
    ClipHistoryPageRequest pr{}; pr.page_ = 1;
    XBusMessage get = makeReq("com.freebsdx.ClipboardHistory",
                              static_cast<uint32_t>(ClipboardHistoryOpcode::GetPage), 0x43000001, &pr, sizeof(pr));
    ClipboardHistoryService::handleMessage(get, p.svc);
    XBusMessage rep{};
    ASSERT_GT(::recv(p.peer.fd(), &rep, sizeof(rep), 0), 0);
    ClipHistoryPage pg{}; std::memcpy(&pg, rep.payload_, sizeof(pg));
    ASSERT_EQ(pg.valid_, 1u);
    EXPECT_EQ(pg.total_, 2u);
    EXPECT_EQ(pg.entry_.text_len_, 1000u);

    auto copy = [&](uint32_t id) {
        ClipHistoryIdRequest r{}; r.id_ = id;
        XBusMessage m = makeReq("com.freebsdx.ClipboardHistory",
                                static_cast<uint32_t>(ClipboardHistoryOpcode::Copy), 0x43000002, &r, sizeof(r));
        ClipboardHistoryService::handleMessage(m, p.svc);
        XBusMessage a{};
        EXPECT_GT(::recv(p.peer.fd(), &a, sizeof(a), 0), 0);
        ClipHistoryStatusResponse s{}; std::memcpy(&s, a.payload_, sizeof(s));
        EXPECT_EQ(s.count_, 2u) << "nothing is cleared";
        return s.success_ != 0;
    };
    EXPECT_TRUE(copy(pg.entry_.id_));
    EXPECT_FALSE(copy(999999));
    XBusMessage cg = makeReq("com.freebsdx.Clipboard", 0x02, 0x43000003);
    ClipboardService::ProcessMessage(p.svc, cg, true);
    XBusMessage cr{};
    ASSERT_GT(::recv(p.peer.fd(), &cr, sizeof(cr), 0), 0);
    EXPECT_EQ(std::string(reinterpret_cast<const char*>(cr.payload_), 255), std::string(255, 'x'));
}

TEST_F(ServiceRoundtrip, EjectSaysWhyNot) {
    auto p = makePipe();
    UsbEjectRequest req{}; req.addr_ = (0u << 8) | 4u;
    XBusMessage m = makeReq("com.freebsdx.Usb", static_cast<uint32_t>(UsbOpcode::Eject), 0x5b000009, &req, sizeof(req));
    UsbService::handleMessage(m, p.svc);   // (no root daemon in this test)
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Usb", static_cast<uint32_t>(UsbOpcode::Eject), 0x5b000009);
    UsbEjectResult r{}; std::memcpy(&r, rep.payload_, sizeof(r));
    EXPECT_EQ(r.ok_, 0u);
    EXPECT_STRNE(r.message_, "");
}

TEST_F(ServiceRoundtrip, GameModeSaysWhenItsOn) {
    auto p = makePipe();
    for (bool on : {true, false}) {
        GameModeEnableRequest req{}; req.enabled_ = on;
        XBusMessage m = makeReq("com.freebsdx.GameMode", static_cast<uint32_t>(GameModeOpcode::SetEnabled), 1, &req, sizeof(req));
        GameModeService::handleMessage(m, p.svc);
        EXPECT_EQ(GameModeService::isOn(), on);
    }
}

TEST_F(ServiceRoundtrip, GestureSettingsReachTheInput) {
    auto p = makePipe();
    auto set = [&](uint32_t on, uint32_t swipe, uint32_t pinch) {
        GestureConfig c{}; c.enabled_ = on; c.swipe3_sensitivity_ = swipe; c.pinch_sensitivity_ = pinch;
        XBusMessage m = makeReq("com.freebsdx.Gesture", static_cast<uint32_t>(GestureOpcode::SetConfig), 0x47000201, &c, sizeof(c));
        GestureService::handleMessage(m, p.svc);
        (void)recvReply(p.peer, "com.freebsdx.Gesture", static_cast<uint32_t>(GestureOpcode::SetConfig), 0x47000201);
    };
    set(1, 50, 50);
    EXPECT_FLOAT_EQ(GestureService::swipeScale(), 1.0f) << "the middle is as made";
    EXPECT_FLOAT_EQ(GestureService::pinchScale(), 1.0f);
    set(1, 100, 0);
    EXPECT_FLOAT_EQ(GestureService::swipeScale(), 2.0f);
    EXPECT_GT(GestureService::pinchScale(), 0.0f) << "least isn't off";
    set(0, 100, 100);
    EXPECT_FLOAT_EQ(GestureService::swipeScale(), 0.0f);
    EXPECT_FLOAT_EQ(GestureService::pinchScale(), 0.0f);
}

TEST_F(ServiceRoundtrip, GestureSetConfigThenGet) {
    GestureConfig c{}; c.enabled_ = 1; c.swipe3_sensitivity_ = 200; c.pinch_sensitivity_ = 70;
    c.natural_scroll_ = 1;
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.Gesture",
                              static_cast<uint32_t>(GestureOpcode::SetConfig), 0x47000101, &c, sizeof(c));
    GestureService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.Gesture",
                    static_cast<uint32_t>(GestureOpcode::SetConfig), 0x47000101);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.Gesture",
                              static_cast<uint32_t>(GestureOpcode::GetConfig), 0x47000102);
    GestureService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.Gesture",
                                static_cast<uint32_t>(GestureOpcode::GetConfig), 0x47000102);
    GestureConfig got{}; std::memcpy(&got, rep.payload_, sizeof(got));
    EXPECT_EQ(got.enabled_, 1u);
    EXPECT_EQ(got.swipe3_sensitivity_, 100u) << "sensitivity clamps to 100";
    EXPECT_EQ(got.pinch_sensitivity_, 70u);
    EXPECT_EQ(got.natural_scroll_, 1u);
}

TEST_F(ServiceRoundtrip, A11ySettingsPerFieldSettersAndNameFits) {
    // The wire name must fit the 32-byte field (this is the bug this service works
    // around): a full STREQ in recvReply would fail if it were truncated.
    ASSERT_LT(std::strlen("com.freebsdx.A11ySettings"), sizeof(XBusMessage{}.service_name_));

    AccessibilityCursorRequest cr{}; cr.scale_ = 5.0f;   // out of 1..3 → clamps to 3
    auto p = makePipe();
    XBusMessage sc = makeReq("com.freebsdx.A11ySettings",
                             static_cast<uint32_t>(AccessibilitySettingsOpcode::SetCursorScale),
                             0x41000201, &cr, sizeof(cr));
    A11ySettingsService::handleMessage(sc, p.svc);   // no reply

    AccessibilityToggleRequest tg{}; tg.enabled_ = 1;
    auto p2 = makePipe();
    XBusMessage hc = makeReq("com.freebsdx.A11ySettings",
                             static_cast<uint32_t>(AccessibilitySettingsOpcode::SetHighContrast),
                             0x41000202, &tg, sizeof(tg));
    A11ySettingsService::handleMessage(hc, p2.svc);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.A11ySettings",
                              static_cast<uint32_t>(AccessibilitySettingsOpcode::GetSettings), 0x41000203);
    A11ySettingsService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.A11ySettings",
                                static_cast<uint32_t>(AccessibilitySettingsOpcode::GetSettings), 0x41000203);
    AccessibilityQuickSettings st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_FLOAT_EQ(st.cursor_scale_, 3.0f) << "cursor scale clamped to 3.0";
    EXPECT_EQ(st.high_contrast_, 1u);
}

// ── UpdateChannel / SpatialAudio / Stylus ─────────────────────────────────────

TEST_F(ServiceRoundtrip, UpdateChannelSetThenGet) {
    UpdateChannelRequest req{}; req.channel_ = 1;   // Beta
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.UpdateChannel",
                              static_cast<uint32_t>(UpdateChannelOpcode::SetChannel), 0x55000201,
                              &req, sizeof(req));
    UpdateChannelService::handleMessage(set, p.svc);   // broadcast only

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.UpdateChannel",
                              static_cast<uint32_t>(UpdateChannelOpcode::GetChannel), 0x55000202);
    UpdateChannelService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.UpdateChannel",
                                static_cast<uint32_t>(UpdateChannelOpcode::GetChannel), 0x55000202);
    UpdateChannelState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.channel_, 1u);
    EXPECT_STREQ(st.channel_name_, "Beta");
}

TEST_F(ServiceRoundtrip, SpatialAudioSetThenGet) {
    SpatialAudioConfig cfg{}; cfg.enabled_ = 1; cfg.mode_ = 9;   // 9 clamps to 2
    auto p = makePipe();
    XBusMessage set = makeReq("com.freebsdx.SpatialAudio",
                              static_cast<uint32_t>(SpatialAudioOpcode::SetConfig), 0x54000201,
                              &cfg, sizeof(cfg));
    SpatialAudioService::handleMessage(set, p.svc);
    (void)recvReply(p.peer, "com.freebsdx.SpatialAudio",
                    static_cast<uint32_t>(SpatialAudioOpcode::SetConfig), 0x54000201);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.SpatialAudio",
                              static_cast<uint32_t>(SpatialAudioOpcode::GetConfig), 0x54000202);
    SpatialAudioService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.SpatialAudio",
                                static_cast<uint32_t>(SpatialAudioOpcode::GetConfig), 0x54000202);
    SpatialAudioConfig got{}; std::memcpy(&got, rep.payload_, sizeof(got));
    EXPECT_EQ(got.enabled_, 1u);
    EXPECT_EQ(got.mode_, 2u) << "mode clamps to 2";
    EXPECT_NE(got.device_[0], '\0');
}

TEST_F(ServiceRoundtrip, StylusPalmRejectAndPressure) {
    StylusRequest pr{}; pr.palm_rejection_ = 0;
    auto p = makePipe();
    XBusMessage sp = makeReq("com.freebsdx.Stylus",
                             static_cast<uint32_t>(StylusOpcode::SetPalmReject), 0x53000201,
                             &pr, sizeof(pr));
    StylusService::handleMessage(sp, p.svc);

    StylusRequest cr{}; cr.pressure_curve_ = 2;
    auto p2 = makePipe();
    XBusMessage sc = makeReq("com.freebsdx.Stylus",
                             static_cast<uint32_t>(StylusOpcode::SetPressure), 0x53000202,
                             &cr, sizeof(cr));
    StylusService::handleMessage(sc, p2.svc);

    auto q = makePipe();
    XBusMessage get = makeReq("com.freebsdx.Stylus",
                              static_cast<uint32_t>(StylusOpcode::GetState), 0x53000203);
    StylusService::handleMessage(get, q.svc);
    XBusMessage rep = recvReply(q.peer, "com.freebsdx.Stylus",
                                static_cast<uint32_t>(StylusOpcode::GetState), 0x53000203);
    StylusState st{}; std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.palm_rejection_, 0u);
    EXPECT_EQ(st.pressure_curve_, 2u);
    EXPECT_EQ(st.connected_, 0u) << "no digitiser detected on this host";
}

// ── Per-user services (CronJobs/SshKeys/Captures/EnvVars) ─────────────────────

void writeHomeFile(const std::string& path, const std::string& body) {
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    std::ofstream(path) << body;
}

std::string readHomeFile(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Reads the real user's crontab (never writes it): framing only.
TEST_F(ServiceRoundtrip, CronListFramingAndStaleToggleAcked) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.CronJobs", static_cast<uint32_t>(CronOpcode::ListJobs),
                              0x63000001, &page, sizeof(page));
    CronJobsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.CronJobs",
                                static_cast<uint32_t>(CronOpcode::ListJobs), 0x63000001);
    CronPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 0);

    // Line 0 is never a job → no crontab install, but still acked.
    CronJobToggleRequest t{};
    t.job_id_ = 0;
    req = makeReq("com.freebsdx.CronJobs", static_cast<uint32_t>(CronOpcode::SetJobEnabled),
                  0x63000002, &t, sizeof(t));
    CronJobsService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.CronJobs",
              static_cast<uint32_t>(CronOpcode::SetJobEnabled), 0x63000002);
}

TEST_F(ServiceRoundtrip, SshKeysListThenRemove) {
    writeHomeFile(home_ + "/.ssh/authorized_keys",
                  "# c\nssh-ed25519 AAAA one@a\nssh-rsa BBBB two@b\nssh-ed25519 CCCC three@c\n"
                  "ssh-ed25519 DDDD four@d\n");
    writeHomeFile(home_ + "/.ssh/known_hosts", "h1 ssh-ed25519 X\nh2 ssh-rsa Y\n");
    auto p = makePipe();
    uint32_t page = 1;
    XBusMessage req = makeReq("com.freebsdx.SshKeys", static_cast<uint32_t>(SshKeyOpcode::ListKeys),
                              0x6b000001, &page, sizeof(page));
    SshKeysService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.SshKeys",
                                static_cast<uint32_t>(SshKeyOpcode::ListKeys), 0x6b000001);
    SshKeyPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 1);
    EXPECT_EQ(pg.total_, 4u);
    ASSERT_EQ(pg.count_, 1u);
    EXPECT_STREQ(pg.entries_[0].comment_, "four@d");
    EXPECT_EQ(pg.known_hosts_count_, 2u);

    SshKeyRemoveRequest rm{};
    rm.key_id_ = 3;   // "two@b"
    req = makeReq("com.freebsdx.SshKeys", static_cast<uint32_t>(SshKeyOpcode::RemoveKey),
                  0x6b000002, &rm, sizeof(rm));
    SshKeysService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.SshKeys",
              static_cast<uint32_t>(SshKeyOpcode::RemoveKey), 0x6b000002);
    std::string after = readHomeFile(home_ + "/.ssh/authorized_keys");
    EXPECT_EQ(after.find("two@b"), std::string::npos);
    EXPECT_NE(after.find("one@a"), std::string::npos);
    struct stat st{};
    ASSERT_EQ(::stat((home_ + "/.ssh/authorized_keys").c_str(), &st), 0);
    EXPECT_EQ(st.st_mode & 0777, 0600u);
}

TEST_F(ServiceRoundtrip, CapturesListNewestFirstAndSafeDelete) {
    std::string shots = home_ + "/Pictures/Screenshots";
    writeHomeFile(shots + "/old.png", std::string(3000, 'x'));
    writeHomeFile(shots + "/new.png", "y");
    writeHomeFile(home_ + "/Videos/Captures/rec.mp4", "z");
    writeHomeFile(home_ + "/keep.txt", "k");
    struct timespec ts[2] = {{1000, 0}, {1000, 0}};
    ::utimensat(AT_FDCWD, (shots + "/old.png").c_str(), ts, 0);
    ts[0].tv_sec = ts[1].tv_sec = 2000;
    ::utimensat(AT_FDCWD, (home_ + "/Videos/Captures/rec.mp4").c_str(), ts, 0);

    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.Captures", static_cast<uint32_t>(CaptureOpcode::ListCaptures),
                              0x70000001, &page, sizeof(page));
    CapturesService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Captures",
                                static_cast<uint32_t>(CaptureOpcode::ListCaptures), 0x70000001);
    CapturePage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 0);
    ASSERT_EQ(pg.count_, 3u);
    EXPECT_STREQ(pg.entries_[0].filename_, "new.png");
    EXPECT_STREQ(pg.entries_[1].filename_, "rec.mp4");
    EXPECT_EQ(pg.entries_[1].type_, 1u);
    EXPECT_STREQ(pg.entries_[2].filename_, "old.png");
    EXPECT_EQ(pg.entries_[2].size_kb_, 3u);
    EXPECT_EQ(std::strlen(pg.entries_[2].timestamp_), 16u);   // "YYYY-MM-DD HH:MM"

    // A traversal name is refused; a plain one is deleted. Both are acked.
    for (const char* name : {"../../keep.txt", "old.png"}) {
        CaptureDeleteRequest d{};
        std::strncpy(d.filename_, name, sizeof(d.filename_) - 1);
        req = makeReq("com.freebsdx.Captures", static_cast<uint32_t>(CaptureOpcode::DeleteCapture),
                      0x70000002, &d, sizeof(d));
        CapturesService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.Captures",
                  static_cast<uint32_t>(CaptureOpcode::DeleteCapture), 0x70000002);
    }
    EXPECT_TRUE(std::filesystem::exists(home_ + "/keep.txt"));
    EXPECT_FALSE(std::filesystem::exists(shots + "/old.png"));
}

TEST_F(ServiceRoundtrip, EnvVarsSetListUnset) {
    auto p = makePipe();
    auto set = [&](const char* k, const char* v, uint32_t tid) {
        EnvSetRequest r{};
        std::strncpy(r.key_, k, sizeof(r.key_) - 1);
        std::strncpy(r.value_, v, sizeof(r.value_) - 1);
        XBusMessage req = makeReq("com.freebsdx.EnvVars", static_cast<uint32_t>(EnvVarOpcode::SetVar),
                                  tid, &r, sizeof(r));
        EnvVarsService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.EnvVars", static_cast<uint32_t>(EnvVarOpcode::SetVar), tid);
    };
    (void)told();
    set("FBX_TEST_VAR", "hello", 0x65000001);
    EXPECT_EQ(told(), "");
    set("XBUS_SOCKET", "/evil", 0x65000002);      // reserved: refused
    EXPECT_EQ(told(), "The variable wasn't set The desktop sets {0} itself.XBUS_SOCKET|");
    set("bad key", "x", 0x65000003);              // invalid: refused
    EXPECT_NE(told().find("Its name can have only"), std::string::npos);
    set("FBX_TEST_VAR", "two\nlines", 0x65000003);
    EXPECT_NE(told().find("Its value can only be one line."), std::string::npos);
    std::string file = readHomeFile(home_ + "/.config/freebsdx/environment");
    EXPECT_NE(file.find("FBX_TEST_VAR=hello\n"), std::string::npos);
    EXPECT_EQ(file.find("XBUS_SOCKET"), std::string::npos);

    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.EnvVars", static_cast<uint32_t>(EnvVarOpcode::ListVars),
                              0x65000004, &page, sizeof(page));
    EnvVarsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.EnvVars",
                                static_cast<uint32_t>(EnvVarOpcode::ListVars), 0x65000004);
    EnvVarPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    expectPageInvariants(pg, 0);
    ASSERT_GE(pg.count_, 2u);                      // user var + at least HOME
    EXPECT_STREQ(pg.entries_[0].key_, "FBX_TEST_VAR");   // user vars come first
    EXPECT_EQ(pg.entries_[0].readonly_, 0u);
    EXPECT_EQ(pg.entries_[1].readonly_, 1u);

    // Inherited vars can't be unset; the user var can.
    for (const char* k : {"HOME", "FBX_TEST_VAR"}) {
        EnvUnsetRequest u{};
        std::strncpy(u.key_, k, sizeof(u.key_) - 1);
        req = makeReq("com.freebsdx.EnvVars", static_cast<uint32_t>(EnvVarOpcode::UnsetVar),
                      0x65000005, &u, sizeof(u));
        EnvVarsService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.EnvVars",
                  static_cast<uint32_t>(EnvVarOpcode::UnsetVar), 0x65000005);
    }
    EXPECT_EQ(readHomeFile(home_ + "/.config/freebsdx/environment").find("FBX_TEST_VAR"),
              std::string::npos);
    EXPECT_STREQ(std::getenv("HOME"), home_.c_str());
}

// ── Batch 3: RemoteLogin / StartupItems / PrintQueue / InputDevice ────────────

TEST_F(ServiceRoundtrip, RemoteLoginGetStateFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.RemoteLogin",
                              static_cast<uint32_t>(RemoteLoginOpcode::GetState), 0x72000001);
    RemoteLoginService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.RemoteLogin",
                                static_cast<uint32_t>(RemoteLoginOpcode::GetState), 0x72000001);
    RemoteLoginState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_LE(st.enabled_, 1u);
    EXPECT_GT(st.port_, 0u);
    EXPECT_LT(st.port_, 65536u);
    EXPECT_NE(st.bind_addr_[0], '\0');
    if (!st.enabled_) EXPECT_EQ(st.sessions_, 0u);
}

TEST_F(ServiceRoundtrip, StartupItemsListToggleRemove) {
    std::string dir = home_ + "/.config/autostart";
    writeHomeFile(dir + "/b-sync.desktop",
                  "[Desktop Entry]\nName=Sync\nExec=/usr/local/bin/syncthing -no-browser\n");
    writeHomeFile(dir + "/a-notes.desktop",
                  "[Desktop Entry]\nName=Notes\nExec=notes %F\nHidden=true\n");
    writeHomeFile(dir + "/readme.txt", "not an entry");
    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.StartupItems",
                                  static_cast<uint32_t>(StartupOpcode::ListItems), tid, &page, sizeof(page));
        StartupItemsService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.StartupItems",
                                    static_cast<uint32_t>(StartupOpcode::ListItems), tid);
        StartupPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        expectPageInvariants(pg, 0);
        return pg;
    };
    StartupPage pg = list(0x73100001);
    ASSERT_EQ(pg.count_, 2u);
    EXPECT_STREQ(pg.entries_[0].name_, "Notes");          // sorted by file name
    EXPECT_EQ(pg.entries_[0].enabled_, 0u);
    EXPECT_STREQ(pg.entries_[1].exec_, "syncthing");
    EXPECT_EQ(pg.entries_[1].enabled_, 1u);
    EXPECT_EQ(pg.entries_[1].builtin_, 0u);

    StartupToggleRequest t{};
    t.item_id_ = pg.entries_[0].item_id_;
    t.enabled_ = 1;
    XBusMessage req = makeReq("com.freebsdx.StartupItems",
                              static_cast<uint32_t>(StartupOpcode::SetEnabled), 0x73100002, &t, sizeof(t));
    StartupItemsService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.StartupItems",
              static_cast<uint32_t>(StartupOpcode::SetEnabled), 0x73100002);
    EXPECT_NE(readHomeFile(dir + "/a-notes.desktop").find("Hidden=false"), std::string::npos);

    StartupRemoveRequest rm{};
    rm.item_id_ = pg.entries_[1].item_id_;
    req = makeReq("com.freebsdx.StartupItems",
                  static_cast<uint32_t>(StartupOpcode::RemoveItem), 0x73100003, &rm, sizeof(rm));
    StartupItemsService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.StartupItems",
              static_cast<uint32_t>(StartupOpcode::RemoveItem), 0x73100003);
    EXPECT_FALSE(std::filesystem::exists(dir + "/b-sync.desktop"));

    pg = list(0x73100004);
    ASSERT_EQ(pg.count_, 1u);
    EXPECT_EQ(pg.entries_[0].enabled_, 1u);
    EXPECT_TRUE(std::filesystem::exists(dir + "/readme.txt"));
}

// cupsd isn't necessarily running: the list must still frame (empty is fine)
// and a bogus cancel must be acked, not hang.
TEST_F(ServiceRoundtrip, PrintQueueFramingAndBogusCancel) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.PrintQueue",
                              static_cast<uint32_t>(PrintOpcode::ListJobs), 0x70100001, &page, sizeof(page));
    PrintQueueService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.PrintQueue",
                                static_cast<uint32_t>(PrintOpcode::ListJobs), 0x70100001);
    PrintJobPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.page_, 0u);
    EXPECT_LE(pg.count_, 2u);
    EXPECT_EQ(pg.has_more_, pg.total_ > 2 ? 1u : 0u);

    PrintCancelRequest c{};
    c.job_id_ = 0;
    req = makeReq("com.freebsdx.PrintQueue",
                  static_cast<uint32_t>(PrintOpcode::CancelJob), 0x70100002, &c, sizeof(c));
    PrintQueueService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.PrintQueue",
              static_cast<uint32_t>(PrintOpcode::CancelJob), 0x70100002);
}

TEST_F(ServiceRoundtrip, InputDeviceListAndPerDeviceSpeed) {
    using fbx::xserver::inputdev::DeviceInfo;
    std::vector<DeviceInfo> devs{
        {fbx::xserver::inputdev::deviceId("AT keyboard"), "AT keyboard", 0x0001, 0x0001, 0, 50, true},
        {fbx::xserver::inputdev::deviceId("TouchPad"),    "TouchPad",    0x06cb, 0x7e7e, 1, 50, true},
    };
    std::vector<std::tuple<uint32_t, uint32_t, bool>> applied;
    InputDeviceService::init([&] { return devs; },
                             [&](uint32_t id, uint32_t s, bool a) { applied.emplace_back(id, s, a); });
    applied.clear();   // init may replay persisted overrides

    auto p = makePipe();
    uint32_t page = 1;
    XBusMessage req = makeReq("com.freebsdx.InputDevice",
                              static_cast<uint32_t>(InputDeviceOpcode::ListDevices), 0x69000001, &page, sizeof(page));
    InputDeviceService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.InputDevice",
                                static_cast<uint32_t>(InputDeviceOpcode::ListDevices), 0x69000001);
    InputDevicePage dp{};
    std::memcpy(&dp, rep.payload_, sizeof(dp));
    EXPECT_EQ(dp.total_, 2u);
    EXPECT_EQ(dp.valid_, 1u);
    EXPECT_EQ(dp.has_more_, 0u);
    EXPECT_STREQ(dp.name_, "TouchPad");
    EXPECT_STREQ(dp.vendor_, "06cb:7e7e");
    EXPECT_EQ(dp.type_, 1u);

    for (uint32_t id : {devs[1].id, 12345u}) {       // known device, then unknown
        InputSensitivityRequest r{};
        r.device_id_ = id;
        r.sensitivity_ = 80;
        r.accel_profile_ = 0;
        req = makeReq("com.freebsdx.InputDevice",
                      static_cast<uint32_t>(InputDeviceOpcode::SetSensitivity), 0x69000002, &r, sizeof(r));
        InputDeviceService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.InputDevice",
                  static_cast<uint32_t>(InputDeviceOpcode::SetSensitivity), 0x69000002);
    }
    ASSERT_EQ(applied.size(), 1u);                    // unknown id ignored
    EXPECT_EQ(std::get<0>(applied[0]), devs[1].id);
    EXPECT_EQ(std::get<1>(applied[0]), 80u);
    EXPECT_FALSE(std::get<2>(applied[0]));

    // Persisted: a fresh init replays the override.
    applied.clear();
    InputDeviceService::init([&] { return devs; },
                             [&](uint32_t id, uint32_t s, bool a) { applied.emplace_back(id, s, a); });
    ASSERT_EQ(applied.size(), 1u);
    EXPECT_EQ(std::get<1>(applied[0]), 80u);
    InputDeviceService::init(nullptr, nullptr);
}

// ── Batch 4: NetworkShare(s) / VirtualMachines / Containers / GpuStats ────────

TEST_F(ServiceRoundtrip, NetworkSharesListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.NetworkShares",
                              static_cast<uint32_t>(NetworkShareOpcode::ListShares), 0x6e000001, &page, sizeof(page));
    NetworkSharesService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.NetworkShares",
                                static_cast<uint32_t>(NetworkShareOpcode::ListShares), 0x6e000001);
    NetworkSharePage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_LE(pg.count_, 2u);
    EXPECT_EQ(pg.has_more_, pg.total_ > 2 ? 1u : 0u);
    for (uint32_t i = 0; i < pg.count_; ++i) {
        std::string type(pg.entries_[i].type_);
        EXPECT_TRUE(type == "SMB" || type == "NFS") << type;
    }
}

// Every request here is refused before anything is spawned, so nothing mounts.
TEST_F(ServiceRoundtrip, NetworkShareMountRefusalsCarryStatus) {
    auto p = makePipe();
    auto mount = [&](const char* host, const char* share, const char* mp, const char* pass,
                     uint32_t proto, uint32_t tid) {
        NetworkShareMountRequest r{};
        std::strncpy(r.host_, host, sizeof(r.host_) - 1);
        std::strncpy(r.share_, share, sizeof(r.share_) - 1);
        std::strncpy(r.mountpoint_, mp, sizeof(r.mountpoint_) - 1);
        std::strncpy(r.password_, pass, sizeof(r.password_) - 1);
        r.protocol_ = proto;
        XBusMessage req = makeReq("com.freebsdx.NetworkShare",
                                  static_cast<uint32_t>(NetworkShareMountOpcode::Mount), tid, &r, sizeof(r));
        NetworkShareService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.NetworkShare",
                                    static_cast<uint32_t>(NetworkShareMountOpcode::Mount), tid);
        uint32_t st = 0;
        std::memcpy(&st, rep.payload_, sizeof(st));
        return st;
    };
    EXPECT_EQ(mount("-oexec", "/x", "/tmp", "", 1, 0x6e100001), static_cast<uint32_t>(EINVAL));
    EXPECT_EQ(mount("nas", "/../etc", "/tmp", "", 1, 0x6e100002), static_cast<uint32_t>(EINVAL));
    (void)told();
    EXPECT_EQ(mount("nas", "media", "/tmp", "secret", 0, 0x6e100003), static_cast<uint32_t>(ENOTSUP));
    EXPECT_TRUE(told().starts_with("The folder isn't connected A password can't be used from here."));
    uint32_t st = mount("nas", "/export", (home_ + "/no-such-dir").c_str(), "", 1, 0x6e100004);
    EXPECT_TRUE(st == static_cast<uint32_t>(EPERM) || st == static_cast<uint32_t>(ENOTDIR)) << st;

    NetworkShareRequest u{};
    u.share_id_ = 0xdeadbeef;
    XBusMessage req = makeReq("com.freebsdx.NetworkShare",
                              static_cast<uint32_t>(NetworkShareMountOpcode::Unmount), 0x6e100005, &u, sizeof(u));
    NetworkShareService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.NetworkShare",
                                static_cast<uint32_t>(NetworkShareMountOpcode::Unmount), 0x6e100005);
    uint32_t ust = 0;
    std::memcpy(&ust, rep.payload_, sizeof(ust));
    EXPECT_EQ(ust, static_cast<uint32_t>(ENOENT));
}

TEST_F(ServiceRoundtrip, VmsAndContainersListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.VirtualMachines",
                              static_cast<uint32_t>(VmOpcode::ListVMs), 0x76000001, &page, sizeof(page));
    VirtualMachinesService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.VirtualMachines",
                                static_cast<uint32_t>(VmOpcode::ListVMs), 0x76000001);
    VmPage vp{};
    std::memcpy(&vp, rep.payload_, sizeof(vp));
    expectPageInvariants(vp, 0);
    for (uint32_t i = 0; i < vp.count_; ++i) EXPECT_STREQ(vp.entries_[i].type_, "bhyve");

    req = makeReq("com.freebsdx.Containers",
                  static_cast<uint32_t>(ContainerOpcode::ListContainers), 0x63100001, &page, sizeof(page));
    ContainersService::handleMessage(req, p.svc);
    rep = recvReply(p.peer, "com.freebsdx.Containers",
                    static_cast<uint32_t>(ContainerOpcode::ListContainers), 0x63100001);
    ContainerPage cp{};
    std::memcpy(&cp, rep.payload_, sizeof(cp));
    expectPageInvariants(cp, 0);
}

TEST_F(ServiceRoundtrip, GpuStatsNameAndNoTempSensor) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.GpuStats",
                              static_cast<uint32_t>(GpuOpcode::GetStats), 0x67000001);
    GpuStatsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.GpuStats",
                                static_cast<uint32_t>(GpuOpcode::GetStats), 0x67000001);
    GpuStats st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_NE(st.name_[0], '\0');
    EXPECT_EQ(st.temp_c_, INT32_MIN);
}

// ── Batch 5: Totp / TextReplacement / Reminder / ScreenLock / License ─────────


TEST_F(ServiceRoundtrip, TotpListAndCodeOnlyFromPrivateFile) {
    std::string path = home_ + "/.config/freebsdx/totp";
    writeHomeFile(path, "otpauth://totp/GitHub:octo?secret=GEZDGNBVGY3TQOJQGEZDGNBVGY3TQOJQ\n");
    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.Totp", static_cast<uint32_t>(TotpOpcode::ListAccounts),
                                  tid, &page, sizeof(page));
        TotpService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Totp",
                                    static_cast<uint32_t>(TotpOpcode::ListAccounts), tid);
        TotpAccountPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    ::chmod(path.c_str(), 0644);
    EXPECT_EQ(list(0x74000001).total_, 0u);        // world-readable secrets are ignored
    ::chmod(path.c_str(), 0600);
    TotpAccountPage pg = list(0x74000002);
    ASSERT_EQ(pg.total_, 1u);
    EXPECT_STREQ(pg.issuer_, "GitHub");
    EXPECT_STREQ(pg.account_, "octo");

    TotpCodeRequest cr{};
    std::strncpy(cr.id_, pg.id_, sizeof(cr.id_) - 1);
    XBusMessage req = makeReq("com.freebsdx.Totp", static_cast<uint32_t>(TotpOpcode::GetCode),
                              0x74000003, &cr, sizeof(cr));
    TotpService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Totp",
                                static_cast<uint32_t>(TotpOpcode::GetCode), 0x74000003);
    TotpCodeResponse code{};
    std::memcpy(&code, rep.payload_, sizeof(code));
    EXPECT_EQ(std::strlen(code.code_), 6u);
    EXPECT_GE(code.seconds_remaining_, 1u);
    EXPECT_LE(code.seconds_remaining_, 30u);
}

TEST_F(ServiceRoundtrip, TextReplacementAddListDelete) {
    auto p = makePipe();
    auto add = [&](const char* k, const char* v, uint32_t tid) {
        TextReplacementAddRequest r{};
        std::strncpy(r.shortcut_, k, sizeof(r.shortcut_) - 1);
        std::strncpy(r.phrase_, v, sizeof(r.phrase_) - 1);
        XBusMessage req = makeReq("com.freebsdx.TextReplacement",
                                  static_cast<uint32_t>(TextReplacementOpcode::AddShortcut), tid, &r, sizeof(r));
        TextReplacementService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.TextReplacement",
                  static_cast<uint32_t>(TextReplacementOpcode::AddShortcut), tid);
    };
    (void)told();
    add("omw", "On my way!", 0x78000001);
    EXPECT_EQ(told(), "");
    add("two words", "nope", 0x78000002);           // invalid shortcut: refused
    EXPECT_TRUE(told().starts_with("The text wasn't added What's typed"));
    add("brb", "Be right back", 0x78000003);
    std::string file = readHomeFile(home_ + "/.config/freebsdx/text-replacements");
    EXPECT_NE(file.find("omw\tOn my way!\n"), std::string::npos);
    EXPECT_EQ(file.find("two words"), std::string::npos);

    uint32_t page = 1;
    XBusMessage req = makeReq("com.freebsdx.TextReplacement",
                              static_cast<uint32_t>(TextReplacementOpcode::ListShortcuts), 0x78000004, &page, sizeof(page));
    TextReplacementService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.TextReplacement",
                                static_cast<uint32_t>(TextReplacementOpcode::ListShortcuts), 0x78000004);
    TextReplacementPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.total_, 2u);
    EXPECT_EQ(pg.valid_, 1u);
    EXPECT_STREQ(pg.shortcut_, "brb");

    TextReplacementDeleteRequest d{};
    d.entry_id_ = pg.entry_id_;
    req = makeReq("com.freebsdx.TextReplacement",
                  static_cast<uint32_t>(TextReplacementOpcode::DeleteShortcut), 0x78000005, &d, sizeof(d));
    TextReplacementService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.TextReplacement",
              static_cast<uint32_t>(TextReplacementOpcode::DeleteShortcut), 0x78000005);
    EXPECT_EQ(readHomeFile(home_ + "/.config/freebsdx/text-replacements").find("brb"), std::string::npos);
}

TEST_F(ServiceRoundtrip, ReminderFromCalendarThenComplete) {
    // An event 2 h from now with a 30-minute reminder, and one without.
    std::time_t start = std::time(nullptr) + 2 * 3600;
    std::tm tm{};
    localtime_r(&start, &tm);
    char line[256];
    std::snprintf(line, sizeof(line), "7|%d|%d|%d|%d|%d|%d|%d|30|0|Dentist|desc|\n"
                                      "8|%d|%d|%d|%d|%d|%d|%d|0|0|No reminder||\n",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_hour, tm.tm_min,
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_hour, tm.tm_min);
    writeHomeFile(home_ + "/.freebsdx-calendar", line);

    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.Reminder", static_cast<uint32_t>(ReminderOpcode::ListReminders),
                                  tid, &page, sizeof(page));
        ReminderService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Reminder",
                                    static_cast<uint32_t>(ReminderOpcode::ListReminders), tid);
        ReminderPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    ReminderPage pg = list(0x52000001);
    ASSERT_EQ(pg.total_, 1u);
    EXPECT_STREQ(pg.id_, "ev-7");
    EXPECT_STREQ(pg.title_, "Dentist");
    EXPECT_EQ(pg.overdue_, 0u);
    EXPECT_EQ(std::strlen(pg.due_), 16u);

    ReminderActionRequest done{};
    std::strncpy(done.id_, "ev-7", sizeof(done.id_) - 1);
    XBusMessage req = makeReq("com.freebsdx.Reminder", static_cast<uint32_t>(ReminderOpcode::CompleteReminder),
                              0x52000002, &done, sizeof(done));
    ReminderService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.Reminder",
              static_cast<uint32_t>(ReminderOpcode::CompleteReminder), 0x52000002);
    EXPECT_EQ(list(0x52000003).total_, 0u);
}

TEST_F(ServiceRoundtrip, ScreenLockPolicyDrivesIdleTimeout) {
    auto p = makePipe();
    auto set = [&](uint32_t enabled, uint32_t timeout, uint32_t tid) {
        ScreenLockPolicy pol{};
        pol.enabled_ = enabled;
        pol.timeout_seconds_ = timeout;
        XBusMessage req = makeReq("com.freebsdx.ScreenLock", static_cast<uint32_t>(ScreenLockOpcode::SetPolicy),
                                  tid, &pol, sizeof(pol));
        ScreenLockService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.ScreenLock",
                  static_cast<uint32_t>(ScreenLockOpcode::SetPolicy), tid);
    };
    auto get = [&](uint32_t tid) {
        XBusMessage req = makeReq("com.freebsdx.ScreenLock", static_cast<uint32_t>(ScreenLockOpcode::GetPolicy), tid);
        ScreenLockService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.ScreenLock",
                                    static_cast<uint32_t>(ScreenLockOpcode::GetPolicy), tid);
        ScreenLockPolicy pol{};
        std::memcpy(&pol, rep.payload_, sizeof(pol));
        return pol;
    };
    set(1, 300, 0x53000001);
    EXPECT_EQ(LockService::timeoutSeconds(), 300u);
    ScreenLockPolicy pol = get(0x53000002);
    EXPECT_EQ(pol.enabled_, 1u);
    EXPECT_EQ(pol.timeout_seconds_, 300u);
    EXPECT_EQ(pol.require_password_, 1u);

    set(0, 300, 0x53000003);                         // off: idle lock disabled...
    EXPECT_EQ(LockService::timeoutSeconds(), 0u);
    pol = get(0x53000004);
    EXPECT_EQ(pol.enabled_, 0u);
    EXPECT_EQ(pol.timeout_seconds_, 300u);           // ...but the chosen timeout is kept

    set(1, 5, 0x53000005);                           // clamped to 30 s
    EXPECT_EQ(LockService::timeoutSeconds(), 30u);

    int before = g_stub_lock_calls.load();
    XBusMessage req = makeReq("com.freebsdx.ScreenLock", static_cast<uint32_t>(ScreenLockOpcode::LockNow), 0x53000006);
    ScreenLockService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.ScreenLock", static_cast<uint32_t>(ScreenLockOpcode::LockNow), 0x53000006);
    EXPECT_EQ(g_stub_lock_calls.load(), before + 1);
}

TEST_F(ServiceRoundtrip, LicenseFraming) {
    auto p = makePipe();
    XBusMessage req = makeReq("com.freebsdx.License", static_cast<uint32_t>(LicenseOpcode::GetInfo), 0x4c000001);
    LicenseService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.License",
                                static_cast<uint32_t>(LicenseOpcode::GetInfo), 0x4c000001);
    LicenseState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_NE(st.tier_[0], '\0');
    EXPECT_NE(st.expiry_[0], '\0');
    // Never more than the last 4 characters of a key.
    std::string key(st.license_key_);
    if (!key.empty()) EXPECT_EQ(key.rfind("****-****-****-", 0), 0u);
}

// ── Batch 6: NotifSchedule / NotifSound / quiet gate / ScreenCapture ──────────

std::vector<size_t> g_played;   // PCM lengths handed to the fake player
void fakePlayer(std::vector<int16_t> pcm) { g_played.push_back(pcm.size()); }

TEST_F(ServiceRoundtrip, NotifScheduleSetGetAndRejectsBadTimes) {
    auto p = makePipe();
    auto set = [&](uint32_t sh, uint32_t sm, uint32_t eh, uint32_t em, uint32_t tid) {
        NotifSchedule r{};
        r.enabled_ = 1; r.start_hour_ = sh; r.start_minute_ = sm; r.end_hour_ = eh; r.end_minute_ = em;
        r.allow_alarms_ = 1;
        XBusMessage req = makeReq("com.freebsdx.NotifSchedule",
                                  static_cast<uint32_t>(NotifScheduleOpcode::SetSchedule), tid, &r, sizeof(r));
        NotifScheduleService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.NotifSchedule",
                  static_cast<uint32_t>(NotifScheduleOpcode::SetSchedule), tid);
    };
    auto get = [&](uint32_t tid) {
        XBusMessage req = makeReq("com.freebsdx.NotifSchedule",
                                  static_cast<uint32_t>(NotifScheduleOpcode::GetSchedule), tid);
        NotifScheduleService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.NotifSchedule",
                                    static_cast<uint32_t>(NotifScheduleOpcode::GetSchedule), tid);
        NotifSchedule w{};
        std::memcpy(&w, rep.payload_, sizeof(w));
        return w;
    };
    NotifSchedule w = get(0x51000001);                // defaults: off, 22:00 → 07:00
    EXPECT_EQ(w.enabled_, 0u);
    EXPECT_EQ(w.start_hour_, 22u);
    EXPECT_EQ(w.end_hour_, 7u);
    set(23, 15, 6, 45, 0x51000002);
    w = get(0x51000003);
    EXPECT_EQ(w.enabled_, 1u);
    EXPECT_EQ(w.start_hour_, 23u);
    EXPECT_EQ(w.start_minute_, 15u);
    EXPECT_EQ(w.end_minute_, 45u);
    set(25, 0, 6, 0, 0x51000004);                     // invalid hour: unchanged
    EXPECT_EQ(get(0x51000005).start_hour_, 23u);
}

TEST_F(ServiceRoundtrip, QuietGateHoldsUnderDndExceptAlarms) {
    EXPECT_FALSE(NotifScheduleService::holdNow("Mail"));
    writeHomeFile(home_ + "/.freebsdx-dnd", "1 0 0\n");       // DND on, no end time
    EXPECT_TRUE(NotifScheduleService::holdNow("Mail"));
    EXPECT_TRUE(NotifScheduleService::holdNow(""));
    EXPECT_FALSE(NotifScheduleService::holdNow("Clock"));     // alarms allowed by default
}

TEST_F(ServiceRoundtrip, NotifSoundRemembersAppsAndPreviews) {
    NotifSoundService::setPlayer(&fakePlayer);
    g_played.clear();
    NotifSoundService::noteApp("Mail");
    NotifSoundService::noteApp("Weather");
    NotifSoundService::noteApp("Mail");                       // once only

    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.NotifSound", static_cast<uint32_t>(NotifSoundOpcode::ListSounds),
                              0x55000001, &page, sizeof(page));
    NotifSoundService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.NotifSound",
                                static_cast<uint32_t>(NotifSoundOpcode::ListSounds), 0x55000001);
    NotifSoundPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_GE(pg.total_, 2u);
    EXPECT_EQ(pg.valid_, 1u);

    NotifSoundRequest r{};
    std::strncpy(r.app_name_, "Mail", sizeof(r.app_name_) - 1);
    r.sound_id_ = 2;                                          // Ping
    req = makeReq("com.freebsdx.NotifSound", static_cast<uint32_t>(NotifSoundOpcode::SetSound),
                  0x55000002, &r, sizeof(r));
    NotifSoundService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.NotifSound", static_cast<uint32_t>(NotifSoundOpcode::SetSound), 0x55000002);
    ASSERT_EQ(g_played.size(), 1u);                           // preview played
    NotifSoundService::playFor("Mail");
    ASSERT_EQ(g_played.size(), 2u);
    EXPECT_EQ(g_played[1], g_played[0]);                      // Mail now pings

    r.sound_id_ = 3;                                          // Silent: nothing plays
    req = makeReq("com.freebsdx.NotifSound", static_cast<uint32_t>(NotifSoundOpcode::SetSound),
                  0x55000003, &r, sizeof(r));
    NotifSoundService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.NotifSound", static_cast<uint32_t>(NotifSoundOpcode::SetSound), 0x55000003);
    NotifSoundService::playFor("Mail");
    EXPECT_EQ(g_played.size(), 2u);
    NotifSoundService::setPlayer(nullptr);
}

std::string g_shot_dir;
void fakeScreenshot() {
    // A 1×1 PNG header is all ListCaptures reads.
    static const unsigned char kPng[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n',
                                         0, 0, 0, 13, 'I', 'H', 'D', 'R', 0, 0, 7, 0x80, 0, 0, 4, 0x38};
    std::ofstream(g_shot_dir + "/screenshot-test.png", std::ios::binary)
        .write(reinterpret_cast<const char*>(kPng), sizeof(kPng));
}

TEST_F(ServiceRoundtrip, ScreenCaptureCaptureListAndSafeDelete) {
    g_shot_dir = home_ + "/Pictures/Screenshots";
    std::filesystem::create_directories(g_shot_dir);
    writeHomeFile(home_ + "/keep.txt", "k");
    CapturesService::setScreenshotHook(&fakeScreenshot);

    auto p = makePipe();
    ScreenCaptureRequest c{};
    c.full_screen_ = 1;
    XBusMessage req = makeReq("com.freebsdx.ScreenCapture", static_cast<uint32_t>(ScreenCaptureOpcode::Capture),
                              0x5c000001, &c, sizeof(c));
    ScreenCaptureService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.ScreenCapture", static_cast<uint32_t>(ScreenCaptureOpcode::Capture), 0x5c000001);

    uint32_t page = 0;
    req = makeReq("com.freebsdx.ScreenCapture", static_cast<uint32_t>(ScreenCaptureOpcode::ListCaptures),
                  0x5c000002, &page, sizeof(page));
    ScreenCaptureService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.ScreenCapture",
                                static_cast<uint32_t>(ScreenCaptureOpcode::ListCaptures), 0x5c000002);
    ScreenCapturePageFlat pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    ASSERT_EQ(pg.total_, 1u);
    EXPECT_EQ(std::string(pg.path_), g_shot_dir + "/screenshot-test.png");
    EXPECT_EQ(pg.width_, 1920u);
    EXPECT_EQ(pg.height_, 1080u);
    EXPECT_EQ(pg.size_bytes_, 24u);

    for (std::string path : {home_ + "/keep.txt", g_shot_dir + "/../../keep.txt", std::string(pg.path_)}) {
        ScreenCaptureDeleteRequest d{};
        std::strncpy(d.path_, path.c_str(), sizeof(d.path_) - 1);
        req = makeReq("com.freebsdx.ScreenCapture", static_cast<uint32_t>(ScreenCaptureOpcode::DeleteCapture),
                      0x5c000003, &d, sizeof(d));
        ScreenCaptureService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.ScreenCapture",
                  static_cast<uint32_t>(ScreenCaptureOpcode::DeleteCapture), 0x5c000003);
    }
    EXPECT_TRUE(std::filesystem::exists(home_ + "/keep.txt"));
    EXPECT_FALSE(std::filesystem::exists(g_shot_dir + "/screenshot-test.png"));
    CapturesService::setScreenshotHook(nullptr);
}

// ── Batch 7: AppPerms / Presentation / Backup / GameController / AudioEq ──────

TEST_F(ServiceRoundtrip, AppPermsListsBundlesAndSetsGrants) {
    std::string apps = home_ + "/apps";
    writeHomeFile(apps + "/Camera.xapp/manifest.json", R"({"name": "Camera", "identifier": "com.freebsdx.camera"})");
    writeHomeFile(apps + "/Maps.xapp/manifest.json", R"({"name": "Maps", "identifier": "com.freebsdx.maps"})");
    writeHomeFile(apps + "/Broken.xapp/manifest.json", R"({"name": "NoId"})");
    AppPermsService::init([apps] { return apps; });

    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.AppPerms", static_cast<uint32_t>(AppPermOpcode::ListPerms),
                                  tid, &page, sizeof(page));
        AppPermsService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.AppPerms",
                                    static_cast<uint32_t>(AppPermOpcode::ListPerms), tid);
        AppPermPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    AppPermPage pg = list(0x41000001);
    ASSERT_EQ(pg.total_, 2u);
    EXPECT_STREQ(pg.entries_[0].name_, "Camera");
    EXPECT_EQ(pg.entries_[0].camera_, 0u);           // camera/mic default-deny
    EXPECT_EQ(pg.entries_[1].location_, 0u);

    auto set = [&](const char* id, uint32_t perm, uint32_t value, uint32_t tid) {
        AppPermSetRequest r{};
        std::strncpy(r.app_id_, id, sizeof(r.app_id_) - 1);
        r.perm_ = perm;
        r.value_ = value;
        XBusMessage req = makeReq("com.freebsdx.AppPerms", static_cast<uint32_t>(AppPermOpcode::SetPerm), tid, &r, sizeof(r));
        AppPermsService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.AppPerms", static_cast<uint32_t>(AppPermOpcode::SetPerm), tid);
    };
    set("com.freebsdx.camera", 0, 1, 0x41000002);
    set("com.freebsdx.maps", 2, 1, 0x41000003);
    set("com.evil.notinstalled", 0, 1, 0x41000004);  // not a bundle: ignored
    pg = list(0x41000005);
    EXPECT_EQ(pg.entries_[0].camera_, 1u);
    EXPECT_EQ(pg.entries_[0].mic_, 0u);
    EXPECT_EQ(pg.entries_[1].location_, 1u);
    EXPECT_TRUE(AppSandboxService::isAllowed("com.freebsdx.camera", PermissionStore::Camera));
    EXPECT_FALSE(AppSandboxService::isAllowed("com.evil.notinstalled", PermissionStore::Camera));
    set("com.freebsdx.camera", 0, 0, 0x41000006);
    EXPECT_FALSE(AppSandboxService::isAllowed("com.freebsdx.camera", PermissionStore::Camera));
    AppPermsService::init(nullptr);
}

TEST_F(ServiceRoundtrip, PresentationHoldsNotifications) {
    NotifScheduleService::setExtraHold([] { return PresentationService::isActive(); });
    auto p = makePipe();
    auto set = [&](uint32_t on, uint32_t tid) {
        PresentationRequest r{};
        r.active_ = on;
        XBusMessage req = makeReq("com.freebsdx.Presentation", static_cast<uint32_t>(PresentationOpcode::SetActive),
                                  tid, &r, sizeof(r));
        PresentationService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.Presentation", static_cast<uint32_t>(PresentationOpcode::SetActive), tid);
    };
    EXPECT_FALSE(NotifScheduleService::holdNow("Mail"));
    set(1, 0x50000001);
    EXPECT_TRUE(PresentationService::isActive());
    EXPECT_TRUE(NotifScheduleService::holdNow("Mail"));
    set(0, 0x50000002);
    EXPECT_FALSE(NotifScheduleService::holdNow("Mail"));
    NotifScheduleService::setExtraHold(nullptr);
}

TEST_F(ServiceRoundtrip, BackupRunsTarOnAWorker) {
    std::string src = home_ + "/data", dst = home_ + "/out";
    writeHomeFile(src + "/a.txt", "hello");
    writeHomeFile(home_ + "/.config/freebsdx/backups", "Data\t" + src + "\t" + dst + "\n");
    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.Backup", static_cast<uint32_t>(BackupOpcode::ListJobs),
                                  tid, &page, sizeof(page));
        BackupService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Backup",
                                    static_cast<uint32_t>(BackupOpcode::ListJobs), tid);
        BackupJobPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    BackupJobPage pg = list(0x42000001);
    ASSERT_EQ(pg.total_, 1u);
    EXPECT_STREQ(pg.name_, "Data");
    EXPECT_STREQ(pg.next_run_, "Manual");
    EXPECT_EQ(pg.last_run_[0], '\0');

    BackupJobRequest r{};
    std::strncpy(r.id_, pg.id_, sizeof(r.id_) - 1);
    XBusMessage req = makeReq("com.freebsdx.Backup", static_cast<uint32_t>(BackupOpcode::RunJob), 0x42000002, &r, sizeof(r));
    BackupService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.Backup", static_cast<uint32_t>(BackupOpcode::RunJob), 0x42000002);

    for (int i = 0; i < 100 && list(0x42000100 + i).status_ == 1; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    pg = list(0x42000003);
    EXPECT_EQ(pg.status_, 0u);
    EXPECT_NE(pg.last_run_[0], '\0');
    std::vector<std::string> archives;
    for (const auto& de : std::filesystem::directory_iterator(dst)) archives.push_back(de.path().string());
    ASSERT_EQ(archives.size(), 1u);
    EXPECT_NE(archives[0].find("/data-"), std::string::npos);
    std::string listing = spawnArgvCapture({"tar", "-tzf", archives[0]});
    EXPECT_NE(listing.find("a.txt"), std::string::npos);
}

TEST_F(ServiceRoundtrip, GameControllerFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.GameController",
                              static_cast<uint32_t>(GameControllerOpcode::ListControllers), 0x47000001, &page, sizeof(page));
    GameControllerService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.GameController",
                                static_cast<uint32_t>(GameControllerOpcode::ListControllers), 0x47000001);
    GameControllerPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.valid_, pg.total_ > 0 ? 1u : 0u);   // no pad on this laptop → empty
}

TEST_F(ServiceRoundtrip, AudioEqPresetsCustomAndApply) {
    std::vector<eq::Gains> applied;
    AudioEqService::init([&](const eq::Gains& g) { applied.push_back(g); });
    ASSERT_EQ(applied.size(), 1u);                   // saved settings pushed at init
    auto p = makePipe();
    auto set = [&](uint8_t preset, std::array<int8_t, 5> g, uint32_t tid) {
        AudioEqConfig c{};
        c.preset_ = preset;
        std::memcpy(c.gains_, g.data(), 5);
        XBusMessage req = makeReq("com.freebsdx.AudioEq", static_cast<uint32_t>(AudioEqOpcode::SetEq), tid, &c, sizeof(c));
        AudioEqService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.AudioEq", static_cast<uint32_t>(AudioEqOpcode::SetEq), tid);
    };
    auto get = [&](uint32_t tid) {
        XBusMessage req = makeReq("com.freebsdx.AudioEq", static_cast<uint32_t>(AudioEqOpcode::GetEq), tid);
        AudioEqService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.AudioEq", static_cast<uint32_t>(AudioEqOpcode::GetEq), tid);
        AudioEqConfig c{};
        std::memcpy(&c, rep.payload_, sizeof(c));
        return c;
    };
    set(1, {0, 0, 0, 0, 0}, 0x45000001);             // Bass Boost: preset gains, not the request's
    AudioEqConfig c = get(0x45000002);
    EXPECT_EQ(c.preset_, 1u);
    EXPECT_EQ(c.gains_[0], 6);
    EXPECT_EQ(applied.back()[0], 6);
    set(4, {20, -3, 0, 2, -20}, 0x45000003);         // Custom, clamped to ±12
    c = get(0x45000004);
    EXPECT_EQ(c.preset_, 4u);
    EXPECT_EQ(c.gains_[0], 12);
    EXPECT_EQ(c.gains_[1], -3);
    EXPECT_EQ(c.gains_[4], -12);
    EXPECT_EQ(applied.back()[4], -12);
    AudioEqService::init(nullptr);
}

// ── Batch 8: Korean IME + InputMethod + FastCharging ─────────────────────────

namespace {
InputMessage key(int32_t code, char ch, uint32_t mods = 0) {
    InputMessage m{};
    m.type_ = InputEventType::KeyPress;
    m.value_a_ = code;
    m.value_b_ = 1;
    m.modifiers_ = mods;
    m.char_value_ = ch;
    return m;
}
// Drain the IME's messages to the client; return the committed text.
std::string drainCommits(IpcSocket& peer) {
    std::string out;
    for (;;) {
        pollfd pfd{peer.fd(), POLLIN, 0};
        if (::poll(&pfd, 1, 50) <= 0) break;
        auto r = peer.receiveMessage();
        if (!r || r->first.size() < sizeof(InputMessage)) break;
        InputMessage m{};
        std::memcpy(&m, r->first.data(), sizeof(m));
        if (m.type_ != InputEventType::ImeCommit) continue;
        char buf[8];
        std::memcpy(buf, &m.value_a_, 4);
        std::memcpy(buf + 4, &m.value_b_, 4);
        out.append(buf, std::min<uint32_t>(m.modifiers_, 8));
    }
    return out;
}
void activate(const std::shared_ptr<IpcSocket>& c, uint32_t locale) {
    IMEActivateRequest req{};
    req.locale_ = locale;
    XBusMessage m = makeReq("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Activate), 0, &req, sizeof(req));
    ImeService::ProcessMessage(c, m);
}
}  // namespace

TEST_F(ServiceRoundtrip, KoreanImeComposesAndCommits) {
    auto p = makePipe();
    activate(p.svc, 3);
    std::string passed;   // keys the IME let through to the app
    for (char c : std::string("gksrmf"))
        if (!ImeService::FilterKeyPress(p.svc, key(30, c))) passed += c;
    EXPECT_EQ(passed, "");
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(57, ' ')));   // space commits, passes through
    EXPECT_EQ(drainCommits(p.peer), "한글");

    // Shift+Space toggles to Latin: letters pass through untouched.
    EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(57, ' ', 1u)));
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(30, 'a')));
    // 한/영 key toggles back.
    EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(122, 0)));
    EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(30, 'd')));
    EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(30, 'k')));
    // Focus moving to another client commits the pending syllable to this one.
    auto other = makePipe();
    EXPECT_FALSE(ImeService::FilterKeyPress(other.svc, key(30, 'x')));
    EXPECT_EQ(drainCommits(p.peer), "아");
}

// Ctrl+Space toggles too (a keyboard without 한/영), finishing the syllable being typed;
// Ctrl with anything else, or with Space and more, is still the app's.
TEST_F(ServiceRoundtrip, CtrlSpaceTogglesTheLanguage) {
    auto p = makePipe();
    activate(p.svc, 0);
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(30, 'g')));          // Latin: the app's
    EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(57, ' ', 2u)));       // Ctrl+Space: Korean
    EXPECT_EQ(ImeService::currentLocale(), 3u);
    for (char c : std::string("gks")) EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(30, c)));
    EXPECT_TRUE(ImeService::FilterKeyPress(p.svc, key(57, ' ', 2u)));       // and back
    EXPECT_EQ(drainCommits(p.peer), "한");
    EXPECT_EQ(ImeService::currentLocale(), 0u);
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(30, 'a')));
    // Not taken: Ctrl+Shift+Space, Ctrl+Alt+Space, Ctrl+A.
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(57, ' ', 3u)));
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(57, ' ', 6u)));
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, key(30, 'a', 2u)));
    EXPECT_EQ(ImeService::currentLocale(), 0u);
    // A release isn't a press: nothing toggles.
    InputMessage up = key(57, ' ', 2u);
    up.value_b_ = 0;
    EXPECT_FALSE(ImeService::FilterKeyPress(p.svc, up));
    EXPECT_EQ(ImeService::currentLocale(), 0u);
}

TEST_F(ServiceRoundtrip, AnAppsFieldKeepsItsLanguage) {
    auto a = makePipe(), b = makePipe();
    activate(a.svc, 0);
    EXPECT_FALSE(ImeService::FilterKeyPress(a.svc, key(30, 'r')));
    EXPECT_TRUE(ImeService::FilterKeyPress(a.svc, key(122, 0)));      // to Korean
    // Off to another window and back, with no click in the text.
    activate(b.svc, 0);
    EXPECT_FALSE(ImeService::FilterKeyPress(b.svc, key(30, 'r')));    // its own: Latin
    EXPECT_TRUE(ImeService::FilterKeyPress(a.svc, key(30, 'r')));     // Korean still
    EXPECT_FALSE(ImeService::FilterKeyPress(b.svc, key(30, 'r')));
    EXPECT_EQ(drainCommits(a.peer), "ㄱ");
    activate(a.svc, 0);                                               // a click in it
    EXPECT_TRUE(ImeService::FilterKeyPress(a.svc, key(30, 's')));
    // A password field, or none: nothing is composed, also after coming back.
    ImeService::ProcessMessage(a.svc, makeReq("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Deactivate), 0, nullptr, 0));
    EXPECT_FALSE(ImeService::FilterKeyPress(a.svc, key(30, 'r')));
    EXPECT_FALSE(ImeService::FilterKeyPress(b.svc, key(30, 'r')));
    EXPECT_FALSE(ImeService::FilterKeyPress(a.svc, key(30, 'r')));
    EXPECT_FALSE(ImeService::FilterKeyPress(a.svc, key(122, 0)));
}

TEST_F(ServiceRoundtrip, HanjaReplacesTheWordBeforeTheCaret) {
    const std::string path = ::testing::TempDir() + "fbx-hanja-" + std::to_string(::getpid());
    { std::ofstream f(path); f << "# header\n\n국:國:나라 국\n국:菊:국화 국\n한국:韓國:대한민국\n"; }
    ImeService::setDictionary(path);
    fbx::xserver::g_to_shell.clear();
    auto p = makePipe();
    activate(p.svc, 3);
    // The field's end: what it was asked, and everything it was told.
    struct Heard { uint32_t query = 0; std::string committed; std::size_t replaced = 0; };
    const auto hear = [&] {
        Heard h;
        fbx::shared::ImeText in;
        for (;;) {
            pollfd pfd{p.peer.fd(), POLLIN, 0};
            if (::poll(&pfd, 1, 50) <= 0) return h;
            auto r = p.peer.receiveMessage();
            if (!r || r->first.size() < sizeof(InputMessage)) return h;
            InputMessage m{};
            std::memcpy(&m, r->first.data(), sizeof(m));
            if (m.type_ == InputEventType::ImeQuery) h.query = static_cast<uint32_t>(m.value_a_);
            if (m.type_ == InputEventType::ImeCommit) {
                if (h.committed.empty()) h.replaced = static_cast<std::size_t>(m.char_value_);
                if (in.take(m)) h.committed += in.text();
            }
        }
    };
    const auto answer = [&](uint32_t query, const std::string& text, bool selected = false) {
        IMEContext c{};
        c.query_ = query; c.selected_ = selected; c.bytes_ = static_cast<uint32_t>(text.size());
        std::memcpy(c.text_, text.data(), text.size());
        ImeService::ProcessMessage(p.svc, makeReq("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Context), 0, &c, sizeof(c)));
    };
    const auto press = [&](uint32_t code, char ch = 0) { return ImeService::FilterKeyPress(p.svc, key(code, ch)); };

    // 한 is in the field, 국 is being composed: the word is both.
    for (char c : std::string("rnr")) EXPECT_TRUE(press(30, c));
    EXPECT_TRUE(press(123));
    auto h = hear();
    ASSERT_NE(h.query, 0u);
    answer(h.query, "나는 한");
    // The shell is told each row, then to show them: 韓國, 國, 菊.
    ASSERT_EQ(fbx::xserver::g_to_shell.size(), 4u);
    ImChoiceRow row{};
    std::memcpy(&row, fbx::xserver::g_to_shell[0].payload_, sizeof(row));
    EXPECT_STREQ(row.text_, "韓國"); EXPECT_STREQ(row.note_, "대한민국");
    ImChoices shown{};
    std::memcpy(&shown, fbx::xserver::g_to_shell[3].payload_, sizeof(shown));
    EXPECT_EQ(shown.rows_, 3u); EXPECT_EQ(shown.selected_, 0u); EXPECT_EQ(shown.pages_, 1u);
    EXPECT_TRUE(press(2));                                     // the first: 韓國
    std::memcpy(&shown, fbx::xserver::g_to_shell.back().payload_, sizeof(shown));
    EXPECT_EQ(shown.rows_, 0u);                                // and to put them away
    h = hear();
    EXPECT_EQ(h.committed, "韓國"); EXPECT_EQ(h.replaced, 3u);  // 한 only: 국 was never there
    EXPECT_FALSE(press(2, '1'));                               // put away: 1 is a 1 again

    // Already typed: the second choice for the last syllable (韓國, 國, 菊).
    EXPECT_TRUE(press(67)); h = hear(); answer(h.query, "한국");
    EXPECT_TRUE(press(4));
    h = hear();
    EXPECT_EQ(h.committed, "菊"); EXPECT_EQ(h.replaced, 3u);

    // Selected text is replaced by being typed over, and only as a whole.
    EXPECT_TRUE(press(123)); h = hear(); answer(h.query, "한국", true);
    EXPECT_TRUE(press(28));
    h = hear();
    EXPECT_EQ(h.committed, "韓國"); EXPECT_EQ(h.replaced, 0u);

    // An answer that comes after more typing, or to another question, opens nothing.
    EXPECT_TRUE(press(123)); h = hear();
    EXPECT_FALSE(press(30, ' '));
    answer(h.query, "한국");
    EXPECT_FALSE(press(2, '1'));
    EXPECT_TRUE(press(123)); h = hear(); answer(h.query + 1, "한국");
    EXPECT_FALSE(press(2, '1'));
    // Esc puts it away and nothing changes; a key it can't use does its usual job.
    EXPECT_TRUE(press(123)); h = hear(); answer(h.query, "한국");
    EXPECT_TRUE(press(1));
    EXPECT_TRUE(press(123)); h = hear(); answer(h.query, "한국");
    EXPECT_FALSE(press(14));                                   // Backspace
    EXPECT_EQ(hear().committed, "");
    ImeService::ProcessMessage(p.svc, makeReq("com.freebsdx.IME", static_cast<uint32_t>(IMEOpcode::Deactivate), 0, nullptr, 0));
    std::remove(path.c_str());
}

TEST_F(ServiceRoundtrip, InputMethodDefaultAppliesToPlainFields) {
    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.InputMethod", static_cast<uint32_t>(ImOpcode::ListMethods),
                                  tid, &page, sizeof(page));
        InputMethodService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.InputMethod",
                                    static_cast<uint32_t>(ImOpcode::ListMethods), tid);
        ImPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    ImPage pg = list(0x49000001);
    ASSERT_EQ(pg.total_, 3u);
    EXPECT_STREQ(pg.entries_[0].name_, "us-qwerty");
    EXPECT_EQ(pg.entries_[0].active_, 1u);            // Latin by default

    ImSetRequest r{};
    std::strncpy(r.name_, "hangul-2beolsik", sizeof(r.name_) - 1);
    XBusMessage req = makeReq("com.freebsdx.InputMethod", static_cast<uint32_t>(ImOpcode::SetActive),
                              0x49000002, &r, sizeof(r));
    InputMethodService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.InputMethod", static_cast<uint32_t>(ImOpcode::SetActive), 0x49000002);
    pg = list(0x49000003);
    EXPECT_EQ(pg.entries_[0].active_, 0u);
    EXPECT_EQ(pg.entries_[1].active_, 1u);
    EXPECT_STREQ(pg.entries_[1].lang_, "ko");

    // A field that asks for no particular locale now gets Korean.
    auto field = makePipe();
    activate(field.svc, 0);
    EXPECT_TRUE(ImeService::FilterKeyPress(field.svc, key(30, 'r')));
    EXPECT_FALSE(ImeService::FilterKeyPress(field.svc, key(28, '\r')));   // Enter commits, passes
    EXPECT_EQ(drainCommits(field.peer), "ㄱ");

    std::strncpy(r.name_, "us-qwerty", sizeof(r.name_) - 1);
    req = makeReq("com.freebsdx.InputMethod", static_cast<uint32_t>(ImOpcode::SetActive), 0x49000004, &r, sizeof(r));
    InputMethodService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.InputMethod", static_cast<uint32_t>(ImOpcode::SetActive), 0x49000004);
}

TEST_F(ServiceRoundtrip, FastChargingReportsAndCannotBeDisabled) {
    auto p = makePipe();
    FastChargingRequest r{};
    r.enabled_ = 0;
    XBusMessage req = makeReq("com.freebsdx.FastCharging", static_cast<uint32_t>(FastChargingOpcode::SetState),
                              0x46000001, &r, sizeof(r));
    FastChargingService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.FastCharging", static_cast<uint32_t>(FastChargingOpcode::SetState), 0x46000001);
    req = makeReq("com.freebsdx.FastCharging", static_cast<uint32_t>(FastChargingOpcode::GetState), 0x46000002);
    FastChargingService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.FastCharging",
                                static_cast<uint32_t>(FastChargingOpcode::GetState), 0x46000002);
    FastChargingState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 1u);
    EXPECT_LT(st.charge_rate_w_, 500u);               // watts, sane for a laptop
}

// ── Batch 9: AudioRouting / LoginItems ───────────────────────────────────────

TEST_F(ServiceRoundtrip, AudioRoutingListsStreamsAndCyclesDevices) {
    std::vector<audioroute::Stream> streams{{7, "com.freebsdx.musicplayer", ""}, {9, "com.freebsdx.videoplayer", ""}};
    std::vector<std::pair<std::string, std::string>> routed;
    AudioRoutingService::init({
        [&] { return streams; },
        [&](const std::string& app, const std::string& path) {
            routed.emplace_back(app, path);
            for (auto& s : streams) if (s.app == app) s.route = path;
        },
        [] { return std::string("pcm0: <Realtek ALC294 (Analog 2.0+HP/4ch)> (play/rec)\n"
                                "pcm1: <Intel Kaby Lake (HDMI/DP 8ch)> (play) default\n"); },
    });
    routed.clear();   // init replays saved routes (none yet)

    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.AudioRouting", static_cast<uint32_t>(AudioRoutingOpcode::ListRoutes),
                                  tid, &page, sizeof(page));
        AudioRoutingService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.AudioRouting",
                                    static_cast<uint32_t>(AudioRoutingOpcode::ListRoutes), tid);
        AudioRoutePage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    AudioRoutePage pg = list(0x41100001);
    ASSERT_EQ(pg.count_, 2u);
    EXPECT_STREQ(pg.entries_[0].app_id_, "7");
    EXPECT_EQ(pg.entries_[0].device_count_, 2u);
    EXPECT_EQ(pg.entries_[0].device_idx_, 1u);        // default = HDMI (pcm1)
    EXPECT_STREQ(pg.entries_[0].device_name_, "HDMI/DP (pcm1)");

    AudioRouteSetRequest r{};
    std::strncpy(r.app_id_, "7", sizeof(r.app_id_) - 1);
    r.device_idx_ = 2;                                 // wraps: 2 % 2 = 0 → Analog
    XBusMessage req = makeReq("com.freebsdx.AudioRouting", static_cast<uint32_t>(AudioRoutingOpcode::SetRoute),
                              0x41100002, &r, sizeof(r));
    AudioRoutingService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.AudioRouting", static_cast<uint32_t>(AudioRoutingOpcode::SetRoute), 0x41100002);
    ASSERT_EQ(routed.size(), 1u);
    EXPECT_EQ(routed[0].first, "com.freebsdx.musicplayer");
    EXPECT_EQ(routed[0].second, "/dev/dsp0");
    pg = list(0x41100003);
    EXPECT_STREQ(pg.entries_[0].device_name_, "Analog (pcm0)");
    EXPECT_STREQ(pg.entries_[1].device_name_, "HDMI/DP (pcm1)");   // other app untouched

    // The route is remembered: a fresh init replays it.
    routed.clear();
    AudioRoutingService::init({[&] { return streams; },
                               [&](const std::string& a, const std::string& pth) { routed.emplace_back(a, pth); },
                               nullptr});
    ASSERT_EQ(routed.size(), 1u);
    EXPECT_EQ(routed[0].second, "/dev/dsp0");
    AudioRoutingService::init({});
}

TEST_F(ServiceRoundtrip, LoginItemsAreRealAutostartEntries) {
    std::string apps = home_ + "/apps";
    writeHomeFile(apps + "/Notes.xapp/manifest.json",
                  R"({"name": "Notes", "identifier": "com.freebsdx.notes", "executable": "bin/notes"})");
    writeHomeFile(apps + "/Weather.xapp/manifest.json",
                  R"({"name": "Weather", "identifier": "com.freebsdx.weather", "executable": "bin/weather"})");
    AppPermsService::init([apps] { return apps; });

    auto p = makePipe();
    auto list = [&](uint32_t page, uint32_t tid) {
        XBusMessage req = makeReq("com.freebsdx.LoginItems", static_cast<uint32_t>(LoginItemOpcode::ListItems),
                                  tid, &page, sizeof(page));
        LoginItemsService::ProcessMessage(p.svc, req);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.LoginItems",
                                    static_cast<uint32_t>(LoginItemOpcode::ListItems), tid);
        LoginItemPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    LoginItemPage pg = list(0, 0x4c100001);
    EXPECT_EQ(pg.total_, 2u);                          // the real bundles, not a seeded list
    EXPECT_STREQ(pg.app_name_, "Notes");
    EXPECT_EQ(pg.enabled_, 0u);

    auto set = [&](const char* name, uint32_t on, uint32_t tid) {
        LoginItemRequest r{};
        std::strncpy(r.app_name_, name, sizeof(r.app_name_) - 1);
        r.enabled_ = on;
        XBusMessage req = makeReq("com.freebsdx.LoginItems", static_cast<uint32_t>(LoginItemOpcode::SetItem),
                                  tid, &r, sizeof(r));
        LoginItemsService::ProcessMessage(p.svc, req);
        recvReply(p.peer, "com.freebsdx.LoginItems", static_cast<uint32_t>(LoginItemOpcode::SetItem), tid);
    };
    set("Notes", 1, 0x4c100002);
    std::string entry = home_ + "/.config/autostart/freebsdx-com.freebsdx.notes.desktop";
    std::string text = readHomeFile(entry);
    EXPECT_NE(text.find("X-FreeBSDX-App=com.freebsdx.notes"), std::string::npos);
    EXPECT_NE(text.find("Notes.xapp/bin/notes"), std::string::npos);
    EXPECT_EQ(list(0, 0x4c100003).enabled_, 1u);
    EXPECT_EQ(list(1, 0x4c100004).enabled_, 0u);

    set("Notes", 0, 0x4c100005);
    EXPECT_FALSE(std::filesystem::exists(entry));
    EXPECT_EQ(list(0, 0x4c100006).enabled_, 0u);
    AppPermsService::init(nullptr);
}

// ── Batch 10: fake services made real ─────────────────────────────────────────

TEST_F(ServiceRoundtrip, KeyboardShortcutsAreTheRealOnesAndToggle) {
    KeyboardShortcutsService::init();
    auto p = makePipe();
    auto get = [&](uint32_t page, uint32_t tid) {
        XBusMessage req = makeReq("com.freebsdx.KeyboardShortcuts",
                                  static_cast<uint32_t>(KeyboardShortcutOpcode::ListShortcuts), tid, &page, sizeof(page));
        KeyboardShortcutsService::ProcessMessage(p.svc, req);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.KeyboardShortcuts",
                                    static_cast<uint32_t>(KeyboardShortcutOpcode::ListShortcuts), tid);
        KeyShortcutPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    KeyShortcutPage pg = get(shortcuts::kLock, 0x4b000001);
    EXPECT_EQ(pg.total_, static_cast<uint32_t>(shortcuts::kCount));
    EXPECT_STREQ(pg.action_, "Lock screen");
    EXPECT_STREQ(pg.binding_, "Super+L");
    EXPECT_EQ(pg.enabled_, 1u);

    KeyShortcutRequest r{};
    std::strncpy(r.action_, "Lock screen", sizeof(r.action_) - 1);
    r.enabled_ = 0;
    XBusMessage req = makeReq("com.freebsdx.KeyboardShortcuts",
                              static_cast<uint32_t>(KeyboardShortcutOpcode::SetShortcut), 0x4b000002, &r, sizeof(r));
    KeyboardShortcutsService::ProcessMessage(p.svc, req);
    recvReply(p.peer, "com.freebsdx.KeyboardShortcuts",
              static_cast<uint32_t>(KeyboardShortcutOpcode::SetShortcut), 0x4b000002);
    EXPECT_FALSE(shortcuts::enabled(shortcuts::kLock));          // the key handler sees it
    EXPECT_EQ(get(shortcuts::kLock, 0x4b000003).enabled_, 0u);
    r.enabled_ = 1;
    req = makeReq("com.freebsdx.KeyboardShortcuts",
                  static_cast<uint32_t>(KeyboardShortcutOpcode::SetShortcut), 0x4b000004, &r, sizeof(r));
    KeyboardShortcutsService::ProcessMessage(p.svc, req);
    recvReply(p.peer, "com.freebsdx.KeyboardShortcuts",
              static_cast<uint32_t>(KeyboardShortcutOpcode::SetShortcut), 0x4b000004);
    EXPECT_TRUE(shortcuts::enabled(shortcuts::kLock));
}

TEST_F(ServiceRoundtrip, DefaultAppsFollowMimeHandlersAndCycleAll) {
    std::string apps = home_ + "/apps";
    writeHomeFile(apps + "/TextEditor.xapp/manifest.json",
                  R"({"name": "TextEditor", "identifier": "com.freebsdx.texteditor", "mime_types": ["text/plain", "text/html"]})");
    writeHomeFile(apps + "/Notes.xapp/manifest.json",
                  R"({"name": "Notes", "identifier": "com.freebsdx.notes", "mime_types": ["text/plain"]})");
    writeHomeFile(apps + "/Viewer.xapp/manifest.json",
                  R"({"name": "Viewer", "identifier": "com.freebsdx.viewer", "mime_types": ["text/plain"]})");
    MimeService::loadFromAppsDir(apps);

    auto p = makePipe();
    auto find = [&](const char* cat) {
        for (uint32_t page = 0; page < 10; ++page) {
            XBusMessage req = makeReq("com.freebsdx.DefaultApps", static_cast<uint32_t>(DefaultAppsOpcode::ListDefaults),
                                      0x44000100 + page, &page, sizeof(page));
            DefaultAppsService::ProcessMessage(p.svc, req);
            XBusMessage rep = recvReply(p.peer, "com.freebsdx.DefaultApps",
                                        static_cast<uint32_t>(DefaultAppsOpcode::ListDefaults), 0x44000100 + page);
            DefaultAppPage pg{};
            std::memcpy(&pg, rep.payload_, sizeof(pg));
            if (!pg.valid_) break;
            if (std::strcmp(pg.category_, cat) == 0) return std::string(pg.handler_);
        }
        return std::string("<none>");
    };
    EXPECT_EQ(find("Music"), "<none>");                // no installed app plays music → not listed
    EXPECT_NE(find("Web Browser"), "<none>");
    std::set<std::string> seen{find("Text Editor")};
    for (int i = 0; i < 3; ++i) {
        DefaultAppRequest r{};
        std::strncpy(r.category_, "Text Editor", sizeof(r.category_) - 1);
        XBusMessage req = makeReq("com.freebsdx.DefaultApps", static_cast<uint32_t>(DefaultAppsOpcode::CycleDefault),
                                  0x44000200 + i, &r, sizeof(r));
        DefaultAppsService::ProcessMessage(p.svc, req);
        recvReply(p.peer, "com.freebsdx.DefaultApps", static_cast<uint32_t>(DefaultAppsOpcode::CycleDefault), 0x44000200 + i);
        seen.insert(find("Text Editor"));
    }
    EXPECT_EQ(seen, (std::set<std::string>{"Notes", "TextEditor", "Viewer"}));   // visits every handler
}

TEST_F(ServiceRoundtrip, TrustedDevicesNoLongerInvented) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.TrustedDevices", static_cast<uint32_t>(TrustedDeviceOpcode::ListDevices),
                              0x54000001, &page, sizeof(page));
    TrustedDevicesService::ProcessMessage(p.svc, req);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.TrustedDevices",
                                static_cast<uint32_t>(TrustedDeviceOpcode::ListDevices), 0x54000001);
    TrustedDevicePage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.valid_, pg.total_ > 0 ? 1u : 0u);
    EXPECT_EQ(std::string(pg.device_name_).find("iPhone"), std::string::npos);
}

TEST_F(ServiceRoundtrip, OptStorageMeasuresAndClearsOnlyOldCacheFiles) {
    std::string cache = home_ + "/.cache";
    writeHomeFile(cache + "/app/old.bin", std::string(2 << 20, 'o'));   // 2 MB, untouched for 40 days
    writeHomeFile(cache + "/app/new.bin", "fresh");
    writeHomeFile(home_ + "/precious.txt", "keep me");
    std::filesystem::create_symlink(home_ + "/precious.txt", cache + "/link");
    struct timespec old[2] = {{std::time(nullptr) - 40 * 86400, 0}, {std::time(nullptr) - 40 * 86400, 0}};
    ::utimensat(AT_FDCWD, (cache + "/app/old.bin").c_str(), old, 0);
    ::utimensat(AT_FDCWD, (home_ + "/precious.txt").c_str(), old, 0);

    auto p = makePipe();
    auto getState = [&](uint32_t tid) {
        XBusMessage req = makeReq("com.freebsdx.OptStorage", static_cast<uint32_t>(OptStorageOpcode::GetState), tid);
        OptStorageService::ProcessMessage(p.svc, req);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.OptStorage",
                                    static_cast<uint32_t>(OptStorageOpcode::GetState), tid);
        OptStorageState st{};
        std::memcpy(&st, rep.payload_, sizeof(st));
        return st;
    };
    getState(0x4f000001);                                  // kicks a scan
    OptStorageState st{};
    for (int i = 0; i < 100 && st.reclaimable_mb_ != 2; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        st = getState(0x4f000100 + i);
    }
    EXPECT_EQ(st.reclaimable_mb_, 2u);                     // the 2 MB old file only

    OptStorageRequest r{};
    r.enabled_ = 1;
    r.target_pct_ = 100;                                   // always "below target" → clean now
    XBusMessage req = makeReq("com.freebsdx.OptStorage", static_cast<uint32_t>(OptStorageOpcode::SetState),
                              0x4f000002, &r, sizeof(r));
    OptStorageService::ProcessMessage(p.svc, req);
    recvReply(p.peer, "com.freebsdx.OptStorage", static_cast<uint32_t>(OptStorageOpcode::SetState), 0x4f000002);
    for (int i = 0; i < 100 && std::filesystem::exists(cache + "/app/old.bin"); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(std::filesystem::exists(cache + "/app/old.bin"));
    EXPECT_TRUE(std::filesystem::exists(cache + "/app/new.bin"));
    EXPECT_TRUE(std::filesystem::exists(home_ + "/precious.txt"));      // symlink target untouched
    EXPECT_TRUE(std::filesystem::is_symlink(cache + "/link"));
    for (int i = 0; i < 50; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));   // let the worker finish
}

TEST_F(ServiceRoundtrip, DevOverlayDrivesTheGpuOverlay) {
    bool visible = false;
    DevOverlayService::init([&] { return visible; }, [&](bool on) { visible = on; });
    auto p = makePipe();
    auto set = [&](uint32_t mode, uint32_t tid) {
        DevOverlayRequest r{};
        r.mode_ = mode;
        XBusMessage req = makeReq("com.freebsdx.DevOverlay", static_cast<uint32_t>(DevOverlayOpcode::SetMode), tid, &r, sizeof(r));
        DevOverlayService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.DevOverlay", static_cast<uint32_t>(DevOverlayOpcode::SetMode), tid);
    };
    set(1, 0x4d000001);
    EXPECT_TRUE(visible);
    set(2, 0x4d000002);                                    // Repaint: unsupported, no change
    EXPECT_TRUE(visible);
    set(0, 0x4d000003);
    EXPECT_FALSE(visible);
    DevOverlayService::init(nullptr, nullptr);
}

// ── Batch 15: Downloads / Transfer ────────────────────────────────────────────

TEST_F(ServiceRoundtrip, DownloadsListFinishedAndPartialAndClearHidesOnly) {
    std::string dl = home_ + "/Downloads";
    writeHomeFile(dl + "/report.pdf", std::string(3000, 'p'));
    writeHomeFile(dl + "/movie.mkv.part", std::string(500, 'm'));
    writeHomeFile(dl + "/.hidden", "h");
    struct timespec old[2] = {{std::time(nullptr) - 3600, 0}, {std::time(nullptr) - 3600, 0}};
    ::utimensat(AT_FDCWD, (dl + "/report.pdf").c_str(), old, 0);

    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.Downloads", static_cast<uint32_t>(DownloadOpcode::ListDownloads),
                                  tid, &page, sizeof(page));
        DownloadsService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Downloads",
                                    static_cast<uint32_t>(DownloadOpcode::ListDownloads), tid);
        DownloadPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    DownloadPage pg = list(0x44100001);
    ASSERT_EQ(pg.total_, 2u);
    EXPECT_STREQ(pg.entries_[0].filename_, "movie.mkv.part");     // newest first
    EXPECT_EQ(pg.entries_[0].state_, 0u);                         // still being written
    EXPECT_STREQ(pg.entries_[1].filename_, "report.pdf");
    EXPECT_EQ(pg.entries_[1].state_, 1u);
    EXPECT_EQ(pg.entries_[1].total_bytes_, 3000u);

    XBusMessage req = makeReq("com.freebsdx.Downloads", static_cast<uint32_t>(DownloadOpcode::ClearCompleted), 0x44100002);
    DownloadsService::handleMessage(req, p.svc);
    pg = list(0x44100003);
    ASSERT_EQ(pg.total_, 1u);                                     // finished one hidden...
    EXPECT_STREQ(pg.entries_[0].filename_, "movie.mkv.part");
    EXPECT_TRUE(std::filesystem::exists(dl + "/report.pdf"));     // ...but never deleted
}

TEST_F(ServiceRoundtrip, TransferListsInProgressDownloadsWithSpeed) {
    std::string part = home_ + "/Downloads/iso.img.crdownload";
    writeHomeFile(part, std::string(1000, 'x'));
    writeHomeFile(home_ + "/Downloads/done.txt", "d");
    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.Transfer", static_cast<uint32_t>(TransferOpcode::ListActive),
                                  tid, &page, sizeof(page));
        TransferService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.Transfer",
                                    static_cast<uint32_t>(TransferOpcode::ListActive), tid);
        TransferPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    TransferPage pg = list(0x54100001);
    ASSERT_EQ(pg.total_, 1u);
    EXPECT_STREQ(pg.filename_, "iso.img.crdownload");
    EXPECT_EQ(pg.bytes_done_, 1000u);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    std::ofstream(part, std::ios::app) << std::string(1024 * 100, 'y');   // +100 KiB
    pg = list(0x54100002);
    EXPECT_GT(pg.speed_kbps_, 0u);                                // growth measured
}

// ── Batch 16: AppTimeLimit / SecurityKey ──────────────────────────────────────

TEST_F(ServiceRoundtrip, AppTimeLimitTracksUsageAndNotifiesOnceAtTheLimit) {
    std::string apps = home_ + "/apps";
    writeHomeFile(apps + "/Browser.xapp/manifest.json", R"({"name": "Browser", "identifier": "com.freebsdx.browser"})");
    AppPermsService::init([apps] { return apps; });
    std::vector<std::string> notes;
    std::vector<std::string> closed;
    AppTimeLimitService::init([&](const std::string&, const std::string& m) { notes.push_back(m); },
                              [&](const std::string& id) { closed.push_back(id); });

    auto p = makePipe();
    auto appReq = [&](AppTimeLimitOpcode op, const char* id, uint32_t min, uint32_t tid) {
        AppTimeLimitAppRequest r{};
        std::strncpy(r.app_id_, id, sizeof(r.app_id_) - 1);
        r.minutes_ = min;
        XBusMessage req = makeReq("com.freebsdx.AppTimeLimit", static_cast<uint32_t>(op), tid, &r, sizeof(r));
        AppTimeLimitService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.AppTimeLimit", static_cast<uint32_t>(op), tid);
    };
    auto setLimit = [&](const char* name, uint32_t min, uint32_t tid) {
        AppTimeLimitSetRequest r{};
        std::strncpy(r.app_name_, name, sizeof(r.app_name_) - 1);
        r.limit_minutes_ = min;
        XBusMessage req = makeReq("com.freebsdx.AppTimeLimit", static_cast<uint32_t>(AppTimeLimitOpcode::SetLimit), tid, &r, sizeof(r));
        AppTimeLimitService::handleMessage(req, p.svc);
        recvReply(p.peer, "com.freebsdx.AppTimeLimit", static_cast<uint32_t>(AppTimeLimitOpcode::SetLimit), tid);
    };
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.AppTimeLimit", static_cast<uint32_t>(AppTimeLimitOpcode::ListLimits), tid, &page, sizeof(page));
        AppTimeLimitService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.AppTimeLimit", static_cast<uint32_t>(AppTimeLimitOpcode::ListLimits), tid);
        AppTimeLimitPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    setLimit("browser", 1, 0x41200001);              // display name, any case
    setLimit("NoSuchApp", 5, 0x41200002);            // refused
    AppTimeLimitPage pg = list(0x41200003);
    ASSERT_EQ(pg.total_, 1u);
    EXPECT_STREQ(pg.app_name_, "Browser");
    EXPECT_EQ(pg.limit_minutes_, 1u);

    for (int i = 0; i < 5; ++i) AppTimeLimitService::tick("com.freebsdx.browser", 10);   // 50 s
    EXPECT_TRUE(notes.empty());
    AppTimeLimitService::tick("com.freebsdx.browser", 10);                              // 60 s
    ASSERT_EQ(notes.size(), 1u);
    EXPECT_NE(notes[0].find("Browser"), std::string::npos);
    AppTimeLimitService::tick("com.freebsdx.browser", 60);
    EXPECT_EQ(notes.size(), 1u);                     // once per day
    EXPECT_EQ(list(0x41200004).used_minutes_today_, 2u);

    // "15 more minutes" (here 2, out of range refused): the card returns when
    // the extra time is used up, once.
    appReq(AppTimeLimitOpcode::Extend, "com.freebsdx.browser", 0, 0x41200010);     // refused
    appReq(AppTimeLimitOpcode::Extend, "com.freebsdx.browser", 2, 0x41200011);     // allowed: 3 min
    AppTimeLimitService::tick("com.freebsdx.browser", 50);                          // 170 s
    EXPECT_EQ(notes.size(), 1u);
    AppTimeLimitService::tick("com.freebsdx.browser", 10);                          // 180 s
    EXPECT_EQ(notes.size(), 2u);
    AppTimeLimitService::tick("com.freebsdx.browser", 60);
    EXPECT_EQ(notes.size(), 2u);

    appReq(AppTimeLimitOpcode::CloseApp, "com.freebsdx.browser", 0, 0x41200012);
    ASSERT_EQ(closed.size(), 1u);
    EXPECT_EQ(closed[0], "com.freebsdx.browser");

    AppTimeLimitRemoveRequest rm{};
    std::strncpy(rm.app_name_, "Browser", sizeof(rm.app_name_) - 1);
    XBusMessage req = makeReq("com.freebsdx.AppTimeLimit", static_cast<uint32_t>(AppTimeLimitOpcode::RemoveLimit), 0x41200005, &rm, sizeof(rm));
    AppTimeLimitService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.AppTimeLimit", static_cast<uint32_t>(AppTimeLimitOpcode::RemoveLimit), 0x41200005);
    EXPECT_EQ(list(0x41200006).total_, 0u);
    AppTimeLimitService::init(nullptr, nullptr);
    AppPermsService::init(nullptr);
}

TEST_F(ServiceRoundtrip, SecurityKeyListFraming) {
    auto p = makePipe();
    uint32_t page = 0;
    XBusMessage req = makeReq("com.freebsdx.SecurityKey", static_cast<uint32_t>(SecurityKeyOpcode::ListKeys),
                              0x53100001, &page, sizeof(page));
    SecurityKeyService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.SecurityKey",
                                static_cast<uint32_t>(SecurityKeyOpcode::ListKeys), 0x53100001);
    SecurityKeyPage pg{};
    std::memcpy(&pg, rep.payload_, sizeof(pg));
    EXPECT_EQ(pg.valid_, pg.total_ > 0 ? 1u : 0u);   // no key plugged in here → empty
}

// ── Batch 17: the last five answer truthfully ─────────────────────────────────

TEST_F(ServiceRoundtrip, HotspotStaysOffAndSaysSo) {
    auto p = makePipe();
    HotspotEnableRequest on{};
    on.enabled_ = 1;
    XBusMessage req = makeReq("com.freebsdx.Hotspot", static_cast<uint32_t>(HotspotOpcode::SetEnabled), 0x48000001, &on, sizeof(on));
    HotspotService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.Hotspot", static_cast<uint32_t>(HotspotOpcode::SetEnabled), 0x48000001);
    req = makeReq("com.freebsdx.Hotspot", static_cast<uint32_t>(HotspotOpcode::GetStatus), 0x48000002);
    HotspotService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Hotspot", static_cast<uint32_t>(HotspotOpcode::GetStatus), 0x48000002);
    HotspotStatus st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 0u);
}

TEST_F(ServiceRoundtrip, LiveCaptionsKeepPrefsButStayOff) {
    auto p = makePipe();
    LiveCaptionsRequest r{};
    r.enabled_ = 1; r.position_ = 1; r.font_size_ = 2;
    XBusMessage req = makeReq("com.freebsdx.LiveCaptions", static_cast<uint32_t>(LiveCaptionsOpcode::SetState), 0x4c200001, &r, sizeof(r));
    LiveCaptionsService::handleMessage(req, p.svc);
    recvReply(p.peer, "com.freebsdx.LiveCaptions", static_cast<uint32_t>(LiveCaptionsOpcode::SetState), 0x4c200001);
    req = makeReq("com.freebsdx.LiveCaptions", static_cast<uint32_t>(LiveCaptionsOpcode::GetState), 0x4c200002);
    LiveCaptionsService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.LiveCaptions", static_cast<uint32_t>(LiveCaptionsOpcode::GetState), 0x4c200002);
    LiveCaptionsState st{};
    std::memcpy(&st, rep.payload_, sizeof(st));
    EXPECT_EQ(st.enabled_, 0u);                       // no speech engine
    EXPECT_EQ(st.position_, 1u);
    EXPECT_EQ(st.font_size_, 2u);
}

TEST_F(ServiceRoundtrip, CastScansTheNetworkAndBtAudioHasNothingToOffer) {
    auto p = makePipe();
    // Scan looks around the local network by mDNS (whatever's there: a consistent page).
    XBusMessage req = makeReq("com.freebsdx.Cast", static_cast<uint32_t>(CastOpcode::Scan), 0x43000001);
    CastService::handleMessage(req, p.svc);
    XBusMessage rep = recvReply(p.peer, "com.freebsdx.Cast", static_cast<uint32_t>(CastOpcode::Scan), 0x43000001);
    CastReceiverPage cp{};
    std::memcpy(&cp, rep.payload_, sizeof(cp));
    EXPECT_LE(cp.count_, 4u);
    EXPECT_EQ(cp.count_, std::min(cp.total_, 4u));
    EXPECT_EQ(cp.has_more_, cp.total_ > 4 ? 1u : 0u);
    for (uint32_t i = 0; i < cp.count_; ++i) {
        EXPECT_NE(cp.entries_[i].name_[0], '\0');
        EXPECT_GE(cp.entries_[i].protocol_, 1u);
    }

    uint32_t page = 0;
    req = makeReq("com.freebsdx.BtAudio", static_cast<uint32_t>(BtAudioOpcode::ListDevices), 0x42000001, &page, sizeof(page));
    BtAudioService::handleMessage(req, p.svc);
    rep = recvReply(p.peer, "com.freebsdx.BtAudio", static_cast<uint32_t>(BtAudioOpcode::ListDevices), 0x42000001);
    BtAudioPage bp{};
    std::memcpy(&bp, rep.payload_, sizeof(bp));
    EXPECT_EQ(bp.valid_, bp.total_ > 0 ? 1u : 0u);     // no controller here → empty
}

TEST_F(ServiceRoundtrip, FileSyncReadsSyncthingConfig) {
    auto p = makePipe();
    auto list = [&](uint32_t tid) {
        uint32_t page = 0;
        XBusMessage req = makeReq("com.freebsdx.FileSync", static_cast<uint32_t>(FileSyncOpcode::ListJobs), tid, &page, sizeof(page));
        FileSyncService::handleMessage(req, p.svc);
        XBusMessage rep = recvReply(p.peer, "com.freebsdx.FileSync", static_cast<uint32_t>(FileSyncOpcode::ListJobs), tid);
        FileSyncPage pg{};
        std::memcpy(&pg, rep.payload_, sizeof(pg));
        return pg;
    };
    EXPECT_EQ(list(0x46100001).total_, 0u);           // no Syncthing → empty
    writeHomeFile(home_ + "/.local/state/syncthing/config.xml",
                  "<configuration><folder id=\"docs\" label=\"Docs\" path=\"/home/u/Docs\"></folder>"
                  "<folder id=\"pics\" label=\"Pics\" path=\"/home/u/Pics\" paused=\"true\"></folder>"
                  "<gui><address>127.0.0.1:1</address><apikey>k</apikey></gui></configuration>");
    FileSyncPage pg = list(0x46100002);
    ASSERT_EQ(pg.total_, 2u);
    EXPECT_STREQ(pg.entries_[0].name_, "Docs");
    EXPECT_EQ(pg.entries_[0].state_, 3u);             // API unreachable (port 1) → error
    EXPECT_EQ(pg.entries_[1].state_, 2u);             // paused
}

}  // namespace
