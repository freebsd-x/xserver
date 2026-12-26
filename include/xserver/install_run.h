#pragma once

// Running the installer's plan (install_plan.h): the steps in order, how far it
// is for the page, and letting go of the disk when a step fails or somebody
// cancels. No system calls: xinstalld plugs in the real ones, the dry run and
// the tests their own.

#include "xserver/install_plan.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::install {

// The log's last lines, for the page: `most` of them, each cut to `bytes` (never inside a
// letter), with nothing in them that isn't text.
inline std::vector<std::string> lastLines(std::string_view log, size_t most, size_t bytes = 247) {
    std::vector<std::string> out;
    while (!log.empty() && out.size() < most) {
        if (log.back() == '\n') { log.remove_suffix(1); if (log.empty()) break; }
        const size_t nl = log.rfind('\n');
        const std::string_view l = nl == std::string_view::npos ? log : log.substr(nl + 1);
        log = nl == std::string_view::npos ? std::string_view{} : log.substr(0, nl + 1);
        size_t n = std::min(l.size(), bytes);
        while (n > 0 && n < l.size() && (static_cast<unsigned char>(l[n]) & 0xC0) == 0x80) --n;
        std::string s(l.substr(0, n));
        for (char& c : s) if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) c = ' ';
        out.push_back(std::move(s));
    }
    std::ranges::reverse(out);
    return out;
}

// The answers as text, "name=value" a line, as the app sends them. An unknown or
// repeated name, or a bad number, is refused: nothing is guessed on the way to a disk.
inline std::optional<Answers> readAnswers(std::string_view text, std::string& wrong) {
    Answers a;
    std::vector<std::string> seen;
    const auto number = [](std::string_view v, uint64_t& to) {
        const auto r = std::from_chars(v.data(), v.data() + v.size(), to);
        return r.ec == std::errc{} && r.ptr == v.data() + v.size();
    };
    // No answer has a control character in it; a line end starts the next.
    if (std::ranges::any_of(text, [](char c) { return (static_cast<unsigned char>(c) < 0x20 && c != '\n') || c == 0x7f; })) {
        wrong = "?";
        return std::nullopt;
    }
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view l = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        if (l.empty()) continue;
        const size_t eq = l.find('=');
        const std::string name(l.substr(0, eq));
        if (eq == std::string_view::npos) { wrong = "?"; return std::nullopt; }      // (never what the line says)
        if (std::ranges::find(seen, name) != seen.end()) { wrong = name; return std::nullopt; }
        seen.push_back(name);
        const std::string_view v = l.substr(eq + 1);
        bool ok = true;
        if (name == "disk") a.disk = v;
        else if (name == "disk_bytes") ok = number(v, a.disk_bytes);
        else if (name == "disk_model") a.disk_model = v;
        else if (name == "disk_serial") a.disk_serial = v;
        else if (name == "login") a.login = v;
        else if (name == "full_name") a.full_name = v;
        else if (name == "password_hash") a.password_hash = v;
        else if (name == "disk_password") a.disk_password = v;
        else if (name == "root_password") { ok = v == "0" || v == "1"; a.root_password = v == "1"; }
        else if (name == "hostname") a.hostname = v;
        else if (name == "keyboard") a.keyboard = v;
        else if (name == "locale") a.locale = v;
        else if (name == "timezone") a.timezone = v;
        else if (name == "clock_local") { ok = v == "0" || v == "1"; a.clock_local = v == "1"; }
        else ok = false;                 // (memory, drivers, packages, recovery: the helper's own to say)
        if (!ok) { wrong = name; return std::nullopt; }
    }
    return a;
}

