#pragma once
// wttr.in's reports, the last one of each place kept on disk (the Weather cache folder): what's
// shown with no connection, and without asking twice within half an hour.

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>

namespace fbx::xserver {

class WeatherReports {
public:
    // The body, or "" if it didn't come.
    using Fetch = std::function<std::string(const std::string& url)>;
    struct Report {
        std::string json;          // "": there's none
        int64_t     when = 0;      // when it was fetched
        bool        tried = false; // a newer one was asked for, and didn't come
    };

    WeatherReports(std::string folder, Fetch fetch) : folder_(std::move(folder)), fetch_(std::move(fetch)) {}

    // May take as long as fetching does. No older than `max_age` seconds, if one can be had.
    Report get(const std::string& city, int64_t now, int64_t max_age);

    // A place's name as it may be asked for: letters of any script, digits, " ,-.'"; "auto"
    // (where this computer seems to be) if nothing's left.
    static std::string place(const std::string& s);

private:
    [[nodiscard]] std::string fileOf(const std::string& city) const;
    void keepFew() const;

    std::mutex  mu_;               // one at a time: the second finds the first one's
    std::string folder_;
    Fetch       fetch_;
};

}  // namespace fbx::xserver
