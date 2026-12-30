#pragma once
#include <cstdint>

// When to say that the disk is nearly full: once as little is left, once more when nothing
// much is; and again only after there was room in between (so not for each file that comes
// and goes about the line).
namespace fbx::xserver {

class DiskRoom {
public:
    enum class Say { Nothing, NearlyFull, Full };
    static constexpr uint64_t kLittle = 1ull << 30, kNone = 100ull << 20;

    Say look(uint64_t free_bytes) noexcept {
        if (free_bytes >= kLittle + kLittle / 2) little_ = false;
        if (free_bytes >= kNone * 2) none_ = false;
        if (free_bytes < kNone && !none_) { none_ = little_ = true; return Say::Full; }
        if (free_bytes < kLittle && !little_) { little_ = true; return Say::NearlyFull; }
        return Say::Nothing;
    }

private:
    bool little_ = false, none_ = false;
};

}  // namespace fbx::xserver
