#include "xserver/audio_service.h"
#include "xserver/config_service.h"
#include "xserver/desktop_services.h"
#include "xserver/bluetooth_audio.h"
#include "xserver/mic_input.h"
#include "xserver/audio_output.h"
#include "xserver/audio_sinks.h"
#include "xserver/screens_service.h"
#include "xserver/mono_audio_service.h"
#include "xserver/mono_mix.h"
#include "xserver/privacy_service.h"
#include <system_error>
#include <iostream>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <cstdio>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/soundcard.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <algorithm>
#include <utility>

namespace fbx::xserver { void BroadcastXBusMessage(const shared::XBusMessage& msg); }

namespace fbx::xserver {

AudioService& AudioService::getInstance() noexcept {
    static AudioService instance;
    return instance;
}

AudioService::~AudioService() noexcept {
    shutdown();
}

// ── /dev/mixer helpers ────────────────────────────────────────────────────────

int AudioService::readMixerVolume() noexcept {
    // Muted, the mixer reads 0: the level to come back to is the one kept.
    if (silent_ || muted_.load()) return master_vol_.load();
    int before = master_vol_.load();
    int fd = ::open(audio::mixerOf(defaultSinkPath()).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return before;
    int vol = 0;
    ::ioctl(fd, SOUND_MIXER_READ_VOLUME, &vol);
    ::close(fd);
    int level = vol & 0xFF; // left channel, 0-100
    // (Read on a thread of its own: a level set meanwhile stays, it's the newer one.)
    return master_vol_.compare_exchange_strong(before, level) ? level : before;
}

void AudioService::writeMixerVolume(int level) noexcept {
    if (silent_) return;
    int fd = ::open(audio::mixerOf(defaultSinkPath()).c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    int vol = (level << 8) | level; // both channels
    ::ioctl(fd, SOUND_MIXER_WRITE_VOLUME, &vol);
    ::close(fd);
}

// ── DSP init / shutdown ───────────────────────────────────────────────────────

bool AudioService::init() noexcept {
    // The first request starts it, on the desktop's loop or on the volume's worker: one of
    // them does, and the other waits for it.
    std::lock_guard<std::mutex> starting(init_mutex_);
    if (!told_of_inputs_) mic::onChanged([this] { broadcastVolumeChanged(); });   // (inputs came, went, or were chosen: Settings follows)
    told_of_inputs_ = true;
    if (running_) return true;

    std::string sink;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        sink = default_sink_path_;
    }
    dsp_fd_ = ::open(silent_ ? "/dev/null" : sink.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (dsp_fd_ < 0) {
        // Asked again with every request (the taskbar's, each second), as a USB sound
        // card may come; said once, not each time.
        if (std::exchange(no_device_said_, sink) != sink)
            std::cerr << "[AudioService] No sound: cannot open " << sink << " ("
                      << std::strerror(errno) << ")\n";
        return false;
    }
    no_device_said_.clear();

    int format = AFMT_S16_LE;
    ::ioctl(dsp_fd_, SNDCTL_DSP_SETFMT, &format);

    int channels = 2;
    ::ioctl(dsp_fd_, SNDCTL_DSP_CHANNELS, &channels);

    int speed = 44100;
    ::ioctl(dsp_fd_, SNDCTL_DSP_SPEED, &speed);
    dsp_sample_rate_ = static_cast<uint32_t>(speed);

    // Read current hardware volume into cache
    master_vol_.store(readMixerVolume());

    // (Silent, as a test's compositor is: into /dev/null, which the log says, not the card.)
    std::cout << "[AudioService] Initialized OSS on " << (silent_ ? std::string("/dev/null (silent)") : sink)
              << " (" << speed << "Hz, " << channels << " ch). Master vol: "
              << master_vol_.load() << "%\n";

    running_ = true;
    try {
        audio_thread_ = std::thread(&AudioService::audioThreadLoop, this);
    } catch (const std::system_error& e) {   // (tried again when an app next wants sound)
        std::cerr << "[AudioService] It couldn't be started: " << e.what() << "\n";
        running_ = false;
        ::close(dsp_fd_);
        dsp_fd_ = -1;
        return false;
    }
    return true;
}

void AudioService::shutdown() noexcept {
    bluetoothaudio::stopAll();
    mic::stopAll();
    std::lock_guard<std::mutex> starting(init_mutex_);
    if (!running_) return;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        running_ = false;
    }
    clients_changed_.notify_all();
    if (audio_thread_.joinable()) audio_thread_.join();
    if (dsp_fd_ >= 0) { ::close(dsp_fd_); dsp_fd_ = -1; }

    std::lock_guard<std::mutex> lock(clients_mutex_);
    clients_.clear();
}

void AudioService::playOnce(std::span<const int16_t> mono) noexcept try {
    if (mono.empty() || mono.size() > kOnceRate * 10 || !init()) return;
    auto ac = std::make_shared<AudioClient>();
    ac->sample_rate_ = kOnceRate;
    ac->channels_ = 2;
    ac->bit_depth_ = 16;
    const size_t head = sizeof(shared::AudioRingHeader), samples = mono.size() * 2;
    ac->buffer_size_ = static_cast<uint32_t>(head + samples * sizeof(int16_t) + 8192);   // (a little silence after it: whole blocks are read)
    void* map = ::mmap(nullptr, ac->buffer_size_, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (map == MAP_FAILED) return;
    ac->mapped_buffer_ = map;                         // (zeroes)
    auto* to = reinterpret_cast<int16_t*>(static_cast<uint8_t*>(map) + head);
    for (size_t i = 0; i < mono.size(); ++i) to[i * 2] = to[i * 2 + 1] = mono[i];
    ac->clocked_ = true;
    ac->once_ = true;
    ac->app_name_ = "Notifications";

    std::lock_guard<std::mutex> lock(clients_mutex_);
    if (own_stream_ && clients_.contains(own_stream_)) return;
    if (auto r = app_routes_.find(ac->app_name_); r != app_routes_.end()) ac->route_path_ = r->second;
    while (next_stream_ == 0 || clients_.contains(next_stream_)) ++next_stream_;
    own_stream_ = next_stream_++;
    clients_[own_stream_] = std::move(ac);
    clients_changed_.notify_all();
    std::cout << "[AudioService] Stream " << own_stream_ << " opened by Notifications\n";
} catch (...) {}

// ── Volume control ────────────────────────────────────────────────────────────

void AudioService::setMasterVolume(int level) noexcept {
    level = std::clamp(level, 0, 100);
    master_vol_.store(level);
    muted_.store(level == 0);
    writeMixerVolume(level);
    broadcastVolumeChanged();
}

void AudioService::adjustVolume(int delta) noexcept {
    int cur = muted_ ? 0 : master_vol_.load();
    setMasterVolume(cur + delta);
}

void AudioService::toggleMute() noexcept {
    bool now_muted = !muted_.load();
    muted_.store(now_muted);
    writeMixerVolume(now_muted ? 0 : master_vol_.load());
    broadcastVolumeChanged();
}

void AudioService::broadcastVolumeChanged() noexcept {
    shared::XBusMessage bcast{};
    bcast.magic_ = shared::XBUS_MAGIC;
    std::strncpy(bcast.service_name_, "com.freebsdx.Audio",
                 sizeof(bcast.service_name_) - 1);
    bcast.opcode_ = static_cast<uint32_t>(shared::AudioOpcode::VolumeChanged);

    shared::AudioVolumeState vs{};
    vs.volume_ = static_cast<uint32_t>(master_vol_.load());
    vs.muted_  = muted_.load() ? 1u : 0u;
    // (Under its lock: this is told from the mixer's worker and the microphone's thread too.)
    const std::string sink = defaultSinkPath();
    std::strncpy(vs.sink_path_, sink.c_str(), sizeof(vs.sink_path_) - 1);
    std::memcpy(bcast.payload_, &vs, sizeof(vs));
    BroadcastXBusMessage(bcast);
    // Headphones that set their own volume are told it (muted: silent here, theirs kept).
    if (!muted_.load()) bluetoothaudio::volumeChanged(master_vol_.load());
}

// ── Device enumeration ────────────────────────────────────────────────────────

std::vector<shared::AudioDevice> AudioService::enumDevices(bool capture,
                                                           std::vector<shared::AudioDeviceKind>* kinds) noexcept {
    std::vector<shared::AudioDevice> devices;
    using K = shared::AudioDeviceKind;
    std::vector<K> kind_of;
    if (kinds) kinds->clear();

    // Privacy: a global mic block hides all capture (input) devices, so no app can
    // discover a source to record from. Output devices are unaffected.
    if (capture && PrivacyService::micBlocked()) return devices;

    // Inputs: the ones recordings come from (mic_input.h): the built-in microphone,
    // then headsets' while they're connected.
    if (capture) {
        for (const auto& in : mic::inputs()) {
            shared::AudioDevice dev{};
            std::strncpy(dev.path_, in.path.c_str(), sizeof(dev.path_) - 1);
            std::strncpy(dev.name_, in.name.c_str(), sizeof(dev.name_) - 1);
            dev.channels_ = 1;
            dev.is_default_ = (in.is_default ? 1u : 0u) | (in.chosen ? 2u : 0u);
            devices.push_back(dev);
            kind_of.push_back(in.path.rfind("bt:", 0) == 0 ? K::Bluetooth : K::Microphone);
        }
        if (kinds) *kinds = std::move(kind_of);
        return devices;
    }

    // The outputs FreeBSD has (/dev/sndstat), by what each is ("Speakers",
    // "Headphones", "HDMI"); the system's default one ticked while no other was chosen.
    int found = 0;
    {
        std::ifstream f("/dev/sndstat");
        const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        const auto sinks = audio::parseSndstat(text);
        const auto names = audio::names(sinks, capture ? std::string{} : ScreensService::monitorName());
        for (size_t i = 0; i < sinks.size(); ++i) {
            const std::string path = "/dev/dsp" + std::to_string(audio::unitOfId(sinks[i].id));
            shared::AudioDevice dev{};
            std::strncpy(dev.path_, path.c_str(), sizeof(dev.path_) - 1);
            std::strncpy(dev.name_, names[i].name.c_str(), sizeof(dev.name_) - 1);
            dev.channels_ = 2;
            dev.is_default_ = (default_sink_path_ == path || (default_sink_path_ == "/dev/dsp" && sinks[i].active)) ? 1u : 0u;
            devices.push_back(dev);
            kind_of.push_back(names[i].kind);
            ++found;
        }
    }

    // Bluetooth headphones while they play, by their name.
    if (!capture)
        for (const auto& p : bluetoothaudio::playing()) {
            shared::AudioDevice dev{};
            std::strncpy(dev.path_, p.path.c_str(), sizeof(dev.path_) - 1);
            std::strncpy(dev.name_, p.name.c_str(), sizeof(dev.name_) - 1);
            dev.channels_ = 2;
            dev.is_default_ = default_sink_path_ == p.path ? 1u : 0u;
            devices.push_back(dev);
            kind_of.push_back(K::Bluetooth);
            ++found;
        }

    // If nothing found, return a placeholder representing the default device
    if (found == 0) {
        shared::AudioDevice dev{};
        std::strncpy(dev.path_, "/dev/dsp", sizeof(dev.path_) - 1);
        std::strncpy(dev.name_, capture ? "Default Input" : "Default Output",
                     sizeof(dev.name_) - 1);
        dev.channels_   = 2;
        dev.is_default_ = 1;
        devices.push_back(dev);
        kind_of.push_back(capture ? K::Microphone : K::Unknown);
    }
    if (kinds) *kinds = std::move(kind_of);
    return devices;
}

void AudioService::setEq(const eq::Gains& gains) noexcept {
    std::lock_guard<std::mutex> lk(eq_mutex_);
    eq_gains_ = eq::clampGains(gains);
    ++eq_version_;
}

// ── Mix loop ──────────────────────────────────────────────────────────────────

namespace {
// Open an OSS playback device the way init() opens the default one.
int openOutput(const std::string& path, uint32_t rate) noexcept {
    int fd = ::open(path.c_str(), O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    int format = AFMT_S16_LE, channels = 2, speed = static_cast<int>(rate);
    ::ioctl(fd, SNDCTL_DSP_SETFMT, &format);
    ::ioctl(fd, SNDCTL_DSP_CHANNELS, &channels);
    ::ioctl(fd, SNDCTL_DSP_SPEED, &speed);
    return fd;
}
}  // namespace

void AudioService::audioThreadLoop() noexcept {
    const size_t mix_frames     = 1024;
    const size_t bytes_per_frame = 2 * 2; // stereo * int16
    const size_t mix_bytes      = mix_frames * bytes_per_frame;

    // One mix (and EQ state) per output device in use; streams go to their
    // app's route, else the default sink.
    struct Output : audio::OutputFile {       // (not owned: the first one's file is init()'s)
        bool                 used = false;
        bool                 own_volume = false;   // headphones that turn it down themselves
        eq::Equalizer        equalizer;
        std::vector<int32_t> mix;
    };
    std::map<std::string, Output> outputs;
    std::vector<int16_t> out_buffer(mix_frames * 2, 0);
    eq::Gains eq_gains{};
    uint32_t eq_seen = UINT32_MAX;
    std::string init_path;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        init_path = default_sink_path_;
    }

    std::vector<int32_t> heard;          // for the listener, if there's one
    std::vector<int16_t> heard_out;

    while (running_) {
        bool eq_changed = false, nothing = false;
        if (uint32_t v = eq_version_.load(); v != eq_seen) {
            std::lock_guard<std::mutex> lk(eq_mutex_);
            eq_gains = eq_gains_;
            eq_seen = v;
            eq_changed = true;
        }
        for (auto& [path, o] : outputs) {
            if (eq_changed) o.equalizer.configure(eq_gains, static_cast<double>(dsp_sample_rate_));
            o.used = false;
            o.own_volume = bluetoothaudio::isBluetoothPath(path) && bluetoothaudio::setsOwnVolume(path);
            std::fill(o.mix.begin(), o.mix.end(), 0);
        }

        const float global_scale = muted_ ? 0.0f
                                          : static_cast<float>(master_vol_.load()) / 100.0f;

        // The output for `path`, opened on first use (one that isn't there is looked for
        // again now and then, not every block).
        auto outputFor = [&](const std::string& path) -> Output& {
            auto [it, inserted] = outputs.try_emplace(path);
            Output& o = it->second;
            // Bluetooth: its stream's socket while it plays; asked again each block
            // till then (it comes and goes; nothing to remember a failure by).
            if (bluetoothaudio::isBluetoothPath(path) && o.fd < 0) {
                o.fd = silent_ ? -1 : bluetoothaudio::outputFd(path);
                if (o.mix.empty()) {
                    o.mix.assign(mix_frames * 2, 0);
                    o.equalizer.configure(eq_gains, static_cast<double>(dsp_sample_rate_));
                }
                return o;
            }
            if (inserted) {
                if (path == init_path && dsp_fd_ >= 0) { o.fd = dsp_fd_; o.owned = false; }
                o.mix.assign(mix_frames * 2, 0);
                o.equalizer.configure(eq_gains, static_cast<double>(dsp_sample_rate_));
            }
            if (o.fd < 0 && o.get(audio::OutputFile::Clock::now(), [&] { return openOutput(silent_ ? "/dev/null" : path, dsp_sample_rate_); }) >= 0)
                std::cout << "[AudioService] Playing on " << path << "\n";
            else if (o.fd < 0 && inserted) std::cerr << "[AudioService] Can't open " << path << "\n";
            return o;
        };

        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            heard.assign(listener_ ? mix_frames * 2 : 0, 0);
            nothing = clients_.empty() && !listener_;
            for (const auto& [id, client] : clients_) {
                if (!client->mapped_buffer_) continue;
                Output* o = &outputFor(client->route_path_.empty() ? default_sink_path_ : client->route_path_);
                // A routed device that's gone (unplugged HDMI…) falls back to
                // the default sink rather than going silent.
                if (o->fd < 0 && !client->route_path_.empty()) o = &outputFor(default_sink_path_);
                // The default one, pulled out: whatever the system has meanwhile.
                if (o->fd < 0 && !bluetoothaudio::isBluetoothPath(default_sink_path_)) o = &outputFor("/dev/dsp");
                if (o->fd < 0) continue;
                o->used = true;

                // (Headphones that set their own volume get it at full level: told
                // the volume, they turn it down themselves. Muted is still silent.)
                const float out_scale = o->own_volume ? (muted_ ? 0.0f : 1.0f) : global_scale;
                float stream_scale = out_scale *
                                     static_cast<float>(client->volume_) / 100.0f;

                const size_t head = client->clocked_ ? sizeof(shared::AudioRingHeader) : 0;
                int16_t* src = reinterpret_cast<int16_t*>(static_cast<uint8_t*>(client->mapped_buffer_) + head);
                const size_t total_samples =
                    (client->buffer_size_ - head) / sizeof(int16_t);

                for (size_t i = 0; i < mix_frames * 2; ++i) {
                    o->mix[i] += static_cast<int32_t>(
                        src[(client->read_offset_ + i) % total_samples] * stream_scale);
                }
                for (size_t i = 0; i < heard.size(); ++i)
                    heard[i] += src[(client->read_offset_ + i) % total_samples] * static_cast<int32_t>(client->volume_) / 100;
                if (client->clocked_) {
                    // Played: silent from now on, and where playing is, said.
                    for (size_t i = 0; i < mix_frames * 2; ++i) src[(client->read_offset_ + i) % total_samples] = 0;
                    auto* h = static_cast<shared::AudioRingHeader*>(client->mapped_buffer_);
                    __atomic_store_n(&h->played_samples, __atomic_load_n(&h->played_samples, __ATOMIC_RELAXED) + mix_frames * 2, __ATOMIC_RELEASE);
                }
                client->read_offset_ =
                    (client->read_offset_ + mix_frames * 2) % total_samples;
                client->mixed_ += mix_frames * 2;
            }
            std::erase_if(clients_, [](const auto& c) {
                const AudioClient& a = *c.second;
                const bool over = a.once_ && a.mixed_ >= (a.buffer_size_ - sizeof(shared::AudioRingHeader)) / sizeof(int16_t);
                if (over) std::cout << "[AudioService] Stream " << c.first << " played, and closed.\n";
                return over;
            });
            if (listener_) {
                heard_out.resize(heard.size());
                for (size_t i = 0; i < heard.size(); ++i) heard_out[i] = static_cast<int16_t>(std::clamp(heard[i], -32768, 32767));
                listener_(heard_out);
            }
        }

        for (auto& [path, o] : outputs) {
            if (!o.used || behind_) continue;
            o.equalizer.process(o.mix.data(), mix_frames);
            if (MonoAudioService::isEnabled()) monoMix(o.mix.data(), mix_frames, MonoAudioService::balance());
            for (size_t i = 0; i < mix_frames * 2; ++i)
                out_buffer[i] = static_cast<int16_t>(std::clamp(o.mix[i], -32768, 32767));
            auto written = ::write(o.fd, out_buffer.data(), mix_bytes);
            if (const int why = errno; audio::OutputFile::isGone(written, why)) {
                if (!bluetoothaudio::isBluetoothPath(path))      // (that's its stream ended: asked for again next block)
                    std::cerr << "[AudioService] " << path << " is gone: " << std::strerror(why) << "\n";
                ::close(o.fd);
                if (!o.owned) dsp_fd_ = -1;                      // (shutdown() closes it only after this thread)
                o.fd = -1;
                o.owned = true;
            }
        }
        // A Bluetooth output no one plays on now (the default went back): let it go.
        for (auto& [path, o] : outputs) {
            if (o.used || o.fd < 0 || !bluetoothaudio::isBluetoothPath(path)) continue;
            ::close(o.fd);
            o.fd = -1;
        }

        // No one plays or listens (and what played last has been let go, above): nothing to
        // do till someone does. It went round 43 times a second, day and night (2026-12-28).
        if (nothing) {
            std::unique_lock<std::mutex> lock(clients_mutex_);
            clients_changed_.wait(lock, [&] { return !running_ || listener_ || !clients_.empty(); });
            continue;
        }
        const uint32_t sleep_us =
            static_cast<uint32_t>(mix_frames) * 1000000u / dsp_sample_rate_;
        std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
    }

    for (auto& [path, o] : outputs)
        if (o.owned && o.fd >= 0) ::close(o.fd);
}

void AudioService::setListener(Listener l) noexcept {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    listener_ = std::move(l);
    clients_changed_.notify_all();
}

// ── Routing ───────────────────────────────────────────────────────────────────

std::vector<AudioService::StreamInfo> AudioService::streams() noexcept {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    std::vector<StreamInfo> v;
    for (const auto& [id, c] : clients_) v.push_back({id, c->app_name_, c->route_path_});
    std::sort(v.begin(), v.end(), [](const StreamInfo& a, const StreamInfo& b) { return a.id < b.id; });
    return v;
}

void AudioService::setAppRoute(const std::string& app, const std::string& path) noexcept {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    if (path.empty()) app_routes_.erase(app);
    else app_routes_[app] = path;
    for (auto& [id, c] : clients_)
        if (c->app_name_ == app) c->route_path_ = path;
}

std::string AudioService::defaultSinkPath() noexcept {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    return default_sink_path_;
}

void AudioService::useSink(const std::string& path) noexcept {
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        if (default_sink_path_ == path) return;
        if (!bluetoothaudio::isBluetoothPath(default_sink_path_)) sink_before_bt_ = default_sink_path_;
        default_sink_path_ = path;
    }
    std::cout << "[AudioService] Default sink → " << path << "\n";
    writeMixerVolume(muted_ ? 0 : master_vol_.load());   // (the desktop's level, on this one too)
    broadcastVolumeChanged();
}

void AudioService::sinkGone(const std::string& path) noexcept {
    std::string now;
    {
        std::lock_guard<std::mutex> lock(clients_mutex_);
        if (default_sink_path_ != path) return;
        default_sink_path_ = sink_before_bt_.empty() ? "/dev/dsp" : sink_before_bt_;
        now = default_sink_path_;
    }
    std::cout << "[AudioService] " << path << " gone: default sink → " << now << "\n";
    writeMixerVolume(muted_ ? 0 : master_vol_.load());
    broadcastVolumeChanged();
}

AudioService::AudioClient::~AudioClient() {
    if (mapped_buffer_) ::munmap(mapped_buffer_, buffer_size_);
}

// (They stayed till the end of the session, silent but mixed: a player that was closed with
// its window never says CloseStream.)
void AudioService::onClientDisconnect(const std::shared_ptr<IpcSocket>& client) noexcept {
    std::lock_guard<std::mutex> lock(clients_mutex_);
    std::erase_if(clients_, [&](const auto& c) {
        if (c.first == own_stream_) return false;            // (the desktop's own sound has no app)
        const auto owner = c.second->owner_.lock();
        if (owner && owner != client) return false;
        std::cout << "[AudioService] Stream " << c.first << " closed with its app.\n";
        return true;
    });
}

// ── ProcessMessage ────────────────────────────────────────────────────────────

bool AudioService::ProcessMessage(std::shared_ptr<IpcSocket> client,
                                  const shared::XBusMessage& msg,
                                  UniqueFd& fd_opt) noexcept {
    if (std::strcmp(msg.service_name_, "com.freebsdx.Audio") != 0) return false;

    if (!running_) {
        (void)init();   // (says why not)
    }

    using namespace shared;
    XBusMessage response = msg;

    switch (static_cast<AudioOpcode>(msg.opcode_)) {

    case AudioOpcode::OpenStream: {
        if (!fd_opt.isValid()) {
            std::cerr << "[AudioService] OpenStream: no SHM fd provided.\n";
            break;
        }
        AudioStreamRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));

        auto ac = std::make_shared<AudioClient>();
        ac->sample_rate_  = req.sample_rate_;
        ac->channels_     = req.channels_;
        ac->bit_depth_    = req.bit_depth_;
        ac->buffer_size_  = req.buffer_size_;
        ac->shm_fd_       = std::move(fd_opt);
        // (Few say who they are, and Settings listed the rest as "Unknown", each of them.)
        ac->app_name_     = client->isTrusted() ? "FreeBSD-X" : programName(client->fd());
        if (ac->app_name_.empty()) ac->app_name_ = client->appId().empty() ? "Unknown" : client->appId();

        // As big as it says, or reading it would fault (SIGBUS past the end of the
        // memory): the client's word isn't taken for it.
        struct stat st{};
        if (::fstat(ac->shm_fd_.get(), &st) != 0 || req.buffer_size_ < 4096 || req.buffer_size_ > (64u << 20) ||
            static_cast<uint64_t>(st.st_size) < req.buffer_size_) {
            std::cerr << "[AudioService] OpenStream: bad buffer size.\n";
            break;
        }
        ac->clocked_ = (req.flags_ & kAudioStreamClocked) != 0;
        ac->mapped_buffer_ = ::mmap(nullptr, req.buffer_size_, ac->clocked_ ? PROT_READ | PROT_WRITE : PROT_READ,
                                    MAP_SHARED, ac->shm_fd_.get(), 0);
        if (ac->mapped_buffer_ == MAP_FAILED) {
            ac->mapped_buffer_ = nullptr;
            std::cerr << "[AudioService] OpenStream: mmap failed.\n";
            break;
        }

        std::lock_guard<std::mutex> lock(clients_mutex_);
        if (auto r = app_routes_.find(ac->app_name_); r != app_routes_.end())
            ac->route_path_ = r->second;
        ac->owner_ = client;
        ac->once_ = ac->clocked_ && (req.flags_ & kAudioStreamOnce) != 0;
        // Numbered here: by the app's own count of its messages, as it was, two apps came to the
        // same number (each counts from 1), and the second's sound took the first's place.
        while (next_stream_ == 0 || clients_.contains(next_stream_)) ++next_stream_;
        const uint32_t stream_id = next_stream_++;
        clients_[stream_id] = ac;
        clients_changed_.notify_all();
        std::cout << "[AudioService] Stream " << stream_id
                  << " opened by " << ac->app_name_ << "\n";
        std::memcpy(response.payload_, &stream_id, sizeof(stream_id));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::CloseStream: {
        uint32_t stream_id = 0;
        std::memcpy(&stream_id, msg.payload_, sizeof(stream_id));
        std::lock_guard<std::mutex> lock(clients_mutex_);
        auto it = clients_.find(stream_id);
        if (it != clients_.end() && it->second->owner_.lock() == client) {   // (its own only)
            clients_.erase(it);
            std::cout << "[AudioService] Stream " << stream_id << " closed.\n";
        }
        break;
    }

    case AudioOpcode::ListSinks:
    case AudioOpcode::ListSources: {
        bool capture = (static_cast<AudioOpcode>(msg.opcode_) == AudioOpcode::ListSources);
        std::vector<AudioDeviceKind> kinds;
        auto devs = enumDevices(capture, &kinds);
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));
        AudioDevicePage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(devs.size());
        if (page < devs.size()) {
            pg.valid_    = 1;
            pg.device_   = devs[page];
            pg.kind_     = static_cast<uint32_t>(page < kinds.size() ? kinds[page] : AudioDeviceKind::Unknown);
            pg.has_more_ = (page + 1 < devs.size()) ? 1u : 0u;
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &pg, sizeof(pg));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::OpenInput: {
        // (The dispatcher checked the permission; the block is checked here, as it is
        // when listing.)
        AudioInputRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        AudioInputReply r{};
        UniqueFd fd;
        if (PrivacyService::micBlocked()) r.status_ = static_cast<uint32_t>(AudioInputStatus::Blocked);
        else r = mic::open(req, client->appId(), fd);
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &r, sizeof(r));
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)}, false, fd ? fd.get() : -1);
        break;
    }

    case AudioOpcode::VoiceRecognitionOff:
        bluetoothaudio::voiceRecognitionOff();
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;

    case AudioOpcode::SetDefaultSource: {
        AudioDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';
        mic::setDefault(std::string(req.path_, strnlen(req.path_, sizeof(req.path_))));   // (it tells: onChanged)
        (void)client->sendSurely({reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::SetDefaultSink: {
        AudioDeviceRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        req.path_[sizeof(req.path_) - 1] = '\0';
        const std::string path(req.path_, strnlen(req.path_, sizeof(req.path_)));
        // Only an output there is: the mix thread writes the sound to whatever this
        // names (any file the desktop could write, before).
        bool known = path == "/dev/dsp";
        for (const auto& d : enumDevices(false)) known = known || path == d.path_;
        if (!known) {
            std::cout << "[AudioService] Default sink " << path << " refused: no such output\n";
        }
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        // The mix thread reads it per block, so the switch takes effect on the next one;
        // the output takes the desktop's level, and the output lists follow (useSink).
        if (known) useSink(path);
        break;
    }

    case AudioOpcode::GetVolume: {
        AudioVolumeState vs{};
        vs.volume_ = static_cast<uint32_t>(readMixerVolume());
        vs.muted_  = muted_.load() ? 1u : 0u;
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            std::strncpy(vs.sink_path_, default_sink_path_.c_str(), sizeof(vs.sink_path_) - 1);
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &vs, sizeof(vs));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::GetStartupSound: {
        const uint32_t on = ConfigService::get("audio.startup_sound", "1") != "0" ? 1u : 0u;
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &on, sizeof(on));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::SetStartupSound: {
        uint32_t on = 1;
        std::memcpy(&on, msg.payload_, sizeof(on));
        ConfigService::set("audio.startup_sound", on ? "1" : "0");
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::SetVolume: {
        AudioVolumeRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        // A level over 100 (0xFF, 0xFFFFFFFF: senders differ) leaves it as it is;
        // so does a mute other than 0 or 1. (Toggling is AudioOpcode::Mute.)
        if (req.volume_ <= 100u) {
            master_vol_.store(static_cast<int>(req.volume_));
            if (req.volume_ > 0) muted_.store(false);   // turned up: heard again
        }
        if (req.muted_ == 0u || req.muted_ == 1u) muted_.store(req.muted_ == 1u);
        writeMixerVolume(muted_ ? 0 : master_vol_.load());
        broadcastVolumeChanged();
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::Mute: {
        toggleMute();
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::SetAppVolume: {
        AudioAppVolumeRequest req{};
        std::memcpy(&req, msg.payload_, sizeof(req));
        std::lock_guard<std::mutex> lock(clients_mutex_);
        auto it = clients_.find(req.stream_id_);
        if (it != clients_.end())
            it->second->volume_ = std::min(req.volume_, 100u);
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    case AudioOpcode::ListStreams: {
        uint32_t page = 0;
        std::memcpy(&page, msg.payload_, sizeof(page));

        std::vector<AudioStreamInfo> streams;
        {
            std::lock_guard<std::mutex> lock(clients_mutex_);
            for (const auto& [id, ac] : clients_) {
                AudioStreamInfo info{};
                info.stream_id_ = id;
                info.volume_    = ac->volume_;
                std::strncpy(info.app_name_,
                             ac->app_name_.empty() ? "Unknown" : ac->app_name_.c_str(),
                             sizeof(info.app_name_) - 1);
                streams.push_back(info);
            }
        }
        AudioStreamPage pg{};
        pg.page_  = page;
        pg.total_ = static_cast<uint32_t>(streams.size());
        if (page < streams.size()) {
            pg.valid_    = 1;
            pg.stream_   = streams[page];
            pg.has_more_ = (page + 1 < streams.size()) ? 1u : 0u;
        }
        std::memset(response.payload_, 0, sizeof(response.payload_));
        std::memcpy(response.payload_, &pg, sizeof(pg));
        (void)client->sendSurely(
            {reinterpret_cast<const uint8_t*>(&response), sizeof(response)});
        break;
    }

    default:
        return false;
    }

    return true;
}

} // namespace fbx::xserver
