#pragma once
#include "shared/personal_data.h"
#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver {

// com.freebsdx.Contacts — the user's address book. On disk: the Contacts data folder (shared/app_data.h).
// (Until 2026 it was ~/.freebsdx-contacts, read once and left there.)
class ContactsService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd = -1) noexcept;

    // Each one's birthday, every year, for the calendar.
    static std::vector<shared::personal::Event> birthdays() noexcept;

private:
    using Contact = shared::personal::Contact;

    static std::vector<const Contact*> view(std::string_view words);   // "" = all; by last name
    static uint32_t import(std::string_view card);
    static void save(const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client, uint32_t count, uint32_t id);

    static std::mutex           mutex_;
    static std::vector<Contact> items_;
    static uint32_t             next_id_;
    static std::string          path_;          // "" if it can't be read: nothing is saved then
};

}  // namespace fbx::xserver
