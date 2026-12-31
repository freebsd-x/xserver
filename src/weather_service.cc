// weather_service.cc — com.freebsdx.Weather
//
// Fetches weather from wttr.in (free JSON API, no key) through
// xfetch every 30 minutes (sooner after a
// time without an answer).  Parses temp/condition/wind/humidity
// and the 3-day forecast from the JSON response.

#include "xserver/aside.h"
#include "xserver/fetch_broker.h"
#include "shared/app_data.h"
#include "shared/personal_data.h"
#include "xserver/weather_service.h"
#include "xserver/weather_parse.h"
#include "xserver/weather_reports.h"
#include "xserver/gps_service.h"
#include "xserver/location_service.h"
#include "xserver/safe_store.h"

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }
using fbx::xserver::BroadcastXBusMessage;

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cctype>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace fbx {

using namespace shared;

std::mutex                          WeatherService::mutex_;
WeatherCondition                    WeatherService::current_{};
std::vector<WeatherForecastDay>     WeatherService::forecast_;
std::string                         WeatherService::city_     = "auto";
std::string                         WeatherService::config_path_;

// ── JSON field extraction ─────────────────────────────────────────────────────
// Minimal key:"value" scanner — sufficient for wttr.in's flat fields.

static std::string jsonStr(const std::string& json, const std::string& key) noexcept {
    std::string needle = "\"" + key + "\"";
    auto pos = json.find(needle);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos);
    if (pos == std::string::npos) return {};
    size_t start = pos + 1;
    size_t end   = json.find('"', start);
    if (end == std::string::npos) return {};
    return json.substr(start, end - start);
}

static int jsonInt(const std::string& json, const std::string& key) noexcept {
    auto v = jsonStr(json, key);
    if (v.empty()) return 0;
    try { return std::stoi(v); } catch (...) { return 0; }
}

static std::atomic<bool> g_offline{false};

// "auto" (Here) as asked of wttr.in: the position the GPS service has (a receiver's, or the one the
// person set), to about a kilometre, if location is on; else "auto", which wttr.in guesses from
// the connection's address (a provider's, often another town's). Other places as they are.
static std::string here(const std::string& city) {
    if (city != "auto" || !xserver::LocationService::isEnabled()) return city;
    const auto f = xserver::GpsService::currentFix();
    if (!f.valid) return city;
    char at[48];
    std::snprintf(at, sizeof at, "%.2f,%.2f", f.lat, f.lon);
    return at;
}
// Another place was chosen: its weather is asked for now, not when the last one's was due.
static uint32_t g_places = 0;                                                  // (under mutex_)
static auto& g_chosen = *new std::condition_variable;                          // (never ends: its thread doesn't)

static void broadcastWeather(const WeatherCondition& now) noexcept {
    XBusMessage out{};
    std::strncpy(out.service_name_, "com.freebsdx.Weather", sizeof(out.service_name_) - 1);
    out.opcode_ = static_cast<uint32_t>(WeatherOpcode::WeatherChanged);
    std::memcpy(out.payload_, &now, sizeof(now));
    BroadcastXBusMessage(out);
}

// Through xfetch (fetch_policy.h allows the compositor wttr.in): no network in the
// compositor itself.
static xserver::WeatherReports& reports() {
    static xserver::WeatherReports r(fbx::shared::appdata::cache("com.freebsdx.weather", "reports"), [](const std::string& url) {
        if (g_offline) return std::string{};   // (what's on the disk, if anything)
        auto f = xserver::FetchBroker::fetchBlocking(url, std::chrono::seconds(30));
        return f.ok() ? std::move(f.body) : std::string{};
    });
    return r;
}

// ── Fetch and parse ───────────────────────────────────────────────────────────

void WeatherService::offline() noexcept { g_offline = true; }

