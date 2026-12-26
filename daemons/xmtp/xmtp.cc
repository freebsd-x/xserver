// xmtp — talks to one phone (MTP) or camera (PTP) for the desktop, as the user, in a sandbox
// of its own: what a USB device says isn't to be trusted with more than the device and a
// socket. Our own client (mtp_session.h), over FreeBSD's libusb.
//
//   xmtp usb BUS.ADDRESS     0: the socket (mtp_wire.h). The device's /dev/usb nodes were
//                            given to the user by xsessiond (media.grant).
//   xmtp fake FOLDER         a made-up phone (mtp_fake.h), for tests: FOLDER's folders are
//                            its storages; a file "locked" in it: it shows none.

#include "xserver/mtp_fake.h"
#include "xserver/mtp_tree.h"
#include "xserver/mtp_wire.h"
#include "xserver/usb_media.h"

#include <cstdio>
#include <libusb.h>
#include <memory>
#include <sys/capsicum.h>
#include <sys/resource.h>
#include <unistd.h>

using namespace fbx::xserver;
using mtpwire::Op;
using mtpwire::What;

namespace {

constexpr int kSock = 0;

void log(const char* what, int e = 0) { std::fprintf(stderr, "[xmtp] %s%s%s\n", what, e ? ": " : "", e ? std::to_string(e).c_str() : ""); }

// The device's bulk pipes, through libusb.
class UsbLink : public mtp::Link {
public:
    ~UsbLink() override {
        if (h_) { (void)libusb_release_interface(h_, iface_); libusb_close(h_); }
        if (ctx_) libusb_exit(ctx_);
    }
    // 0, or why not.
    int open(unsigned bus, unsigned address) {
        if (libusb_init(&ctx_) != 0) return EIO;
        libusb_device** all = nullptr;
        const ssize_t n = libusb_get_device_list(ctx_, &all);
        int e = ENODEV;
        for (ssize_t i = 0; i < n && e == ENODEV; ++i)
            if (libusb_get_bus_number(all[i]) == bus && libusb_get_device_address(all[i]) == address) e = take(all[i]);
        if (all) libusb_free_device_list(all, 1);
        return e;
    }
    [[nodiscard]] size_t packet() const override { return packet_; }
    int write(const uint8_t* p, size_t n) override {
        int done = 0;
        const int rc = libusb_bulk_transfer(h_, out_, const_cast<uint8_t*>(p), static_cast<int>(n), &done, 30000);
        if (rc == LIBUSB_ERROR_PIPE) (void)libusb_clear_halt(h_, out_);
        return rc == 0 && static_cast<size_t>(done) == n ? 0 : -EIO;
    }
    int read(uint8_t* p, size_t n, int timeout_ms) override {
        int got = 0;
        const int rc = libusb_bulk_transfer(h_, in_, p, static_cast<int>(n), &got, static_cast<unsigned>(timeout_ms));
        if (rc == 0 || (rc == LIBUSB_ERROR_TIMEOUT && got > 0)) return got;
        if (rc == LIBUSB_ERROR_TIMEOUT) return -ETIMEDOUT;
        if (rc == LIBUSB_ERROR_PIPE) (void)libusb_clear_halt(h_, in_);
        return -EIO;
    }

private:
    // Its still-image interface (a camera's; most phones' too), else one called "MTP".
    int take(libusb_device* dev) {
        libusb_config_descriptor* c = nullptr;
        if (libusb_get_active_config_descriptor(dev, &c) != 0) return EIO;
        if (libusb_open(dev, &h_) != 0) { libusb_free_config_descriptor(c); return EACCES; }
        int found = -1, alt = 0;
        for (int pass = 0; pass < 2 && found < 0; ++pass)
            for (uint8_t i = 0; i < c->bNumInterfaces && found < 0; ++i)
                for (int a = 0; a < c->interface[i].num_altsetting && found < 0; ++a) {
                    const auto& d = c->interface[i].altsetting[a];
                    bool it = d.bInterfaceClass == 6 && d.bInterfaceSubClass == 1;
                    if (pass == 1 && !it && d.iInterface) {
                        unsigned char s[128] = {};
                        if (libusb_get_string_descriptor_ascii(h_, d.iInterface, s, sizeof(s)) > 0) {
                            const std::string_view name(reinterpret_cast<char*>(s));
                            it = name == "MTP" || name.starts_with("MTP ") || name.find("(MTP)") != name.npos;   // (as usb_media.h's kindOf)
                        }
                    }
                    if (!it) continue;
                    uint8_t in = 0, out = 0;
                    size_t packet = 0;
                    for (uint8_t k = 0; k < d.bNumEndpoints; ++k) {
                        const auto& ep = d.endpoint[k];
                        if ((ep.bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_BULK) continue;
                        if (ep.bEndpointAddress & LIBUSB_ENDPOINT_IN) in = ep.bEndpointAddress; else out = ep.bEndpointAddress;
                        packet = ep.wMaxPacketSize & 0x7FF;
                    }
                    if (!in || !out || !packet) continue;
                    found = d.bInterfaceNumber;
                    alt = d.bAlternateSetting;
                    in_ = in;
                    out_ = out;
                    packet_ = packet;
                }
        libusb_free_config_descriptor(c);
        if (found < 0) return ENODEV;
        iface_ = found;
        if (libusb_claim_interface(h_, iface_) != 0) return EBUSY;
        if (alt) (void)libusb_set_interface_alt_setting(h_, iface_, alt);
        return 0;
    }

    libusb_context* ctx_ = nullptr;
    libusb_device_handle* h_ = nullptr;
    int iface_ = 0;
    uint8_t in_ = 0, out_ = 0;
    size_t packet_ = 512;
};

std::string firstText(const std::vector<uint8_t>& b, size_t i = 0) {
    const auto all = mtpwire::split(b);
    return i < all.size() ? all[i] : std::string{};
}

void serve(mtp::Tree& tree, const std::string& model, size_t storages) {
    for (;;) {
        mtpwire::Ask a;
        if (!mtpwire::getAll(kSock, &a, sizeof(a)) || a.magic != mtpwire::kMagic || a.len > 64 * 1024) return;
        std::vector<uint8_t> body(a.len);
        if (a.len && !mtpwire::getAll(kSock, body.data(), a.len)) return;
        const auto words = mtpwire::split(body);
        const auto word = [&](size_t i) { return i < words.size() ? words[i] : std::string{}; };
        bool fine = true;
        switch (a.op) {
        case Op::Hello:
            fine = mtpwire::say(kSock, What::Reply, 0, storages, model.data(), model.size());
            break;
        case Op::List: {
            std::vector<mtp::Item> in;
            const int e = tree.list(word(0), in);
            std::string out;
            for (const auto& i : in) {
                mtpwire::Entry r;
                r.folder = i.folder ? 1 : 0;
                r.size = i.size;
                r.mtime = i.mtime;
                out.append(reinterpret_cast<const char*>(&r), sizeof(r));
                out.append(i.name.c_str(), i.name.size() + 1);
            }
            fine = e ? mtpwire::say(kSock, What::Reply, e) : mtpwire::say(kSock, What::Reply, 0, in.size(), out.data(), out.size());
            break;
        }
        case Op::Get: {
            mtp::Item file;
            int e = tree.get(word(0), file);
            if (e == 0 && file.folder) e = EISDIR;
            if (!mtpwire::say(kSock, What::Reply, e, file.size)) return;
            if (e) break;
            // (A file over 4 GB says 0xFFFFFFFF: the desktop counts what comes.)
            e = tree.download(file, [&](const uint8_t* p, size_t n) {
                for (size_t at = 0; at < n; at += mtpwire::kChunk)
                    if (!mtpwire::say(kSock, What::Data, 0, 0, p + at, std::min<size_t>(mtpwire::kChunk, n - at))) { fine = false; return false; }
                return true;
            });
            if (!fine) return;
            fine = mtpwire::say(kSock, What::End, e);
            break;
        }
        case Op::Put: {
            uint64_t left = a.size;
            std::vector<uint8_t> chunk;
            size_t at = 0;
            bool ended = false;
            const auto source = [&](uint8_t* p, size_t n) -> size_t {
                while (at == chunk.size()) {
                    if (ended || left == 0) return 0;
                    mtpwire::Said s;
                    if (!mtpwire::hear(kSock, s, chunk, mtpwire::kChunk)) { fine = false; ended = true; return 0; }
                    at = 0;
                    if (s.what != What::Data || chunk.size() > left) { ended = true; chunk.clear(); return 0; }
                    left -= chunk.size();
                }
                const size_t k = std::min(n, chunk.size() - at);
                std::memcpy(p, chunk.data() + at, k);
                at += k;
                return k;
            };
            int e = tree.make(word(0), word(1), false, a.size, source);
            if (!fine) return;
            // What wasn't read (it was refused before), read and let go: the next ask follows it.
            while (!ended && left > 0) {
                mtpwire::Said s;
                if (!mtpwire::hear(kSock, s, chunk, mtpwire::kChunk)) return;
                if (s.what != What::Data || chunk.size() > left) break;
                left -= chunk.size();
            }
            if (e == 0 && (ended && left > 0)) e = EIO;
            fine = mtpwire::say(kSock, What::Reply, e);
            break;
        }
        case Op::Folder:
            fine = mtpwire::say(kSock, What::Reply, tree.make(word(0), word(1), true, 0, {}));
            break;
        case Op::Remove:
            fine = mtpwire::say(kSock, What::Reply, tree.remove(word(0)));
            break;
        case Op::Space:
            fine = mtpwire::say(kSock, What::Reply, 0, tree.space(word(0)));
            break;
        default:
            fine = mtpwire::say(kSock, What::Reply, ENOTSUP);
        }
        if (!fine) return;
    }
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) { std::fprintf(stderr, "usage: xmtp usb BUS.ADDRESS | xmtp fake FOLDER\n"); return 2; }
    const std::string how = argv[1], what = argv[2];
    std::unique_ptr<mtp::Link> link;
    if (how == "usb") {
        unsigned bus = 0, address = 0;
        if (!usbmedia::parseAddress(what, bus, address)) return 2;
        auto usb = std::make_unique<UsbLink>();
        if (const int e = usb->open(bus, address)) { log("can't open the device", e); (void)mtpwire::say(kSock, What::Reply, e); return 1; }
        link = std::move(usb);
    } else if (how == "fake") {
        auto fake = std::make_unique<mtp::FakeDevice>(what);
        fake->locked = ::access((what + "/locked").c_str(), F_OK) == 0;
        link = std::move(fake);
    } else return 2;

    mtp::Session session(*link);
    if (const int rc = session.open()) { log("the device didn't open a session", rc); (void)mtpwire::say(kSock, What::Reply, mtp::errnoOf(rc)); return 1; }

    // From here: the device and the socket only. (libusb has its files open; what it does
    // with them is ioctls and poll.)
    const rlimit none{0, 0};
    if (how == "usb") (void)::setrlimit(RLIMIT_FSIZE, &none);    // (the made-up one is a folder: what's sent is put there)
    (void)::setrlimit(RLIMIT_NPROC, &none);
    if (how == "usb" && ::cap_enter() != 0) log("no sandbox (cap_enter)", errno);

    mtp::Tree tree(session);
    size_t storages = 0;
    if (const int e = tree.storages(storages)) {
        log("the device didn't list its storages", e);
        (void)mtpwire::say(kSock, What::Reply, e);
        return 1;
    }
    const std::string model = session.device().model;
    serve(tree, model, storages);
    (void)session.close();
    return 0;
}
