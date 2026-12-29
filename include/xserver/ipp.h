#pragma once
// IPP's messages, as RFC 8010 writes them down: what's sent to a printer and read back from it.
// Our own, for printing without CUPS. Pure logic.
//
// What comes back is what a device on the network says: every length is checked against
// what's left, and a message that doesn't add up is no message. Collections (media-col and
// the like) are read past, not kept: nothing here needs what's inside them.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace fbx::xserver::ipp {

enum class Group : uint8_t { Operation = 0x01, Job = 0x02, End = 0x03, Printer = 0x04, Unsupported = 0x05 };

enum class Tag : uint8_t {
    Unsupported = 0x10, Unknown = 0x12, NoValue = 0x13,
    Integer = 0x21, Boolean = 0x22, Enum = 0x23,
    OctetString = 0x30, DateTime = 0x31, Resolution = 0x32, Range = 0x33,
    BeginCollection = 0x34, TextWithLanguage = 0x35, NameWithLanguage = 0x36, EndCollection = 0x37,
    Text = 0x41, Name = 0x42, Keyword = 0x44, Uri = 0x45, UriScheme = 0x46,
    Charset = 0x47, Language = 0x48, MimeType = 0x49, MemberName = 0x4A,
};

enum Operation : uint16_t {
    PrintJob = 0x0002, ValidateJob = 0x0004, CancelJob = 0x0008,
    GetJobAttributes = 0x0009, GetPrinterAttributes = 0x000B,
};

// Status codes worth telling apart.
inline constexpr uint16_t kOk = 0x0000, kOkIgnored = 0x0001, kOkConflicting = 0x0002;
inline constexpr uint16_t kNotPossible = 0x0404, kFormatUnsupported = 0x040A, kBusy = 0x0507,
                          kNotAccepting = 0x0506, kTemporary = 0x0505;
inline bool ok(uint16_t status) noexcept { return status < 0x0100; }

// The job's states (job-state) and the printer's (printer-state).
enum JobState : int32_t { Pending = 3, Held = 4, Processing = 5, Stopped = 6, Canceled = 7, Aborted = 8, Completed = 9 };
enum PrinterState : int32_t { Idle = 3, Busy = 4, Halted = 5 };

struct Value {
    std::string text;                  // strings of every kind; the bytes of a date
    int32_t     a = 0, b = 0;          // integer, enum, boolean; a range's ends; a resolution's x and y
    uint8_t     units = 0;             // a resolution's: 3 per inch, 4 per cm
};

struct Attribute {
    Group              group = Group::Operation;
    Tag                tag = Tag::Keyword;       // the first value's
    std::string        name;
    std::vector<Value> values;
};

struct Message {
    uint8_t                major = 2, minor = 0;
    uint16_t               code = 0;            // the operation asked, or the status answered
    uint32_t               request = 1;
    std::vector<Attribute> attributes;

    [[nodiscard]] const Attribute* find(std::string_view name, std::optional<Group> in = {}) const noexcept {
        for (const auto& a : attributes)
            if (a.name == name && (!in || a.group == *in)) return &a;
        return nullptr;
    }
    [[nodiscard]] std::optional<int32_t> integer(std::string_view name) const noexcept {
        const Attribute* a = find(name);
        if (!a || a->values.empty() || (a->tag != Tag::Integer && a->tag != Tag::Enum && a->tag != Tag::Boolean)) return {};
        return a->values.front().a;
    }
    [[nodiscard]] std::string text(std::string_view name) const {
        const Attribute* a = find(name);
        return a && !a->values.empty() && a->tag != Tag::Integer && a->tag != Tag::Enum ? a->values.front().text : std::string{};
    }
    [[nodiscard]] std::vector<std::string> texts(std::string_view name) const {
        std::vector<std::string> out;
        if (const Attribute* a = find(name)) for (const auto& v : a->values) out.push_back(v.text);
        return out;
    }
    [[nodiscard]] bool has(std::string_view name, std::string_view value) const {
        if (const Attribute* a = find(name))
            for (const auto& v : a->values) if (v.text == value) return true;
        return false;
    }

