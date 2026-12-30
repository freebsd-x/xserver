#include "xserver/weather_reports.h"
#include "xserver/url_encode.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <vector>

namespace fbx::xserver {

namespace fs = std::filesystem;

namespace {
constexpr size_t kMostPlaces = 16, kMostBytes = 1u << 20;

// "<when> <place>\n" and the report. Another place under the same number isn't this one.
WeatherReports::Report read(const std::string& path, const std::string& city) {
    std::ifstream in(path, std::ios::binary);
    std::string first;
    if (!in || !std::getline(in, first)) return {};
    char* end = nullptr;
    const long long when = std::strtoll(first.c_str(), &end, 10);
    if (*end != ' ' || end + 1 != city) return {};
    std::stringstream s;
    s << in.rdbuf();
    return {s.str(), when, false};
}
}  // namespace

std::string WeatherReports::place(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size() && out.size() < 90;) {
        const auto c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
        bool good = n > 1 ? i + n <= s.size() : n == 1 && (std::isalnum(c) || c == ' ' || c == ',' || c == '-' || c == '.' || c == '\'');
        for (size_t k = 1; good && k < n; ++k) good = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (good) out += s.substr(i, n);
        i += good ? n : 1;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    const size_t from = out.find_first_not_of(" .");      // (wttr.in has pages that start with a dot)
    out = from == std::string::npos ? "" : out.substr(from);
    return out.empty() ? "auto" : out;
}

std::string WeatherReports::fileOf(const std::string& city) const {
    uint64_t h = 1469598103934665603ull;
    for (const char c : city) h = (h ^ static_cast<unsigned char>(c)) * 1099511628211ull;
    char name[24];
    std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(h));
    return folder_ + "/" + name;
}

void WeatherReports::keepFew() const {
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> all;
    for (const auto& e : fs::directory_iterator(folder_, ec)) all.emplace_back(e.last_write_time(ec), e.path());
    if (all.size() <= kMostPlaces) return;
    std::sort(all.begin(), all.end());
    for (size_t i = 0; i + kMostPlaces < all.size(); ++i) fs::remove(all[i].second, ec);
}

WeatherReports::Report WeatherReports::get(const std::string& wanted, int64_t now, int64_t max_age) {
    const std::string city = place(wanted), path = fileOf(city);
    std::unique_lock lk(mu_);
    uint64_t waited = 0;                                  // the one of this place waited for
    Report kept;
    for (;;) {
        kept = read(path, city);
        if (!kept.json.empty() && kept.when <= now && now - kept.when < max_age) return kept;
        const auto it = going_.find(city);
        if (it == going_.end()) {
            if (const auto f = failed_.find(city); waited && f != failed_.end() && f->second == waited) { kept.tried = true; return kept; }
            if (going_.size() < kAtOnce) break;
        } else {
            waited = it->second;
        }
        done_.wait(lk);
    }
    const uint64_t mine = going_[city] = ++count_;
    failed_.erase(city);
    lk.unlock();
    // (wttr.in guesses the place itself when none is named.)
    std::string body;
    try {
        if (fetch_) body = fetch_("https://wttr.in/" + (city == "auto" ? std::string{} : urlEncodeQuery(city)) + "?format=j1");
    } catch (...) { body.clear(); }                       // (whatever happens, the next one isn't kept waiting)
    lk.lock();
    going_.erase(city);
    done_.notify_all();                                   // (they look once this lock is let go)
    if (body.size() > kMostBytes || body.find("\"current_condition\"") == std::string::npos) {
        if (failed_.size() >= 64) failed_.clear();
        failed_[city] = mine;
        kept.tried = true;
        return kept;
    }
    std::error_code ec;
    fs::create_directories(folder_, ec);
    const std::string part = path + ".new";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out << now << ' ' << city << '\n' << body;
        out.close();
        if (!out) fs::remove(part, ec);
        else fs::rename(part, path, ec);
    }
    keepFew();
    return {std::move(body), now, false};
}

}  // namespace fbx::xserver
