#pragma once

// A Bluetooth keyboard's or mouse's reports as input events: pure, bytes in and events out.
// What a report holds is said by the device's own report descriptor (HID 1.11, 6.2.2), read
// here once with the system's libusbhid; the numbers are the HID Usage Tables'. Whoever has
// the device's connection feeds its reports in, and writes the events to /dev/uinput.
//
// All of it comes over the air: a descriptor or a report may be anything. Nothing is trusted
// to be as long as it says, and a report too short for its fields is dropped.

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include <dev/evdev/input-event-codes.h>
#include <usbhid.h>

namespace fbx::xserver::hid {

// HID Usage Tables: the pages used here.
inline constexpr uint32_t kDesktop = 0x01, kKeyboard = 0x07, kLeds = 0x08, kButton = 0x09, kConsumer = 0x0C;
inline constexpr uint32_t kFlagConstant = 1, kFlagVariable = 2, kFlagRelative = 4;

// The keyboard page (0x07): a usage's key, 0 for none. By position, as evdev has them: the
// layout makes the letter.
[[nodiscard]] constexpr uint16_t keyOfUsage(uint32_t u) noexcept {
    constexpr uint16_t letters[] = {KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
                                    KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z};
    // 0x1E to 0x38
    constexpr uint16_t row[] = {KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
                                KEY_ENTER, KEY_ESC, KEY_BACKSPACE, KEY_TAB, KEY_SPACE, KEY_MINUS, KEY_EQUAL, KEY_LEFTBRACE,
                                KEY_RIGHTBRACE, KEY_BACKSLASH, KEY_BACKSLASH, KEY_SEMICOLON, KEY_APOSTROPHE, KEY_GRAVE,
                                KEY_COMMA, KEY_DOT, KEY_SLASH};
    // 0x46 to 0x67
    constexpr uint16_t pad[] = {KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_HOME, KEY_PAGEUP, KEY_DELETE, KEY_END,
                                KEY_PAGEDOWN, KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP, KEY_NUMLOCK, KEY_KPSLASH, KEY_KPASTERISK,
                                KEY_KPMINUS, KEY_KPPLUS, KEY_KPENTER, KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6,
                                KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT, KEY_102ND, KEY_COMPOSE, KEY_POWER, KEY_KPEQUAL};
    constexpr uint16_t held[] = {KEY_LEFTCTRL, KEY_LEFTSHIFT, KEY_LEFTALT, KEY_LEFTMETA,
                                 KEY_RIGHTCTRL, KEY_RIGHTSHIFT, KEY_RIGHTALT, KEY_RIGHTMETA};
    if (u >= 0x04 && u <= 0x1D) return letters[u - 0x04];
    if (u >= 0x1E && u <= 0x38) return row[u - 0x1E];
    if (u == 0x39) return KEY_CAPSLOCK;
    if (u >= 0x3A && u <= 0x43) return static_cast<uint16_t>(KEY_F1 + (u - 0x3A));    // F1 to F10
    if (u == 0x44) return KEY_F11;
    if (u == 0x45) return KEY_F12;
    if (u >= 0x46 && u <= 0x67) return pad[u - 0x46];
    if (u >= 0x68 && u <= 0x73) return static_cast<uint16_t>(KEY_F13 + (u - 0x68));   // F13 to F24
    if (u >= 0xE0 && u <= 0xE7) return held[u - 0xE0];
    switch (u) {
        case 0x7F: return KEY_MUTE;
        case 0x80: return KEY_VOLUMEUP;
        case 0x81: return KEY_VOLUMEDOWN;
        case 0x85: return KEY_KPCOMMA;
        case 0x87: return KEY_RO;                    // International1 to 5 (Japanese)
        case 0x88: return KEY_KATAKANAHIRAGANA;
        case 0x89: return KEY_YEN;
        case 0x8A: return KEY_HENKAN;
        case 0x8B: return KEY_MUHENKAN;
        case 0x90: return KEY_HANGEUL;               // LANG1 and 2 (Korean)
        case 0x91: return KEY_HANJA;
        default:   return 0;
    }
}

// The consumer page (0x0C): the media keys.
[[nodiscard]] constexpr uint16_t keyOfConsumer(uint32_t u) noexcept {
    switch (u) {
        case 0x030: return KEY_POWER;
        case 0x032: return KEY_SLEEP;
        case 0x06F: return KEY_BRIGHTNESSUP;
        case 0x070: return KEY_BRIGHTNESSDOWN;
        case 0x0B5: return KEY_NEXTSONG;
        case 0x0B6: return KEY_PREVIOUSSONG;
        case 0x0B7: return KEY_STOPCD;
        case 0x0B8: return KEY_EJECTCD;
        case 0x0CD: return KEY_PLAYPAUSE;
        case 0x0E2: return KEY_MUTE;
        case 0x0E9: return KEY_VOLUMEUP;
        case 0x0EA: return KEY_VOLUMEDOWN;
        case 0x18A: return KEY_MAIL;
        case 0x192: return KEY_CALC;
        case 0x221: return KEY_SEARCH;
        case 0x223: return KEY_HOMEPAGE;
        case 0x224: return KEY_BACK;
        case 0x225: return KEY_FORWARD;
        case 0x227: return KEY_REFRESH;
        default:    return 0;
    }
}

struct Event {
    bool     mouse = false;    // for the pointer's device; else the keyboard's
    uint16_t type = 0;         // EV_KEY, EV_REL
    uint16_t code = 0;
    int32_t  value = 0;
    bool operator==(const Event&) const = default;
};

class Reader {
public:
    static constexpr size_t kMaxDescriptor = 4096;
    static constexpr size_t kMaxFields = 512;