bool WeatherService::fetchAndStore() noexcept {
    std::string city;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        city = city_;
    }

    // (From a few minutes ago, if the Weather app has just asked; from the disk, if
    // there's no connection.)
    const auto got = reports().get(here(city), std::time(nullptr), 10 * 60);
    const std::string& json = got.json;

    // (An old one kept on the disk is shown all the same, and asked for again soon.)
    const bool fresh = !got.tried;
    if (json.empty() || json.find("current_condition") == std::string::npos) {
        std::cerr << "[WeatherService] empty or invalid response\n";
        return false;
    }

    // ── Current conditions ────────────────────────────────────────────────────
    WeatherCondition cond{};

    const xserver::wttr::Report report = xserver::wttr::parse(json);
    std::string area = report.area;
    if (area.empty()) area = city == "auto" ? "Unknown" : city;
    shared::personal::put(cond.city_, area);

    const std::string& desc = report.desc;
    shared::personal::put(cond.condition_, desc);
    std::strncpy(cond.icon_,      xserver::wttr::iconFor(desc), sizeof(cond.icon_)      - 1);
    std::strncpy(cond.wind_dir_,  jsonStr(json, "winddir16Point").c_str(),
                 sizeof(cond.wind_dir_) - 1);

    cond.temp_c_   = jsonInt(json, "temp_C");
    cond.temp_f_   = jsonInt(json, "temp_F");
    cond.feels_c_  = jsonInt(json, "FeelsLikeC");
    cond.humidity_ = static_cast<uint32_t>(jsonInt(json, "humidity"));
    cond.wind_kph_ = static_cast<uint32_t>(jsonInt(json, "windspeedKmph"));
    cond.uv_index_ = static_cast<uint32_t>(jsonInt(json, "uvIndex"));

    // ── 3-day forecast ────────────────────────────────────────────────────────
    std::vector<WeatherForecastDay> forecast;
    for (const auto& day : report.days) {
        if (forecast.size() == 3) break;
        WeatherForecastDay fd{};
        std::strncpy(fd.date_,      day.date.c_str(),         sizeof(fd.date_)      - 1);
        shared::personal::put(fd.condition_, day.desc);
        std::strncpy(fd.icon_,      xserver::wttr::iconFor(day.desc), sizeof(fd.icon_)      - 1);
        try { fd.max_c_ = day.max_c.empty() ? 0 : std::stoi(day.max_c); } catch(...) {}
        try { fd.min_c_ = day.min_c.empty() ? 0 : std::stoi(day.min_c); } catch(...) {}
        try { fd.max_f_ = day.max_f.empty() ? 0 : std::stoi(day.max_f); } catch(...) {}
        try { fd.min_f_ = day.min_f.empty() ? 0 : std::stoi(day.min_f); } catch(...) {}
        forecast.push_back(fd);
    }

    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (city_ != city) return true;   // (another place was chosen meanwhile: its own answer is on its way)
        current_  = cond;
        forecast_ = forecast;
    }

    broadcastWeather(cond);

    std::cout << "[WeatherService] " << area << ": "
              << cond.temp_c_ << "°C " << desc << "\n";
    return fresh;
}

void WeatherService::backgroundThread() noexcept {
    // First fetch after a short delay (let the server finish init), or once a place is chosen.
    {
        std::unique_lock<std::mutex> lk(mutex_);
        (void)g_chosen.wait_for(lk, std::chrono::seconds(5), [] { return g_places != 0; });
    }
    for (int failed = 0;;) {
        uint32_t place;
        { std::lock_guard<std::mutex> lk(mutex_); place = g_places; }
        bool ok = false;
        try { ok = fetchAndStore(); } catch (...) { std::cerr << "[WeatherService] the fetch threw, will retry\n"; }
        failed = ok ? 0 : failed + 1;
        std::unique_lock<std::mutex> lk(mutex_);
        if (g_chosen.wait_for(lk, std::chrono::seconds(g_offline ? 30 * 60 : xserver::wttr::secondsToNext(failed)), [&] { return g_places != place; })) failed = 0;
    }
}

// ── Public API ────────────────────────────────────────────────────────────────

void WeatherService::init() noexcept {
    const char* home = getenv("HOME");
    (void)home;
    config_path_ = fbx::shared::appdata::data("com.freebsdx.weather", "places");

    // Load saved city
    std::ifstream ifs(config_path_);
    if (ifs) {
        std::getline(ifs, city_);
        city_ = xserver::WeatherReports::place(city_);
    }
    if (city_.empty()) city_ = "auto";

    std::cout << "[WeatherService] init (city=" << city_ << ")\n";

    xserver::GpsService::onMoved(&WeatherService::hereMoved);   // (Here set or forgotten: asked again)

    // Start background fetch thread
    xserver::aside([]() { WeatherService::backgroundThread(); });
}

void WeatherService::forget() noexcept { choose("auto"); }

void WeatherService::hereMoved() noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    if (city_ != "auto") return;
    ++g_places;                 // (the desktop's Here, asked for now)
    g_chosen.notify_all();
}

void WeatherService::choose(const std::string& city) noexcept {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const bool same = city_ == city;
        city_ = city;
        ++g_places;
        g_chosen.notify_all();
        if (same) return;
        // (With no connection, the last place's weather stayed, as if it were this one's.)
        current_ = {};
        forecast_.clear();
    }
    broadcastWeather({});
}

