#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include <memory>
#include <string>
#include <string_view>

namespace fbx::xserver {

// com.freebsdx.Locale — the language of the desktop's words (one of
// kDesktopLocales). Kept in the desktop folder's locale; the shell is started with it as
// FBX_LOCALE (and the apps it opens have it from there); a change is broadcast
// (LocaleChanged): the shell starts again in it, an app takes it as it next opens.
//   GetLocale     → LocaleState
//   SetLocale(req)→ persist + broadcast LocaleChanged
class LocaleService {
public:
    static void init() noexcept;
    static void handleMessage(const shared::XBusMessage& msg,
                              std::shared_ptr<IpcSocket> client) noexcept;

    static std::string currentLocale() noexcept;
    // The one of kDesktopLocales meant ("ko" → "ko_KR.UTF-8"), or "" for none.
    static std::string supported(std::string_view wanted) noexcept;

private:
    static shared::LocaleState buildState() noexcept;
    static void sendState(IpcSocket* client, uint32_t tid) noexcept;
    static std::string path() noexcept;

    static std::string locale_;   // e.g. "en_US.UTF-8"
};

}  // namespace fbx::xserver