    explicit Reader(std::span<const uint8_t> descriptor) {
        if (descriptor.empty() || descriptor.size() > kMaxDescriptor) return;
        std::vector<uint8_t> copy(descriptor.begin(), descriptor.end());
        const report_desc_t d = ::hid_use_report_desc(copy.data(), static_cast<unsigned>(copy.size()));
        if (!d) return;
        if (const hid_data_t p = ::hid_start_parse(d, 1 << hid_input | 1 << hid_output, -1)) {
            hid_item_t h{};
            while (inputs_.size() + leds_.size() < kMaxFields && ::hid_get_item(p, &h) > 0) {
                if (h.report_ID != 0) ids_ = true;
                if ((h.flags & kFlagConstant) || h.report_size < 1 || h.report_size > 32 || h.report_count < 1) continue;
                take(h);
            }
            ::hid_end_parse(p);
        }
        ::hid_dispose_report_desc(d);
    }

    [[nodiscard]] bool keyboard() const noexcept { return keys_.any(); }
    [[nodiscard]] bool mouse() const noexcept { return moves_; }
    // What the two devices can say, for uinput.
    [[nodiscard]] const std::bitset<KEY_CNT>& keys() const noexcept { return keys_; }
    [[nodiscard]] const std::bitset<KEY_CNT>& buttons() const noexcept { return buttons_; }
    [[nodiscard]] bool wheel() const noexcept { return wheel_; }
    [[nodiscard]] bool sideWheel() const noexcept { return side_; }

    // One input report, as it came (its number first, if the device numbers them). Keys let go
    // come before those pressed.
    [[nodiscard]] std::vector<Event> feed(std::span<const uint8_t> report) {
        std::vector<Event> out;
        if (report.empty()) return out;
        const int id = ids_ ? report[0] : 0;
        std::bitset<KEY_CNT> now;
        bool known = false, too_many = false;
        std::array<int32_t, 4> moved{};              // x, y, wheel, side wheel
        for (const Field& f : inputs_) {
            if (f.item.report_ID != id) continue;
            const uint64_t end = uint64_t{f.item.pos} + uint64_t(f.item.report_size) * uint64_t(f.array ? f.item.report_count : 1) + (id ? 8 : 0);
            if (end > uint64_t{report.size()} * 8) return {};
            known = true;
            hid_item_t h = f.item;
            if (f.axis >= 0) { moved[static_cast<size_t>(f.axis)] += ::hid_get_data(report.data(), &h); continue; }
            if (!f.array) {
                if (::hid_get_data(report.data(), &h) != 0) now.set(f.code);
                continue;
            }
            for (int i = 0; i < f.item.report_count; ++i, h.pos += static_cast<uint32_t>(h.report_size)) {
                const int64_t v = int64_t{::hid_get_data(report.data(), &h)} - h.logical_minimum;
                if (v < 0) continue;
                const uint64_t usage = uint64_t{HID_USAGE(static_cast<uint32_t>(h.usage_minimum))} + static_cast<uint64_t>(v);
                if (f.page == kKeyboard && usage >= 1 && usage <= 3) { too_many = true; continue; }   // (it can't tell which)
                if (const uint16_t c = codeOf(f.page, usage)) now.set(c);
            }
        }
        if (!known || too_many) return out;
        std::bitset<KEY_CNT>& was = down_[id];
        for (const int32_t v : {0, 1}) {
            const auto change = v ? now & ~was : was & ~now;
            for (size_t c = 0; change.any() && c < KEY_CNT; ++c)
                if (change[c]) out.push_back({c >= BTN_MOUSE && c < BTN_JOYSTICK, EV_KEY, static_cast<uint16_t>(c), v});
        }
        was = now;
        constexpr uint16_t axes[] = {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL};
        for (size_t i = 0; i < moved.size(); ++i) if (moved[i]) out.push_back({true, EV_REL, axes[i], moved[i]});
        return out;
    }

