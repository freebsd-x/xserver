#pragma once
// The Browser's files kept between visits: the scripts, style sheets, pictures and fonts
// pages are made of, as their servers allow (RFC 9111, a private cache). Never a page
// itself, nothing marked private or no-store, nothing that came with a cookie.
//
// Kept apart by the site whose page asked (the compositor says which, not the page): what
// one site's pages loaded can't be told, by how fast it comes, from another's.
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>

namespace fbx::xfetch {

// What a response says that decides whether and how long it's kept ("" where it doesn't).
struct Said {
    std::string cache_control, pragma, expires, date, age, etag, last_modified, vary, content_type;
    bool        set_cookie = false;
};

// Whether a 200 may be kept, and until when it may be used without asking again (0: ask
// each time).
struct Verdict {
    bool   keep = false;
    time_t fresh_until = 0;
};
[[nodiscard]] Verdict judge(const Said& said, time_t now);

struct WebKey {
    std::string site;   // whose page asked
    std::string url;
    std::string kind;   // how it was asked for (what the reply holds differs), one word
};

struct KeptFile {
    std::string payload;              // the reply's body, as it was sent
    std::string etag, last_modified;  // to ask whether it's still good
    time_t      fresh_until = 0;
};

// One file each, in a folder only the user can read. find() reads on the caller's thread;
// writing is on one of the store's own, so a big file doesn't hold up the network.
class WebCache {
public:
    static constexpr uint64_t kMaxBytes = 500ull << 20;       // all of them; the longest unused go first
    static constexpr uint64_t kLeaveFree = 1024ull << 20;     // of the disk: with less left, nothing more is kept

    ~WebCache();
    // The folder is made if need be; false if it can't be (then nothing is kept).
    bool open(const std::filesystem::path& dir, uint64_t max_bytes = kMaxBytes, uint64_t leave_free = kLeaveFree);
    [[nodiscard]] std::optional<KeptFile> find(const WebKey& key);
    void keep(WebKey key, KeptFile file);
    // Still good, its server says (a 304): until then.
    void freshen(WebKey key, time_t until);
    // Not to be kept any more, its server says.
    void drop(WebKey key);
    // Every one gone, those still to be written too. False if one couldn't be removed.
    bool clear();
    // Waits for the writing asked for so far (tests).
    void settle();

private:
    struct Work {
        WebKey                  key;
        std::optional<KeptFile> file;   // none: freshened, or dropped
        time_t                  until = 0;
        bool                    drop = false;
    };
    void writer();
    void write(const Work& w);
    void makeRoom();
    [[nodiscard]] std::filesystem::path pathOf(const WebKey& key) const;

    std::filesystem::path   dir_;
    uint64_t                max_bytes_ = 0, leave_free_ = 0;
    std::mutex              mu_;          // the queue
    std::condition_variable cv_, idle_;
    std::deque<Work>        queue_;
    uint64_t                queued_bytes_ = 0;
    bool                    busy_ = false, stop_ = false, running_ = false;
    std::mutex              disk_mu_;     // the folder: written, tidied, cleared one at a time
    uint64_t                total_ = 0;   // bytes there, about (counted again when it's tidied)
    uint64_t                cleared_ = 0; // times cleared: what was queued before isn't written after
};

}  // namespace fbx::xfetch
