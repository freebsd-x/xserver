#include "xserver/ime_service.h"
#include "shared/ime_text.h"
#include "xserver/ipc_socket.h"
#include "xserver/config_service.h"
#include "xserver/xbus_reply.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <span>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace fbx::xserver {

bool SendToShell(const shared::XBusMessage&);   // xbus_dispatcher.cc

// ─── Static state ─────────────────────────────────────────────────────────────

std::shared_ptr<IpcSocket> ImeService::active_client_;
std::map<std::weak_ptr<IpcSocket>, ImeService::Field, std::owner_less<std::weak_ptr<IpcSocket>>> ImeService::fields_;
uint32_t                   ImeService::locale_      = 0;
std::string                ImeService::composition_;
hangul::Composer           ImeService::hangul_;
hanja::List                ImeService::list_;
uint32_t                   ImeService::query_ = 0, ImeService::queries_ = 0;
bool                       ImeService::selected_ = false;
float                      ImeService::caret_x_ = 0, ImeService::caret_y_ = 0, ImeService::caret_h_ = 0;

namespace {
constexpr uint32_t kLocaleJa = 1, kLocaleKo = 3;
constexpr uint32_t kKeySpace = 57, kKeyHangul = 122, kKeyHanja = 123, kKeyF9 = 67;   // evdev
bool supportedLocale(uint32_t l) { return l == 0 || l == kLocaleJa || l == kLocaleKo; }
}  // namespace

// ─── UTF-8 helpers ────────────────────────────────────────────────────────────

static std::string encodeUtf8(uint32_t cp) noexcept {
    std::string s;
    if (cp < 0x80u) {
        s += static_cast<char>(cp);
    } else if (cp < 0x800u) {
        s += static_cast<char>(0xC0u | (cp >> 6));
        s += static_cast<char>(0x80u | (cp & 0x3Fu));
    } else {
        s += static_cast<char>(0xE0u | (cp >> 12));
        s += static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu));
        s += static_cast<char>(0x80u | (cp & 0x3Fu));
    }
    return s;
}

// ─── Romaji → Hiragana table ──────────────────────────────────────────────────
// Each entry maps a lowercase ASCII romaji string to a pre-encoded UTF-8
// hiragana string (monograph or digraph).  Longer entries must appear before
// shorter ones so that the prefix-matching logic terminates correctly.

struct REntry { std::string romaji; std::string utf8; };

static std::vector<REntry> g_table; // built lazily on first use

