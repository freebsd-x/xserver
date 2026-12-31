#include "xserver/local_ai_service.h"

#include "shared/app_data.h"
#include "shared/personal_data.h"
#include "xserver/aside.h"
#include "xserver/consent_broker.h"
#include "xserver/desktop_services.h"
#include "xserver/local_ai.h"
#include "xserver/peer_identity.h"

#include <cstdlib>
#include <cstring>
#include <optional>

namespace fbx::xserver {

namespace {

constexpr const char* kService = "com.freebsdx.LocalAi";
constexpr const char* kApp = "com.freebsdx.assistant";
std::optional<bool> g_answer;                                // (the loop's thread only)

localai::LocalAi& ai() {
    static localai::LocalAi* const one = [] {
        localai::Places at;
        const char* home = std::getenv("HOME");
        const std::string h = home ? home : "";
        at.data = shared::appdata::data(kApp, "assistant");
        const char* config = std::getenv("XDG_CONFIG_HOME");
        at.autostart = (config && *config == '/' ? std::string(config) : h + "/.config") + "/autostart";
        // One built for this very processor first (the Assistant's setup-local-model); then
        // our own (packaging/mkllama.sh), and FreeBSD's package.
        at.programs = {h + "/.local/opt/llama.cpp-b10975/bin/llama-server",
                       "/usr/local/lib/freebsdx/llama/bin/llama-server", "/usr/local/bin/llama-server"};
        for (const auto& a : installedApps())
            if (a.id == kApp && a.exec.ends_with("/bin/assistant"))
                at.helper = {a.exec.substr(0, a.exec.size() - 14) + "/Resources/freebsdx-local-model"};
        // (A test's own: a folder with a fetcher in it, and made-up models.)
        localai::Piece model = localai::model(), speech = localai::speech();
        if (const char* made_up = std::getenv("FBX_LOCAL_AI_TEST"); made_up && *made_up == '/') {
            const std::string t = made_up;
            at.programs = {t + "/llama-server"};
            at.fetcher = {t + "/fetcher"};
            at.helper = {t + "/helper"};
            at.port = 1;
            at.spare = 0;
            const char* sum = std::getenv("FBX_LOCAL_AI_SUM");
            const char* bytes = std::getenv("FBX_LOCAL_AI_BYTES");
            for (localai::Piece* p : {&model, &speech}) {
                p->sha256 = sum ? sum : "";
                p->bytes = bytes ? std::strtoull(bytes, nullptr, 10) : 0;
                p->url = t + "/model";
            }
        }
        return new localai::LocalAi(at, model, speech);      // (never taken down)
    }();
    return *one;
}

void reply(const std::shared_ptr<IpcSocket>& client, const shared::XBusMessage& to, bool declined = false) {
    const localai::Status s = ai().status();
    shared::LocalAiState r{};
    r.is_ = static_cast<uint32_t>(s.state);
    r.program_ = s.program;
    r.speech_ = s.speech;
    r.declined_ = declined;
    r.done_ = s.done;
    r.all_ = s.all;
    r.model_bytes_ = localai::model().bytes;
    r.speech_bytes_ = localai::speech().bytes;
    shared::personal::put(r.why_, s.why);
    shared::XBusMessage m{};
    m.transaction_id_ = to.transaction_id_;
    std::strncpy(m.service_name_, kService, sizeof(m.service_name_) - 1);
    m.opcode_ = to.opcode_;
    std::memcpy(m.payload_, &r, sizeof(r));
    client->sendMessage({reinterpret_cast<const uint8_t*>(&m), sizeof(m)});
}

}  // namespace

void LocalAiService::answered(bool yes) noexcept { g_answer = yes; }
void LocalAiService::answerOver() noexcept { g_answer.reset(); }

void LocalAiService::handleMessage(const shared::XBusMessage& msg, std::shared_ptr<IpcSocket> client) noexcept {
    using O = shared::LocalAiOpcode;
    shared::LocalAiAsk ask{};
    std::memcpy(&ask, msg.payload_, sizeof(ask));
    const auto op = static_cast<O>(msg.opcode_);
    if (op == O::SetUp) {
        const auto answer = std::exchange(g_answer, std::nullopt);
        if (!answer) {
            if (consent::pending(kApp, shared::kConsentLocalAi)) { aside([msg, client] { reply(client, msg); }); return; }
            // What it says is ours, not the app's.
            consent::hold(kApp, "Assistant", shared::kConsentLocalAi, client, msg,
                          std::to_string(localai::model().bytes) + "\n" + std::to_string(ask.speech_ ? localai::speech().bytes : 0));
            return;
        }
        if (!*answer) { aside([msg, client] { reply(client, msg, true); }); return; }
        aside([speech = ask.speech_ != 0] { if (ai().setUp(speech)) ai().start(); });
    }
    // Off the loop: it looks at files, and asks the model whether it's there.
    aside([op, ask, msg, client] {
        if (op == O::Stop) ai().stop();
        if (op == O::Start) ai().start();
        if (op == O::Remove) ai().remove(ask.speech_ != 0);
        if (op >= O::GetState && op <= O::Remove) reply(client, msg);
    });
}

}  // namespace fbx::xserver
