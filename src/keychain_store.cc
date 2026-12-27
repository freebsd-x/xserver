#include "xserver/keychain_store.h"

#include "shared/app_data.h"
#include "xserver/unique_fd.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <mutex>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

// The file:
//   # FreeBSD-X Keychain v1
//   SALT:<16 bytes in hex>
//   CHECK:<IV>:<kCheck, encrypted>              (not in one from before 27 December 2026)
//   <service>\t<account>\t<IV>\t<the secret, encrypted>
//   ...

namespace fbx::xserver::keychain {

namespace {

using Bytes = std::vector<uint8_t>;
using Key = std::array<uint8_t, 32>;

constexpr const char* kCheck = "FreeBSD-X Keychain";

struct Item { std::string service, account, iv, cipher; };

std::mutex        g_mu;                                          // all of these
std::string       g_file;
std::vector<Item> g_items;
Bytes             g_salt;
std::string       g_check_iv, g_check;
bool              g_usable = true;                               // false: there's a file, and it can't be read
bool              g_open = false;
Key               g_key{};

std::string file() { return g_file.empty() ? fbx::shared::appdata::desktop("keychain") : g_file; }

std::string toHex(const Bytes& b) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    for (const uint8_t c : b) { out += kHex[c >> 4]; out += kHex[c & 15]; }
    return out;
}
std::optional<Bytes> fromHex(const std::string& s) {
    const auto digit = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    if (s.size() % 2) return std::nullopt;
    Bytes out;
    for (size_t i = 0; i < s.size(); i += 2) {
        const int a = digit(s[i]), b = digit(s[i + 1]);
        if (a < 0 || b < 0) return std::nullopt;
        out.push_back(static_cast<uint8_t>(a << 4 | b));
    }
    return out;
}

bool encrypt(const Key& key, const std::string& plain, std::string& iv_hex, std::string& cipher_hex) {
    Bytes iv(16), out(plain.size() + EVP_MAX_BLOCK_LENGTH);
    if (RAND_bytes(iv.data(), static_cast<int>(iv.size())) != 1) return false;
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    if (!c) return false;
    int a = 0, b = 0;
    const bool ok = EVP_EncryptInit_ex(c, EVP_aes_256_cbc(), nullptr, key.data(), iv.data()) == 1 &&
                    EVP_EncryptUpdate(c, out.data(), &a, reinterpret_cast<const uint8_t*>(plain.data()), static_cast<int>(plain.size())) == 1 &&
                    EVP_EncryptFinal_ex(c, out.data() + a, &b) == 1;
    EVP_CIPHER_CTX_free(c);
    if (!ok) return false;
    out.resize(static_cast<size_t>(a + b));
    iv_hex = toHex(iv);
    cipher_hex = toHex(out);
    return true;
}
std::optional<std::string> decrypt(const Key& key, const std::string& iv_hex, const std::string& cipher_hex) {
    const auto iv = fromHex(iv_hex), in = fromHex(cipher_hex);
    if (!iv || !in || iv->size() != 16 || in->empty()) return std::nullopt;
    EVP_CIPHER_CTX* c = EVP_CIPHER_CTX_new();
    if (!c) return std::nullopt;
    Bytes out(in->size() + EVP_MAX_BLOCK_LENGTH);
    int a = 0, b = 0;
    const bool ok = EVP_DecryptInit_ex(c, EVP_aes_256_cbc(), nullptr, key.data(), iv->data()) == 1 &&
                    EVP_DecryptUpdate(c, out.data(), &a, in->data(), static_cast<int>(in->size())) == 1 &&
                    EVP_DecryptFinal_ex(c, out.data() + a, &b) == 1;
    EVP_CIPHER_CTX_free(c);
    std::optional<std::string> plain;
    if (ok) plain.emplace(reinterpret_cast<const char*>(out.data()), static_cast<size_t>(a + b));
    ::explicit_bzero(out.data(), out.size());
    return plain;
}

// (These four with g_mu held.)
void load() {
    if (g_open) return;                                          // (what's here is what's there)
    g_items.clear();
    g_salt.clear();
    g_check_iv.clear();
    g_check.clear();
    struct stat st{};
    if (::stat(file().c_str(), &st) != 0) { g_usable = errno == ENOENT; return; }
    std::ifstream f(file());
    g_usable = f.is_open();
    for (std::string line; std::getline(f, line);) {
        if (line.empty() || line[0] == '#') continue;
        const size_t a = line.find('\t'), b = a == line.npos ? a : line.find('\t', a + 1), c = b == line.npos ? b : line.find('\t', b + 1);
        if (c != line.npos) g_items.push_back({line.substr(0, a), line.substr(a + 1, b - a - 1), line.substr(b + 1, c - b - 1), line.substr(c + 1)});
        else if (line.starts_with("SALT:")) { if (auto s = fromHex(line.substr(5)); s && s->size() == 16) g_salt = std::move(*s); }
        else if (line.starts_with("CHECK:")) {
            const size_t colon = line.find(':', 6);
            if (colon != line.npos) { g_check_iv = line.substr(6, colon - 6); g_check = line.substr(colon + 1); }
        }
    }
    if (f.bad() || (g_salt.empty() && (!g_items.empty() || !g_check.empty()))) g_usable = false;   // (never written over)
}
bool fresh() { return g_items.empty() && g_check.empty(); }
// Whole or not at all: it's written beside the old one, and takes its place.
int save() {
    std::string text = "# FreeBSD-X Keychain v1\nSALT:" + toHex(g_salt) + "\n";
    if (!g_check.empty()) text += "CHECK:" + g_check_iv + ":" + g_check + "\n";
    for (const auto& i : g_items) text += i.service + "\t" + i.account + "\t" + i.iv + "\t" + i.cipher + "\n";
    const std::string to = file(), part = to + ".new";
    UniqueFd fd(::open(part.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (!fd.isValid()) return errno;
    for (size_t at = 0; at < text.size();) {
        const ssize_t n = ::write(fd.get(), text.data() + at, text.size() - at);
        if (n <= 0) { const int e = n < 0 ? errno : EIO; (void)::unlink(part.c_str()); return e; }
        at += static_cast<size_t>(n);
    }
    if (::fsync(fd.get()) != 0 || ::rename(part.c_str(), to.c_str()) != 0) { const int e = errno; (void)::unlink(part.c_str()); return e; }
    return 0;
}
// Is it the key of what's there? One without a check: of half of it at least, as any
// password used to be taken, and what was saved with a mistyped one is lost.
bool fits(const Key& key) {
    if (!g_check.empty()) return decrypt(key, g_check_iv, g_check) == kCheck;
    const auto opened = std::count_if(g_items.begin(), g_items.end(), [&](const Item& i) { return decrypt(key, i.iv, i.cipher).has_value(); });
    return static_cast<size_t>(opened) * 2 >= g_items.size();
}

bool plain(const std::string& s) { return s.find_first_of("\t\r\n") == s.npos; }
auto find(const std::string& service, const std::string& account) {
    return std::find_if(g_items.begin(), g_items.end(), [&](const Item& i) { return i.service == service && i.account == account; });
}

}  // namespace

State state() {
    std::lock_guard lk(g_mu);
    load();
    return g_open ? State::Open : g_usable && fresh() ? State::New : State::Locked;
}

bool unlock(const std::string& password) {
    if (password.empty()) return false;
    Bytes salt;
    {
        std::lock_guard lk(g_mu);
        load();
        if (!g_usable) return false;
        if (g_salt.empty()) {
            g_salt.resize(16);
            if (RAND_bytes(g_salt.data(), 16) != 1) { g_salt.clear(); return false; }
            if (save() != 0) { g_salt.clear(); return false; }   // (another one asking meanwhile has the same)
        }
        salt = g_salt;
    }
    Key key{};
    struct Wipe { Key& k; ~Wipe() { ::explicit_bzero(k.data(), k.size()); } } wipe{key};
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()), salt.data(), static_cast<int>(salt.size()), 100000, EVP_sha256(),
                          static_cast<int>(key.size()), key.data()) != 1) return false;
    std::lock_guard lk(g_mu);
    load();
    if (!g_usable || g_salt != salt || !fits(key)) return false;
    if (g_check.empty()) {
        if (!encrypt(key, kCheck, g_check_iv, g_check)) { g_check.clear(); return false; }
        if (save() != 0) { g_check.clear(); return false; }
    }
    g_key = key;
    g_open = true;
    return true;
}

