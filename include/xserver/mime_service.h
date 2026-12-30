#pragma once

#include "shared/protocol.h"
#include <memory>
#include <string>
#include <vector>
#include <unordered_map>

namespace fbx::xserver {

class IpcSocket;

// MimeService — file type → application handler registry.
//
// Populated at startup by scanning .xapp bundle manifests for their
// declared mime_types. Persists user overrides via ConfigService
// (key pattern: "mime.default.<mime_type>").
//
// Thread safety: all methods are called from the single-threaded event
// loop; no locking needed. (loadInBackground()'s thread is the one other that
// touches the registry, and every method waits for it to end first.)
class MimeService {
public:
    // Scan .xapp bundles in apps_dirs (tried in order) and build the
    // initial registry. Call once at server startup.
    static void loadFromAppsDir(const std::string& apps_dir) noexcept;

    // The same for several folders, in order, on a thread of its own: the
    // desktop's start doesn't wait for a cold disk to give every manifest (half
    // a second of the first start after a boot). Whatever asks before it's done
    // waits for it then.
    static void loadInBackground(std::vector<std::string> apps_dirs) noexcept;

    // Handle a com.freebsdx.MIME XBus message.
    static void ProcessMessage(std::shared_ptr<IpcSocket> client,
                               const shared::XBusMessage& msg) noexcept;

    // Derive the MIME type from a file extension (e.g. ".txt" → "text/plain").
    // Returns "application/octet-stream" for unknown extensions.
    [[nodiscard]] static std::string mimeFromExtension(std::string_view ext) noexcept;

    // The same for a file's name or path: one with no ending can be known too (README, .zshrc).
    [[nodiscard]] static std::string mimeFromName(const std::string& path) noexcept;

    // It was uninstalled: it opens nothing any more. (What was chosen is kept, for if it's back.)
    static void forget(const std::string& app_id) noexcept;

    // Return the default handler app_id for a given MIME type, or "" if none.
    [[nodiscard]] static std::string defaultHandler(const std::string& mime_type) noexcept;

    // Return all handler app_ids for a given MIME type (default handler first).
    [[nodiscard]] static std::vector<std::string> allHandlers(const std::string& mime_type) noexcept;

    // Make app_id the default for mime_type (persisted). False if it isn't a
    // registered handler for that type.
    static bool setDefault(const std::string& mime_type, const std::string& app_id) noexcept;

    // Display name of a handler app ("" if unknown).
    [[nodiscard]] static std::string appName(const std::string& app_id) noexcept;
    // The name of the app whose program is called that ("texteditor"), or "".
    [[nodiscard]] static std::string nameOfProgram(const std::string& program) noexcept;

private:
    static void load(const std::string& apps_dir) noexcept;
    static void settle() noexcept;       // loadInBackground()'s thread has ended

    struct AppEntry {
        std::string app_id;
        std::string app_name;
    };

    // mime_type → ordered list of capable apps (index 0 = default unless overridden)
    static inline std::unordered_map<std::string, std::vector<AppEntry>> registry_;

    // app_id → display name (for building response payloads)
    static inline std::unordered_map<std::string, std::string> app_names_;
    static inline std::unordered_map<std::string, std::string> programs_;   // program → app's name
};

} // namespace fbx::xserver
