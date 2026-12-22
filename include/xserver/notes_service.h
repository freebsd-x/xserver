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

// com.freebsdx.Notes — the user's notes: pinned ones first, coloured, searched through.
// On disk: the Notes data folder, notes/<id>.note, a file each, so a save writes only the note
// changed. (Until 2026 it was ~/.freebsdx-notes, read once and left there.)
class NotesService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client, int fd = -1) noexcept;

private:
    using Note = shared::personal::Note;

    static void load();
    static std::vector<const Note*> view(std::string_view words);      // "" = all; as listed
    static void save(const Note& n, const shared::XBusMessage& msg, const std::shared_ptr<IpcSocket>& client);
    static void changed() noexcept;

    static std::mutex        mutex_;
    static std::vector<Note> items_;
    static uint32_t          next_id_;
    static std::string       dir_;              // "" if it can't be read: nothing is saved then
};

}  // namespace fbx::xserver
