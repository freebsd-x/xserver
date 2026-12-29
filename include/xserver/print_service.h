#pragma once

#include "shared/protocol.h"
#include "xserver/unique_fd.h"
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

class IpcSocket;

// com.freebsdx.Print, without CUPS: the printers an administrator added (printer_ops.h's file),
// and xprint, our own, that talks IPP to them, a job at a time. An app can't print by itself: it asks, the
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

    // xprint's options for what was answered, after "print URI FILE".
    [[nodiscard]] static std::vector<std::string> xprintArguments(const shared::PrintAnswer& answer, const std::string& title,
                                                                  bool own_pages);
    // What xprint said: the value after `key` on its line ("job 42" → "42"); "" if no such line.
    [[nodiscard]] static std::string said(const std::string& out, std::string_view key);

    // For the tests: xprint stands in for by another program, and the printers file elsewhere.
    static void useProgram(std::string path);
    static void useList(std::string path);

private:
    static void listPrinters(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg) noexcept;
    static void find(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg);
    static void add(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg);
    static void remove(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg);
    static void addAddress(std::shared_ptr<IpcSocket> client, const shared::XBusMessage& msg);
    static void ask(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, bool has_focus, const std::string& app);
    static void answer(const std::shared_ptr<IpcSocket>& shell, const shared::XBusMessage& msg);
    static void submit(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& msg, UniqueFd fd);
    static void showNext();
};

} // namespace fbx::xserver
