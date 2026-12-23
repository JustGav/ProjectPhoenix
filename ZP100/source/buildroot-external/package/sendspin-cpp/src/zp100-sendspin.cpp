// zp100-sendspin.cpp — Thin Sendspin player executable for Sonos ZP100 (SH-4 musl)
// Links sendspin-cpp v0.10.0 static libraries (libsendspin.a, libixwebsocket.a,
// libmicro_flac.a, libmicro_ogg_demuxer.a, libnoise_c.a) with a pluggable PCM file/device sink.

#include "sendspin/client.h"
#include "sendspin/player_role.h"
#include "zp100_state_store.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

using namespace sendspin;

namespace {

std::atomic<bool> g_running{true};

// Hands the library a JFFS-backed blob store, so the player keeps one identity and its
// pairings across restarts (see zp100_state_store.h).
class JffsPersistence : public SendspinPersistenceProvider {
public:
    explicit JffsPersistence(std::string dir) : store_(std::move(dir)) {}
    std::optional<size_t> read_blob(std::string_view key, std::span<uint8_t> out) override {
        return store_.read(key, out.data(), out.size());
    }
    bool write_blob(std::string_view key, std::span<const uint8_t> data) override {
        const bool ok = store_.write(key, data.data(), data.size());
        if (!ok)
            std::fprintf(stderr, "zp100-sendspin: could not save %.*s in %s\n",
                         static_cast<int>(key.size()), key.data(), store_.dir().c_str());
        return ok;
    }
    const std::string& dir() const { return store_.dir(); }

private:
    zp100::StateStore store_;
};

void handle_signal(int) {
    g_running.store(false);
}

int64_t monotonic_us() {
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

const char* zp100d_sock_path() {
    const char* v = std::getenv("ZP100D_SOCK");
    return (v != nullptr && v[0] != '\0') ? v : "/var/run/zp100d.sock";
}

// Sends one command line to zp100d and returns its one-line JSON reply ("" when unreachable).
// Bounded by a 500 ms socket timeout so a stuck zp100d cannot stall the main loop.
std::string zp100d_ctl(const char* cmd) {
    std::string reply;
    int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return reply;
    timeval tv{0, 500000};
    (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    std::snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", zp100d_sock_path());
    if (::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0) {
        std::string req = std::string(cmd) + "\n";
        if (::write(fd, req.data(), req.size()) == static_cast<ssize_t>(req.size())) {
            char buf[512];
            while (reply.size() < 4096) {
                ssize_t n = ::read(fd, buf, sizeof buf);
                if (n <= 0) break;
                reply.append(buf, static_cast<size_t>(n));
                if (reply.find('\n') != std::string::npos) break;
            }
        }
    }
    ::close(fd);
    return reply;
}

// The 8-digit static pairing code, made once from /dev/urandom and kept in the state store so
// a server can be paired with the code the dashboard shows. nullopt if it cannot be made.
std::optional<std::string> load_pairing_code(zp100::StateStore& store) {
    uint8_t buf[16];
    if (auto n = store.read("pairing_code", buf, sizeof buf); n.has_value() && *n == 8) {
        bool digits = true;
        for (size_t i = 0; i < 8; i++) digits = digits && buf[i] >= '0' && buf[i] <= '9';
        if (digits) return std::string(reinterpret_cast<char*>(buf), 8);
    }
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return std::nullopt;
    std::string code;
    while (code.size() < 8) {
        uint8_t b;
        if (::read(fd, &b, 1) != 1) break;
        if (b >= 250) continue;  // reject 250-255 so every digit is equally likely
        code.push_back(static_cast<char>('0' + b % 10));
    }
    ::close(fd);
    if (code.size() != 8 ||
        !store.write("pairing_code", reinterpret_cast<const uint8_t*>(code.data()), 8)) {
        return std::nullopt;
    }
    return code;
}

// Speaker volume (0-100) and mute as zp100d reports them; nullopt when the reply lacks them.
struct SpeakerLevel {
    uint8_t volume;
    bool muted;
};

std::optional<SpeakerLevel> parse_speaker_level(const std::string& json) {
    // Keys are matched with their opening quote so "hw_volume" and "amp_mute" never match.
    const size_t v = json.find("\"volume\":");
    const size_t m = json.find("\"mute\":");
    if (json.find("\"ok\":true") == std::string::npos || v == std::string::npos ||
        m == std::string::npos) {
        return std::nullopt;
    }
    char* end = nullptr;
    const long vol = std::strtol(json.c_str() + v + 9, &end, 10);
    if (end == json.c_str() + v + 9 || vol < 0 || vol > 100) return std::nullopt;
    const bool muted = json.compare(m + 7, 4, "true") == 0;
    return SpeakerLevel{static_cast<uint8_t>(vol), muted};
}

void notify_audio_active(bool active) {
    zp100d_ctl(active ? "audio_active 1" : "audio_active 0");
}

const char* sendspin_status_path() {
    const char* v = std::getenv("SENDSPIN_STATUS");
    return (v != nullptr && v[0] != '\0') ? v : "/var/run/zp100-sendspin.status";
}

void write_playing_status(int playing) {
    const char* path = sendspin_status_path();
    char tmp[512];
    std::snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE* fp = std::fopen(tmp, "w");
    if (fp == nullptr) {
        return;
    }
    std::fprintf(fp, "playing=%d\n", playing ? 1 : 0);
    if (std::fclose(fp) != 0) {
        std::remove(tmp);
        return;
    }
    if (std::rename(tmp, path) != 0) {
        std::remove(tmp);
    }
}

// zp100_dsp.h ZP100_DSP_GET_DELAY: bytes queued in the driver ring plus the DSP's own buffer.
constexpr unsigned long kDspGetDelay = _IOR('Z', 11, int32_t);

struct PcmSink {
    std::string path;
    int fd = -1;
    uint64_t total_bytes = 0;
    uint64_t total_frames = 0;
    bool device = false;
    bool have_delay = true;  // cleared when the device does not answer GET_DELAY

    // Microseconds of audio still queued ahead of the speaker, 0 when unknown.
    int64_t queued_us(const AudioFormat& fmt) {
        if (fd < 0 || !device || !have_delay) return 0;
        int32_t bytes = 0;
        if (::ioctl(fd, kDspGetDelay, &bytes) != 0) {
            have_delay = false;
            return 0;
        }
        const int64_t bpf = static_cast<int64_t>(fmt.channels) * (fmt.bits_per_sample / 8);
        if (bytes <= 0 || bpf <= 0 || fmt.sample_rate == 0) return 0;
        return (static_cast<int64_t>(bytes) / bpf) * 1000000 / fmt.sample_rate;
    }

    bool open_sink() {
        if (path.empty() || path == "null") {
            return true;
        }
        struct stat st {};
        const bool dev = ::stat(path.c_str(), &st) == 0 && S_ISCHR(st.st_mode);
        device = dev;
        fd = dev ? ::open(path.c_str(), O_WRONLY | O_CLOEXEC)
                 : ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            std::perror("zp100-sendspin: open sink");
            return false;
        }
        return true;
    }

    void close_sink() {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }

    size_t write_pcm(std::span<const uint8_t> pcm, const AudioFormat& fmt) {
        if (pcm.empty()) return 0;
        // A device sink must never get a format it cannot play.
        if (fd >= 0 && (!device || (fmt.sample_rate == 44100 && fmt.channels == 2 &&
                                              fmt.bits_per_sample == 16))) {
            const uint8_t* p = pcm.data();
            size_t rem = pcm.size();
            while (rem > 0) {
                ssize_t n = ::write(fd, p, rem);
                if (n <= 0) break;
                p += n;
                rem -= static_cast<size_t>(n);
            }
        }
        total_bytes += pcm.size();
        const size_t bpf = static_cast<size_t>(fmt.channels) * (fmt.bits_per_sample / 8);
        if (bpf > 0) {
            total_frames += pcm.size() / bpf;
        }
        return pcm.size();
    }
};

struct Zp100PlayerListener : PlayerRoleListener {
    PcmSink& sink;
    PlayerRole& player;
    int64_t last_wake_us = 0;

    Zp100PlayerListener(PcmSink& s, PlayerRole& p) : sink(s), player(p) {}

    size_t on_audio_output(std::span<const uint8_t> pcm, const AudioFormat& format,
                           uint32_t /*timeout_ms*/) override {
        size_t written = sink.write_pcm(pcm, format);
        const size_t bpf = static_cast<size_t>(format.channels) * (format.bits_per_sample / 8);
        if (bpf > 0 && written >= bpf) {
            // The library wants the time these frames finish playing: after everything still
            // queued in the driver and DSP. Reporting the write time instead made the sync loop
            // chase the queue's fill level and hard-correct every few seconds (audible skips).
            player.notify_audio_played(static_cast<uint32_t>(written / bpf),
                                       monotonic_us() + sink.queued_us(format));
        }
        int64_t now = monotonic_us();
        if (now - last_wake_us >= 1000000) {
            notify_audio_active(true);
            last_wake_us = now;
        }
        return written;
    }

    void on_stream_start() override {
        std::fprintf(stderr, "zp100-sendspin: stream start\n");
        notify_audio_active(true);
        write_playing_status(1);
        last_wake_us = monotonic_us();
    }

    void on_stream_end() override {
        std::fprintf(stderr, "zp100-sendspin: stream end (bytes=%llu frames=%llu)\n",
                     static_cast<unsigned long long>(sink.total_bytes),
                     static_cast<unsigned long long>(sink.total_frames));
        notify_audio_active(false);
        write_playing_status(0);
    }

    // The server's volume and mute drive the speaker itself through zp100d (DSP gain and amp
    // mute), the same controls as the front buttons and the dashboard. Audio keeps flowing
    // while muted so playback stays in sync.
    void on_volume_changed(uint8_t vol) override {
        char cmd[32];
        std::snprintf(cmd, sizeof cmd, "set_volume %u", static_cast<unsigned>(vol));
        const bool ok = !zp100d_ctl(cmd).empty();
        std::fprintf(stderr, "zp100-sendspin: volume=%u%s\n", static_cast<unsigned>(vol),
                     ok ? "" : " (zp100d unreachable)");
    }

    void on_mute_changed(bool muted) override {
        const bool ok = !zp100d_ctl(muted ? "set_mute 1" : "set_mute 0").empty();
        std::fprintf(stderr, "zp100-sendspin: mute=%d%s\n", muted ? 1 : 0,
                     ok ? "" : " (zp100d unreachable)");
    }
};

struct Zp100ClientListener : SendspinClientListener {
    void on_time_sync_updated(float err) override {
        std::fprintf(stderr, "zp100-sendspin: time_sync_err=%.1fus\n", err);
    }
    void on_pairing_attempt(std::string_view sid) override {
        std::fprintf(stderr, "zp100-sendspin: pairing_attempt server=%.*s\n",
                     static_cast<int>(sid.size()), sid.data());
    }
    void on_open_pairing_window() override {
        std::fprintf(stderr, "zp100-sendspin: pairing attempt waiting (pairing is turned off)\n");
    }
    void on_paired(std::string_view sid) override {
        std::fprintf(stderr, "zp100-sendspin: paired server=%.*s\n",
                     static_cast<int>(sid.size()), sid.data());
    }
};

struct AlwaysReadyNetwork : SendspinNetworkProvider {
    bool is_network_ready() override { return true; }
};

void print_usage(const char* prog) {
    std::fprintf(stderr,
                 "Usage: %s [options]\n"
                 "  -n NAME   Friendly player name (default: Sonos ZP100)\n"
                 "  -p PORT   WebSocket listen port (default: 8927)\n"
                 "  -u URL    Connect outbound to ws://host:port/path\n"
                 "  -o PATH   PCM audio sink path (file/FIFO/device, or 'null'; default: null)\n"
                 "  -a        Allow unpaired access\n"
                 "  -P        Allow pairing with the static pairing code (holds the window open)\n"
                 "  -t SECS   Auto-exit after SECS seconds (0 = run until SIGINT/SIGTERM)\n"
                 "  -v        Verbose logging\n"
                 "  -h        Show this help\n",
                 prog);
}

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    std::string name = "Sonos ZP100";
    std::string url;
    std::string sink_path = "null";
    uint16_t port = 8927;
    bool unpaired = false;
    bool pairing = false;
    int run_secs = 0;
    LogLevel log_level = LogLevel::INFO;

    int opt;
    while ((opt = getopt(argc, argv, "n:p:u:o:aPt:vh")) != -1) {
        switch (opt) {
            case 'n': name = optarg; break;
            case 'p': port = static_cast<uint16_t>(std::strtoul(optarg, nullptr, 10)); break;
            case 'u': url = optarg; break;
            case 'o': sink_path = optarg; break;
            case 'a': unpaired = true; break;
            case 'P': pairing = true; break;
            case 't': run_secs = std::atoi(optarg); break;
            case 'v': log_level = LogLevel::VERBOSE; break;
            case 'h': print_usage(argv[0]); return 0;
            default: print_usage(argv[0]); return 1;
        }
    }

    SendspinClient::set_log_level(log_level);

    // "auto": the zp100_dsp device when its driver is loaded, else null.
    if (sink_path == "auto") {
        sink_path = ::access("/dev/dsp_dev", W_OK) == 0 ? "/dev/dsp_dev" : "null";
    }
    struct stat sink_st {};
    // The DSP device takes 44.1 kHz s16 stereo only; ask the server for that.
    const bool sink_is_device = ::stat(sink_path.c_str(), &sink_st) == 0 && S_ISCHR(sink_st.st_mode);

    PcmSink sink;
    sink.path = sink_path;
    if (!sink.open_sink()) {
        return 1;
    }
    write_playing_status(0);

    const char* state_env = std::getenv("SENDSPIN_STATE_DIR");
    JffsPersistence persistence(state_env != nullptr && state_env[0] != '\0'
                                    ? state_env
                                    : "/jffs/pp-settings/sendspin");
    zp100::StateStore code_store(persistence.dir());
    const auto pairing_code = load_pairing_code(code_store);

    SendspinClientConfig cfg;
    if (pairing_code) cfg.static_pairing_code = *pairing_code;
    cfg.name = name;
    cfg.product_name = "Sonos ZP100 (Rincon SH-4)";
    cfg.manufacturer = "Sonos-SendSpin";
    cfg.software_version = "0.2.0-sh4";
    cfg.server_port = port;

    SendspinClient client(std::move(cfg));
    client.set_unpaired_access_enabled(unpaired);

    PlayerRoleConfig pcfg;
    if (sink_is_device) {
        pcfg.audio_formats = {
            {SendspinCodecFormat::FLAC, 2, 44100, 16},
            {SendspinCodecFormat::PCM, 2, 44100, 16},
        };
    } else {
        pcfg.audio_formats = {
            {SendspinCodecFormat::FLAC, 2, 44100, 16},
            {SendspinCodecFormat::FLAC, 2, 48000, 16},
            {SendspinCodecFormat::PCM, 2, 44100, 16},
            {SendspinCodecFormat::PCM, 2, 48000, 16},
        };
    }
    auto& player = client.add_player(std::move(pcfg));
    player.set_output_delay_adjustable(true);
    player.set_volume_adjustable(true);
    player.set_mute_adjustable(true);

    Zp100PlayerListener plistener(sink, player);
    Zp100ClientListener clistener;
    AlwaysReadyNetwork net;
    player.set_listener(&plistener);
    client.set_listener(&clistener);
    client.set_network_provider(&net);
    client.set_persistence_provider(&persistence);
    std::fprintf(stderr, "zp100-sendspin: identity and pairings in %s\n", persistence.dir().c_str());

    if (!client.start()) {
        std::fprintf(stderr, "zp100-sendspin: failed to start on port %u\n", port);
        sink.close_sink();
        return 1;
    }

    std::fprintf(stderr, "zp100-sendspin: listening port=%u name=\"%s\" sink=%s unpaired=%d pairing=%d%s\n",
                 port, name.c_str(), sink_path.c_str(), unpaired ? 1 : 0, pairing ? 1 : 0,
                 pairing_code ? "" : " (no pairing code)");
    std::fprintf(stderr, "zp100-sendspin: client_id=%s\n", client.client_id().c_str());
    if (auto tok = client.client_pairing_token(); tok.has_value()) {
        std::fprintf(stderr, "zp100-sendspin: pairing_token=%.*s\n",
                     static_cast<int>(tok->size()), tok->data());
    }

    if (!url.empty()) {
        client.connect_to(std::move(url));
    }

    // Keep the server's view of volume and mute in step with the speaker: changes from the
    // buttons or dashboard are reported back, polled once a second on the main loop.
    auto sync_speaker_level = [&player]() {
        const auto level = parse_speaker_level(zp100d_ctl("status"));
        if (!level) return;
        if (level->volume != player.get_volume()) player.update_volume(level->volume);
        if (level->muted != player.get_muted()) player.update_muted(level->muted);
    };
    sync_speaker_level();
    int64_t next_level_poll = monotonic_us() + 1000000;
    // With pairing allowed, keep the pairing window open: the library closes it after 5 minutes,
    // a success or five failed codes, so re-open it every 30 s. With pairing off it stays shut
    // and code attempts wait for a window that never opens.
    int64_t next_window = 0;

    const auto start = std::chrono::steady_clock::now();
    while (g_running.load()) {
        client.loop();
        if (pairing && pairing_code && monotonic_us() >= next_window) {
            client.confirm_pairing_window();
            next_window = monotonic_us() + 30000000;
        }
        if (monotonic_us() >= next_level_poll) {
            sync_speaker_level();
            next_level_poll = monotonic_us() + 1000000;
        }
        if (run_secs > 0) {
            auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();
            if (elapsed >= run_secs) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    client.stop();
    sink.close_sink();
    write_playing_status(0);
    std::fprintf(stderr, "zp100-sendspin: stopped cleanly (pcm_bytes=%llu pcm_frames=%llu)\n",
                 static_cast<unsigned long long>(sink.total_bytes),
                 static_cast<unsigned long long>(sink.total_frames));
    return 0;
}
