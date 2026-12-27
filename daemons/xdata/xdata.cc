// xdata — keeps the person's own data (notes, contacts, the calendar, the Browser's
// bookmarks and history, crash reports, computers to wake, short lists as text shortcuts), for
// the desktop's server.
//
// Started by the server, which is the only one it hears: over the socket it's given as
// descriptor 3. The server has checked who asks. When that socket closes (the server
// ended, or crashed) what's still to be written is written, and it ends.
#include "shared/logger.h"
#include "shared/protocol.h"
#include "xserver/calendar_service.h"
#include "xserver/contacts_service.h"
#include "xserver/crash_handler.h"
#include "xserver/crash_reporter_service.h"
#include "xserver/helper_road.h"
#include "xserver/ipc_socket.h"
#include "xserver/notes_service.h"
#include "xserver/own_lists.h"
#include "xserver/reminder_service.h"
#include "xserver/safe_store.h"
#include "xserver/shared_text.h"
#include "xserver/told_text.h"
#include "xserver/web_data_service.h"
#include "xserver/wol_service.h"
#include "xserver/xbus_reply.h"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

using namespace fbx;
using xserver::HelperRoad;

namespace {

std::shared_ptr<xserver::IpcSocket> g_server;
volatile sig_atomic_t               g_end = 0;
bool                                g_from_assistant = false;   // what's being handled

void handle(const shared::XBusMessage& m, int fd) {
    // Who asks is in the number. (Answers go to the server, whose socket this is.)
    g_server->setTrusted((m.transaction_id_ & HelperRoad::FromDesktop) != 0);
    g_from_assistant = (m.transaction_id_ & HelperRoad::FromAssistant) != 0;
    const std::string_view service(m.service_name_, ::strnlen(m.service_name_, sizeof(m.service_name_)));
    if (service == "com.freebsdx.Notes") return xserver::NotesService::handleMessage(m, g_server, fd);
    if (service == "com.freebsdx.WebData") return xserver::WebDataService::handleMessage(m, g_server, fd);
    if (service == "com.freebsdx.WakeOnLan") return xserver::WakeOnLanService::handleMessage(m, g_server);
    if (service == "com.freebsdx.CrashReporter") return xserver::CrashReporterService::handleMessage(m, g_server);
    if (service == "com.freebsdx.EnvVars") return xserver::EnvVarsService::handleMessage(m, g_server);
    if (service == "com.freebsdx.SshKeys") return xserver::SshKeysService::handleMessage(m, g_server);
    if (service == "com.freebsdx.TextReplacement") return xserver::TextReplacementService::handleMessage(m, g_server);
    if (service == "com.freebsdx.Contacts") return xserver::ContactsService::handleMessage(m, g_server, fd);
    if (service == "com.freebsdx.Calendar") return (void)xserver::CalendarService::ProcessMessage(g_server, m, fd);
    if (service == "com.freebsdx.Reminder") return xserver::ReminderService::handleMessage(m, g_server);
    if (service != HelperRoad::kControl) return;
    switch (static_cast<HelperRoad::Control>(m.opcode_)) {
    case HelperRoad::Control::Reread: {
        const std::string_view app(reinterpret_cast<const char*>(m.payload_), ::strnlen(reinterpret_cast<const char*>(m.payload_), sizeof(m.payload_)));
        if (app == "com.freebsdx.notes") xserver::NotesService::init();
        if (app == "com.freebsdx.contacts") xserver::ContactsService::init();
        if (app == "com.freebsdx.calendar") xserver::CalendarService::init();
        if (app == "com.freebsdx.browser") xserver::WebDataService::init();
        return;
    }
    case HelperRoad::Control::Flush:
        if (xserver::safestore::flush(60'000)) (void)g_server->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
        return;
    case HelperRoad::Control::Due: {
        HelperRoad::Span span{};
        std::memcpy(&span, m.payload_, sizeof(span));
        const auto text = xserver::toShared(xserver::due::write(xserver::CalendarService::dueBetween(static_cast<std::time_t>(span.since), static_cast<std::time_t>(span.until))));
        (void)g_server->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, text.get());
        return;
    }
    case HelperRoad::Control::Tell: return;               // (ours to send)
    }
}

// What the services want the person to know: the server shows it.
void tellServer() {
    std::vector<xserver::svc::Told> now;
    {
        std::lock_guard lk(xserver::svc::g_told_mu);
        now.swap(xserver::svc::g_told);
    }
    for (const auto& t : now) {
        shared::XBusMessage m{};
        std::strncpy(m.service_name_, HelperRoad::kControl, sizeof(m.service_name_) - 1);
        m.opcode_ = static_cast<uint32_t>(HelperRoad::Control::Tell);
        const auto text = xserver::toShared(xserver::packTold(t));
        (void)g_server->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)}, text.get());
    }
}

}  // namespace

namespace fbx::xserver {
// To everyone, by way of the server (0: no answer to anything).
void BroadcastXBusMessage(const shared::XBusMessage& msg) {
    shared::XBusMessage m = msg;
    m.transaction_id_ = 0;
    if (g_server) (void)g_server->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}
}  // namespace fbx::xserver

int main() {
    shared::Logger::init("xdata");
    int type = 0;
    socklen_t n = sizeof(type);
    if (::getsockopt(3, SOL_SOCKET, SO_TYPE, &type, &n) != 0 || type != SOCK_SEQPACKET) {
        std::fputs("xdata: started by the desktop, not by hand\n", stderr);
        return 2;
    }
    xserver::installCrashHandler("xdata");
    ::umask(077);
    (void)::fcntl(3, F_SETFD, FD_CLOEXEC);
    ::signal(SIGPIPE, SIG_IGN);
    ::signal(SIGHUP, SIG_IGN);
    // Asked to end: only while it waits, never in the middle of something.
    struct sigaction sa{};
    sa.sa_handler = [](int) { g_end = 1; };
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    sigset_t block, waiting;
    ::sigemptyset(&block);
    ::sigaddset(&block, SIGTERM);
    ::sigaddset(&block, SIGINT);
    ::sigprocmask(SIG_BLOCK, &block, &waiting);
    ::sigdelset(&waiting, SIGTERM);
    ::sigdelset(&waiting, SIGINT);

    g_server = std::make_shared<xserver::IpcSocket>(xserver::UniqueFd(3));
    xserver::CalendarService::isAssistant = [](const xserver::IpcSocket&) { return g_from_assistant; };
    xserver::NotesService::init();
    xserver::ContactsService::init();
    xserver::CalendarService::init();
    xserver::WebDataService::init();
    while (!g_end) {
        pollfd p{3, POLLIN, 0};
        if (::ppoll(&p, 1, nullptr, &waiting) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        auto r = g_server->receiveMessage();
        if (!r) {
            if (r.error().value() == EAGAIN || r.error().value() == EINTR) continue;
            break;                                        // (the server is gone)
        }
        if (r->first.size() < sizeof(shared::XBusMessage)) continue;
        shared::XBusMessage m;
        std::memcpy(&m, r->first.data(), sizeof(m));
        if (m.magic_ == shared::XBUS_MAGIC) handle(m, r->second.get());
        tellServer();
    }
    if (!xserver::safestore::flush(10'000)) LOG_ERROR("Some changes aren't saved");
    std::fflush(nullptr);
    ::_exit(0);                                           // (the writing thread still waits for work)
}