static void ensureTable() noexcept {
    if (!g_table.empty()) return;

    // Helper lambdas
    auto H  = [](uint32_t cp)              { return encodeUtf8(cp); };
    auto H2 = [](uint32_t a, uint32_t b)   { return encodeUtf8(a) + encodeUtf8(b); };

    // Codepoints used:
    // Vowels: あ=3042 い=3044 う=3046 え=3048 お=304A
    // K: か=304B き=304D く=304F け=3051 こ=3053
    // G: が=304C ぎ=304E ぐ=3050 げ=3052 ご=3054
    // S/Z: さ=3055 し=3057 す=3059 せ=305B そ=305D
    //      ざ=3056 じ=3058 ず=305A ぜ=305C ぞ=305E
    // T/D: た=305F ち=3061 つ=3064 て=3066 と=3068
    //      だ=3060 ぢ=3062 づ=3065 で=3067 ど=3069
    // N:   な=306A に=306B ぬ=306C ね=306D の=306E
    // H/B/P: は=306F ひ=3072 ふ=3075 へ=3078 ほ=307B
    //        ば=3070 び=3073 ぶ=3076 べ=3079 ぼ=307C
    //        ぱ=3071 ぴ=3074 ぷ=3077 ぺ=307A ぽ=307D
    // M:   ま=307E み=307F む=3080 め=3081 も=3082
    // Y:   や=3084 ゆ=3086 よ=3088
    // R:   ら=3089 り=308A る=308B れ=308C ろ=308D
    // W/N: わ=308F を=3092 ん=3093
    // Small: っ=3063 ゃ=3083 ゅ=3085 ょ=3087
    //        ぁ=3041 ぃ=3043 ぅ=3045 ぇ=3047 ぉ=3049

    g_table = {
        // ── Digraphs (must be before shorter prefixes) ─────────────────────
        // S/Z digraphs
        {"sha",  H2(0x3057,0x3083)}, // しゃ
        {"shi",  H(0x3057)},         // し
        {"shu",  H2(0x3057,0x3085)}, // しゅ
        {"sho",  H2(0x3057,0x3087)}, // しょ
        {"ja",   H2(0x3058,0x3083)}, // じゃ
        {"ji",   H(0x3058)},         // じ
        {"ju",   H2(0x3058,0x3085)}, // じゅ
        {"jo",   H2(0x3058,0x3087)}, // じょ
        // T/D digraphs
        {"cha",  H2(0x3061,0x3083)}, // ちゃ
        {"chi",  H(0x3061)},         // ち
        {"chu",  H2(0x3061,0x3085)}, // ちゅ
        {"cho",  H2(0x3061,0x3087)}, // ちょ
        {"tsu",  H(0x3064)},         // つ
        // K digraphs
        {"kya",  H2(0x304D,0x3083)}, // きゃ
        {"kyu",  H2(0x304D,0x3085)}, // きゅ
        {"kyo",  H2(0x304D,0x3087)}, // きょ
        // G digraphs
        {"gya",  H2(0x304E,0x3083)}, // ぎゃ
        {"gyu",  H2(0x304E,0x3085)}, // ぎゅ
        {"gyo",  H2(0x304E,0x3087)}, // ぎょ
        // N digraphs
        {"nya",  H2(0x306B,0x3083)}, // にゃ
        {"nyu",  H2(0x306B,0x3085)}, // にゅ
        {"nyo",  H2(0x306B,0x3087)}, // にょ
        // H digraphs
        {"hya",  H2(0x3072,0x3083)}, // ひゃ
        {"hyu",  H2(0x3072,0x3085)}, // ひゅ
        {"hyo",  H2(0x3072,0x3087)}, // ひょ
        // B digraphs
        {"bya",  H2(0x3073,0x3083)}, // びゃ
        {"byu",  H2(0x3073,0x3085)}, // びゅ
        {"byo",  H2(0x3073,0x3087)}, // びょ
        // P digraphs
        {"pya",  H2(0x3074,0x3083)}, // ぴゃ
        {"pyu",  H2(0x3074,0x3085)}, // ぴゅ
        {"pyo",  H2(0x3074,0x3087)}, // ぴょ
        // M digraphs
        {"mya",  H2(0x307F,0x3083)}, // みゃ
        {"myu",  H2(0x307F,0x3085)}, // みゅ
        {"myo",  H2(0x307F,0x3087)}, // みょ
        // R digraphs
        {"rya",  H2(0x308A,0x3083)}, // りゃ
        {"ryu",  H2(0x308A,0x3085)}, // りゅ
        {"ryo",  H2(0x308A,0x3087)}, // りょ
        // Small kana (x prefix — must come before single-letter entries)
        {"xtu",  H(0x3063)},         // っ
        {"xya",  H(0x3083)},         // ゃ
        {"xyu",  H(0x3085)},         // ゅ
        {"xyo",  H(0x3087)},         // ょ
        {"xa",   H(0x3041)},         // ぁ
        {"xi",   H(0x3043)},         // ぃ
        {"xu",   H(0x3045)},         // ぅ
        {"xe",   H(0x3047)},         // ぇ
        {"xo",   H(0x3049)},         // ぉ
        // ── Monographs ───────────────────────────────────────────────────────
        // Vowels
        {"a",    H(0x3042)},  // あ
        {"i",    H(0x3044)},  // い
        {"u",    H(0x3046)},  // う
        {"e",    H(0x3048)},  // え
        {"o",    H(0x304A)},  // お
        // K row
        {"ka",   H(0x304B)}, {"ki",   H(0x304D)}, {"ku",   H(0x304F)},
        {"ke",   H(0x3051)}, {"ko",   H(0x3053)},
        // G row
        {"ga",   H(0x304C)}, {"gi",   H(0x304E)}, {"gu",   H(0x3050)},
        {"ge",   H(0x3052)}, {"go",   H(0x3054)},
        // S row (shi handled above)
        {"sa",   H(0x3055)}, {"si",   H(0x3057)}, {"su",   H(0x3059)},
        {"se",   H(0x305B)}, {"so",   H(0x305D)},
        // Z row
        {"za",   H(0x3056)}, {"zi",   H(0x3058)}, {"zu",   H(0x305A)},
        {"ze",   H(0x305C)}, {"zo",   H(0x305E)},
        // T row (chi/tsu handled above)
        {"ta",   H(0x305F)}, {"ti",   H(0x3061)}, {"tu",   H(0x3064)},
        {"te",   H(0x3066)}, {"to",   H(0x3068)},
        // D row
        {"da",   H(0x3060)}, {"di",   H(0x3062)}, {"du",   H(0x3065)},
        {"de",   H(0x3067)}, {"do",   H(0x3069)},
        // N row
        {"na",   H(0x306A)}, {"ni",   H(0x306B)}, {"nu",   H(0x306C)},
        {"ne",   H(0x306D)}, {"no",   H(0x306E)},
        // H row
        {"ha",   H(0x306F)}, {"hi",   H(0x3072)}, {"fu",   H(0x3075)},
        {"hu",   H(0x3075)}, {"he",   H(0x3078)}, {"ho",   H(0x307B)},
        // B row
        {"ba",   H(0x3070)}, {"bi",   H(0x3073)}, {"bu",   H(0x3076)},
        {"be",   H(0x3079)}, {"bo",   H(0x307C)},
        // P row
        {"pa",   H(0x3071)}, {"pi",   H(0x3074)}, {"pu",   H(0x3077)},
        {"pe",   H(0x307A)}, {"po",   H(0x307D)},
        // M row
        {"ma",   H(0x307E)}, {"mi",   H(0x307F)}, {"mu",   H(0x3080)},
        {"me",   H(0x3081)}, {"mo",   H(0x3082)},
        // Y row
        {"ya",   H(0x3084)}, {"yu",   H(0x3086)}, {"yo",   H(0x3088)},
        // R row
        {"ra",   H(0x3089)}, {"ri",   H(0x308A)}, {"ru",   H(0x308B)},
        {"re",   H(0x308C)}, {"ro",   H(0x308D)},
        // W row
        {"wa",   H(0x308F)}, {"wi",   H(0x3090)}, {"we",   H(0x3091)},
        {"wo",   H(0x3092)},
        // N (double-n for ん; single-n is handled as a special case in FilterKeyPress)
        {"nn",   H(0x3093)},  // ん
    };
}

