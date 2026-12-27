#pragma once
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/unique_fd.h"
#include "xserver/xbus_reply.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

// What a service is asked goes to a program of its own (xdata) and the answer comes back.
//
// The server has checked who asks before anything gets here; the helper hears nobody else:
// their socket has no name. Each question gets a number of the server's, so the helper can
// answer only what it was asked, and only the one who asked hears it.
//
// It's started when first needed, and again if it ends. Whoever waits then is answered with
// nothing (all zeros: "it didn't work"); it isn't asked again, as it may be what ended it.
class HelperRoad {
public:
    using Clock = std::chrono::steady_clock;
    // The service of the messages between the two themselves; never one of an app's.
    static constexpr const char* kControl = "com.freebsdx.Helper";
    enum class Control : uint32_t {
        Reread = 1,   // an app's id: its data was deleted; forget what was read of it
        Flush  = 2,   // answered once everything asked for before it is on the disk
        Tell   = 3,   // from the helper: a notice for the person (packTold; memory)
        Due    = 4,   // which calendar reminders came due in this Span? Answered with it (calendar_due.h; memory)
    };
    struct Span { int64_t since, until; };                         // seconds since 1970

    // Who asks, in the number of the question: the helper can't see it, and some answers differ.
    enum Who : uint32_t {
        FromDesktop   = 1u << 31,
        FromAssistant = 1u << 30,
    };

    struct Hooks {
        std::function<UniqueFd()>   start;                         // our end of its socket; invalid if it can't be
        std::function<void(int)>    watch, unwatch;                // readable: call readable(). On the event loop
        std::function<void(const shared::XBusMessage&)> broadcast; // to everyone
        std::function<void(svc::Told)> tell;                       // the helper has a notice for the person
        std::function<bool(std::string_view service, const IpcSocket&)> assistant;   // is it the built-in Assistant that asks?
        std::function<void(Span, std::string)> due;                // what's come due
        std::function<void()>       ended;                         // it's gone (to be waited for)
        std::function<void()>       gave_up;
        std::function<Clock::time_point()> now = [] { return Clock::now(); };
    };

    HelperRoad(std::vector<std::string> services, Hooks hooks) : services_(std::move(services)), hooks_(std::move(hooks)) {}

    // On the event loop:
    void ask(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, UniqueFd fd = {}) noexcept;
    void readable() noexcept;
    void tick() noexcept;                                          // once a second: what couldn't be sent before
    void askDue(Span span) noexcept;                               // starts it if need be; nothing if one is open
    // On any thread:
    void reread(const std::string& app) noexcept;
    bool flush(int milliseconds) noexcept;                         // false: not in that time

    [[nodiscard]] bool running() const noexcept;

private:
    struct Waiting { std::weak_ptr<IpcSocket> client; uint32_t txn; std::string service; uint32_t opcode; };
    struct Unsent  { shared::XBusMessage msg; UniqueFd fd; };

    static constexpr size_t kMostWaiting = 512, kMostUnsent = 256;
    static constexpr int    kMostStarts = 3;                       // in a minute

    static constexpr uint32_t kMostNumber = FromAssistant - 1;
    static constexpr int    kDueTicks = 30;                        // no answer in as many: it hangs

    uint32_t number() noexcept { return next_ = next_ % kMostNumber + 1; }
    bool startLocked() noexcept;
    void sendLocked(const shared::XBusMessage& msg, UniqueFd fd) noexcept;
    void sendUnsentLocked() noexcept;
    void readLocked() noexcept;
    void heardLocked(const shared::XBusMessage& msg, const UniqueFd& fd) noexcept;
    void endLocked() noexcept;
    static void answerNothing(const Waiting& w) noexcept;
    [[nodiscard]] bool serves(std::string_view service) const noexcept;

    const std::vector<std::string> services_;
    const Hooks                    hooks_;
    mutable std::recursive_mutex   mu_;                            // (a broadcast may ask something)
    std::shared_ptr<IpcSocket>     helper_;
    bool                           gone_ = false;                  // it hung up; cleared away on the event loop
    uint32_t                       next_ = 0;                      // the last number given (never 0: that's a broadcast's)
    uint32_t                       flushed_ = 0;                   // the last Flush answered
    std::map<uint32_t, Waiting>    waiting_;
    std::deque<Unsent>             unsent_;
    std::deque<Clock::time_point>  starts_;
    bool                           told_ = false;
    std::optional<int>             due_;                           // a Due is open, for so many ticks
};

}  // namespace fbx::xserver
