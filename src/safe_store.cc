#include "xserver/aside.h"
#include "xserver/safe_store.h"
#include "shared/app_data.h"
#include "xserver/user_files.h"
#include "shared/logger.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>

namespace fbx::xserver::safestore {
namespace {

struct Job {
    std::string path;
    std::optional<std::string> content;                   // none: the file goes
    std::vector<std::function<void(bool)>> done;
};

struct Queue {
    std::mutex mu;
    std::condition_variable work, idle;
    std::deque<Job> jobs;
    bool running = false, busy = false;
};
Queue& queue() {
    static Queue* q = new Queue;                          // (its thread outlives main())
    return *q;
}

// A renamed or removed file is only sure to be so once its folder is written too.
bool syncFolderOf(const std::string& path) {
    const int fd = ::open(path.substr(0, path.rfind('/') + 1).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::fsync(fd) == 0;
    ::close(fd);
    return ok;
}

bool put(const std::string& path, const std::string& content) {
    return userfiles::writeFileAtomic(path, content, 0600) && syncFolderOf(path);
}

void run() {
    Queue& q = queue();
    std::unique_lock lk(q.mu);
    for (;;) {
        q.work.wait(lk, [&] { return !q.jobs.empty(); });
        Job job = std::move(q.jobs.front());
        q.jobs.pop_front();
        q.busy = true;
        lk.unlock();
        bool ok;
        if (job.content) ok = put(job.path, *job.content);
        else ok = (::unlink(job.path.c_str()) == 0 && syncFolderOf(job.path)) || errno == ENOENT;
        if (!ok) LOG_ERROR("Couldn't save {}: {}", job.path, std::strerror(errno));
        for (const auto& f : job.done) if (f) f(ok);
        lk.lock();
        q.busy = false;
        if (q.jobs.empty()) q.idle.notify_all();
    }
}

void add(std::string path, std::optional<std::string> content, std::function<void(bool)> done) {
    Queue& q = queue();
    {
        std::lock_guard lk(q.mu);
        if (!q.running) {
            aside(run);
            q.running = true;
        }
        Job* job = nullptr;
        for (Job& j : q.jobs) if (j.path == path) job = &j;
        if (!job) job = &q.jobs.emplace_back(Job{std::move(path), {}, {}});
        job->content = std::move(content);
        job->done.push_back(std::move(done));
    }
    q.work.notify_one();
}

}  // namespace

void write(std::string path, std::string content, std::function<void(bool)> done) { add(std::move(path), std::move(content), std::move(done)); }
void remove(std::string path, std::function<void(bool)> done) { add(std::move(path), std::nullopt, std::move(done)); }

bool flush(int milliseconds) {
    Queue& q = queue();
    std::unique_lock lk(q.mu);
    return q.idle.wait_for(lk, std::chrono::milliseconds(milliseconds), [&] { return q.jobs.empty() && !q.busy; });
}

std::string folder() {
    return fbx::shared::appdata::dataDir(fbx::shared::appdata::kDesktop);   // (each app's: shared/app_data.h)
}

std::optional<std::string> load(const std::string& path, const std::string& old_path,
                                const std::function<std::string(const std::string&)>& convert) {
    if (::access(path.c_str(), F_OK) == 0 || errno != ENOENT) {
        auto text = userfiles::readFile(path);
        if (!text) LOG_ERROR("{} can't be read, so nothing will be saved to it", path);
        return text;
    }
    if (::access(old_path.c_str(), F_OK) != 0 && errno == ENOENT) return std::string{};
    const auto old = userfiles::readFile(old_path);
    if (!old) {
        LOG_ERROR("{} can't be read, so nothing will be saved in its place", old_path);
        return std::nullopt;
    }
    std::string text = convert(*old);
    if (!put(path, text)) LOG_ERROR("Couldn't save {}: {}", path, std::strerror(errno));
    return text;
}

std::vector<std::string> oldFields(const std::string& line) {
    std::vector<std::string> out(1);
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\' && i + 1 < line.size()) {
            const char c = line[++i];
            if (c == 'n') out.back() += '\n';
            else if (c == '|' || c == '\\') out.back() += c;
            else { out.back() += '\\'; out.back() += c; }
        } else if (line[i] == '|') out.emplace_back();
        else out.back() += line[i];
    }
    return out;
}

}  // namespace fbx::xserver::safestore