void WeatherService::handleMessage(const XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    auto op = static_cast<WeatherOpcode>(msg.opcode_);

    if (op == WeatherOpcode::GetCurrent) {
        std::lock_guard<std::mutex> lk(mutex_);
        XBusMessage resp{};
        resp.transaction_id_ = msg.transaction_id_;
        std::strncpy(resp.service_name_, "com.freebsdx.Weather",
                     sizeof(resp.service_name_) - 1);
        resp.opcode_ = static_cast<uint32_t>(WeatherOpcode::WeatherChanged);
        std::memcpy(resp.payload_, &current_, sizeof(current_));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        return;
    }

    if (op == WeatherOpcode::GetForecast) {
        std::lock_guard<std::mutex> lk(mutex_);
        // One request, one reply: the page asked for (an empty request is page 0).
        uint32_t want = 0;
        std::memcpy(&want, msg.payload_, sizeof(want));
        uint32_t total = static_cast<uint32_t>(forecast_.size());
        WeatherForecastPage page{};
        page.page_  = want;
        page.total_ = total;
        if (want < total) {
            page.has_more_ = (want + 1 < total) ? 1 : 0;
            page.count_    = 1;
            page.day_      = forecast_[want];
        }
        XBusMessage resp{};
        resp.transaction_id_ = msg.transaction_id_;
        std::strncpy(resp.service_name_, "com.freebsdx.Weather",
                     sizeof(resp.service_name_) - 1);
        resp.opcode_ = static_cast<uint32_t>(WeatherOpcode::GetForecast);
        std::memcpy(resp.payload_, &page, sizeof(page));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&resp), sizeof(resp)});
        return;
    }

    if (op == WeatherOpcode::Report) {
        WeatherReportRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.city_[sizeof(req.city_) - 1] = '\0';
        std::string city = req.city_;
        if (city.empty()) { std::lock_guard<std::mutex> lk(mutex_); city = city_; }
        static std::atomic<int> waiting{0};
        if (waiting >= 24) {                             // (each holds a thread) Said, or it's waited for in vain.
            WeatherReportReply r{};
            r.old_ = 1;
            const std::string of = xserver::WeatherReports::place(city);
            std::memcpy(r.city_, of.data(), std::min(of.size(), sizeof(r.city_) - 1));
            XBusMessage out{};
            out.transaction_id_ = msg.transaction_id_;
            out.opcode_ = static_cast<uint32_t>(WeatherOpcode::Report);
            std::strncpy(out.service_name_, "com.freebsdx.Weather", sizeof(out.service_name_) - 1);
            std::memcpy(out.payload_, &r, sizeof(r));
            client->sendMessage({reinterpret_cast<const uint8_t*>(&out), sizeof(out)});
            return;
        }
        ++waiting;
        try {
            xserver::aside([client, city = xserver::WeatherReports::place(city), tid = msg.transaction_id_, fresh = req.fresh_ != 0] {
                xserver::UniqueFd fd;
                WeatherReportReply r{};
                try {
                    const auto got = reports().get(here(city), std::time(nullptr), fresh ? 60 : 30 * 60);
                    if (!got.json.empty()) {
                        fd = xserver::UniqueFd(::memfd_create("weather", MFD_CLOEXEC));
                        if (fd.isValid() && ::pwrite(fd.get(), got.json.data(), got.json.size(), 0) == static_cast<ssize_t>(got.json.size())) r.when_ = got.when;
                    }
                    r.old_ = got.tried ? 1 : 0;
                } catch (...) {}
                std::memcpy(r.city_, city.data(), std::min(city.size(), sizeof(r.city_) - 1));
                XBusMessage out{};
                out.transaction_id_ = tid;
                out.opcode_ = static_cast<uint32_t>(WeatherOpcode::Report);
                std::strncpy(out.service_name_, "com.freebsdx.Weather", sizeof(out.service_name_) - 1);
                std::memcpy(out.payload_, &r, sizeof(r));
                (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&out), sizeof(out)}, false, r.when_ ? fd.get() : -1);
                --waiting;
            });
        } catch (...) { --waiting; }
        return;
    }

    if (op == WeatherOpcode::SetLocation) {
        const auto* req = reinterpret_cast<const WeatherSetLocationRequest*>(msg.payload_);
        std::string new_city(req->city_,
            strnlen(req->city_, sizeof(req->city_)));
        new_city = xserver::WeatherReports::place(new_city);
        if (new_city.empty()) return;

        xserver::safestore::write(config_path_, new_city + "\n");
        choose(new_city);

        // Acknowledge
        WeatherStatusResponse resp{};
        resp.success_ = 1;
        std::strncpy(resp.message_, "Location updated", sizeof(resp.message_) - 1);
        XBusMessage out{};
        out.transaction_id_ = msg.transaction_id_;
        std::strncpy(out.service_name_, "com.freebsdx.Weather",
                     sizeof(out.service_name_) - 1);
        out.opcode_ = static_cast<uint32_t>(WeatherOpcode::SetLocation);
        std::memcpy(out.payload_, &resp, sizeof(resp));
        client->sendMessage({reinterpret_cast<const uint8_t*>(&out), sizeof(out)});
        return;
    }
}

} // namespace fbx
