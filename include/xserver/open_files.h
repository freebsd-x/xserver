#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fbx::xserver {

// Which files each running program has open, and which of them the person opened in that app
// (or gave it): only those are kept. No clock, socket or disk of its own (open_files_service.h).
class OpenFiles {
public:
    using Clock = std::chrono::steady_clock;
    // How long a program that has ended still counts: at the end of a session they go one
    // after another, and what they had open is what's wanted the next time.
    static constexpr auto kStill = std::chrono::seconds(20);
    static constexpr size_t kMostGiven = 500, kMostFiles = 40;

    struct Program {
        std::string app;
        std::vector<std::string> files;
        bool operator==(const Program&) const = default;
    };

    // A path that means one place, and that the list can hold.
    [[nodiscard]] static bool sound(std::string_view path) {
        if (path.empty() || path[0] != '/' || path.size() >= 1024) return false;
        if (std::ranges::any_of(path, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; })) return false;
        return std::filesystem::path(path).lexically_normal().native() == path;      // (as text: paths compare by their parts)
    }

    // The person opened `path` in `app`. `beside`: started with it, so it had the folder too.
    void given(const std::string& app, const std::string& path, bool beside = false) {
        if (app.empty() || !sound(path)) return;
        auto& all = given_[app];
        std::erase_if(all, [&](const Given& g) { return g.path == path && (beside || !g.beside); });
        all.push_back({path, beside});
        if (all.size() > kMostGiven) all.pop_front();
    }

    // What an app may have beyond that: anywhere (Files, which shows every folder), the
    // pictures beside one it was started with (Image Viewer), and what's in a folder the
    // person let it read.
    struct May {
        bool anywhere = false, beside = false;
        std::string folder;
    };

    // The program `who` has these open now, and no others.
    void now(uint64_t who, const std::string& app, const std::vector<std::string>& files, const May& may) {
        Running& r = running_[who];
        r.program = {app, {}};
        r.ended = {};
        for (const auto& f : files)
            if (r.program.files.size() < kMostFiles && sound(f) && allowed(app, f, may)) r.program.files.push_back(f);
    }

    void ended(uint64_t who, Clock::time_point at) {
        if (const auto it = running_.find(who); it != running_.end() && it->second.ended == Clock::time_point{}) it->second.ended = at;
    }
    // Those that ended a while ago are forgotten.
    void second(Clock::time_point at) {
        std::erase_if(running_, [&](const auto& r) { return r.second.ended != Clock::time_point{} && at - r.second.ended >= kStill; });
    }

    // The last session's, until they've been asked for.
    void begin(const std::string& text) { last_ = read(text); }
    [[nodiscard]] std::vector<Program> last() { return std::exchange(last_, {}); }

    // What's kept: a line for each program with something open.
    [[nodiscard]] std::string text() const {
        std::vector<Program> all = last_;
        for (const auto& [who, r] : running_) if (!r.program.files.empty()) all.push_back(r.program);
        return write(all);
    }
    [[nodiscard]] static std::string write(const std::vector<Program>& all) {
        std::string s;
        for (const auto& p : all) {
            s += p.app;
            for (const auto& f : p.files) s += '\t' + f;
            s += '\n';
        }
        return s;
    }
    [[nodiscard]] static std::vector<Program> read(std::string_view text) {
        std::vector<Program> all;
        for (const auto line : cut(text, '\n')) {
            const auto parts = cut(line, '\t');
            if (parts.size() < 2 || parts[0].empty()) continue;
            Program p{std::string(parts[0]), {}};
            for (size_t i = 1; i < parts.size() && p.files.size() < kMostFiles; ++i) if (sound(parts[i])) p.files.emplace_back(parts[i]);
            if (!p.files.empty()) all.push_back(std::move(p));
        }
        return all;
    }
    [[nodiscard]] static std::vector<std::string_view> cut(std::string_view s, char at) {
        std::vector<std::string_view> parts;
        while (!s.empty()) {
            const size_t end = std::min(s.find(at), s.size());
            parts.push_back(s.substr(0, end));
            s.remove_prefix(std::min(end + 1, s.size()));
        }
        return parts;
    }

private:
    struct Given { std::string path; bool beside; };
    struct Running { Program program; Clock::time_point ended{}; };

    [[nodiscard]] static std::string_view folderOf(std::string_view path) { return path.substr(0, path.rfind('/')); }
    [[nodiscard]] bool allowed(const std::string& app, const std::string& path, const May& may) const {
        if (may.anywhere) return true;
        if (!may.folder.empty() && path.starts_with(may.folder + "/")) return true;
        const auto it = given_.find(app);
        return it != given_.end() && std::ranges::any_of(it->second, [&](const Given& g) {
            return g.path == path || (may.beside && g.beside && folderOf(g.path) == folderOf(path));
        });
    }

    std::map<std::string, std::deque<Given>> given_;   // by the app's identifier
    std::map<uint64_t, Running> running_;              // in the order they started
    std::vector<Program> last_;
};

}  // namespace fbx::xserver