// ─── Internal helpers ─────────────────────────────────────────────────────────

static void sendText(IpcSocket& to, shared::InputEventType type, const std::string& utf8, std::size_t replace = 0) noexcept {
    for (const auto& m : shared::imeMessages(type, utf8, static_cast<uint32_t>(replace)))
        (void)to.sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});   // (in turn with the keys)
}

void ImeService::sendPreedit(const std::string& preedit) noexcept {
    if (active_client_) sendText(*active_client_, shared::InputEventType::ImePreedit, preedit);
}

void ImeService::sendCommit(const std::string& utf8, std::size_t replace) noexcept {
    if (active_client_ && !utf8.empty()) sendText(*active_client_, shared::InputEventType::ImeCommit, utf8, replace);
}

void ImeService::clearComposition() noexcept {
    composition_.clear();
    sendPreedit(""); // clear preedit display
}

void ImeService::commitPending() noexcept {
    if (locale_ == kLocaleKo) {
        std::string s = hangul_.flush();
        if (!s.empty()) { sendCommit(s); sendPreedit(""); }
    } else if (!composition_.empty()) {
        sendCommit(composition_);
        clearComposition();
    }
}

// The focused field: from Latin to the default method (Korean when that's Latin), or back.
void ImeService::toggleMethod() noexcept {
    commitPending();
    const uint32_t target = defaultLocale() ? defaultLocale() : kLocaleKo;
    locale_ = locale_ ? 0 : target;
    fields_[active_client_].locale = locale_;
    std::cout << "[ime] Toggled, locale=" << locale_ << "\n";
    broadcastMethodChanged();
}

