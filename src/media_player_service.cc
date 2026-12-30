// media_player_service.cc — compositor-side relay for com.freebsdx.MediaPlayer
//
// This service is a thin relay + state store:
//   • ReportState from a client  → update stored state, broadcast StateChanged
//   • Play/Pause/.../Seek/Volume → broadcast the command to all clients
//   • broadcastMediaKey()        → called from input event loop, broadcasts MediaKey

#include "xserver/media_player_service.h"

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }
using fbx::xserver::BroadcastXBusMessage;

#include <algorithm>
#include <cstring>
#include <iostream>

namespace fbx {

using namespace shared;

std::mutex               MediaPlayerService::mutex_;
std::vector<MediaPlayerService::Player> MediaPlayerService::players_;

static void broadcastState(const MediaPlayerState& s) noexcept {
    XBusMessage out{};
    std::strncpy(out.service_name_, "com.freebsdx.MediaPlayer", sizeof(out.service_name_) - 1);
    out.opcode_ = static_cast<uint32_t>(MediaPlayerOpcode::StateChanged);
    std::memcpy(out.payload_, &s, sizeof(s));
    BroadcastXBusMessage(out);
}

void MediaPlayerService::init() noexcept {
    std::cout << "[MediaPlayerService] ready\n";
}

void MediaPlayerService::handleMessage(const XBusMessage& msg,
                                       std::shared_ptr<IpcSocket> client) noexcept {
    auto op = static_cast<MediaPlayerOpcode>(msg.opcode_);

    if (op == MediaPlayerOpcode::GetState) {
        // What is playing, for who asks (the Assistant: "what's playing?"): the last
        // player's own words, and whether it is still open. Answered, not broadcast.
        XBusMessage out = msg;
        MediaPlayerState s{};
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (!players_.empty() && !players_.back().by.expired()) {
                s = players_.back().state;
                s.player_open_ = 1;
            }
        }
        std::memset(out.payload_, 0, sizeof(out.payload_));
        std::memcpy(out.payload_, &s, sizeof(s));
        if (client) (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&out), sizeof(out)});
        return;
    }

    if (op == MediaPlayerOpcode::ReportState) {
        // Active player reporting its current state — store and rebroadcast.
        MediaPlayerState s{};
        std::memcpy(&s, msg.payload_, sizeof(s));
        s.player_open_ = 0;
        {
            std::lock_guard<std::mutex> lk(mutex_);
            std::erase_if(players_, [](const Player& p) { return p.by.expired(); });
            const auto it = std::find_if(players_.begin(), players_.end(), [&](const Player& p) { return p.by.lock() == client; });
            // The keys and the panel are for the one that began to play last. What another says
            // of itself meanwhile (where it is, each second) doesn't take them.
            const bool came = it == players_.end();
            const bool begins = s.is_playing_ && (came || !it->state.is_playing_);
            if (it != players_.end() && !begins) {
                it->state = s;
            } else {
                if (it != players_.end()) players_.erase(it);
                const bool behind = !begins && !players_.empty() && players_.back().state.is_playing_;   // (opened, and not playing yet)
                players_.insert(behind ? players_.end() - 1 : players_.end(), {client, s});
            }
            if (players_.back().by.lock() != client) {
                if (!came) return;
                s = players_.back().state;               // (told whose they are)
            }
        }
        broadcastState(s);
        return;
    }

    // All other opcodes (Play/Pause/Stop/Next/Previous/Seek/SetVolume) are
    // relayed as-is so the active player receives them.
    XBusMessage out = msg;
    out.transaction_id_ = 0;
    BroadcastXBusMessage(out);
}

bool MediaPlayerService::playing() noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return std::any_of(players_.begin(), players_.end(), [](const Player& p) { return p.state.is_playing_ && !p.by.expired(); });
}

void MediaPlayerService::onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept {
    MediaPlayerState now{};
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const bool heard_last = !players_.empty() && players_.back().by.lock() == client;
        std::erase_if(players_, [&](const Player& p) { const auto by = p.by.lock(); return !by || by == client; });
        if (!client || !heard_last) return;
        if (!players_.empty()) now = players_.back().state;
    }
    broadcastState(now);
}

void MediaPlayerService::broadcastMediaKey(uint32_t key) noexcept {
    XBusMessage msg{};
    std::strncpy(msg.service_name_, "com.freebsdx.MediaPlayer",
                 sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(MediaPlayerOpcode::MediaKey);
    auto* req   = reinterpret_cast<MediaPlayerKeyRequest*>(msg.payload_);
    req->key_   = key;
    BroadcastXBusMessage(msg);
}

void MediaPlayerService::pause() noexcept {
    XBusMessage msg{};
    std::strncpy(msg.service_name_, "com.freebsdx.MediaPlayer", sizeof(msg.service_name_) - 1);
    msg.opcode_ = static_cast<uint32_t>(MediaPlayerOpcode::Pause);
    BroadcastXBusMessage(msg);
}

} // namespace fbx
