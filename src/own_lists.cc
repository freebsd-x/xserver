#include "xserver/own_lists.h"
#include "shared/logger.h"
#include "shared/text_replace.h"
#include "shared/user_env.h"
#include "xserver/user_files.h"
#include "xserver/user_parse.h"
#include "xserver/xbus_reply.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

extern "C" char** environ;

namespace fbx::xserver {

namespace {

using namespace svc;

using userfiles::homeDir;
using userfiles::readFile;
using userfiles::writeFileAtomic;

// ── Env ──────────────────────────────────────────────────────────────────────

constexpr const char* kEnvName = "com.freebsdx.EnvVars";

// xshell sets these itself for every launched app; an override would be
// silently ignored, so refuse it up front.
bool reservedEnvKey(std::string_view k) {
    return k == "WAYLAND_DISPLAY" || k == "XBUS_SOCKET";
}

std::vector<shared::userenv::Var> readUserEnv() {
    auto text = readFile(shared::userenv::filePath(homeDir()));
    return text ? shared::userenv::parse(*text) : std::vector<shared::userenv::Var>{};
}

bool writeUserEnv(const std::vector<shared::userenv::Var>& vars) {
    std::string path = shared::userenv::filePath(homeDir());
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path).parent_path(), ec);
    return writeFileAtomic(path, shared::userenv::serialize(vars), 0600);
}

struct EnvRow {
    std::string key, value;
    bool        readonly = false;
    uint32_t    id       = 0;
};

// User overrides first (editable), then the inherited environment (read-only,
// sorted), minus keys the user overrides.
std::vector<EnvRow> envRows() {
    std::vector<EnvRow> rows;
    auto user = readUserEnv();
    for (size_t i = 0; i < user.size(); ++i)
        rows.push_back({user[i].key, user[i].value, false, userdata::fileId(user[i].key)});
    std::vector<EnvRow> inherited;
    for (char** e = environ; e && *e; ++e) {
        std::string_view kv(*e);
        size_t eq = kv.find('=');
        if (eq == std::string_view::npos || eq == 0) continue;
        std::string_view k = kv.substr(0, eq);
        bool overridden = false;
        for (const auto& u : user) overridden = overridden || u.key == k;
        if (!overridden) inherited.push_back({std::string(k), std::string(kv.substr(eq + 1)), true, 0});
    }
    std::sort(inherited.begin(), inherited.end(),
              [](const EnvRow& a, const EnvRow& b) { return a.key < b.key; });
    for (size_t i = 0; i < inherited.size(); ++i) {
        inherited[i].id = userdata::fileId(inherited[i].key);
        rows.push_back(std::move(inherited[i]));
    }
    return rows;
}

// ── Text replacements ────────────────────────────────────────────────────────

std::string replacementsPath() { return shared::textreplace::filePath(homeDir()); }

std::vector<shared::textreplace::Entry> readReplacements() {
    auto text = readFile(replacementsPath());
    return text ? shared::textreplace::parse(*text) : std::vector<shared::textreplace::Entry>{};
}

bool writeReplacements(const std::vector<shared::textreplace::Entry>& e) {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(replacementsPath()).parent_path(), ec);
    return writeFileAtomic(replacementsPath(), shared::textreplace::serialize(e), 0644);
}

}  // namespace

// ── SshKeysService ───────────────────────────────────────────────────────────