// "[12/345] Extracting …", as pkg says, maybe after another word in brackets: how
// much of its work is done, 0 to 1.
inline std::optional<double> pkgProgress(std::string_view line) {
    for (size_t open = line.find('['); open != std::string_view::npos; open = line.find('[', open + 1)) {
        const size_t close = line.find(']', open);
        if (close == std::string_view::npos) break;
        const char* const end = line.data() + close;
        unsigned n = 0, of = 0;
        const auto a = std::from_chars(line.data() + open + 1, end, n);
        if (a.ec != std::errc{} || a.ptr == end || *a.ptr != '/') continue;
        const auto b = std::from_chars(a.ptr + 1, end, of);
        if (b.ec != std::errc{} || b.ptr != end || of == 0 || n > of) continue;
        return static_cast<double>(n) / of;
    }
    return std::nullopt;
}

struct Status {
    enum class State : uint8_t { Running, Done, Failed, Cancelled };
    State state = State::Running;
    int percent = 0;
    std::string say;                    // what it's doing, or did when it stopped
    std::string error;                  // Failed: in words, one line

    std::string text() const {
        static constexpr const char* names[] = {"running", "done", "failed", "cancelled"};
        return std::string("state=") + names[static_cast<int>(state)] + "\npercent=" + std::to_string(percent) +
               "\nsay=" + say + "\nerror=" + error + "\n";
    }
};

// Status::text again, and the process that wrote it (0: it didn't say).
struct Report { Status status; long pid = 0; };
inline std::optional<Report> readStatus(std::string_view text) {
    Report r;
    bool state = false;
    while (!text.empty()) {
        const size_t nl = std::min(text.find('\n'), text.size());
        const std::string_view l = text.substr(0, nl);
        text.remove_prefix(std::min(nl + 1, text.size()));
        const size_t eq = l.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view name = l.substr(0, eq), v = l.substr(eq + 1);
        if (name == "state") {
            state = true;
            if (v == "running") r.status.state = Status::State::Running;
            else if (v == "done") r.status.state = Status::State::Done;
            else if (v == "failed") r.status.state = Status::State::Failed;
            else if (v == "cancelled") r.status.state = Status::State::Cancelled;
            else return std::nullopt;
        }
        else if (name == "percent") { int n = 0; std::from_chars(v.data(), v.data() + v.size(), n); r.status.percent = std::clamp(n, 0, 100); }
        else if (name == "say") r.status.say = v;
        else if (name == "error") r.status.error = v;
        else if (name == "pid") std::from_chars(v.data(), v.data() + v.size(), r.pid);
    }
    if (!state) return std::nullopt;
    return r;
}

// What "xinstalld disks" prints: "live<tab>1" and "bios<tab>0" first, then a disk a line.
struct FoundDisk { std::string name, why_not, model, serial; uint64_t bytes = 0; };
struct DiskList { bool live = false, bios = false; std::vector<FoundDisk> disks; };
inline DiskList readDisks(std::string_view text) {
    DiskList out;
    while (!text.empty()) {
        const size_t nl = std::min(text.find('\n'), text.size());
        std::string_view l = text.substr(0, nl);
        text.remove_prefix(std::min(nl + 1, text.size()));
        std::array<std::string_view, 5> f{};
        for (auto& w : f) { const size_t t = std::min(l.find('\t'), l.size()); w = l.substr(0, t); l.remove_prefix(std::min(t + 1, l.size())); }
        if (f[0] == "live") { out.live = f[1] == "1"; continue; }
        if (f[0] == "bios") { out.bios = f[1] == "1"; continue; }
        FoundDisk d{std::string(f[0]), std::string(f[2]), std::string(f[3]), std::string(f[4]), 0};
        const auto r = std::from_chars(f[1].data(), f[1].data() + f[1].size(), d.bytes);
        if (goodDiskName(d.name) && r.ec == std::errc{} && r.ptr == f[1].data() + f[1].size()) out.disks.push_back(std::move(d));
    }
    return out;
}