void ImeService::broadcastMethodChanged() noexcept {
    svc::broadcast<char>("com.freebsdx.InputMethod", static_cast<uint32_t>(shared::ImOpcode::MethodChanged), nullptr);
}

uint32_t ImeService::defaultLocale() noexcept {
    uint32_t l = static_cast<uint32_t>(std::strtoul(ConfigService::get("ime.default", "0").c_str(), nullptr, 10));
    return supportedLocale(l) ? l : 0;
}

void ImeService::setDefaultLocale(uint32_t locale) noexcept {
    if (!supportedLocale(locale)) return;
    ConfigService::set("ime.default", std::to_string(locale));
    for (auto& [client, field] : fields_) field.locale = locale;
    if (active_client_ && locale_ != locale) {
        commitPending();
        locale_ = locale;
    }
}

uint32_t ImeService::currentLocale() noexcept {
    return active_client_ ? locale_ : defaultLocale();
}

// Korean: letters compose; anything else commits the syllable and passes through.
bool ImeService::filterHangul(const shared::InputMessage& msg) noexcept {
    uint32_t key = static_cast<uint32_t>(msg.value_a_);
    if (key == 14) {                                   // Backspace edits the syllable
        if (hangul_.backspace()) { sendPreedit(hangul_.preedit()); return true; }
        return false;
    }
    char ch = static_cast<char>(msg.char_value_);
    // Shift alone makes ㄲ of ㄱ: with Caps Lock on, every letter came as its capital.
    if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) ch = static_cast<char>((msg.modifiers_ & 1u) ? ch & ~0x20 : ch | 0x20);
    if (msg.char_value_ == 0 || !hangul::jamoForKey(ch)) {
        commitPending();
        return false;
    }
    std::string done = hangul_.feed(ch);
    if (!done.empty()) sendCommit(done);
    sendPreedit(hangul_.preedit());
    return true;
}

bool ImeService::tryCommitRomaji() noexcept {
    ensureTable();

    // Exact match → commit and clear
    for (const auto& e : g_table) {
        if (e.romaji == composition_) {
            sendCommit(e.utf8);
            composition_.clear();
            sendPreedit(""); // ensure preedit is cleared
            return true;
        }
    }

    // Prefix match → keep preedit visible, wait for more input
    for (const auto& e : g_table) {
        if (e.romaji.starts_with(composition_)) {
            sendPreedit(composition_);
            return true;
        }
    }

    // No match: try to salvage the prefix by committing it, then retry with tail
    if (composition_.size() > 1) {
        std::string prefix = composition_.substr(0, composition_.size() - 1);
        char tail = composition_.back();

        bool committed = false;
        for (const auto& e : g_table) {
            if (e.romaji == prefix) {
                sendCommit(e.utf8);
                committed = true;
                break;
            }
        }
        composition_.clear();
        if (!committed) {
            // Prefix itself is invalid; forward tail as plain ASCII
            sendPreedit("");
            return false;
        }
        composition_ += tail;
        return tryCommitRomaji(); // recurse with remaining char
    }

    // Single unrecognised character — pass through
    sendPreedit("");
    composition_.clear();
    return false;
}

