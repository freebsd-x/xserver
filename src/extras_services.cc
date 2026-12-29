#include "xserver/extras_services.h"
#include "xserver/extras_parse.h"
#include "xserver/async_shell.h"
#include "xserver/config_service.h"
#include "xserver/shell_util.h"
#include "xserver/sysadmin_parse.h"
#include "xserver/user_files.h"
#include "xserver/xbus_reply.h"
#include "shared/logger.h"
#include "shared/personal_data.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace fbx::xserver {

namespace {

using namespace svc;

// ── Syncthing ────────────────────────────────────────────────────────────────

struct Syncthing {
    std::string apikey, address = "127.0.0.1:8384";
    std::vector<extras::SyncFolder> folders;
    bool present = false;
};

Syncthing loadSyncthing() {
    Syncthing st;
    const std::string home = userfiles::homeDir();
    for (const std::string& path : {home + "/.local/state/syncthing/config.xml",
                                    home + "/.config/syncthing/config.xml"}) {
        auto xml = userfiles::readFile(path);
        if (!xml) continue;
        st.present = true;
        st.folders = extras::parseFolders(*xml);
        st.apikey  = extras::parseApiKey(*xml);
        size_t g = xml->find("<gui ");
        if (g != std::string::npos) {
            size_t a = xml->find("<address>", g), e = xml->find("</address>", g);
            if (a != std::string::npos && e != std::string::npos && e > a + 9)
                st.address = xml->substr(a + 9, e - a - 9);
        }
        break;
    }
    // Both go onto a curl command line: keep them to what Syncthing produces.
    auto ok = [](const std::string& s, std::string_view extra) {
        return !s.empty() && s.size() <= 64 &&
               std::all_of(s.begin(), s.end(), [&](char c) {
                   return std::isalnum(static_cast<unsigned char>(c)) || extra.find(c) != std::string_view::npos;
               });
    };
    if (!ok(st.apikey, "-_")) st.apikey.clear();
    if (!ok(st.address, ".:[]")) st.address = "127.0.0.1:8384";
    return st;
}

// Syncthing's local REST API. The API key goes to curl on stdin (-H @-):
// on the command line (as before) any local user could read it with ps.
std::string restGet(const Syncthing& st, const std::string& path) {
    if (st.apikey.empty()) return {};
    return spawnArgvCapture({"curl", "-sf", "-m", "3", "-H", "@-", "http://" + st.address + path},
                            {.stdin_data = "X-API-Key: " + st.apikey + "\n"});
}

}  // namespace

// ── FileSyncService ──────────────────────────────────────────────────────────

void FileSyncService::handleMessage(const shared::XBusMessage& msg,
                                    std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::FileSyncOpcode;
    constexpr const char* kName = "com.freebsdx.FileSync";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListJobs: {
        Syncthing st = loadSyncthing();
        auto pg = makePage<shared::FileSyncPage>(readPage(msg), st.folders,
            [&st](shared::FileSyncEntry& e, const extras::SyncFolder& f) {
                shared::personal::put(e.name_, f.label);
                std::strncpy(e.path_, f.path.c_str(), sizeof(e.path_) - 1);
                std::string status = extras::safeFolderId(f.id) ? restGet(st, "/rest/db/status?folder=" + f.id) : "";
                extras::folderState(status, f.paused, e.state_, e.progress_);
            });
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::PauseJob:
    case O::ResumeJob: {
        shared::FileSyncActionRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.name_[sizeof(req.name_) - 1] = '\0';
        bool pause = static_cast<O>(msg.opcode_) == O::PauseJob;
        Syncthing st = loadSyncthing();
        bool ok = false;
        for (const auto& f : st.folders) {
            if (f.label != req.name_ || !extras::safeFolderId(f.id) || st.apikey.empty()) continue;
            int rc = -1;   // API key on stdin, as in restGet
            (void)spawnArgvCapture({"curl", "-sf", "-m", "5", "-X", "PATCH", "-H", "@-",
                                    "-H", "Content-Type: application/json",
                                    "-d", pause ? "{\"paused\":true}" : "{\"paused\":false}",
                                    "http://" + st.address + "/rest/config/folders/" + f.id},
                                   {.stdin_data = "X-API-Key: " + st.apikey + "\n", .exit_code = &rc});
            ok = rc == 0;
            break;
        }
        if (!ok) LOG_WARN("FileSync: can't {} '{}'{}", pause ? "pause" : "resume", req.name_,
                          st.present ? "" : " (Syncthing isn't set up)");
        if (!ok) tellUser("Network", pause ? "The folder wasn't paused" : "The folder didn't go on",
                          st.present ? "Syncthing didn't answer. Is it running?" : "Syncthing isn't set up.");
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::JobsChanged), nullptr);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
