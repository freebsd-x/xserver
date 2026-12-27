#pragma once

#include "shared/protocol.h"
#include "xserver/unique_fd.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Print, on CUPS (lpstat, lp). An app can't print by itself: it asks, the
// shell shows the print window, and the answer given there is good for handing over one
// document (protocol/desktop.h). How it went is said in a notification, also when the
// printer gives up later.
class PrintService {
public:
    // On the event loop. `has_focus`: the window in front is this client's; only that one
    // may ask, so the window that comes up belongs to what's on the screen. `app`: its name.
    static void ProcessMessage(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg,
                               UniqueFd* fd, bool has_focus, const std::string& app) noexcept;

    // The shell has started again: the question that was on the screen goes up once more.
    static void askAgain() { showNext(); }

    // Often, on the event loop: the notifications the print threads left.
    static void poll() noexcept;

    struct Printer {
        std::string name, description, location;
        bool        is_default = false;
        uint32_t    state = 0;  // 0 idle, 1 printing, 2 stopped
    };
    // `lpstat -p -l`'s answer; `standard` is `lpstat -d`'s.
    [[nodiscard]] static std::vector<Printer> parsePrinters(const std::string& lpstat, const std::string& standard);
    // lp's arguments for what was answered, up to the file's name.
    [[nodiscard]] static std::vector<std::string> lpArguments(const shared::PrintAnswer& answer, const std::string& title,
                                                              bool own_pages);
    // "request id is HP-42 (1 file(s))" → 42; 0 if that isn't what it says.
    [[nodiscard]] static uint32_t jobId(const std::string& lp) noexcept;

private:
    static void listPrinters(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept;
    static void find(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg);
    static void add(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg);
    static void ask(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, bool has_focus, const std::string& app);
    static void answer(const std::shared_ptr<IpcSocket>& shell, const shared::XBusMessage& msg);
    static void submit(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, UniqueFd fd);
    static void showNext();
};

} // namespace fbx::xserver
