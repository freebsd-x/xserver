#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <cctype>

#include "shared/protocol/audio.h"

// Pure parser for /dev/sndstat (Audio's output list, audio_service.cc). Lists
// play-capable pcm devices (output sinks); "default" marks the system's default one
// (hw.snd.default_unit). Dependency-free / unit-testable.
//
//   pcm0: <Realtek ALC294 (Analog 2.0+HP/4ch)> (play/rec) default
//   pcm1: <Intel Kaby Lake (HDMI/DP 8ch)> (play)
namespace fbx::xserver::audio {

struct AudioSink {
    std::string id;       // "pcm0"
    std::string name;     // "Realtek ALC294 (Analog 2.0+HP/4ch)"
    bool        active = false;
};

// Unit number from a "pcmN" id (N); UINT32_MAX if malformed.
inline uint32_t unitOfId(std::string_view id) {
    if (id.substr(0, 3) != "pcm") return UINT32_MAX;
    uint32_t v = 0; bool any = false;
    for (size_t i = 3; i < id.size() && id[i] >= '0' && id[i] <= '9'; ++i) {
        v = v * 10 + static_cast<uint32_t>(id[i] - '0'); any = true;
    }
    return any ? v : UINT32_MAX;
}

inline std::vector<AudioSink> parseSndstat(std::string_view out) {
    std::vector<AudioSink> v;
    size_t start = 0;
    while (true) {
        size_t nl = out.find('\n', start);
        std::string_view line = out.substr(start, (nl == std::string_view::npos ? out.size() : nl) - start);

        size_t i = 0;
        while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
        if (line.substr(i, 3) == "pcm") {
            size_t j = i + 3; uint32_t unit = 0; bool any = false;
            while (j < line.size() && std::isdigit(static_cast<unsigned char>(line[j]))) {
                unit = unit * 10 + static_cast<uint32_t>(line[j] - '0'); ++j; any = true;
            }
            if (any && j < line.size() && line[j] == ':') {
                // name = <...>; the device description may itself contain "(...)".
                size_t lt = line.find('<', j);
                size_t gt = (lt == std::string_view::npos) ? std::string_view::npos : line.find('>', lt);
                std::string name = (lt != std::string_view::npos && gt != std::string_view::npos && gt > lt)
                                       ? std::string(line.substr(lt + 1, gt - lt - 1)) : std::string{};
                // capability + flags live after the closing '>'.
                std::string_view tail = (gt != std::string_view::npos) ? line.substr(gt + 1) : std::string_view{};
                if (tail.find("play") != std::string_view::npos) {   // output sinks only
                    AudioSink s;
                    s.id     = "pcm" + std::to_string(unit);
                    s.name   = name;
                    s.active = (tail.find("default") != std::string_view::npos);
                    v.push_back(std::move(s));
                }
            }
        }
        if (nl == std::string_view::npos) break;
        start = nl + 1;
    }
    return v;
}

// What a person would call each one, and what kind of thing it is (its icon).
// FreeBSD's sound driver describes an output "<codec> (<where> <connector> <channels>)",
// e.g. "Cirrus Logic CS4206 (Internal Analog 4.0/2.0)": where is Internal, Front, Rear…
// (or left out), the connector Analog, Digital, HDMI or DisplayPort, and "+HP" in the
// channels says the speakers' output also feeds the headphone jack. A description
// without those (a USB device's own name) is kept as it is.
struct Named {
    std::string            name;
    shared::AudioDeviceKind kind = shared::AudioDeviceKind::Unknown;
};

inline Named describe(const std::string& desc) {
    using K = shared::AudioDeviceKind;
    const size_t open = desc.rfind('(');
    if (desc.empty() || desc.back() != ')' || open == std::string::npos || open + 2 >= desc.size())
        return {desc, K::Unknown};
    const std::string inner = desc.substr(open + 1, desc.size() - open - 2);
    std::vector<std::string> words;
    for (size_t k = 0; k < inner.size();) {
        size_t e = inner.find(' ', k);
        if (e == std::string::npos) e = inner.size();
        if (e > k) words.push_back(inner.substr(k, e - k));
        k = e + 1;
    }
    auto has = [&](std::string_view w) {
        for (const auto& x : words) if (x == w || x.rfind(std::string(w) + "/", 0) == 0) return true;
        return false;
    };
    if (has("HDMI"))                    return {"HDMI", K::Hdmi};
    if (has("DisplayPort") || has("DP")) return {"DisplayPort", K::Hdmi};
    if (has("Digital"))                 return {"Digital Out", K::Digital};
    if (!has("Analog"))                 return {inner, K::Unknown};
    const bool hp = inner.find("+HP") != std::string::npos;
    const std::string where = words.front() == "Analog" ? std::string{} : words.front();
    if (where == "Internal" || (where.empty() && hp))
        return {hp ? "Speakers / Headphones" : "Speakers", K::Speakers};
    if (where.empty() || where == "Front") return {"Headphones", K::Headphones};
    if (where == "Rear")                   return {"Line Out", K::LineOut};
    return {where + " Jack", K::LineOut};
}

// The volume of an output ("/dev/dsp1") is its own mixer's ("/dev/mixer1"): a TV's
// over HDMI isn't the laptop's. The system's default output, and others, the default mixer.
inline std::string mixerOf(const std::string& dsp) {
    constexpr std::string_view head = "/dev/dsp";
    if (!dsp.starts_with(head) || dsp.size() == head.size() || dsp.size() > head.size() + 3) return "/dev/mixer";
    for (size_t i = head.size(); i < dsp.size(); ++i)
        if (dsp[i] < '0' || dsp[i] > '9') return "/dev/mixer";
    return "/dev/mixer" + dsp.substr(head.size());
}

// Every output's, in order; two that would read the same are told apart by number
// ("Headphones", "Headphones 2"). With a monitor plugged in (its name, from its
// description) and one HDMI or DisplayPort output, that one's the monitor's: "LG TV SSCR2".
inline std::vector<Named> names(const std::vector<AudioSink>& sinks, const std::string& monitor = {}) {
    std::vector<Named> v;
    for (const auto& s : sinks) v.push_back(describe(s.name));
    if (!monitor.empty() && std::ranges::count(v, shared::AudioDeviceKind::Hdmi, &Named::kind) == 1)
        for (auto& n : v) if (n.kind == shared::AudioDeviceKind::Hdmi) n.name = monitor;
    const std::vector<Named> plain = v;
    for (size_t i = 0; i < v.size(); ++i) {
        int nth = 1;
        for (size_t j = 0; j < i; ++j) if (plain[j].name == plain[i].name) ++nth;
        if (nth > 1) v[i].name += " " + std::to_string(nth);
    }
    return v;
}

}  // namespace fbx::xserver::audio
