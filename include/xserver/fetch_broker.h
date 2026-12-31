#pragma once
#include "shared/protocol.h"
#include "xserver/unique_fd.h"
#include <chrono>
#include <functional>
#include <memory>
#include <string>

namespace fbx::xserver {
class IpcSocket;

// com.freebsdx.Fetch: relays an app's allowed fetch to the xfetch daemon and
// its reply (with the body fd) back to the app. Policy: fetch_policy.h.
class FetchBroker {
public:
    // Headless sessions only: let FBX_TEST_CONNECT_PORTS add ports for direct
    // connections, so tests can talk to a server of their own.
    static void allowTestPorts() noexcept;

    // The desktop's locale ("ko_KR.UTF-8"): sites are asked for their pages in it.
    static void onLanguage(std::function<std::string()> locale) noexcept;

    // A browser process handing its browsing to a new one (FetchOpcode::Handoff):
    // `launcher` sends the shell the message that starts it (false: no shell), and
    // `placer` puts the new one's window where the old one's was. Called on the loop.
    static void onHandoff(std::function<bool(const shared::XBusMessage&)> launcher,
                          std::function<void(const IpcSocket* from, const IpcSocket* to, std::function<void()> placed)> placer) noexcept;

    // The Browser's tabs: `shower` puts `to`'s window where `from`'s is and hides `from`'s
    // and calls `shown`, once it's done or can't be; `titler` gives a client's window title;
    // `ender` closes a client's window and sees its process end; `asker` asks a tab that may
    // want to stay instead (true: asked, and it's not to be closed now). Called on the loop.
    static void onTabs(std::function<void(const IpcSocket* from, const IpcSocket* to, std::function<void()> shown)> shower,
                       std::function<std::string(const IpcSocket*)> titler,
                       std::function<void(const std::shared_ptr<IpcSocket>&)> ender,
                       std::function<bool(const std::shared_ptr<IpcSocket>&)> asker) noexcept;
    // The tabs of the window `tab` is in, itself too, from left to right.
    [[nodiscard]] static std::vector<std::shared_ptr<IpcSocket>> tabsOf(const std::shared_ptr<IpcSocket>& tab) noexcept;
    // The user closed tab `id` of the group `shown`, the tab in front, is of. False if it's
    // not one of several: then it's the window to close.
    static bool closeTab(const std::shared_ptr<IpcSocket>& shown, uint32_t id) noexcept;
    // The user went to another tab of the group `shown`, the tab in front, is of: the next or
    // the one before (round), the one at place `n` (from 0), the last, or the one with the id
    // `n`. True if there's a tab like that, that one already included.
    [[nodiscard]] static uint32_t tabId(const std::shared_ptr<IpcSocket>& tab) noexcept;
    enum class Go { Next, Before, Place, Last, Id };
    static bool showTab(const std::shared_ptr<IpcSocket>& shown, Go go, uint32_t n = 0) noexcept;
    // The window `shown` is in front in was closed: its other tabs, to be ended with it.
    // They're out of the session: only a sudden end leaves tabs to offer on the next start.
    static std::vector<std::shared_ptr<IpcSocket>> windowClosed(const std::shared_ptr<IpcSocket>& shown) noexcept;
    // The user signs out, or the desktop stops or restarts as asked: no sudden end, for the
    // Browser's tabs open. Before their processes are ended.
    static void sessionEnds() noexcept;

    // `client` hung up: if it was a tab of several, one that wasn't being closed (it
    // crashed), it's out of its group and can be opened again as a closed one can; the
    // others, the one to show in its place first.
    static std::vector<std::shared_ptr<IpcSocket>> tabGone(const std::shared_ptr<IpcSocket>& client) noexcept;

    // Every com.freebsdx.Fetch message, from apps and from xfetch itself.
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg, UniqueFd& fd) noexcept;

    // For the compositor's own services (weather, package catalog/downloads,
    // ad-block list): fetch `url` through xfetch under the compositor's
    // policy rules and wait for the body. Worker threads only — the reply is
    // handled on the main loop, so calling it there would wait on itself (it
    // refuses, returning Unavailable).
    struct Result {
        shared::FetchStatus status = shared::FetchStatus::Unavailable;
        uint32_t            http_status = 0;
        std::string         body;
        [[nodiscard]] bool ok() const noexcept { return status == shared::FetchStatus::Ok; }
    };
    static Result fetchBlocking(const std::string& url,
                                std::chrono::seconds timeout = std::chrono::seconds(60)) noexcept;
    // Is any of the Browser's downloads coming in?
    [[nodiscard]] static bool downloading() noexcept;
    // fetchBlocking, then write the body to `path` (atomically: a temp file
    // renamed into place). False if the fetch or the write failed.
    static bool fetchToFile(const std::string& url, const std::string& path,
                            std::chrono::seconds timeout = std::chrono::seconds(60)) noexcept;
};

}  // namespace fbx::xserver