void ImeService::finishTyping(const std::shared_ptr<IpcSocket>& client) noexcept {
    // (With the choices open, a click may be on one: it takes the syllable's place.)
    if (client && active_client_ == client && !list_.isOpen()) commitPending();
}

// ─── FilterKeyPress ───────────────────────────────────────────────────────────

bool ImeService::FilterKeyPress(const std::shared_ptr<IpcSocket>& focused_client,
                                const shared::InputMessage& msg) noexcept {
    // If the focused client changed, finish what was typed, and go on with its field
    if (active_client_ != focused_client) {
        closeChoices();
        commitPending();
        hangul_.flush();
        composition_.clear();
        query_ = 0;
        const auto f = fields_.find(focused_client);
        const bool on = focused_client && f != fields_.end() && f->second.on;
        active_client_ = on ? focused_client : nullptr;
        locale_ = on ? f->second.locale : 0;
        if (!on) return false;
    }

    // Only handle key-down events
    if (msg.value_b_ == 0) return false; // key release

    uint32_t key = static_cast<uint32_t>(msg.value_a_);
    const bool again = msg.value_b_ == 2;   // held down: it does what it does once

    // Ctrl+Space (Ctrl alone held): toggle, as 한/영 does (below). The only Ctrl key
    // taken: a keyboard without 한/영 has it, as on other systems.
    if (active_client_ && key == kKeySpace && (msg.modifiers_ & 0xFu) == 2u) {
        if (again) return true;
        closeChoices();
        toggleMethod();
        return true;
    }

    // Never intercept modified keys (Ctrl, Alt, Super)
    query_ = 0;   // (typing on before the field answered: the caret has moved)
    if (msg.modifiers_ & 0xEu) {   // bits 1(Ctrl) 2(Alt) 3(Super)
        closeChoices();
        commitPending();           // (a shortcut is about the whole text: Ctrl+S saves the last syllable too)
        return false;
    }

    // The list of choices has the keyboard while it's open; a key it has no use for
    // puts it away and does what it always does.
    const bool hanja_key = key == kKeyHanja || (key == kKeyF9 && locale_ == kLocaleKo);
    if (again && hanja_key && active_client_) return true;
    if (list_.isOpen()) {
        if (hanja_key) { closeChoices(); return true; }
        switch (list_.key(key)) {
        case hanja::List::Key::Chosen: commitChoice(); return true;
        case hanja::List::Key::Moved:  showChoices();  return true;
        case hanja::List::Key::Closed: closeChoices(); return true;
        case hanja::List::Key::Ignored:
            if (key == 42 || key == 54) return false;   // Shift alone
            closeChoices();
        }
    } else if (hanja_key && active_client_) {
        askContext();
        return true;
    }

    // 한/영 or Shift+Space (and Ctrl+Space, above): toggle this field between Latin
    // and the default method (Korean when the default is Latin).
    if (active_client_ && (key == kKeyHangul || (key == kKeySpace && (msg.modifiers_ & 1u)))) {
        if (again) return true;
        toggleMethod();
        return true;
    }

    if (locale_ == 0) return false; // passthrough — no interception
    if (locale_ == kLocaleKo) return filterHangul(msg);

    // ── Backspace ─────────────────────────────────────────────────────────────
    if (key == 14) {
        if (!composition_.empty()) {
            composition_.pop_back();
            sendPreedit(composition_);
            return true; // consumed
        }
        return false; // let app handle normal delete
    }

    // ── Escape: cancel composition ────────────────────────────────────────────
    if (key == 1) {
        if (!composition_.empty()) {
            clearComposition();
            return true;
        }
        return false;
    }

    // ── Enter: commit raw romaji as ASCII, then pass Enter through ────────────
    if (key == 28) {
        if (!composition_.empty()) {
            sendCommit(composition_);
            clearComposition();
        }
        return false; // let Enter through for newline / form submission
    }

    // ── Only intercept printable ASCII a-z (and x for small kana) ────────────
    if (msg.char_value_ == 0) {
        // Non-printable (arrows, F-keys, etc.) — commit pending if any, pass through
        if (!composition_.empty()) {
            sendCommit(composition_); // commit raw
            clearComposition();
        }
        return false;
    }

    char ch = static_cast<char>(msg.char_value_);
    if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'))) {
        // Digit, punctuation, space etc. — commit pending and pass through
        if (!composition_.empty()) {
            sendCommit(composition_); // raw romaji
            clearComposition();
        }
        return false;
    }

    // Normalise to lowercase
    char lc = (ch >= 'A' && ch <= 'Z') ? static_cast<char>(ch - 'A' + 'a') : ch;

    // ── Special "n" rule ──────────────────────────────────────────────────────
    // If composition is "n" and the next char is a consonant (not n, vowel),
    // commit ん first then start a fresh composition with the new char.
    if (composition_ == "n" &&
        lc != 'n' && lc != 'a' && lc != 'i' && lc != 'u' && lc != 'e' && lc != 'o') {
        sendCommit(encodeUtf8(0x3093)); // ん
        composition_.clear();
        // Fall through: append lc below
    }

    // ── Double-consonant → っ ─────────────────────────────────────────────────
    // e.g. "kk" → っ + restart with "k"
    if (composition_.size() == 1 && composition_[0] == lc &&
        lc != 'n' && lc != 'a' && lc != 'i' && lc != 'u' && lc != 'e' && lc != 'o') {
        sendCommit(encodeUtf8(0x3063)); // っ
        composition_.clear();
        // Fall through: append lc below
    }

    composition_ += lc;
    return tryCommitRomaji();
}

