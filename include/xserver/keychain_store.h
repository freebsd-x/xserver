#pragma once

// The keychain: passwords in one file of the desktop's folder, locked with a password of its
// own (PBKDF2, AES-256-CBC). The first one given is the one it has from then on; the names of
// what's in it can be read without. Thread-safe. Over XBus: keychain_service.h.

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace fbx::xserver::keychain {

enum class State { New, Locked, Open };                          // New: it has no password yet
State state();

// False: that isn't its password (what was open stays open), or the file can't be used.
// New: this is its password from now on. (Takes a moment, on purpose.)
bool unlock(const std::string& password);
void lock();

int  put(const std::string& service, const std::string& account, const std::string& secret);   // 0, or an errno (EPERM: not open)
std::optional<std::string> get(const std::string& service, const std::string& account);        // nothing too if it isn't open
bool erase(const std::string& service, const std::string& account);                            // false: it wasn't there. Locked too
std::vector<std::pair<std::string, std::string>> names();                                      // service and account

void setFile(std::string path);                                  // for tests

}  // namespace fbx::xserver::keychain