    // Adding, for what's sent. Each in its group, in the order they're added.
    Message& add(Group g, Tag t, std::string name, std::vector<std::string> texts) {
        Attribute at{g, t, std::move(name), {}};
        for (auto& s : texts) at.values.push_back({std::move(s)});
        attributes.push_back(std::move(at));
        return *this;
    }
    Message& add(Group g, Tag t, std::string name, std::string text) {
        return add(g, t, std::move(name), std::vector<std::string>{std::move(text)});
    }
    Message& add(Group g, Tag t, std::string name, int32_t n) {
        attributes.push_back({g, t, std::move(name), {Value{{}, n}}});
        return *this;
    }
    Message& range(Group g, std::string name, int32_t from, int32_t to) {
        attributes.push_back({g, Tag::Range, std::move(name), {Value{{}, from, to}}});
        return *this;
    }
};

// A request to a printer, with the three attributes every one begins with.
inline Message request(uint16_t op, uint32_t id, const std::string& printer_uri, const std::string& user) {
    Message m;
    m.code = op;
    m.request = id;
    m.add(Group::Operation, Tag::Charset, "attributes-charset", std::string("utf-8"))
     .add(Group::Operation, Tag::Language, "attributes-natural-language", std::string("en"))
     .add(Group::Operation, Tag::Uri, "printer-uri", printer_uri)
     .add(Group::Operation, Tag::Name, "requesting-user-name", user.empty() ? std::string("user") : user);
    return m;
}

namespace detail {
inline void u16(std::string& o, uint32_t v) { o += static_cast<char>(v >> 8 & 0xFF); o += static_cast<char>(v & 0xFF); }
inline void u32(std::string& o, uint32_t v) { u16(o, v >> 16); u16(o, v & 0xFFFF); }
inline uint32_t r16(std::string_view s, size_t at) {
    return static_cast<uint32_t>(static_cast<uint8_t>(s[at])) << 8 | static_cast<uint8_t>(s[at + 1]);
}
inline uint32_t r32(std::string_view s, size_t at) { return r16(s, at) << 16 | r16(s, at + 2); }

inline bool numeric(Tag t) noexcept { return t == Tag::Integer || t == Tag::Enum; }
}  // namespace detail

// The message's bytes, up to where a document would follow. Values too long for IPP's 16-bit
// lengths are cut.
inline std::string encode(const Message& m) {
    using namespace detail;
    std::string o;
    o += static_cast<char>(m.major);
    o += static_cast<char>(m.minor);
    u16(o, m.code);
    u32(o, m.request);
    std::optional<Group> open;
    for (const auto& a : m.attributes) {
        if (open != a.group) { o += static_cast<char>(a.group); open = a.group; }
        bool first = true;
        for (const auto& v : a.values.empty() ? std::vector<Value>{Value{}} : a.values) {
            o += static_cast<char>(a.tag);
            const std::string_view name = first ? std::string_view(a.name).substr(0, 0x7FFF) : std::string_view{};
            u16(o, static_cast<uint32_t>(name.size()));
            o += name;
            first = false;
            if (numeric(a.tag)) { u16(o, 4); u32(o, static_cast<uint32_t>(v.a)); }
            else if (a.tag == Tag::Boolean) { u16(o, 1); o += static_cast<char>(v.a ? 1 : 0); }
            else if (a.tag == Tag::Range) { u16(o, 8); u32(o, static_cast<uint32_t>(v.a)); u32(o, static_cast<uint32_t>(v.b)); }
            else if (a.tag == Tag::Resolution) { u16(o, 9); u32(o, static_cast<uint32_t>(v.a)); u32(o, static_cast<uint32_t>(v.b)); o += static_cast<char>(v.units); }
            else if (a.tag == Tag::NoValue || a.tag == Tag::Unknown || a.tag == Tag::Unsupported) u16(o, 0);
            else {
                const std::string_view s = std::string_view(v.text).substr(0, 0x7FFF);
                u16(o, static_cast<uint32_t>(s.size()));
                o += s;
            }
        }
    }
    o += static_cast<char>(Group::End);
    return o;
}