// ─── XBus handler ─────────────────────────────────────────────────────────────

void ImeService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                const shared::XBusMessage& msg) noexcept {
    auto op = static_cast<shared::IMEOpcode>(msg.opcode_);

    if (op == shared::IMEOpcode::Activate) {
        const auto* req = reinterpret_cast<const shared::IMEActivateRequest*>(msg.payload_);
        // Finish what was being typed into the previous field
        closeChoices();
        query_ = 0;
        if (active_client_ && active_client_ != client) commitPending();
        hangul_.flush();
        active_client_ = client;
        // A field with no preference gets what the app's last one had, at first the
        // system default method.
        std::erase_if(fields_, [](const auto& f) { return f.first.expired(); });
        const auto [f, first] = fields_.try_emplace(client, Field{defaultLocale(), true});
        if (req->locale_) f->second.locale = req->locale_;
        f->second.on = true;
        locale_ = f->second.locale;
        composition_.clear();
        std::cout << "[ime] Activated for client, locale=" << locale_ << "\n";
    }
    else if (op == shared::IMEOpcode::Deactivate) {
        if (const auto f = fields_.find(client); f != fields_.end()) f->second.on = false;
        if (active_client_ == client) {
            closeChoices();
            query_ = 0;
            commitPending();
            active_client_ = nullptr;
            locale_        = 0;
            std::cout << "[ime] Deactivated\n";
        }
    }
    else if (op == shared::IMEOpcode::Context) {
        shared::IMEContext c{};
        std::memcpy(&c, msg.payload_, sizeof(c));
        if (client == active_client_ && query_ != 0 && c.query_ == query_) takeContext(c);
    }
}

// ─── Hanja ────────────────────────────────────────────────────────────────────