// Would xinstalld take these answers, for some disk? What only the live stick can say
// (which disks there are, the packages) it asks itself. The root broker's gate (priv_ops.h).
inline bool answersFit(std::string_view text) {
    std::string wrong;
    auto a = readAnswers(text, wrong);
    if (!a) return false;
    a->packages = "/";
    return problems(*a, {Disk{a->disk, a->disk_model, a->disk_bytes, false, false, false, a->disk_serial}}).empty();
}

class RunOps {
public:
    virtual ~RunOps() = default;
    // The command's exit status (0: it worked), or -1; each line it prints goes to `line`.
    virtual int run(const std::vector<std::string>& argv, const std::string& input,
                    const std::function<void(std::string_view)>& line) = 0;
    virtual bool write(const std::string& path, const std::string& text) = 0;
    virtual void publish(const Status& s) = 0;
    virtual void log(const std::string& line) = 0;
    virtual bool cancelled() = 0;
};

// The packages take nearly all the time: the bar gives them 8 to 92.
inline int percentAt(const std::vector<Step>& steps, size_t i, double part) {
    size_t big = steps.size();
    for (size_t k = 0; k < steps.size(); ++k)
        if (std::ranges::find(steps[k].argv, "install") != steps[k].argv.end()) big = k;
    if (big == steps.size()) return static_cast<int>(100 * (static_cast<double>(i) + part) / static_cast<double>(steps.size()));
    if (i < big) return static_cast<int>(8 * i / big);
    if (i == big) return 8 + static_cast<int>(84 * part);
    return 92 + static_cast<int>(8 * (i - big - 1) / (steps.size() - big));
}

// `let_go`: run after a step that failed, or a cancel (each may fail).
inline Status execute(const std::vector<Step>& steps, RunOps& ops, const std::vector<std::vector<std::string>>& let_go = letGo()) {
    Status st;
    const auto stop = [&](Status::State state, std::string error) {
        // The disk let go of, so it can be tried again (each fails if it hadn't got that far).
        ops.log("-- letting go of the disk");
        for (const auto& argv : let_go) {
            std::string cmd = "$";
            for (const auto& w : argv) cmd += " " + w;
            ops.log(cmd);
            (void)ops.run(argv, {}, [&](std::string_view l) { ops.log("   " + std::string(l)); });
        }
        st.state = state;
        st.error = std::move(error);
        ops.log(state == Status::State::Failed ? "FAILED: " + st.error : "cancelled");
        ops.publish(st);
        return st;
    };
    for (size_t i = 0; i < steps.size(); ++i) {
        if (ops.cancelled()) return stop(Status::State::Cancelled, {});
        const Step& s = steps[i];
        st.say = s.say;
        st.percent = std::max(st.percent, percentAt(steps, i, 0));
        ops.publish(st);
        if (s.kind == Step::Kind::Write) {
            ops.log("write " + s.path);
            if (!ops.write(s.path, s.text)) return stop(Status::State::Failed, "Could not write " + s.path);
            continue;
        }
        std::string cmd, last;
        for (const auto& w : s.argv) cmd += (cmd.empty() ? "" : " ") + w;
        ops.log("$ " + cmd);
        const int rc = ops.run(s.argv, s.input, [&](std::string_view l) {
            if (l.empty()) return;
            last = l.substr(0, 200);
            ops.log("   " + std::string(l));
            if (const auto p = pkgProgress(l)) {
                const int now = percentAt(steps, i, *p);
                if (now > st.percent) { st.percent = now; ops.publish(st); }
            }
        });
        if (ops.cancelled()) return stop(Status::State::Cancelled, {});
        if (rc == 0) continue;
        ops.log("   (exit " + std::to_string(rc) + (s.may_fail ? ", which is fine here)" : ")"));
        if (!s.may_fail) return stop(Status::State::Failed, last.empty() ? s.argv[0] + " did not work" : last);
    }
    st.state = Status::State::Done;
    st.percent = 100;
    ops.log("done");
    ops.publish(st);
    return st;
}

} // namespace fbx::xserver::install
