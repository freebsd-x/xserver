#pragma once

#include "shared/protocol.h"
#include "xserver/ipc_socket.h"
#include "xserver/audio_eq.h"
#include <memory>
#include <span>
#include <thread>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace fbx::xserver {

class AudioService {
public:
    static AudioService& getInstance() noexcept;
    // An output's name may be another now (a TV plugged in): whoever lists them, again.
    void outputsRenamed() noexcept { broadcastVolumeChanged(); }

    bool init() noexcept;
    void shutdown() noexcept;

    // A headless run's: the machine's sound card and mixer are not its own.
    // Every stream is mixed and clocked as ever (so video keeps time) but
    // written to /dev/null, and the volume lives here only. Before init().
    void setSilent() noexcept { silent_ = true; }
    // Behind (switching user): streams play on, mixed and clocked, but nothing
    // is written to a device, so nothing from here is heard.
    void setBehind(bool b) noexcept { behind_ = b; }

    // Master volume (0-100) via /dev/mixer SOUND_MIXER_WRITE_VOL.
    void setMasterVolume(int level) noexcept;
    [[nodiscard]] int masterVolume() noexcept { return readMixerVolume(); }   // 0-100
    void adjustVolume(int delta) noexcept;  // clamp-safe ±delta
    void toggleMute() noexcept;

    // 5-band EQ (com.freebsdx.AudioEq); the mix thread picks it up on its next
    // block.
    void setEq(const eq::Gains& gains) noexcept;

    // Per-app output routing (com.freebsdx.AudioRouting). A route is a
    // /dev/dspN path; "" means "the default sink". Applies to the app's open
    // streams now and to streams it opens later.
    struct StreamInfo {
        uint32_t    id;
        std::string app;
        std::string route;   // "" = default sink
    };
    [[nodiscard]] std::vector<StreamInfo> streams() noexcept;
    void setAppRoute(const std::string& app, const std::string& path) noexcept;
    [[nodiscard]] std::string defaultSinkPath() noexcept;
    // A Bluetooth output began playing: everything plays there now (the output
    // before is kept to go back to). sinkGone: it stopped; back, if it was in use.
    void useSink(const std::string& path) noexcept;
    void sinkGone(const std::string& path) noexcept;

    // All that apps play, mixed as loud as each plays it, whatever the speakers are set
    // to: for a recording. Called on the sound thread; null: no longer. 16 bits, stereo.
    using Listener = std::function<void(std::span<const int16_t>)>;
    void setListener(Listener l) noexcept;
    [[nodiscard]] uint32_t sampleRate() const noexcept { return dsp_sample_rate_; }

    // A short sound of the desktop's own, mixed with what the apps play and heard where they
    // are (a headset too). 16 bits, one channel, at kOnceRate. While the last one still
    // plays, another isn't begun: many at once don't pile up.
    static constexpr uint32_t kOnceRate = 44100;
    void playOnce(std::span<const int16_t> mono) noexcept;

    // Handles incoming XBus Audio service messages.
    // The app is gone: so are its streams.
    void onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept;

    bool ProcessMessage(std::shared_ptr<IpcSocket> client,
                        const shared::XBusMessage& msg, UniqueFd& fd_opt) noexcept;

private:
    AudioService() noexcept = default;
    ~AudioService() noexcept;

    void audioThreadLoop() noexcept;

    int  readMixerVolume() noexcept;   // open/ioctl/close, returns 0-100
    void writeMixerVolume(int level) noexcept;
    void broadcastVolumeChanged() noexcept;

    // The devices to list; `kinds`, if given, gets what each is (its icon), in step.
    std::vector<shared::AudioDevice> enumDevices(bool capture,
                                                 std::vector<shared::AudioDeviceKind>* kinds = nullptr) noexcept;

    struct AudioClient {
        AudioClient() = default;
        AudioClient(const AudioClient&) = delete;
        AudioClient& operator=(const AudioClient&) = delete;
        ~AudioClient();                                      // (its memory is let go of)
        uint32_t    sample_rate_;
        uint32_t    channels_;
        uint32_t    bit_depth_;
        uint32_t    buffer_size_;
        UniqueFd    shm_fd_;
        void*       mapped_buffer_{nullptr};
        std::weak_ptr<IpcSocket> owner_;                     // who opened it: only it closes it, and it goes with it
        bool        once_{false};                            // kAudioStreamOnce
        uint64_t    mixed_{0};         // samples played since it opened
        size_t      read_offset_{0};   // ring-buffer read position (samples)
        bool        clocked_{false};   // kAudioStreamClocked: a header, then the ring
        uint32_t    volume_{100};      // per-stream scalar 0-100
        std::string app_name_;         // app identifier (from IpcSocket::appId())
        std::string route_path_;       // output device; "" = default sink
    };

    std::unordered_map<uint32_t, std::shared_ptr<AudioClient>> clients_;
    uint32_t next_stream_{1};                                // guarded by clients_mutex_
    uint32_t own_stream_{0};                                 // playOnce's last; the same
    std::mutex clients_mutex_;
    std::condition_variable clients_changed_;            // with it: there may be something to mix again, or an end

    int      dsp_fd_{-1};
    uint32_t dsp_sample_rate_{44100};
    std::atomic<bool> running_{false};
    std::mutex        init_mutex_;                       // starting and stopping; before clients_mutex_
    bool              told_of_inputs_ = false;           // guarded by init_mutex_
    std::thread audio_thread_;

    std::atomic<int>  master_vol_{80}; // 0-100, mirrors /dev/mixer
    std::atomic<bool> muted_{false};
    std::atomic<bool> silent_{false};
    std::atomic<bool> behind_{false};
    std::mutex            eq_mutex_;
    eq::Gains             eq_gains_{};
    std::atomic<uint32_t> eq_version_{0};
    Listener listener_;                                  // guarded by clients_mutex_
    std::string default_sink_path_{"/dev/dsp"};          // guarded by clients_mutex_
    std::string no_device_said_;                         // the one the log says cannot be opened
    std::map<std::string, std::string> app_routes_;      // app → /dev/dspN; clients_mutex_
    std::string sink_before_bt_;                         // clients_mutex_
};

} // namespace fbx::xserver
