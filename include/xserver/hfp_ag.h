#pragma once

// The audio gateway (the "phone") side of the Hands-Free Profile's AT commands,
// for a headset's microphone: the service level connection a headset sets up
// over RFCOMM (features, indicators, event reporting), then what it says after
// (gains, battery, its button asking for voice recognition). Pure: bytes in,
// replies out, events said; the RFCOMM socket and the SCO audio are the
// caller's. From the HFP 1.7 specification.
//
// We say we do voice recognition (the headset's button then sends AT+BVRA=1: the
// Assistant's cue) and nothing else of a phone's: no calls, no in-band ringing,
// no codec negotiation (narrowband CVSD only, for now).

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::hfp {

// Our features (+BRSF): bit 2, voice recognition.
inline constexpr uint32_t kAgFeatures = 1u << 2;
// The headset's bits we look at.
inline constexpr uint32_t kHfVoiceRecognition = 1u << 3;
inline constexpr uint32_t kHfCodecNegotiation = 1u << 7;
inline constexpr uint32_t kHfIndicators       = 1u << 8;

struct Event {
    enum Kind { Connected, VoiceRecognition, SpeakerGain, MicGain, Battery, Button } kind;
    int value = 0;      // on/off, a gain 0-15, battery 0-100
};

class AudioGateway {
public:
    // Bytes from the headset; returns what to send back.
    std::string feed(std::string_view bytes) {
        std::string out;
        buf_.append(bytes);
        for (;;) {
            const size_t cr = buf_.find_first_of("\r\n");
            if (cr == std::string::npos) break;
            std::string line = buf_.substr(0, cr);
            buf_.erase(0, cr + 1);
            while (!line.empty() && (line.back() == ' ')) line.pop_back();
            if (line.empty()) continue;
            out += command(line);
        }
        if (buf_.size() > 512) buf_.clear();      // no line end in sight: junk
        return out;
    }

    // Events since the last call.
    std::vector<Event> takeEvents() { return std::exchange(events_, {}); }

    [[nodiscard]] bool connected() const { return slc_; }
    [[nodiscard]] uint32_t headsetFeatures() const { return hf_features_; }

    // Ours to say: voice recognition started or ended here (the Assistant listening).
    [[nodiscard]] std::string voiceRecognition(bool on) const { return reply(on ? "+BVRA: 1" : "+BVRA: 0"); }
    [[nodiscard]] std::string speakerGain(int g) const { return reply("+VGS: " + std::to_string(clampGain(g))); }

private:
    static std::string reply(const std::string& s) { return "\r\n" + s + "\r\n"; }
    static std::string ok() { return reply("OK"); }
    static std::string error() { return reply("ERROR"); }
    static int clampGain(int g) { return g < 0 ? 0 : g > 15 ? 15 : g; }

    static std::string upper(std::string s) {
        for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        return s;
    }
    static std::optional<int> number(std::string_view s) {
        int v = 0;
        bool any = false;
        for (char c : s) {
            if (c == ' ') continue;
            if (c < '0' || c > '9') return std::nullopt;
            v = v * 10 + (c - '0');
            any = true;
            if (v > 1000000) return std::nullopt;
        }
        return any ? std::optional<int>(v) : std::nullopt;
    }
    void say(Event::Kind k, int v) { events_.push_back({k, v}); }

    std::string command(const std::string& raw) {
        const std::string line = upper(raw);
        if (!line.starts_with("AT")) return error();
        const std::string c = line.substr(2);
        if (c.starts_with("+BRSF=")) {
            if (auto f = number(c.substr(6))) hf_features_ = static_cast<uint32_t>(*f);
            return reply("+BRSF: " + std::to_string(kAgFeatures)) + ok();
        }
        if (c == "+CIND=?")
            return reply("+CIND: (\"service\",(0,1)),(\"call\",(0,1)),(\"callsetup\",(0-3)),"
                         "(\"callheld\",(0-2)),(\"signal\",(0-5)),(\"roam\",(0,1)),(\"battchg\",(0-5))") + ok();
        if (c == "+CIND?") return reply("+CIND: 1,0,0,0,5,0,5") + ok();
        if (c.starts_with("+CMER=")) {
            // The service level connection is up once event reporting is on (we
            // don't do three-way calling, so no AT+CHLD=? follows).
            if (!slc_) { slc_ = true; say(Event::Connected, 1); }
            return ok();
        }
        if (c == "+CHLD=?") return reply("+CHLD: (0,1,2)") + ok();
        if (c.starts_with("+BVRA=")) {
            const auto on = number(c.substr(6));
            if (!on || *on > 1) return error();
            say(Event::VoiceRecognition, *on);
            return ok();
        }
        if (c.starts_with("+VGS=")) {
            if (auto g = number(c.substr(5))) say(Event::SpeakerGain, clampGain(*g));
            return ok();
        }
        if (c.starts_with("+VGM=")) {
            if (auto g = number(c.substr(5))) say(Event::MicGain, clampGain(*g));
            return ok();
        }
        if (c.starts_with("+CKPD=")) { say(Event::Button, 1); return ok(); }   // a headset-profile button
        // Battery: Apple's accessory report and HFP 1.7's indicator 2.
        if (c.starts_with("+IPHONEACCEV=")) {
            // count, then key/value pairs; key 1 is the battery, 0-9.
            std::vector<int> v;
            std::string_view rest = std::string_view(c).substr(13);
            while (!rest.empty()) {
                const size_t comma = rest.find(',');
                if (auto n = number(rest.substr(0, comma))) v.push_back(*n);
                else break;
                if (comma == std::string_view::npos) break;
                rest.remove_prefix(comma + 1);
            }
            for (size_t i = 1; i + 1 < v.size(); i += 2)
                if (v[i] == 1 && v[i + 1] <= 9) say(Event::Battery, (v[i + 1] + 1) * 10);
            return ok();
        }
        if (c.starts_with("+BIEV=")) {
            const std::string v = c.substr(6);
            const size_t comma = v.find(',');
            if (comma != std::string::npos) {
                const auto ind = number(std::string_view(v).substr(0, comma));
                const auto val = number(std::string_view(v).substr(comma + 1));
                if (ind && *ind == 2 && val && *val <= 100) say(Event::Battery, *val);
            }
            return ok();
        }
        if (c == "+BIND=?") return reply("+BIND: (2)") + ok();
        if (c == "+BIND?") return reply("+BIND: 2,1") + ok();
        if (c == "+COPS?") return reply("+COPS: 0,0,\"FreeBSD-X\"") + ok();
        if (c == "+CLCC" || c == "+BTRH?" || c == "+CNUM") return ok();
        // Asked for and harmless to accept: caller id, call waiting, echo cancelling
        // off, extended errors, which indicators to report, the codecs it has, Apple's
        // accessory hello (only OK: we don't say we're one), HF indicators it has,
        // operator format.
        static constexpr std::string_view kFine[] = {"+CLIP=", "+CCWA=", "+NREC=", "+CMEE=", "+BIA=", "+BAC=",
                                                     "+XAPL=", "+BIND=", "+COPS="};
        for (auto p : kFine)
            if (c.starts_with(p)) return ok();
        return error();
    }

    std::string buf_;
    std::vector<Event> events_;
    uint32_t hf_features_ = 0;
    bool slc_ = false;
};

// The RFCOMM channel in an SDP protocol descriptor list (as sdp_search gives it):
// UUID16 0x0003 (19 00 03), then the channel as a uint8 (08 nn); 0 if there's none.
// (It's often the list's very last bytes, as the QCY T13's is.)
inline int rfcommChannel(const uint8_t* buf, size_t len) {
    for (size_t i = 0; i + 5 <= len; ++i)
        if (buf[i] == 0x19 && buf[i + 1] == 0x00 && buf[i + 2] == 0x03 && buf[i + 3] == 0x08) return buf[i + 4];
    return 0;
}

}  // namespace fbx::xserver::hfp