    // The connection ended: everything held is let go (a key would repeat for ever).
    [[nodiscard]] std::vector<Event> letGo() {
        std::bitset<KEY_CNT> all;
        for (const auto& [id, keys] : down_) all |= keys;
        down_.clear();
        std::vector<Event> out;
        for (size_t c = 0; c < KEY_CNT; ++c)
            if (all[c]) out.push_back({c >= BTN_MOUSE && c < BTN_JOYSTICK, EV_KEY, static_cast<uint16_t>(c), 0});
        return out;
    }

    // The report that lights its Num, Caps and Scroll Lock lamps; empty if it has none.
    [[nodiscard]] std::vector<uint8_t> lamps(bool num, bool caps, bool scroll) const {
        std::vector<uint8_t> out;
        if (leds_.empty()) return out;
        const int id = leds_.front().report_ID;
        uint64_t bits = 0;
        for (const hid_item_t& h : leds_)
            if (h.report_ID == id) bits = std::max(bits, uint64_t{h.pos} + static_cast<uint64_t>(h.report_size));
        if (bits > 512) return out;
        out.resize((bits + 7) / 8 + (id ? 1 : 0));
        if (id) out[0] = static_cast<uint8_t>(id);
        for (const hid_item_t& h : leds_) {
            if (h.report_ID != id) continue;
            const uint32_t u = HID_USAGE(h.usage);
            if ((u == 1 && num) || (u == 2 && caps) || (u == 3 && scroll)) {
                const size_t bit = h.pos + (id ? 8 : 0);
                out[bit / 8] = static_cast<uint8_t>(out[bit / 8] | 1u << (bit % 8));
            }
        }
        return out;
    }

private:
    struct Field {
        hid_item_t item{};
        uint32_t   page = 0;
        bool       array = false;    // "which are down", not one bit each
        int        axis = -1;
        uint16_t   code = 0;
    };

    [[nodiscard]] static uint16_t codeOf(uint32_t page, uint64_t usage) noexcept {
        if (usage > 0xFFFF) return 0;
        const auto u = static_cast<uint32_t>(usage);
        if (page == kKeyboard) return keyOfUsage(u);
        if (page == kConsumer) return keyOfConsumer(u);
        if (page == kButton) return u >= 1 && u <= 8 ? static_cast<uint16_t>(BTN_MOUSE + u - 1) : uint16_t{0};
        return 0;
    }

    void can(uint32_t page, uint16_t code) { (page == kButton ? buttons_ : keys_).set(code); }

    void take(const hid_item_t& h) {
        Field f{h};
        f.array = !(h.flags & kFlagVariable);
        f.page = HID_PAGE(f.array && h.usage_minimum ? static_cast<uint32_t>(h.usage_minimum) : h.usage);
        if (f.page == 0) f.page = HID_PAGE(h._usage_page) ? HID_PAGE(h._usage_page) : h._usage_page;
        if (h.kind == hid_output) {
            if (f.page == kLeds && !f.array) leds_.push_back(h);
            return;
        }
        if (h.kind != hid_input) return;
        if (f.array) {
            if (f.page != kKeyboard && f.page != kConsumer && f.page != kButton) return;
            if (h.report_count > 64) return;
            const uint64_t from = HID_USAGE(static_cast<uint32_t>(h.usage_minimum));
            const uint64_t to = std::min<uint64_t>(std::max<uint64_t>(HID_USAGE(static_cast<uint32_t>(h.usage_maximum)), from), 0x3FF);
            for (uint64_t u = from; u <= to; ++u) if (const uint16_t c = codeOf(f.page, u)) can(f.page, c);
            inputs_.push_back(f);
            return;
        }
        const uint32_t u = HID_USAGE(h.usage);
        if (h.flags & kFlagRelative) {
            if (f.page == kDesktop) f.axis = u == 0x30 ? 0 : u == 0x31 ? 1 : u == 0x38 ? 2 : -1;
            else if (f.page == kConsumer && u == 0x238) f.axis = 3;       // AC Pan
        }
        if (f.axis >= 0) {
            (f.axis < 2 ? moves_ : f.axis == 2 ? wheel_ : side_) = true;
            inputs_.push_back(f);
        } else if ((f.code = codeOf(f.page, u)) != 0) {
            can(f.page, f.code);
            inputs_.push_back(f);
        }
    }

    std::vector<Field> inputs_;
    std::vector<hid_item_t> leds_;
    std::map<int, std::bitset<KEY_CNT>> down_;       // by report: each says all of its own keys
    std::bitset<KEY_CNT> keys_, buttons_;
    bool ids_ = false, moves_ = false, wheel_ = false, side_ = false;
};

}  // namespace fbx::xserver::hid
