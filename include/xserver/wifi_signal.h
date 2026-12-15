#pragma once

// The Wi-Fi connection's signal, from what `ifconfig wlanN list sta` prints:
//
//   ADDR               AID CHAN RATE RSSI IDLE  TXSEQ  RXSEQ CAPS FLAG
//   00:11:22:33:44:55    2  149  54M 43.5    0   3559  33040 EP   AQU
//
// FreeBSD's RSSI is how far the signal is above the noise floor, in dB.

#include <sstream>
#include <string>

namespace fbx::xserver::wifi {

// About what net80211 reports as noise for nearly every card; `list sta` doesn't say.
inline constexpr float kNoiseFloorDbm = -96.0f;

// In dBm; 0 if unknown (not associated, or not in this form).
inline int signalDbm(const std::string& list_sta) noexcept {
    try {
        std::istringstream in(list_sta);
        std::string line, word;
        if (!std::getline(in, line)) return 0;
        int column = -1;
        std::istringstream head(line);
        for (int i = 0; head >> word; ++i)
            if (word == "RSSI") { column = i; break; }
        if (column < 0 || !std::getline(in, line)) return 0;
        std::istringstream row(line);
        for (int i = 0; i <= column; ++i)
            if (!(row >> word)) return 0;
        std::size_t used = 0;
        const float rssi = std::stof(word, &used);
        if (used != word.size() || !(rssi > 0.0f && rssi < 96.0f)) return 0;
        return static_cast<int>(kNoiseFloorDbm + rssi - 0.5f);   // rounded (it is below 0)
    } catch (...) { return 0; }
}

}  // namespace fbx::xserver::wifi