// The message at the start of `s`; `end` is where it stops (what follows is a document).
// Nothing if it doesn't add up, or if it holds more than `most` attributes.
inline std::optional<Message> decode(std::string_view s, size_t* end = nullptr, size_t most = 20000) {
    using namespace detail;
    if (s.size() < 9) return std::nullopt;
    Message m;
    m.major = static_cast<uint8_t>(s[0]);
    m.minor = static_cast<uint8_t>(s[1]);
    m.code = static_cast<uint16_t>(r16(s, 2));
    m.request = r32(s, 4);
    if (m.major < 1 || m.major > 2) return std::nullopt;
    size_t at = 8;
    std::optional<Group> group;
    int depth = 0;                                   // inside collections: read past
    while (true) {
        if (at >= s.size()) return std::nullopt;
        const uint8_t t = static_cast<uint8_t>(s[at]);
        if (t < 0x10) {                              // a group begins, or the end
            if (depth != 0) return std::nullopt;
            ++at;
            if (t == static_cast<uint8_t>(Group::End)) break;
            if (t == 0x00) return std::nullopt;
            group = static_cast<Group>(t);
            continue;
        }
        if (!group || at + 3 > s.size()) return std::nullopt;
        const size_t name_len = r16(s, at + 1);
        if (at + 3 + name_len + 2 > s.size()) return std::nullopt;
        const std::string_view name = s.substr(at + 3, name_len);
        const size_t value_len = r16(s, at + 3 + name_len);
        const size_t v = at + 5 + name_len;
        if (v + value_len > s.size()) return std::nullopt;
        const std::string_view value = s.substr(v, value_len);
        at = v + value_len;
        const Tag tag = static_cast<Tag>(t);
        if (t == 0x7F) return std::nullopt;          // an extended tag: not ours to read
        if (tag == Tag::BeginCollection) { if (++depth > 8) return std::nullopt; if (depth == 1 && !name.empty()) m.attributes.push_back({*group, tag, std::string(name), {}}); continue; }
        if (tag == Tag::EndCollection) { if (--depth < 0) return std::nullopt; continue; }
        if (depth > 0) continue;                     // a member's name or value
        if (tag == Tag::MemberName) return std::nullopt;
        if (name.empty()) {                          // another value of the one before
            if (m.attributes.empty()) return std::nullopt;
        } else {
            if (m.attributes.size() >= most) return std::nullopt;
            m.attributes.push_back({*group, tag, std::string(name), {}});
        }
        Attribute& a = m.attributes.back();
        if (a.tag == Tag::BeginCollection) continue;  // (a 1setOf collection's next value)
        Value val;
        if (numeric(tag)) {
            if (value_len != 4) return std::nullopt;
            val.a = static_cast<int32_t>(r32(value, 0));
        } else if (tag == Tag::Boolean) {
            if (value_len != 1) return std::nullopt;
            val.a = value[0] != 0;
        } else if (tag == Tag::Range) {
            if (value_len != 8) return std::nullopt;
            val.a = static_cast<int32_t>(r32(value, 0));
            val.b = static_cast<int32_t>(r32(value, 4));
        } else if (tag == Tag::Resolution) {
            if (value_len != 9) return std::nullopt;
            val.a = static_cast<int32_t>(r32(value, 0));
            val.b = static_cast<int32_t>(r32(value, 4));
            val.units = static_cast<uint8_t>(value[8]);
        } else if (tag == Tag::TextWithLanguage || tag == Tag::NameWithLanguage) {
            // (two lengths inside: the language's, then the text's)
            if (value_len < 4) return std::nullopt;
            const size_t ll = r16(value, 0);
            if (2 + ll + 2 > value_len) return std::nullopt;
            const size_t tl = r16(value, 2 + ll);
            if (2 + ll + 2 + tl != value_len) return std::nullopt;
            val.text = std::string(value.substr(4 + ll, tl));
        } else {
            val.text = std::string(value);
        }
        a.values.push_back(std::move(val));
    }
    if (end) *end = at;
    return m;
}

}  // namespace fbx::xserver::ipp