namespace {
std::string g_dictionary_path;
std::function<std::pair<float, float>(const IpcSocket*)> g_origin;
std::function<void()> g_refocus;
std::function<std::shared_ptr<IpcSocket>()> g_target;

// Mapped, not read: only the pages a search touches come into memory.
std::string_view dictionary() noexcept {
    static const std::string_view d = []() -> std::string_view {
        const int fd = ::open(g_dictionary_path.c_str(), O_RDONLY | O_CLOEXEC);
        struct stat st{};
        void* p = fd >= 0 && ::fstat(fd, &st) == 0 && st.st_size > 0
                      ? ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
        if (fd >= 0) ::close(fd);
        if (p == MAP_FAILED) {
            std::cerr << "[ime] No Hanja dictionary at '" << g_dictionary_path << "'\n";
            return {};
        }
        return {static_cast<const char*>(p), static_cast<size_t>(st.st_size)};
    }();
    return d;
}

void toShell(shared::ImOpcode op, const void* payload, size_t n) noexcept {
    shared::XBusMessage m{};
    m.magic_ = shared::XBUS_MAGIC;
    std::strncpy(m.service_name_, "com.freebsdx.InputMethod", sizeof(m.service_name_) - 1);
    m.opcode_ = static_cast<uint32_t>(op);
    std::memcpy(m.payload_, payload, n);
    (void)SendToShell(m);
}
// Cut at a whole character.
template <size_t N>
void copyText(char (&to)[N], std::string_view s) noexcept {
    size_t n = std::min(s.size(), N - 1);
    while (n > 0 && n < s.size() && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    std::memcpy(to, s.data(), n);
}
}  // namespace

void ImeService::setDictionary(std::string path) noexcept { g_dictionary_path = std::move(path); }
void ImeService::setOrigin(std::function<std::pair<float, float>(const IpcSocket*)> origin) noexcept { g_origin = std::move(origin); }
void ImeService::setRefocus(std::function<void()> refocus) noexcept { g_refocus = std::move(refocus); }

void ImeService::askContext() noexcept {
    if (++queries_ == 0) ++queries_;
    query_ = queries_;
    shared::InputMessage m{};
    m.type_ = shared::InputEventType::ImeQuery;
    m.value_a_ = static_cast<int32_t>(query_);
    (void)active_client_->sendSurely({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

void ImeService::takeContext(const shared::IMEContext& c) noexcept {
    query_ = 0;
    std::string text(c.text_, std::min<size_t>(c.bytes_, sizeof(c.text_)));
    const std::string composing = locale_ == kLocaleKo ? hangul_.preedit() : std::string{};
    selected_ = c.selected_ != 0 && composing.empty();
    if (c.selected_ && !selected_) text.clear();   // what's typed is about to replace it
    text += composing;
    auto found = selected_ ? hanja::lookup(dictionary(), text) : hanja::choices(dictionary(), text);
    if (found.empty()) return;
    const auto [ox, oy] = g_origin ? g_origin(active_client_.get()) : std::pair{0.0f, 0.0f};
    caret_x_ = ox + c.x_;
    caret_y_ = oy + c.y_;
    caret_h_ = c.height_;
    list_.open(std::move(found));
    showChoices();
}

void ImeService::showChoices() noexcept {
    for (size_t i = 0; i < list_.pageSize(); ++i) {
        const auto& c = list_.items()[list_.pageStart() + i];
        shared::ImChoiceRow r{};
        r.row_ = static_cast<uint32_t>(i);
        copyText(r.text_, c.text);
        copyText(r.note_, c.note);
        toShell(shared::ImOpcode::ChoiceRow, &r, sizeof(r));
    }
    shared::ImChoices l{};
    l.rows_ = static_cast<uint32_t>(list_.pageSize());
    l.selected_ = static_cast<uint32_t>(list_.selected() - list_.pageStart());
    l.page_ = static_cast<uint32_t>(list_.pageStart() / hanja::List::kPage);
    l.pages_ = static_cast<uint32_t>((list_.items().size() + hanja::List::kPage - 1) / hanja::List::kPage);
    l.x_ = caret_x_; l.y_ = caret_y_; l.height_ = caret_h_;
    toShell(shared::ImOpcode::Choices, &l, sizeof(l));
}

void ImeService::closeChoices() noexcept {
    if (!list_.isOpen()) return;
    list_.close();
    const shared::ImChoices none{};
    toShell(shared::ImOpcode::Choices, &none, sizeof(none));
}

void ImeService::commitChoice() noexcept {
    const hanja::Choice c = list_.items()[list_.selected()];
    closeChoices();
    // The syllable being composed is the end of what's converted, and isn't in the
    // field yet: only what comes before it is replaced there.
    const size_t composing = locale_ == kLocaleKo ? hangul_.flush().size() : 0;
    sendPreedit("");
    sendCommit(c.text, selected_ || c.replaces <= composing ? 0 : c.replaces - composing);
}

void ImeService::choose(uint32_t row) noexcept {
    if (!list_.select(row)) return;
    commitChoice();
    if (g_refocus) g_refocus();
}

void ImeService::setTarget(std::function<std::shared_ptr<IpcSocket>()> target) noexcept { g_target = std::move(target); }

bool ImeService::typeInto(const std::string& utf8) noexcept {
    const auto to = g_target ? g_target() : nullptr;
    const auto f = to ? fields_.find(to) : fields_.end();
    if (utf8.empty() || f == fields_.end() || !f->second.on) return false;
    if (active_client_ == to) { closeChoices(); commitPending(); }   // what was being composed, first
    sendText(*to, shared::InputEventType::ImeCommit, utf8);
    return true;
}

// ─── InputMethodService ───────────────────────────────────────────────────────

namespace {
struct Method { const char* name; const char* lang; uint32_t locale; };
constexpr Method kMethods[] = {
    {"us-qwerty",       "en", 0},
    {"hangul-2beolsik", "ko", kLocaleKo},
    {"romaji-kana",     "ja", kLocaleJa},
};
}  // namespace

void InputMethodService::handleMessage(const shared::XBusMessage& msg,
                                       std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::ImOpcode;
    constexpr const char* kName = "com.freebsdx.InputMethod";
    switch (static_cast<O>(msg.opcode_)) {
    case O::ListMethods: {
        std::vector<Method> all(std::begin(kMethods), std::end(kMethods));
        uint32_t cur = ImeService::currentLocale();
        auto pg = svc::makePage<shared::ImPage>(svc::readPage(msg), all,
            [cur](shared::ImEntry& e, const Method& m) {
                std::strncpy(e.name_, m.name, sizeof(e.name_) - 1);
                std::strncpy(e.lang_, m.lang, sizeof(e.lang_) - 1);
                e.active_ = m.locale == cur ? 1u : 0u;
            });
        svc::reply(msg, client, kName, msg.opcode_, &pg);
        break;
    }
    case O::SetActive: {
        shared::ImSetRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.name_[sizeof(req.name_) - 1] = '\0';
        bool ok = false;
        for (const auto& m : kMethods)
            if (std::strcmp(m.name, req.name_) == 0) { ImeService::setDefaultLocale(m.locale); ok = true; }
        if (!ok) std::cerr << "[ime] Unknown input method '" << req.name_ << "'\n";
        svc::ack(msg, client, kName);
        if (ok) svc::broadcast<char>(kName, static_cast<uint32_t>(O::MethodChanged), nullptr);
        break;
    }
    case O::Type: {
        shared::ImType t{};
        std::memcpy(&t, msg.payload_, sizeof(t));
        const uint32_t typed = ImeService::typeInto(std::string(t.text_, strnlen(t.text_, sizeof(t.text_))));
        svc::reply(msg, client, kName, msg.opcode_, &typed);
        break;
    }
    case O::Choose: {   // (the service is the shell's alone)
        uint32_t row = 0;
        std::memcpy(&row, msg.payload_, sizeof(row));
        ImeService::choose(row);
        break;
    }
    default: break;
    }
}

} // namespace fbx::xserver
