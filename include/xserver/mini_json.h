#pragma once

#include <cctype>
#include <string>
#include <unordered_map>
#include <vector>

// The minimal JSON scanning the compositor does on files it didn't write —
// app manifests and the downloaded package catalog (AppManager, MimeService).
// Flat "key":"value" lookups only, no nesting. Bounds-checked std::string
// scanning throughout, linear time in the input, never throws on malformed
// input (tests/unit/mini_json_fuzz_test.cc runs it on mutated/hostile input
// under ASan+UBSan).
namespace fbx::xserver::mini_json {

// Where the string opened by the quote at `quote` closes, or npos. (A \" is part of it.)
inline size_t closing(const std::string& json, size_t quote) {
    for (size_t i = quote + 1; (i = json.find_first_of("\"\\", i)) != std::string::npos; i += 2)
        if (json[i] == '"') return i;
    return std::string::npos;
}

// The first of `wanted` at or after `from` that isn't within a string, or npos.
inline size_t outside(const std::string& json, const char* wanted, size_t from) {
    const std::string stops = std::string("\"") + wanted;
    for (size_t i = from; (i = json.find_first_of(stops, i)) != std::string::npos; ++i) {
        if (json[i] != '"') return i;
        if ((i = closing(json, i)) == std::string::npos) break;
    }
    return std::string::npos;
}

// What the string between the quotes at `open` and `close` says: \" is ", \n a new line,
// \u00e9 a letter. (One that isn't as it should be is left out; so is a zero, that would end the text.)
inline std::string text(const std::string& json, size_t open, size_t close) {
    std::string out;
    const auto four = [&](size_t at) -> long {
        if (at + 4 > close) return -1;
        long v = 0;
        for (size_t i = at; i < at + 4; ++i) {
            const char c = json[i];
            const int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
            if (d < 0) return -1;
            v = v * 16 + d;
        }
        return v;
    };
    for (size_t i = open + 1; i < close; ++i) {
        if (json[i] != '\\') { out += json[i]; continue; }
        if (++i >= close) break;
        switch (json[i]) {
        case 'n': out += '\n'; break;
        case 't': out += '\t'; break;
        case 'r': case 'b': case 'f': break;
        case 'u': {
            long v = four(i + 1);
            if (v < 0) break;
            i += 4;
            if (v >= 0xD800 && v < 0xDC00 && i + 2 < close && json[i + 1] == '\\' && json[i + 2] == 'u') {   // (two make one sign)
                const long low = four(i + 3);
                if (low >= 0xDC00 && low < 0xE000) { v = 0x10000 + ((v - 0xD800) << 10) + (low - 0xDC00); i += 6; }
            }
            if (v == 0 || (v >= 0xD800 && v < 0xE000)) break;
            const auto put = [&](long b) { out += static_cast<char>(b); };
            if (v < 0x80) put(v);
            else if (v < 0x800) { put(0xC0 | (v >> 6)); put(0x80 | (v & 63)); }
            else if (v < 0x10000) { put(0xE0 | (v >> 12)); put(0x80 | ((v >> 6) & 63)); put(0x80 | (v & 63)); }
            else { put(0xF0 | (v >> 18)); put(0x80 | ((v >> 12) & 63)); put(0x80 | ((v >> 6) & 63)); put(0x80 | (v & 63)); }
            break;
        }
        default: out += json[i];                                   // \" \\ \/
        }
    }
    return out;
}

// The first "key":"string" value, or "".
inline std::string value(const std::string& json, const std::string& key) {
    const std::string k = "\"" + key + "\":";
    size_t pos = json.find(k);
    if (pos == std::string::npos) return "";
    size_t s = json.find('"', pos + k.size());
    if (s == std::string::npos) return "";
    size_t e = closing(json, s);
    if (e == std::string::npos) return "";
    return text(json, s, e);
}

// The strings of the first "key": [ "a", "b" ] array.
inline std::vector<std::string> array(const std::string& json, const std::string& key) {
    std::vector<std::string> result;
    const std::string k = "\"" + key + "\"";
    size_t pos = json.find(k);
    if (pos == std::string::npos) return result;
    size_t bracket = json.find('[', pos + k.size());
    if (bracket == std::string::npos) return result;
    const size_t end = outside(json, "]", bracket + 1);
    if (end == std::string::npos) return result;
    size_t i = bracket + 1;
    while (i < end) {
        size_t q1 = json.find('"', i);
        if (q1 == std::string::npos || q1 >= end) break;
        size_t q2 = closing(json, q1);
        if (q2 == std::string::npos || q2 >= end) break;
        result.push_back(text(json, q1, q2));
        i = q2 + 1;
    }
    return result;
}

// The flat objects of the first "key": [ {...}, {...} ] array, as key→value
// maps (string values unquoted, others as written, trimmed). Read once from
// one end to the other, whatever is in it: a catalog is downloaded.
inline std::vector<std::unordered_map<std::string, std::string>>
objectArray(const std::string& json, const std::string& array_key) {
    std::vector<std::unordered_map<std::string, std::string>> result;
    const std::string k = "\"" + array_key + "\"";
    size_t pos = json.find(k);
    if (pos == std::string::npos) return result;
    size_t bracket = json.find('[', pos + k.size());
    if (bracket == std::string::npos) return result;

    // (Not past the entry's end: with thousands of empty ones, each would be a search of the whole.)
    const auto within = [&](char c, size_t from, size_t end) { while (from < end && json[from] != c) ++from; return from; };
    size_t i = bracket + 1;
    while (i < json.size()) {
        const size_t obj_start = outside(json, "{]", i);
        if (obj_start == std::string::npos || json[obj_start] == ']') break;
        const size_t obj_end = outside(json, "}", obj_start + 1);
        if (obj_end == std::string::npos) break;

        std::unordered_map<std::string, std::string> entry;
        size_t j = obj_start + 1;
        while (j < obj_end) {
            const size_t kq1 = within('"', j, obj_end);
            if (kq1 == obj_end) break;
            size_t kq2 = closing(json, kq1);
            if (kq2 == std::string::npos || kq2 >= obj_end) break;
            std::string key = text(json, kq1, kq2);
            const size_t colon = within(':', kq2 + 1, obj_end);
            if (colon == obj_end) break;
            size_t vstart = colon + 1;
            while (vstart < obj_end && std::isspace(static_cast<unsigned char>(json[vstart]))) ++vstart;
            std::string val;
            if (vstart < obj_end && json[vstart] == '"') {
                size_t vq2 = closing(json, vstart);
                if (vq2 == std::string::npos || vq2 >= obj_end) break;
                val = text(json, vstart, vq2);
                j = vq2 + 1;
            } else {
                size_t vend = json.find_first_of(",}", vstart);
                if (vend == std::string::npos || vend > obj_end) vend = obj_end;
                val = json.substr(vstart, vend - vstart);
                while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();
                j = vend + 1;
            }
            entry[std::move(key)] = std::move(val);
        }
        if (!entry.empty()) result.push_back(std::move(entry));
        i = obj_end + 1;
    }
    return result;
}

}  // namespace fbx::xserver::mini_json