void lock() {
    std::lock_guard lk(g_mu);
    g_open = false;
    ::explicit_bzero(g_key.data(), g_key.size());
}

int put(const std::string& service, const std::string& account, const std::string& secret) {
    if (service.empty() || service[0] == '#' || !plain(service) || !plain(account)) return EINVAL;
    std::lock_guard lk(g_mu);
    if (!g_open) return EPERM;
    Item now{service, account, {}, {}};
    if (!encrypt(g_key, secret, now.iv, now.cipher)) return EIO;
    const auto was = g_items;
    if (const auto it = find(service, account); it != g_items.end()) *it = std::move(now);
    else g_items.push_back(std::move(now));
    const int e = save();
    if (e) g_items = was;
    return e;
}

std::optional<std::string> get(const std::string& service, const std::string& account) {
    std::lock_guard lk(g_mu);
    if (!g_open) return std::nullopt;
    const auto it = find(service, account);
    return it == g_items.end() ? std::nullopt : decrypt(g_key, it->iv, it->cipher);
}

bool erase(const std::string& service, const std::string& account) {
    std::lock_guard lk(g_mu);
    load();
    const auto it = find(service, account);
    if (!g_usable || it == g_items.end()) return false;
    const auto was = g_items;
    g_items.erase(it);
    if (save() == 0) return true;
    g_items = was;
    return false;
}

std::vector<std::pair<std::string, std::string>> names() {
    std::lock_guard lk(g_mu);
    load();
    std::vector<std::pair<std::string, std::string>> out;
    for (const auto& i : g_items) out.emplace_back(i.service, i.account);
    return out;
}

void setFile(std::string path) {
    lock();
    std::lock_guard lk(g_mu);
    g_file = std::move(path);
}

}  // namespace fbx::xserver::keychain
