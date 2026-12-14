#pragma once

// A text field of a wire struct (char name_[N]) as a std::string. A client
// needn't end the field with a zero byte: reading it as a C string ran past
// the struct (the XBus fuzzer found several, review #6). Only char arrays
// are accepted, so it can't be handed a pointer whose size it doesn't know.

#include <cstddef>
#include <cstring>
#include <string>

namespace fbx::xserver {

template <std::size_t N>
std::string wireString(const char (&field)[N]) {
    return std::string(field, ::strnlen(field, N));
}

}  // namespace fbx::xserver
