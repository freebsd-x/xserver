#pragma once
// What xarchive says on its pipe about the archive it's reading. It reads what a stranger
// made, so nothing here is trusted: the reader checks every size and name.

#include <cstdint>

namespace fbx::xserver::archive {

enum class Kind : uint8_t { File = 0, Folder = 1, Link = 2, HardLink = 3, Other = 4, End = 0x40, Failed = 0x41 };
enum class Trouble : uint32_t { None = 0, NeedsPassword = 1, WrongPassword = 2, Damaged = 3, NotAnArchive = 4 };

// Before each entry; then its name and what it links to. Of a File, when its data is
// asked for, the pieces: a Piece and its bytes, until one of no bytes.
struct Record {
    uint32_t magic = 0x58415243;
    Kind     kind = Kind::File;
    uint8_t  encrypted = 0;
    uint16_t mode = 0;
    uint32_t name = 0, link = 0;      // how long
    Trouble  trouble = Trouble::None; // Failed
    uint32_t pad = 0;
    int64_t  size = -1;               // -1: it doesn't say
    int64_t  mtime = 0;
};
static_assert(sizeof(Record) == 40);
struct Piece { uint32_t bytes = 0, pad = 0; uint64_t at = 0; };   // at: how far into the archive
static_assert(sizeof(Piece) == 16);

constexpr uint32_t kMostName = 4096, kMostPiece = 1u << 20;

}  // namespace fbx::xserver::archive