void SshKeysService::handleMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::SshKeyOpcode;
    constexpr const char* kName = "com.freebsdx.SshKeys";
    const std::string ssh = homeDir() + "/.ssh";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListKeys: {
        auto keys = userdata::parseAuthorizedKeys(readFile(ssh + "/authorized_keys").value_or(""));
        auto pg = makePage<shared::SshKeyPage>(readPage(msg), keys,
            [](shared::SshKeyEntry& e, const userdata::SshKey& k) {
                std::strncpy(e.comment_, k.comment.c_str(), sizeof(e.comment_) - 1);
                std::strncpy(e.algo_, k.algo.c_str(), sizeof(e.algo_) - 1);
                e.key_id_ = k.id;
            });
        pg.known_hosts_count_ = userdata::countKnownHosts(readFile(ssh + "/known_hosts").value_or(""));
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::RemoveKey: {
        shared::SshKeyRemoveRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        const std::string path = ssh + "/authorized_keys";
        bool ok = false;
        std::string updated;
        if (auto text = readFile(path);
            text && userdata::removeAuthorizedKey(*text, req.key_id_, updated)) {
            ok = writeFileAtomic(path, updated, 0600);   // sshd's StrictModes wants 0600
            if (ok) LOG_INFO("SshKeysService: removed key {:#x}", req.key_id_);
            else {
                LOG_WARN("SshKeysService: rewriting {} failed", path);
                svc::tellUser("System", "The key wasn't removed", {"{0} couldn't be changed.", path});
            }
        } else {
            LOG_WARN("SshKeysService: no key {:#x}", req.key_id_);
            svc::tellUser("System", "The key wasn't removed", "It isn't in the list any more.");
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::KeysChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── EnvVarsService ───────────────────────────────────────────────────────────

void EnvVarsService::handleMessage(const shared::XBusMessage& msg,
                                   std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::EnvVarOpcode;
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListVars: {
        auto rows = envRows();
        auto pg = makePage<shared::EnvVarPage>(readPage(msg), rows,
            [](shared::EnvVarEntry& e, const EnvRow& r) {
                std::strncpy(e.key_, r.key.c_str(), sizeof(e.key_) - 1);
                std::strncpy(e.value_, r.value.c_str(), sizeof(e.value_) - 1);
                e.readonly_ = r.readonly ? 1u : 0u;
                e.entry_id_ = r.id;
            });
        reply(msg, client, kEnvName, msg.opcode_, &pg);
        break;
    }
    case O::SetVar: {
        shared::EnvSetRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.key_[sizeof(req.key_) - 1]     = '\0';
        req.value_[sizeof(req.value_) - 1] = '\0';
        bool ok = false;
        auto vars = readUserEnv();
        const auto refused = [](Words why) { svc::tellUser("System", "The variable wasn't set", std::move(why)); };
        if (reservedEnvKey(req.key_)) {
            LOG_WARN("EnvVarsService: {} is set by the shell; not overridable", req.key_);
            refused({"The desktop sets {0} itself.", req.key_});
        } else if (!shared::userenv::set(vars, req.key_, req.value_)) {
            LOG_WARN("EnvVarsService: invalid variable '{}'", std::string_view(req.key_, ::strnlen(req.key_, sizeof(req.key_))));
            refused(shared::userenv::validKey(req.key_) ? "Its value can only be one line."
                                                        : "Its name can have only A to Z, numbers and _, and not begin with a number.");
        } else if (!(ok = writeUserEnv(vars))) {
            LOG_WARN("EnvVarsService: writing the environment file failed");
            refused("Couldn't be saved. Is the disk full?");
        }
        ack(msg, client, kEnvName);
        if (ok) broadcast<char>(kEnvName, static_cast<uint32_t>(O::EnvChanged), nullptr);
        break;
    }
    case O::UnsetVar: {
        shared::EnvUnsetRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.key_[sizeof(req.key_) - 1] = '\0';
        auto vars = readUserEnv();
        // (Its whole name: the list has the first letters of a long one.)
        std::string key = req.key_;
        if (req.entry_id_)
            for (const auto& v : vars) if (userdata::fileId(v.key) == req.entry_id_ && v.key.starts_with(key)) key = v.key;
        // Inherited vars aren't in the file, so they can't be unset.
        const bool there = shared::userenv::unset(vars, key);
        bool ok = there && writeUserEnv(vars);
        if (!ok) {
            LOG_WARN("EnvVarsService: '{}' wasn't removed ({})", key, there ? "not saved" : "not a user variable");
            svc::tellUser("System", "The variable wasn't removed", there ? "Couldn't be saved. Is the disk full?" : "It isn't in the list any more.");
        }
        ack(msg, client, kEnvName);
        if (ok) broadcast<char>(kEnvName, static_cast<uint32_t>(O::EnvChanged), nullptr);
        break;
    }
    default: break;
    }
}

// ── TextReplacementService ───────────────────────────────────────────────────

void TextReplacementService::handleMessage(const shared::XBusMessage& msg,
                                           std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::TextReplacementOpcode;
    constexpr const char* kName = "com.freebsdx.TextReplacement";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListShortcuts: {
        auto entries = readReplacements();
        uint32_t page = readPage(msg);
        shared::TextReplacementPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(entries.size());
        if (page < entries.size()) {
            const auto& e = entries[page];
            pg.valid_    = 1;
            pg.has_more_ = page + 1 < entries.size() ? 1u : 0u;
            std::strncpy(pg.shortcut_, e.shortcut.c_str(), sizeof(pg.shortcut_) - 1);
            std::strncpy(pg.phrase_, e.phrase.c_str(), sizeof(pg.phrase_) - 1);
            pg.entry_id_ = shared::textreplace::entryId(e.shortcut);
        }
        reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::AddShortcut: {
        shared::TextReplacementAddRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.shortcut_[sizeof(req.shortcut_) - 1] = '\0';
        req.phrase_[sizeof(req.phrase_) - 1]     = '\0';
        bool ok = false;
        if (!shared::textreplace::validShortcut(req.shortcut_) || !shared::textreplace::validPhrase(req.phrase_)) {
            LOG_WARN("TextReplacementService: invalid shortcut '{}'", std::string_view(req.shortcut_, ::strnlen(req.shortcut_, sizeof(req.shortcut_))));
            tellUser("System", "The text wasn't added", "What's typed can't have a space in it, and each is one line.");
        } else {
            auto entries = readReplacements();
            bool replaced = false;
            for (auto& e : entries)
                if (e.shortcut == req.shortcut_) { e.phrase = req.phrase_; replaced = true; }
            if (!replaced) entries.push_back({req.shortcut_, req.phrase_});
            ok = writeReplacements(entries);
            if (!ok) tellUser("System", "The text wasn't added", "Couldn't be saved. Is the disk full?");
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::ShortcutsChanged), nullptr);
        break;
    }
    case O::DeleteShortcut: {
        shared::TextReplacementDeleteRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        auto entries = readReplacements();
        size_t before = entries.size();
        std::erase_if(entries, [&](const shared::textreplace::Entry& e) {
            return shared::textreplace::entryId(e.shortcut) == req.entry_id_;
        });
        const bool there = entries.size() != before;
        bool ok = there && writeReplacements(entries);
        if (!ok) {
            LOG_WARN("TextReplacementService: shortcut {:#x} wasn't removed ({})", req.entry_id_, there ? "not saved" : "there's none");
            tellUser("System", "The text wasn't removed", there ? "Couldn't be saved. Is the disk full?" : "It isn't in the list any more.");
        }
        ack(msg, client, kName);
        if (ok) broadcast<char>(kName, static_cast<uint32_t>(O::ShortcutsChanged), nullptr);
        break;
    }
    default: break;
    }
}

}  // namespace fbx::xserver
