#pragma once
// Remote Desktop's encrypted sign-in (VeNCrypt's X509Vnc): the certificate the desktop shows
// a viewer, and what a viewer checks it by. remote_desktop_service.cc does the talking.
//
// MIT License, (c) 2026 The FreeBSD-X Project.
#include <cstdint>
#include <string>

struct ssl_ctx_st;

namespace fbx::xserver::rfb {

// The security type, the one way of it we speak, and its version.
constexpr uint8_t  kVeNCrypt = 19;
constexpr uint32_t kX509Vnc = 261;

// What a visitor's connection is encrypted with: the key and certificate in the file at
// `path`, made (for this desktop alone, signed by itself, good for ten years) if there's
// none that can be used. It stays the same from then on, so a viewer that has seen it once
// knows the desktop again. Null: it couldn't be made, and there's no encrypted sign-in.
// `fingerprint`: the certificate's SHA-256, as viewers show it (AB:CD:...).
[[nodiscard]] ssl_ctx_st* serverContext(const std::string& path, std::string& fingerprint) noexcept;

}  // namespace fbx::xserver::rfb
