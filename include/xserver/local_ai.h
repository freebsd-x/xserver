#pragma once
// The AI that runs on this computer (the Assistant's "llama.cpp on this PC"): fetched, checked,
// started and removed by the desktop, as the person, when they've said so. The Assistant is in
// a sandbox and only asks (LocalAiService). The program is a package of its own (llama-cpp),
// installed through the root service; the rest is here and in the Assistant's data folder.
//
// What's fetched, its size and its sum are ours (kModel, kSpeech): nothing of them comes
// from the app or the network. No desktop code here, so that it can be tested alone.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace fbx::xserver::localai {

struct Piece {
    std::string path;       // in the Assistant's data folder
    std::string url;
    std::string sha256;     // lower case
    uint64_t    bytes = 0;
};
// Qwen2.5 1.5B Instruct, Q4_K_M (Apache-2.0), and whisper's base model (MIT).
Piece model();
Piece speech();

enum class State : uint8_t {
    Absent,       // the model isn't here
    Fetching,
    Checking,     // what was fetched, against its sum
    Stopped,      // it's here, but not running
    Starting,     // running, not answering yet
    Ready,
    Failed,       // see why
};
struct Status {
    State       state = State::Absent;
    uint64_t    done = 0, all = 0;       // bytes, while fetching
    bool        program = false;         // llama-server is on this computer
    bool        speech = false;          // the speech model is here
    std::string why;                     // English, for the person (Failed)
};

struct Places {
    std::string data;                    // the Assistant's folder
    std::string autostart;               // ~/.config/autostart
    std::vector<std::string> programs;   // where llama-server may be, the best first
    std::vector<std::string> fetcher{"/usr/bin/fetch"};
    std::vector<std::string> helper;     // what starts the model, its script last (freebsdx-local-model)
    uint16_t    port = 8080;
    uint64_t    spare = 500u << 20;      // left free on the disk
};

class LocalAi {
public:
    LocalAi(Places at, Piece model, Piece speech);
    ~LocalAi();                          // (a transfer is stopped; what's fetched of it stays)
    LocalAi(const LocalAi&) = delete;
    LocalAi& operator=(const LocalAi&) = delete;

    [[nodiscard]] Status status();
    // Fetches what isn't here, checks it, and has the model start at each sign-in. On the
    // caller's thread, however long that is: true once it's here. False (and Failed, or as it
    // was if stop() was called) otherwise. One at a time: a second call is false at once.
    bool setUp(bool with_speech);
    void stop();                         // the transfer: gone on with by the next setUp()
    // The model, what's fetched of it, and its starting at sign-in; a model running is ended.
    // The speech model too, if asked. The program is a package's: not here.
    bool remove(bool speech_too);
    bool start();                        // now, not only at the next sign-in
    // The first of the programs that's there, or "".
    [[nodiscard]] std::string program() const;

private:
    bool get(const Piece& p);
    void fail(std::string why);
    [[nodiscard]] std::string full(const Piece& p) const { return at_.data + "/" + p.path; }
    [[nodiscard]] std::string entry() const { return at_.autostart + "/freebsdx-local-model.desktop"; }
    [[nodiscard]] bool here(const Piece& p) const;

    const Places at_;
    const Piece model_, speech_;
    std::mutex m_;                       // status_ and child_
    Status status_;
    int child_ = -1;                     // the transfer
    int server_ = -1;                    // the model, if we started it
    std::atomic<bool> busy_{false}, stopped_{false};
};

// Does something answer as an AI server at 127.0.0.1:port (GET /health)? 0: nothing listens;
// 1: it's loading; 2: it's ready. Waits for half a second at most.
int answers(uint16_t port);

}  // namespace fbx::xserver::localai
