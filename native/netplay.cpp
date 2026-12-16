// Native-to-native online play: the runtime side of netplay_session.h.
//
// Two devices running the same release meet on the LAN (UDP beacons + a TCP handshake started from
// the Online Play screen), agree on a seed, an input delay and the host's save, then both relaunch
// the game with the session in the environment (MELEE_ONLINE_*). From the first pad poll on, every
// PADRead goes through the lockstep session, so both games see identical inputs at identical polls;
// the per-frame simulation digest travels with the inputs and flags a desync on screen and in the log.
#include "include/melee_netplay.h"
#include "include/melee_settings.h"
#include "netplay_session.h"

#include <dolphin/os.h>
#include <imgui.h>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ifaddrs.h>
#include <mutex>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>
extern "C" char** environ;

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr uint16_t kDiscoveryPort = 26261; // UDP beacons from hosts
constexpr uint16_t kControlPort = 26262;   // TCP handshake on the host
constexpr uint16_t kInputPortHost = 26263; // UDP lockstep
constexpr uint16_t kInputPortGuest = 26264;
constexpr uint32_t kHelloMagic = 0x484E4C4Du; // "MLNH"
constexpr uint32_t kAckMagic = 0x5941444Fu;   // "OKAY"
constexpr uint32_t kPingMagic = 0x474E4950u;  // "PING"
constexpr uint32_t kPongMagic = 0x474E4F50u;  // "PONG"
constexpr uint8_t kHandshakeVersion = 1;

void logf(const char* format, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    std::fprintf(stderr, "[netplay] ");
    std::vfprintf(stderr, format, args);
    std::fprintf(stderr, "\n");
    va_end(args);
}

// 32-bit FNV-1a over the running executable: both peers must run the same release.
uint32_t build_digest() {
    static const uint32_t digest = [] {
        uint32_t h = 2166136261u;
        std::ifstream exe("/proc/self/exe", std::ios::binary);
        std::vector<char> chunk(1 << 20);
        while (exe) {
            exe.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const auto n = exe.gcount();
            for (std::streamsize i = 0; i < n; ++i) { h ^= static_cast<uint8_t>(chunk[i]); h *= 16777619u; }
        }
        return h ? h : 1u;
    }();
    return digest;
}

std::vector<std::string> local_addresses() {
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* a = list; a; a = a->ifa_next) {
        if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET || (a->ifa_flags & IFF_LOOPBACK) || !(a->ifa_flags & IFF_UP)) continue;
        char text[INET_ADDRSTRLEN];
        const auto* in = reinterpret_cast<sockaddr_in*>(a->ifa_addr);
        if (inet_ntop(AF_INET, &in->sin_addr, text, sizeof text)) out.emplace_back(text);
    }
    freeifaddrs(list);
    return out;
}

std::string local_address() {
    std::string best;
    for (const auto& text : local_addresses()) {
        // Prefer a Wi-Fi/Ethernet address over the Flip's USB gadget link-local one.
        if (best.empty() || text.rfind("169.254.", 0) != 0) best = text;
        if (text.rfind("169.254.", 0) != 0) break;
    }
    return best;
}

bool is_local_address(const std::string& ip) {
    for (const auto& text : local_addresses()) if (text == ip) return true;
    return false;
}

std::string device_name() {
    char name[64] = {};
    if (gethostname(name, sizeof name - 1) != 0 || !name[0]) return "melee";
    return name;
}

const char* env_or(const char* name, const char* fallback) {
    const char* v = std::getenv(name);
    return v && *v ? v : fallback;
}

// ---- the in-game session ----------------------------------------------------------------------
struct Runtime {
    bool active = false;
    bool host = false;
    int local_port = 0;
    unsigned delay = 3;
    std::string peer;
    std::string user_path;
    netplay::Session session;
    bool opened = false;
    std::string overlay;
    bool overlay_warning = false;
    Clock::time_point started = Clock::now();
    // Scene tracking (MeleeNativeNetplayScene) for the lobby hotkey and the autopilot.
    int scene = -1;
    unsigned polls_in_scene = 0;
    // Autopilot: after the relaunch the host's pad walks both games from the title screen to the
    // VS-mode character select screen (the online lobby); the guest's pad stays neutral meanwhile.
    bool autopilot = false;
    bool autopilot_done = false;
    // 3-4 players: MELEE_ONLINE_PLAYERS=3|4 + MELEE_ONLINE_PEERS. 2 = the original session.
    int players = 2;
    std::vector<netplay::PeerConfig> peers;
} rt;

// MELEE_ONLINE_PEERS for 3-4 players: one entry per GameCube port in port order, comma separated, each
// "ip" or "ip:udp_port" (default udp port 26263 + port). This device's own entry is skipped, so all
// devices can share one list, e.g. "192.168.1.10,192.168.1.11,192.168.1.12,192.168.1.13" (P1..P4).
// "N=ip[:udp]" entries name the port explicitly (1-based) and may come in any order.
bool parse_peers(const char* text, int players, int local_port, std::vector<netplay::PeerConfig>& out) {
    out.clear();
    std::string list = text ? text : "";
    int next_port = 0;
    size_t at = 0;
    while (at <= list.size()) {
        size_t comma = list.find(',', at);
        if (comma == std::string::npos) comma = list.size();
        std::string item = list.substr(at, comma - at);
        at = comma + 1;
        while (!item.empty() && item.front() == ' ') item.erase(item.begin());
        while (!item.empty() && item.back() == ' ') item.pop_back();
        if (item.empty() || item == "-") { if (comma == list.size()) break; ++next_port; continue; } // "-" = a placeholder
        int port = next_port++;
        if (const size_t eq = item.find('='); eq != std::string::npos) {
            port = std::atoi(item.substr(0, eq).c_str()) - 1;
            item = item.substr(eq + 1);
            next_port = port + 1;
        }
        if (port < 0 || port >= players) { logf("MELEE_ONLINE_PEERS: entry for player %d, but only %d players", port + 1, players); return false; }
        if (port == local_port) continue; // ourselves
        netplay::PeerConfig peer;
        peer.port = port;
        peer.udp_port = static_cast<uint16_t>(26263 + port);
        if (const size_t colon = item.find(':'); colon != std::string::npos) {
            peer.udp_port = static_cast<uint16_t>(std::strtoul(item.substr(colon + 1).c_str(), nullptr, 10));
            item = item.substr(0, colon);
        }
        peer.ip = item;
        for (const auto& other : out)
            if (other.port == port) { logf("MELEE_ONLINE_PEERS: player %d listed twice", port + 1); return false; }
        out.push_back(peer);
        if (comma == list.size()) break;
    }
    if (static_cast<int>(out.size()) != players - 1) {
        logf("MELEE_ONLINE_PEERS: %d players need %d other players, found %zu", players, players - 1, out.size());
        return false;
    }
    return true;
}

void configure_from_env() {
    const char* role = std::getenv("MELEE_ONLINE_ROLE");
    if (!role || !*role) return;
    rt.active = true;
    rt.host = std::strcmp(role, "host") == 0;
    rt.players = std::atoi(env_or("MELEE_ONLINE_PLAYERS", "2"));
    if (rt.players < 2 || rt.players > 4) rt.players = 2;
    if (rt.players == 2) {
        rt.local_port = std::atoi(env_or("MELEE_ONLINE_PORT", rt.host ? "0" : "1")) != 0 ? 1 : 0;
    } else {
        // 3-4 players: MELEE_ONLINE_PORT is this device's port, 0-based (the host is 0).
        rt.local_port = std::atoi(env_or("MELEE_ONLINE_PORT", rt.host ? "0" : "1"));
        if (rt.local_port < 0 || rt.local_port >= rt.players) rt.local_port = rt.host ? 0 : 1;
    }
    rt.delay = static_cast<unsigned>(std::strtoul(env_or("MELEE_ONLINE_DELAY", "3"), nullptr, 10));
    if (rt.delay < 1) rt.delay = 1;
    if (rt.delay > 15) rt.delay = 15;
    rt.peer = env_or("MELEE_ONLINE_PEER", "");
    if (rt.players > 2) {
        if (parse_peers(std::getenv("MELEE_ONLINE_PEERS"), rt.players, rt.local_port, rt.peers)) {
            rt.peer.clear();
            for (const auto& p : rt.peers) rt.peer += (rt.peer.empty() ? "" : ",") + p.ip;
        } else {
            rt.peers.clear();
            rt.peer.clear(); // open_session reports it and plays offline
        }
    }
    rt.autopilot = std::strcmp(env_or("MELEE_ONLINE_AUTOPILOT", "0"), "0") != 0;
}

// Scenes as MeleeNativeInputScene reports them.
constexpr int kSceneTitle = 0, kSceneMenu = 1, kSceneCss = 8;
constexpr uint16_t kPadStart = 1u << 12, kPadA = 1u << 8, kPadB = 1u << 9, kPadZ = 1u << 4, kPadUp = 1u << 3, kPadDown = 1u << 2;

// The host's autopilot input for this poll; neutral when nothing is due. Title: Start after a short
// settle. Main menu: one row down (VS Mode), A, then A again (Melee) with the menu's slide-in waits.
netplay::Pad autopilot_pad() {
    netplay::Pad pad;
    const unsigned p = rt.polls_in_scene;
    if (rt.scene == kSceneTitle && p >= 30 && p < 36) pad.button = kPadStart;
    if (rt.scene == kSceneMenu) {
        if (p >= 90 && p < 92) pad.stick_y = -80;
        if ((p >= 112 && p < 118) || (p >= 210 && p < 216)) pad.button = kPadA;
    }
    return pad;
}

// A 16-bit digest of the settings that can change the simulation: every MELEE_* / AURORA_* variable
// except per-device and diagnostic ones. Sent with every packet; a peer with another digest gets a
// warning in the log (in testing, one device with a different AURORA_* switch desynced with no other sign).

uint16_t settings_digest() {
    static const char* const skip[] = {
        "MELEE_ONLINE_PEER=", "MELEE_ONLINE_PEERS=", "MELEE_ONLINE_PORT=", "MELEE_ONLINE_ROLE=", "MELEE_ONLINE_UDP_LOCAL=",
        "MELEE_ONLINE_UDP_PEER=", "MELEE_ONLINE_ROLLBACK=", "MELEE_ONLINE_READY_TIMEOUT_MS=", "MELEE_ONLINE_STALL_TIMEOUT_MS=",
        "MELEE_ONLINE_TEST_LOSS=", "MELEE_ONLINE_TEST_LAG_MS=", "MELEE_ONLINE_LEAVE_TO_MENU=", "MELEE_ROLLBACK_TRACE=",
        "MELEE_ROLLBACK_PROCTRACE=", "MELEE_ROLLBACK_WATCH=", "MELEE_ROLLBACK_DIAG=", "MELEE_ROLLBACK_SNAP=",
        "MELEE_ROLLBACK_HOT_GLOBALS=", "MELEE_ROLLBACK_WATCHDOG=", "MELEE_SIM_TIMING=", "MELEE_SLOW_FRAME_MS=",
        "MELEE_STATE_HASH_LOG=", "MELEE_TRACE_PADS=", "MELEE_SHOW_FPS=", "MELEE_PICTURE_FPS=",
        "MELEE_ONLINE_PICTURE_FPS="};
    std::vector<std::string> kept;
    for (char** e = environ; e && *e; ++e) {
        const char* v = *e;
        if (std::strncmp(v, "MELEE_", 6) != 0 && std::strncmp(v, "AURORA_", 7) != 0) continue;
        bool drop = false;
        for (const char* k : skip) drop |= std::strncmp(v, k, std::strlen(k)) == 0;
        if (!drop) kept.emplace_back(v);
    }
    std::sort(kept.begin(), kept.end());
    uint32_t h = 2166136261u;
    std::string line;
    for (const std::string& k : kept) {
        for (unsigned char c : k) h = (h ^ c) * 16777619u;
        h = (h ^ '\n') * 16777619u;
        line += ' ';
        line += k;
    }
    uint16_t d = static_cast<uint16_t>(h ^ (h >> 16));
    if (!d) d = 1;
    std::fprintf(stderr, "[netplay] settings %04x:%s\n", d, line.c_str());
    return d;
}

bool open_session() {
    if (rt.opened) return true;
    if (rt.peer.empty()) {
        logf(rt.players > 2 ? "MELEE_ONLINE_PEERS is missing or wrong; playing offline" : "MELEE_ONLINE_PEER is not set; playing offline");
        rt.active = false;
        return false;
    }
    netplay::Config config;
    config.local_player = rt.local_port;
    config.delay = rt.delay;
    config.peer_ip = rt.peer;
    config.local_udp_port = static_cast<uint16_t>(std::strtoul(env_or("MELEE_ONLINE_UDP_LOCAL", rt.local_port == 0 ? "26263" : "26264"), nullptr, 10));
    if (rt.players > 2) {
        config.players = rt.players;
        config.peers = rt.peers;
        config.local_udp_port = static_cast<uint16_t>(std::strtoul(
            env_or("MELEE_ONLINE_UDP_LOCAL", std::to_string(26263 + rt.local_port).c_str()), nullptr, 10));
    }
    config.peer_udp_port = static_cast<uint16_t>(std::strtoul(env_or("MELEE_ONLINE_UDP_PEER", rt.local_port == 0 ? "26264" : "26263"), nullptr, 10));
    config.build = build_digest();
    config.settings = settings_digest();
    config.ready_timeout_ms = static_cast<unsigned>(std::strtoul(env_or("MELEE_ONLINE_READY_TIMEOUT_MS", "90000"), nullptr, 10));
    config.stall_timeout_ms = static_cast<unsigned>(std::strtoul(env_or("MELEE_ONLINE_STALL_TIMEOUT_MS", "10000"), nullptr, 10));
    config.test_loss_percent = static_cast<unsigned>(std::strtoul(env_or("MELEE_ONLINE_TEST_LOSS", "0"), nullptr, 10));
    if (config.test_loss_percent) logf("TEST: dropping %u%% of outgoing input packets", config.test_loss_percent);
    {
        // MELEE_ONLINE_TEST_LAG_MS=N holds every packet this device receives N ms (0-500): added latency
        // for demos (set it on both devices for +2N ms round trip) and tests.
        unsigned lag = static_cast<unsigned>(std::strtoul(env_or("MELEE_ONLINE_TEST_LAG_MS", "0"), nullptr, 10));
        config.test_lag_ms = lag > 500 ? 500 : lag;
        if (config.test_lag_ms) logf("TEST: holding every received packet %u ms (added latency)", config.test_lag_ms);
    }
    // Rollback: MELEE_ONLINE_ROLLBACK=N lets up to N polls run on predicted
    // remote input inside a match (rollback.cpp re-simulates when a guess was wrong). Needs the same
    // binary on both sides; N may differ per side. 0 = the port's plain lockstep.
    {
        unsigned n = static_cast<unsigned>(std::strtoul(env_or("MELEE_ONLINE_ROLLBACK", "0"), nullptr, 10));
        config.rollback_frames = n > 8 ? 8 : n;
        // 3-4 players: each re-run frame costs ~3.0 ms with 2 fighters,
        // 3.5 with 3 and 4.3 with 4 (p95 7.3, plus a 6.3 ms save per guessed frame), so deep rollbacks blow the
        // frame budget with more players. Cap the window at 5 frames for 3 players and 4 for 4;
        // MELEE_ONLINE_ROLLBACK_CAP=N (tests) replaces the cap. 2 players: no cap, as before.
        if (rt.players > 2 && config.rollback_frames) {
            unsigned cap = rt.players == 3 ? 5u : 4u;
            if (const char* v = std::getenv("MELEE_ONLINE_ROLLBACK_CAP"); v && *v) cap = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
            if (cap > 8) cap = 8;
            if (config.rollback_frames > cap) {
                logf("rollback: window %u capped to %u for %d players", config.rollback_frames, cap, rt.players);
                config.rollback_frames = cap;
            }
        }
        if (config.rollback_frames) logf("rollback: up to %u predicted frames in matches", config.rollback_frames);
    }
    // MELEE_ONLINE_TIME_SYNC=0 goes back to the older one-sided lead (both sides must match).
    config.time_sync = std::strtoul(env_or("MELEE_ONLINE_TIME_SYNC", "1"), nullptr, 10) ? 1 : 0;
    config.log = [](const std::string& text) { std::fprintf(stderr, "[%s]\n", text.c_str()); };
    if (!rt.session.open(config)) { rt.active = false; return false; }
    rt.opened = true;
    if (rt.players > 2)
        logf("session: %s, player %d of %d, delay %u, build %08x", rt.host ? "host" : "guest", rt.local_port + 1, rt.players, rt.delay, config.build);
    else
        logf("session: %s, player %d, delay %u, build %08x", rt.host ? "host" : "guest", rt.local_port + 1, rt.delay, config.build);
    return true;
}

// ---- lobby: discovery and handshake, on a background thread while the menu is open --------------
struct HostEntry {
    std::string name, ip;
    uint16_t control_port = kControlPort;
    uint32_t build = 0;
    Clock::time_point seen;
};

// The lobby's Frame rate setting snapped to 60 / 45 / 30 (settings.cfg online_frame_rate).
int MeleeNativeLobbyFrameRate() {
    const int v = MeleeNativeSettingsData.online_frame_rate;
    return v <= 30 ? 30 : v <= 45 ? 45 : 60;
}

struct SessionPlan {
    bool valid = false;
    bool host = false;
    std::string peer;
    uint32_t seed = 0;
    unsigned delay = 3;
    std::string card_dir; // guest: the copied save
    int debug_overlays = 0, debug_level = 0; // the host's, applied on both sides
    // 3-4 players: the host starts with however many joined (2-4 players).
    int players = 2;
    int port = 0;          // this device's GameCube port
    std::string peers;     // 3-4 players: MELEE_ONLINE_PEERS (one address per port, "-" for this device)
    int picture_fps = 60;  // the host's lobby "Frame rate" (60/45/30); every player draws at it
};

// A guest that finished the handshake and waits in the host's lobby for the host to start.
struct JoinedGuest {
    int fd = -1;
    std::string ip, name;
    unsigned rtt_ms = 0;
};

class Lobby {
public:
    void enter();      // listen for beacons
    void leave();
    void host();           // host a lobby; pressed again with players in it, start the match
    void join(int index);
    bool hosting() const { return hosting_; }
    int joined() const { return joined_count_; } // guests waiting in this host's lobby
    std::vector<HostEntry> hosts() const { std::lock_guard lock(mutex_); return hosts_; }
    // Lobby (MELEE_LOBBY_STYLE=melee): who sits where, as this device knows it.
    // Host: [this device, guests in join order]. Guest waiting in a lobby: [the host, this device].
    std::vector<std::string> seats() const { std::lock_guard lock(mutex_); return seats_; }
    bool guest_waiting() const { return guest_waiting_; }
    void stop_hosting() { stop_request_ = true; }
    std::string status() const { std::lock_guard lock(mutex_); return status_; }
    SessionPlan take_plan() { std::lock_guard lock(mutex_); SessionPlan p = plan_; return p; }

private:
    void run();
    void set_status(const std::string& s) { std::lock_guard lock(mutex_); status_ = s; logf("%s", s.c_str()); }
    void send_beacons();
    void read_beacons();
    void accept_guest();
    void connect_to(const HostEntry& target);
    bool handshake_host(int fd, const std::string& guest_ip, unsigned& rtt_ms, std::string& name);
    bool handshake_guest(int fd, const HostEntry& target);
    void drop_gone_guests();
    void start_match();
    void close_guests();
    void update_joined_status();
    static bool send_all(int fd, const void* data, size_t size);
    static bool recv_all(int fd, void* data, size_t size);

    std::thread thread_;
    std::atomic_bool running_{false};
    std::atomic_bool hosting_{false};
    std::atomic_int join_request_{-1};
    std::atomic_bool start_request_{false};
    std::atomic_int joined_count_{0};
    std::atomic_bool stop_request_{false};
    std::atomic_bool guest_waiting_{false};
    std::vector<std::string> seats_; // mutex_
    void publish_host_seats() {
        std::lock_guard lock(mutex_);
        seats_.assign(1, device_name());
        for (const auto& g : guests_) seats_.push_back(g.name);
    }
    std::vector<JoinedGuest> guests_; // lobby thread only
    mutable std::mutex mutex_;
    std::vector<HostEntry> hosts_;
    std::string status_;
    SessionPlan plan_;
    int beacon_in_ = -1, beacon_out_ = -1, listen_ = -1;
    Clock::time_point last_beacon_{};
} lobby;

#pragma pack(push, 1)
struct Hello { uint32_t magic; uint8_t version; uint8_t reserved[3]; uint32_t build; char name[32]; };
// Port settings that change gameplay code paths travel with the session: the two-device test
// diverged on the title's first frame because one side had the debug overlays on.
struct SessionHeader { uint32_t seed; uint8_t delay; uint8_t guest_port; uint16_t file_count; uint8_t debug_overlays; uint8_t debug_level; uint8_t reserved[2]; };
struct FileHeader { uint16_t name_length; uint16_t reserved; uint32_t size; };
// 3-4 players: the host's "start now" to each waiting guest. ips[port] = that player's IPv4 as the
// host sees it (network order); 0 for the host itself (the guest uses the address it connected to).
// picture_fps (was reserved; 0 = 60): the host's lobby Frame rate, 60 / 45 / 30, used by every player.
struct StartMessage { uint32_t magic; uint8_t players; uint8_t your_port; uint8_t delay; uint8_t picture_fps; uint32_t seed; uint32_t ips[4]; };
#pragma pack(pop)
constexpr uint32_t kStartMagic = 0x5452544Du; // "MTRT"

bool Lobby::send_all(int fd, const void* data, size_t size) {
    const char* p = static_cast<const char*>(data);
    while (size) {
        const ssize_t n = send(fd, p, size, MSG_NOSIGNAL);
        if (n <= 0) return false;
        p += n; size -= static_cast<size_t>(n);
    }
    return true;
}
bool Lobby::recv_all(int fd, void* data, size_t size) {
    char* p = static_cast<char*>(data);
    while (size) {
        const ssize_t n = recv(fd, p, size, 0);
        if (n <= 0) return false;
        p += n; size -= static_cast<size_t>(n);
    }
    return true;
}

void Lobby::enter() {
    if (running_) return;
    running_ = true;
    join_request_ = -1;
    { std::lock_guard lock(mutex_); hosts_.clear(); plan_ = {}; status_ = "Searching for hosts on this network..."; }
    thread_ = std::thread([this] { run(); });
}

void Lobby::leave() {
    if (!running_) return;
    running_ = false;
    if (thread_.joinable()) thread_.join();
    hosting_ = false;
}

void Lobby::host() {
    if (!running_) enter();
    if (!hosting_) { std::lock_guard lock(mutex_); seats_.assign(1, device_name()); }
    if (hosting_) {
        // The host decides when to play, with however many have joined.
        if (joined_count_ > 0) start_request_ = true;
        return;
    }
    hosting_ = true;
    set_status("Hosting: waiting for players. This device is " + local_address());
}

void Lobby::join(int index) {
    if (!running_) return;
    join_request_ = index;
}

void Lobby::run() {
    // Beacon listener (guest side) and sender (host side) share the discovery port.
    beacon_in_ = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    setsockopt(beacon_in_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in any{};
    any.sin_family = AF_INET;
    any.sin_addr.s_addr = htonl(INADDR_ANY);
    any.sin_port = htons(kDiscoveryPort);
    if (bind(beacon_in_, reinterpret_cast<sockaddr*>(&any), sizeof any) < 0) logf("beacon bind: %s", strerror(errno));
    fcntl(beacon_in_, F_SETFL, fcntl(beacon_in_, F_GETFL) | O_NONBLOCK);
    beacon_out_ = socket(AF_INET, SOCK_DGRAM, 0);
    setsockopt(beacon_out_, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);

    while (running_) {
        if (hosting_ && listen_ < 0) {
            listen_ = socket(AF_INET, SOCK_STREAM, 0);
            setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(kControlPort);
            if (bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 || listen(listen_, 3) < 0) {
                set_status(std::string("Cannot host: ") + strerror(errno));
                close(listen_); listen_ = -1; hosting_ = false;
            } else {
                fcntl(listen_, F_SETFL, fcntl(listen_, F_GETFL) | O_NONBLOCK);
            }
        }
        if (hosting_ && static_cast<int>(guests_.size()) < 3) send_beacons(); // a full lobby stops announcing
        read_beacons();
        if (hosting_ && listen_ >= 0) accept_guest();
        if (hosting_) drop_gone_guests();
        if (hosting_ && start_request_.exchange(false)) start_match();
        if (stop_request_.exchange(false) && hosting_) {
            // Lobby: "Close lobby". Waiting guests see the connection close.
            close_guests();
            if (listen_ >= 0) { close(listen_); listen_ = -1; }
            hosting_ = false;
            { std::lock_guard lock(mutex_); seats_.clear(); }
            set_status("Searching for hosts on this network...");
        }
        const int request = join_request_.exchange(-1);
        if (request >= 0) {
            HostEntry target;
            bool found = false;
            { std::lock_guard lock(mutex_); if (request < static_cast<int>(hosts_.size())) { target = hosts_[request]; found = true; } }
            if (found) connect_to(target);
        }
        // Forget hosts that stopped announcing.
        {
            std::lock_guard lock(mutex_);
            const auto now = Clock::now();
            hosts_.erase(std::remove_if(hosts_.begin(), hosts_.end(), [&](const HostEntry& h) {
                return now - h.seen > std::chrono::seconds(4);
            }), hosts_.end());
        }
        pollfd fds[2] = {{beacon_in_, POLLIN, 0}, {listen_, POLLIN, 0}};
        poll(fds, listen_ >= 0 ? 2 : 1, 150);
    }
    close_guests();
    if (listen_ >= 0) close(listen_);
    close(beacon_in_);
    close(beacon_out_);
    listen_ = beacon_in_ = beacon_out_ = -1;
}

void Lobby::send_beacons() {
    const auto now = Clock::now();
    if (now - last_beacon_ < std::chrono::milliseconds(500)) return;
    last_beacon_ = now;
    char text[160];
    std::snprintf(text, sizeof text, "MLNP1 %08x %u %s", build_digest(), kControlPort, device_name().c_str());
    // Every interface's broadcast address, plus the limited broadcast.
    std::vector<in_addr_t> targets{htonl(INADDR_BROADCAST)};
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* a = list; a; a = a->ifa_next)
            if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && a->ifa_broadaddr && (a->ifa_flags & IFF_BROADCAST) && !(a->ifa_flags & IFF_LOOPBACK))
                targets.push_back(reinterpret_cast<sockaddr_in*>(a->ifa_broadaddr)->sin_addr.s_addr);
        freeifaddrs(list);
    }
    for (in_addr_t target : targets) {
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = target;
        to.sin_port = htons(kDiscoveryPort);
        sendto(beacon_out_, text, std::strlen(text), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    }
}

void Lobby::read_beacons() {
    for (;;) {
        char text[256];
        sockaddr_in from{};
        socklen_t from_length = sizeof from;
        const ssize_t n = recvfrom(beacon_in_, text, sizeof text - 1, 0, reinterpret_cast<sockaddr*>(&from), &from_length);
        if (n <= 0) break;
        text[n] = '\0';
        unsigned build = 0, port = 0;
        char name[64] = {};
        if (std::sscanf(text, "MLNP1 %x %u %63s", &build, &port, name) != 3) continue;
        char ip[INET_ADDRSTRLEN];
        if (!inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip)) continue;
        if (is_local_address(ip)) continue; // our own announcement, on any of our interfaces
        std::lock_guard lock(mutex_);
        bool updated = false;
        for (auto& h : hosts_)
            if (h.ip == ip) { h.name = name; h.build = build; h.control_port = static_cast<uint16_t>(port); h.seen = Clock::now(); updated = true; }
        if (!updated && hosts_.size() < 8) {
            hosts_.push_back({name, ip, static_cast<uint16_t>(port), build, Clock::now()});
            logf("found host %s at %s (build %08x%s)", name, ip, build, build == build_digest() ? "" : ", DIFFERENT RELEASE");
        }
    }
}

void Lobby::accept_guest() {
    sockaddr_in from{};
    socklen_t from_length = sizeof from;
    const int fd = accept(listen_, reinterpret_cast<sockaddr*>(&from), &from_length);
    if (fd < 0) return;
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
    timeval timeout{10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    if (guests_.size() >= 3) { close(fd); return; } // four players at most
    set_status(std::string("Player joining from ") + ip + "...");
    unsigned rtt_ms = 0;
    std::string name;
    if (!handshake_host(fd, ip, rtt_ms, name)) { close(fd); update_joined_status(); return; }
    // 3-4 players: the guest stays connected and waits; the host starts when it wants to.
    guests_.push_back({fd, ip, name, rtt_ms});
    joined_count_ = static_cast<int>(guests_.size());
    publish_host_seats();
    update_joined_status();
}

void Lobby::update_joined_status() {
    if (guests_.empty()) { set_status("Hosting: waiting for players. This device is " + local_address()); return; }
    std::string text = std::to_string(guests_.size() + 1) + " players: you";
    for (const auto& g : guests_) text += ", " + g.name;
    text += ". Press Host again to start";
    if (guests_.size() < 3) text += " (more can still join)";
    set_status(text + ".");
}

void Lobby::close_guests() {
    for (auto& g : guests_) if (g.fd >= 0) close(g.fd);
    guests_.clear();
    joined_count_ = 0;
    publish_host_seats();
}

// A guest that left the lobby (closed its connection) gives its place back.
void Lobby::drop_gone_guests() {
    bool changed = false;
    for (size_t i = 0; i < guests_.size();) {
        pollfd p{guests_[i].fd, POLLIN, 0};
        char byte;
        if (poll(&p, 1, 0) > 0 && ((p.revents & (POLLHUP | POLLERR)) || recv(guests_[i].fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT) <= 0)) {
            logf("lobby: %s (%s) left", guests_[i].name.c_str(), guests_[i].ip.c_str());
            close(guests_[i].fd);
            guests_.erase(guests_.begin() + static_cast<long>(i));
            changed = true;
            continue;
        }
        ++i;
    }
    if (changed) { joined_count_ = static_cast<int>(guests_.size()); publish_host_seats(); update_joined_status(); }
}

// The host pressed start: tell every waiting guest its port, the players' addresses, the seed and the
// delay, then relaunch. Two players = exactly the original session plan.
void Lobby::start_match() {
    drop_gone_guests();
    if (guests_.empty()) { set_status("Nobody has joined yet."); return; }
    uint32_t seed = 0;
    if (std::ifstream random("/dev/urandom", std::ios::binary); random) random.read(reinterpret_cast<char*>(&seed), sizeof seed);
    if (!seed) seed = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()) | 1u;
    unsigned delay = static_cast<unsigned>(MeleeNativeSettingsData.online_input_delay);
    if (delay == 0) {
        // Auto: the slowest link's one-way latency in frames, plus one frame of slack; 1..8.
        unsigned rtt_ms = 0;
        for (const auto& g : guests_) rtt_ms = std::max(rtt_ms, g.rtt_ms);
        delay = (rtt_ms / 2 + 16) / 17 + 1;
        if (delay < 1) delay = 1;
        if (delay > 8) delay = 8;
    }
    const int players = static_cast<int>(guests_.size()) + 1;
    const int picture_fps = MeleeNativeLobbyFrameRate();
    StartMessage start{kStartMagic, static_cast<uint8_t>(players), 0, static_cast<uint8_t>(delay), static_cast<uint8_t>(picture_fps), seed, {}};
    for (size_t i = 0; i < guests_.size(); ++i) inet_pton(AF_INET, guests_[i].ip.c_str(), &start.ips[i + 1]);
    for (size_t i = 0; i < guests_.size(); ++i) {
        start.your_port = static_cast<uint8_t>(i + 1);
        uint32_t ack = 0;
        if (!send_all(guests_[i].fd, &start, sizeof start) || !recv_all(guests_[i].fd, &ack, sizeof ack) || ack != kAckMagic) {
            // A guest that vanished at this moment: the others already got the start, so nobody can play.
            set_status(guests_[i].name + " dropped out while starting; everyone has to join again.");
            close_guests();
            return;
        }
    }
    std::string peers = "-";
    for (const auto& g : guests_) peers += "," + g.ip;
    logf("host starts the match: %d players, seed %u, delay %u, frame rate %d, peers %s", players, seed, delay, picture_fps, peers.c_str());
    {
        std::lock_guard lock(mutex_);
        plan_ = {true, true, guests_[0].ip, seed, delay, {}, MeleeNativeSettingsData.debug_overlays != 0,
                 MeleeNativeSettingsData.debug_level, players, 0, players > 2 ? peers : std::string(), picture_fps};
    }
    set_status("Starting with " + std::to_string(players) + " players...");
    close_guests();
}

void Lobby::connect_to(const HostEntry& target) {
    if (target.build != build_digest()) { set_status("That host runs a different release; update both devices."); return; }
    set_status("Joining " + target.name + " at " + target.ip + "...");
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    timeval timeout{10, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(target.control_port);
    inet_pton(AF_INET, target.ip.c_str(), &addr.sin_addr);
    // Bounded connect: non-blocking + poll, then back to blocking with the timeouts above.
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    int result = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    if (result < 0 && errno == EINPROGRESS) {
        pollfd p{fd, POLLOUT, 0};
        if (poll(&p, 1, 5000) <= 0) result = -1;
        else { int err = 0; socklen_t len = sizeof err; getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len); result = err ? -1 : 0; }
    }
    if (result < 0) { set_status("Could not reach " + target.name + "."); close(fd); return; }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    const bool ok = handshake_guest(fd, target);
    close(fd);
    if (ok) set_status("Connected to " + target.name + ". Starting...");
}

std::string host_card_dir(const std::string& user_path) { return user_path + "/USA/Card A"; }
std::string guest_card_dir(const std::string& user_path) { return user_path + "/USA/Card A.online"; }

bool Lobby::handshake_host(int fd, const std::string& guest_ip, unsigned& rtt_out, std::string& name_out) {
    Hello hello{kHelloMagic, kHandshakeVersion, {}, build_digest(), {}};
    std::strncpy(hello.name, device_name().c_str(), sizeof hello.name - 1);
    Hello theirs{};
    if (!recv_all(fd, &theirs, sizeof theirs) || theirs.magic != kHelloMagic) { set_status("Handshake failed: bad hello."); return false; }
    if (!send_all(fd, &hello, sizeof hello)) { set_status("Handshake failed: connection dropped."); return false; }
    if (theirs.version != kHandshakeVersion || theirs.build != build_digest()) { set_status("That player runs a different release; update both devices."); return false; }
    // Round trip, for the automatic input delay: one 4-byte ping the guest echoes.
    const auto ping_sent = Clock::now();
    uint32_t ping = kPingMagic, pong = 0;
    if (!send_all(fd, &ping, sizeof ping) || !recv_all(fd, &pong, sizeof pong) || pong != kPongMagic) { set_status("Handshake failed: no echo."); return false; }
    const unsigned rtt_ms = static_cast<unsigned>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - ping_sent).count());
    // The session: a fresh seed, this device's input-delay setting, and its save so both menus agree.
    uint32_t seed = 0;
    if (std::ifstream random("/dev/urandom", std::ios::binary); random) random.read(reinterpret_cast<char*>(&seed), sizeof seed);
    if (!seed) seed = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count()) | 1u;
    unsigned delay = static_cast<unsigned>(MeleeNativeSettingsData.online_input_delay);
    if (delay == 0) {
        // Auto: one-way latency in frames, plus one frame of slack; 1..8.
        delay = (rtt_ms / 2 + 16) / 17 + 1;
        if (delay < 1) delay = 1;
        if (delay > 8) delay = 8;
        // with rollback on, rollback covers the latency the delay used to hide: cap auto at 2
        // frames (Slippi's default). Longer one-way trips (up to the 7-frame window) become rollbacks,
        // not extra input lag; lockstep (MELEE_ONLINE_ROLLBACK unset/0) keeps the old formula.
        const char* rb = std::getenv("MELEE_ONLINE_ROLLBACK");
        if (rb && std::atoi(rb) > 0 && delay > 2) delay = 2;
    }
    logf("round trip %u ms, input delay %u frames", rtt_ms, delay);
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(host_card_dir(rt.user_path), ec))
        if (entry.is_regular_file()) files.push_back(entry.path());
    SessionHeader header{seed, static_cast<uint8_t>(delay), 1, static_cast<uint16_t>(files.size()),
                         static_cast<uint8_t>(MeleeNativeSettingsData.debug_overlays != 0),
                         static_cast<uint8_t>(MeleeNativeSettingsData.debug_level), {}};
    if (!send_all(fd, &header, sizeof header)) return false;
    for (const auto& path : files) {
        const std::string name = path.filename().string();
        std::ifstream in(path, std::ios::binary);
        std::vector<char> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        FileHeader fh{static_cast<uint16_t>(name.size()), 0, static_cast<uint32_t>(data.size())};
        if (!send_all(fd, &fh, sizeof fh) || !send_all(fd, name.data(), name.size()) || !send_all(fd, data.data(), data.size())) {
            set_status("Handshake failed while sending the save."); return false;
        }
    }
    uint32_t ack = 0;
    if (!recv_all(fd, &ack, sizeof ack) || ack != kAckMagic) { set_status("Handshake failed: no acknowledgement."); return false; }
    logf("host handshake done: guest %s (%s), %zu save files; waiting for the host to start", theirs.name, guest_ip.c_str(), files.size());
    // 3-4 players: the session (seed, delay, ports) is decided when the host presses start.
    rtt_out = rtt_ms;
    theirs.name[sizeof theirs.name - 1] = '\0';
    name_out = theirs.name[0] ? theirs.name : guest_ip;
    return true;
}

bool Lobby::handshake_guest(int fd, const HostEntry& target) {
    Hello hello{kHelloMagic, kHandshakeVersion, {}, build_digest(), {}};
    std::strncpy(hello.name, device_name().c_str(), sizeof hello.name - 1);
    if (!send_all(fd, &hello, sizeof hello)) { set_status("Handshake failed: connection dropped."); return false; }
    Hello theirs{};
    if (!recv_all(fd, &theirs, sizeof theirs) || theirs.magic != kHelloMagic) { set_status("Handshake failed: bad hello."); return false; }
    if (theirs.version != kHandshakeVersion || theirs.build != build_digest()) { set_status("That host runs a different release; update both devices."); return false; }
    uint32_t ping = 0, pong = kPongMagic;
    if (!recv_all(fd, &ping, sizeof ping) || ping != kPingMagic || !send_all(fd, &pong, sizeof pong)) { set_status("Handshake failed: no ping."); return false; }
    SessionHeader header{};
    if (!recv_all(fd, &header, sizeof header)) { set_status("Handshake failed: no session."); return false; }
    // The host's save replaces ours for this session only, in a directory of its own.
    const fs::path dir = guest_card_dir(rt.user_path);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    for (unsigned i = 0; i < header.file_count; ++i) {
        FileHeader fh{};
        if (!recv_all(fd, &fh, sizeof fh) || fh.name_length == 0 || fh.name_length > 255 || fh.size > (64u << 20)) { set_status("Handshake failed: bad save file."); return false; }
        std::string name(fh.name_length, '\0');
        std::vector<char> data(fh.size);
        if (!recv_all(fd, name.data(), name.size()) || (fh.size && !recv_all(fd, data.data(), data.size()))) { set_status("Handshake failed while receiving the save."); return false; }
        if (name.find('/') != std::string::npos || name == "." || name == "..") { set_status("Handshake failed: bad save name."); return false; }
        std::ofstream out(dir / name, std::ios::binary);
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    const uint32_t ack = kAckMagic;
    if (!send_all(fd, &ack, sizeof ack)) return false;
    logf("guest handshake done: host %s (%s), %u save files", theirs.name, target.ip.c_str(), header.file_count);
    // 3-4 players: wait in the host's lobby until the host starts the match (or closes it).
    set_status("Joined " + target.name + ". Waiting for the host to start...");
    { std::lock_guard lock(mutex_); seats_ = {target.name, device_name()}; }
    guest_waiting_ = true;
    struct WaitingFlag { std::atomic_bool& flag; std::mutex& m; std::vector<std::string>& seats;
        ~WaitingFlag() { flag = false; std::lock_guard lock(m); seats.clear(); } } waiting_flag{guest_waiting_, mutex_, seats_};
    StartMessage start{};
    size_t have = 0;
    while (running_) {
        pollfd p{fd, POLLIN, 0};
        if (poll(&p, 1, 150) <= 0) continue;
        const ssize_t n = recv(fd, reinterpret_cast<char*>(&start) + have, sizeof start - have, 0);
        if (n <= 0) { set_status("The host closed the lobby."); return false; }
        have += static_cast<size_t>(n);
        if (have == sizeof start) break;
    }
    if (!running_) return false; // we left the lobby; closing the connection tells the host
    if (start.magic != kStartMagic || start.players < 2 || start.players > 4 || start.your_port < 1 ||
        start.your_port >= start.players) { set_status("Bad start message from the host."); return false; }
    if (!send_all(fd, &ack, sizeof ack)) return false;
    std::string peers;
    for (int port = 0; port < start.players; ++port) {
        if (!peers.empty()) peers += ",";
        if (port == start.your_port) { peers += "-"; continue; }
        if (port == 0) { peers += target.ip; continue; }
        char text[INET_ADDRSTRLEN] = "";
        inet_ntop(AF_INET, &start.ips[port], text, sizeof text);
        peers += text;
    }
    const int picture_fps = start.picture_fps == 30 ? 30 : start.picture_fps == 45 ? 45 : 60;
    logf("host started the match: %u players, this is player %u, seed %u, delay %u, frame rate %d", start.players, start.your_port + 1u,
         start.seed, start.delay, picture_fps);
    std::lock_guard lock(mutex_);
    plan_ = {true, false, target.ip, start.seed, start.delay, dir.string(), header.debug_overlays, header.debug_level,
             start.players, start.your_port, start.players > 2 ? peers : std::string(), picture_fps};
    return true;
}

std::atomic_bool relaunch_pending{false};
std::string menu_status_cache, local_address_cache;
std::vector<std::string> host_labels_cache;
} // namespace

extern "C" {

int MeleeNativeNetplayActive(void) { return rt.active; }
int MeleeNativeNetplayLocalPort(void) { return rt.local_port; }
unsigned MeleeNativeNetplayPolls(void) { return rt.session.stats().polls; }
int MeleeNativeNetplayRelaunchPending(void) { return relaunch_pending; }

void MeleeNativeNetplayInit(const char* user_path) {
    rt.user_path = user_path ? user_path : "";
    configure_from_env();
    if (rt.active) {
        // The intro movie is skipped and disc/ARAM I/O completes deterministically; see gmopening.c
        // and MeleeNativeDeterministicIO().
        open_session();
    }
}

// Rollback test (MELEE_ONLINE_TEST_PLAY=1, test only, off by default): in a match the local pad
// plays itself with a seeded pseudo-random mix of moves (stick, A, B, X jump, R shield; never Start), held
// 2-24 polls each, so both sides send real, changing inputs and prediction, rollback and the desync check
// get exercised. The seed differs per side (MELEE_TEST_SEED ^ port). MATRIX_TEST keeps both slots human
// with it (matrix_runtime.c).
constexpr int kSceneMatch = 2;
static netplay::Pad test_play_pad(unsigned poll) {
    static const bool on = std::strcmp(env_or("MELEE_ONLINE_TEST_PLAY", "0"), "0") != 0;
    static uint32_t state = 0;
    static unsigned left = 0;
    static netplay::Pad held{};
    if (!on) return netplay::Pad{};
    if (!state) {
        state = static_cast<uint32_t>(std::strtoul(env_or("MELEE_TEST_SEED", "1"), nullptr, 10)) ^
                (0x9E3779B9u * static_cast<uint32_t>(rt.local_port + 1));
        if (!state) state = 1;
        logf("test play: seeded pad for player %d", rt.local_port + 1);
    }
    auto next = [] { state ^= state << 13; state ^= state >> 17; state ^= state << 5; return state; };
    if (poll < 150) return netplay::Pad{}; // let the countdown run
    if (!left) {
        held = netplay::Pad{};
        const uint32_t r = next();
        left = 2 + r % 23;
        const int8_t dirs[5][2] = {{0, 0}, {-80, 0}, {80, 0}, {0, 80}, {0, -80}};
        const auto& d = dirs[(r >> 8) % 5];
        held.stick_x = d[0];
        held.stick_y = d[1];
        switch ((r >> 12) % 6) {
        case 0: break;                                              // move only
        case 1: held.button = kPadA; held.analog_a = 0xFF; break;  // attack / tilt / smash
        case 2: held.button = kPadB; held.analog_b = 0xFF; break;  // special
        case 3: held.button = 1u << 10; break;                     // X: jump
        case 4: held.button = 1u << 5; held.trigger_right = 0xFF; break; // R: shield / dodge
        case 5: held.stick_x = held.stick_y = 0; break;            // let go
        }
    }
    --left;
    return held;
}

// From MeleeNativePADRead: output holds the four 12-byte pads as the game will see them, with the
// local player's pad (physical controller + keyboard/script) in port 0.
// big centred notice while the session ends (the top status line was easy to miss).
static std::chrono::steady_clock::time_point leave_notice_at{};
const char* MeleeNativeNetplayLeaveNotice(void) {
    if (leave_notice_at == std::chrono::steady_clock::time_point{}) return nullptr;
    return rt.players > 2 ? "A player left. Returning to the menu..." : "The other player left. Returning to the menu...";
}

int MeleeNativeNetplayPads(void* output) {
    if (!rt.active || !rt.opened) return 0;
    // once a connected session is lost (the other player quit or timed out), show the notice
    // for 3 s, then restart offline the way a game reset does (title screen, online variables cleared)
    // instead of playing on alone. MELEE_ONLINE_LEAVE_TO_MENU=0 keeps playing offline (old behaviour).
    {
        static const bool leave_to_menu = std::strcmp(env_or("MELEE_ONLINE_LEAVE_TO_MENU", "1"), "0") != 0;
        const auto& s = rt.session.stats();
        if (leave_to_menu && s.lost && s.connected && !relaunch_pending) {
            const auto now = std::chrono::steady_clock::now();
            if (leave_notice_at == std::chrono::steady_clock::time_point{}) {
                leave_notice_at = now;
                logf("the other player left: notice shown, returning to the menu in 3 s");
            } else if (now - leave_notice_at > std::chrono::seconds(3)) {
                logf("the other player left: leaving the session, restarting offline");
                // test-harness switches must not carry into the offline restart (MATRIX_TEST would
                // start an offline match and panic "Matrix selection mismatch").
                for (const char* name : {"MELEE_MATRIX_TEST", "MELEE_INPUT_SCRIPT", "MELEE_INPUT_SCRIPT_ONLINE", "MELEE_ONLINE_TEST_PLAY"})
                    unsetenv(name);
                OSResetSystem(0, 0, 0);
            }
        }
    }
    netplay::Pad pads[4];
    std::memcpy(pads, output, sizeof pads);
    netplay::Pad local = pads[0];
    local.err = 0;
    local.reserved = 0;
    if (rt.autopilot && !rt.autopilot_done) {
        ++rt.polls_in_scene;
        if (rt.scene == kSceneCss) {
            rt.autopilot_done = true;
            logf("autopilot: character select reached, players have control");
        } else {
            local = rt.local_port == 0 ? autopilot_pad() : netplay::Pad{};
        }
    }
    // Test play also gets the host through character and stage select by itself: one Start at character
    // select sometimes didn't take on the devices, so Start is pressed every second until the
    // scene changes, then A on stage select (MATRIX_TEST has picked the fighters, FORCE_STAGE the stage).
    static const bool test_play = std::strcmp(env_or("MELEE_ONLINE_TEST_PLAY", "0"), "0") != 0;
    if (test_play && rt.host && (rt.autopilot_done || !rt.autopilot) && (rt.scene == kSceneCss || rt.scene == 9)) {
        static int menu_scene = -1;
        static unsigned menu_polls = 0;
        if (menu_scene != rt.scene) { menu_scene = rt.scene; menu_polls = 0; }
        const unsigned t = menu_polls++;
        if (t >= 90 && t % 60 < 3) {
            local = netplay::Pad{};
            local.button = rt.scene == kSceneCss ? kPadStart : kPadA;
            if (t % 60 == 0) logf("test play: pressing %s on %s", rt.scene == kSceneCss ? "Start" : "A",
                                  rt.scene == kSceneCss ? "character select" : "stage select");
        }
    }
    // Results: every human player toggles "ready" with Start and the screen leaves when all are
    // ready, so BOTH sides press Start once (the host alone pressing every second only toggled
    // its own ready on and off). If the screen is still up 10 s later, press once more.
    if (test_play && (rt.autopilot_done || !rt.autopilot) && rt.scene == 5) {
        static unsigned results_polls = 0;
        static int last_scene = -1;
        if (last_scene != rt.scene || rt.polls_in_scene == 0) results_polls = 0;
        last_scene = rt.scene;
        ++rt.polls_in_scene;
        const unsigned t = results_polls++;
        if ((t >= 240 && t < 243) || (t >= 840 && (t - 840) % 600 < 3)) {
            local = netplay::Pad{};
            local.button = kPadStart;
            if (t == 240 || (t >= 840 && (t - 840) % 600 == 0)) logf("test play: pressing Start on results");
        }
    }
    if (rt.scene == kSceneMatch && (rt.autopilot_done || !rt.autopilot)) {
        static unsigned match_polls = 0;
        static int last_scene_seen = -1;
        if (last_scene_seen != rt.scene || rt.polls_in_scene == 0) match_polls = 0;
        last_scene_seen = rt.scene;
        ++rt.polls_in_scene;
        const netplay::Pad played = test_play_pad(match_polls++);
        if (std::strcmp(env_or("MELEE_ONLINE_TEST_PLAY", "0"), "0") != 0) local = played;
    }
    netplay::Pad out[4];
    rt.session.poll(local, out);
    // Rollback: tag every pad set with its poll index in the four spare bytes (byte 11 of
    // each 12-byte PADStatus, which the game never reads), so rollback.cpp knows which poll the frame
    // it is about to run consumes, however many polls sit in the game's queue.
    if (rt.session.rollback_enabled()) {
        const uint32_t tag = rt.session.stats().polls - 1;
        for (int port = 0; port < 4; ++port) out[port].reserved = static_cast<uint8_t>(tag >> (8 * port));
    }
    std::memcpy(output, out, sizeof out);
    // MELEE_TRACE_PADS=lo-hi: the four pads applied at polls lo..hi, to diff the two sides byte for byte.
    static int trace_lo = -1, trace_hi = -1;
    if (trace_lo < 0) {
        trace_lo = trace_hi = 0;
        if (const char* v = std::getenv("MELEE_TRACE_PADS")) std::sscanf(v, "%d-%d", &trace_lo, &trace_hi);
    }
    const unsigned poll = rt.session.stats().polls;
    if (trace_hi > 0 && poll >= static_cast<unsigned>(trace_lo) && poll <= static_cast<unsigned>(trace_hi)) {
        char text[160];
        int n = std::snprintf(text, sizeof text, "[pad-trace] poll=%u", poll);
        for (int port = 0; port < 4; ++port) {
            const auto* b = reinterpret_cast<const unsigned char*>(&out[port]);
            n += std::snprintf(text + n, sizeof text - n, " P%d=", port + 1);
            for (int i = 0; i < 12; ++i) n += std::snprintf(text + n, sizeof text - n, "%02x", b[i]);
        }
        std::fprintf(stderr, "%s\n", text);
    }
    return 1;
}

// ---- Rollback: the session's side, for rollback.cpp -------------------------------------
unsigned MeleeNativeNetplayRollbackFrames(void) {
    return (rt.active && rt.opened && !rt.session.stats().lost) ? rt.session.config().rollback_frames : 0;
}
void MeleeNativeNetplaySetPrediction(int allowed) { if (rt.opened) rt.session.set_prediction_allowed(allowed != 0); }
int MeleeNativeNetplayRemotePort(void) { return rt.session.remote_player(); }
// 3-4 players: every other device's port (bit n = port n), and the pad for one of them.
int MeleeNativeNetplayRemotePortMask(void) { return static_cast<int>(rt.session.remote_port_mask()); }
int MeleeNativeNetplayRemotePadPort(int port, unsigned poll, void* pad12) {
    netplay::Pad pad;
    const bool real = rt.session.remote_pad(port, poll, pad);
    std::memcpy(pad12, &pad, sizeof pad);
    return real ? 1 : 0;
}
int MeleeNativeNetplayRemotePad(unsigned poll, void* pad12) {
    netplay::Pad pad;
    const bool real = rt.session.remote_pad(poll, pad);
    std::memcpy(pad12, &pad, sizeof pad);
    return real ? 1 : 0;
}
long long MeleeNativeNetplayFirstMispredict(void) { return rt.session.first_mispredict(); }
int MeleeNativeNetplayAnyUnconfirmed(void) { return rt.session.any_unconfirmed() ? 1 : 0; }
void MeleeNativeNetplayWaitRemote(unsigned poll) { rt.session.wait_remote(poll); }
void MeleeNativeNetplayNoteRollback(unsigned depth) {
    rt.session.note_rollback(depth);
}

void MeleeNativeNetplayFrameHash(unsigned frame, unsigned hash) {
    if (rt.active && rt.opened) rt.session.frame_hash(frame, hash);
}

const char* MeleeNativeNetplayOverlayText(void) {
    if (!rt.active || !rt.opened) return nullptr;
    const auto& s = rt.session.stats();
    char text[200];
    if (s.lost && !s.connected)
        std::snprintf(text, sizeof text, "ONLINE: the other player did not connect; playing offline");
    else if (s.lost)
        std::snprintf(text, sizeof text, std::strcmp(env_or("MELEE_ONLINE_LEAVE_TO_MENU", "1"), "0") != 0
                                             ? "ONLINE: the other player left (after %u polls); returning to the menu"
                                             : "ONLINE: connection lost after %u polls; playing offline", s.polls);
    else if (s.desync && rt.players > 2)
        std::snprintf(text, sizeof text, "ONLINE P%d: DESYNC with P%d at frame %u (local %08x, remote %08x)", rt.local_port + 1,
                      s.desync_player + 1, s.desync_frame, s.desync_local, s.desync_remote);
    else if (s.desync)
        std::snprintf(text, sizeof text, "ONLINE P%d: DESYNC at frame %u (local %08x, remote %08x)", rt.local_port + 1,
                      s.desync_frame, s.desync_local, s.desync_remote);
    else if (!s.connected)
        std::snprintf(text, sizeof text, rt.players > 2 ? "ONLINE P%d: waiting for the other players (%s)..."
                                                        : "ONLINE P%d: waiting for the other player (%s)...",
                      rt.local_port + 1, rt.peer.c_str());
    else if (rt.session.config().rollback_frames)
        std::snprintf(text, sizeof text, "ONLINE P%d  delay %u  ping %u ms  rollbacks %u (%u frames re-run)", rt.local_port + 1,
                      rt.delay, s.ping_ms, s.rollbacks, s.resim_frames);
    else
        std::snprintf(text, sizeof text, "ONLINE P%d  delay %u  ping %u ms  stalls %u (%.0f ms, worst %.0f)", rt.local_port + 1,
                      rt.delay, s.ping_ms, s.stalls, s.stall_ms, s.worst_stall_ms);
    rt.overlay = text;
    rt.overlay_warning = s.lost || s.desync;
    return rt.overlay.c_str();
}
int MeleeNativeNetplayOverlayIsWarning(void) { return rt.overlay_warning; }

int MeleeNativeNetplayTakeTimeSyncHold(void) {
    if (!rt.active || !rt.opened) return 0;
    return rt.session.take_vi_hold();
}

// For the periodic [perf] block in log.txt.
const char* MeleeNativeNetplayStatsLine(void) {
    if (!rt.active || !rt.opened) return nullptr;
    static char text[600];
    const auto& s = rt.session.stats();
    std::snprintf(text, sizeof text,
                  "[netplay-stats] player=%d connected=%d lost=%d polls=%u stalls=%u stall_ms=%.0f worst_stall_ms=%.0f ping_ms=%u "
                  "sent=%u received=%u keepalives=%u rejected=%u remote_ack=%u desync=%d desync_frame=%u"
                  " rb_window=%u predicted=%u mispredicted=%u rollbacks=%u resim_frames=%u max_depth=%u window_full=%u sync_waits=%u adv=%.2f",
                  rt.local_port + 1, s.connected, s.lost, s.polls, s.stalls, s.stall_ms, s.worst_stall_ms, s.ping_ms, s.sent,
                  s.received, s.keepalives, s.rejected, s.remote_ack, s.desync, s.desync_frame,
                  rt.session.config().rollback_frames, s.predicted, s.mispredicted, s.rollbacks, s.resim_frames, s.max_depth,
                  s.full_stalls, s.sync_waits, s.frame_advantage);
    if (rt.players > 2) {
        // 4-player: per port ping / wrong guesses ("-" = this device), and who disagreed first on a desync.
        size_t n = std::strlen(text);
        n += std::snprintf(text + n, sizeof text - n, " players=%d ping_ms=", rt.players);
        for (int port = 0; port < rt.players; ++port)
            n += port == rt.local_port ? std::snprintf(text + n, sizeof text - n, "%s-", port ? "/" : "")
                                       : std::snprintf(text + n, sizeof text - n, "%s%u", port ? "/" : "", s.peer_ping_ms[port]);
        n += std::snprintf(text + n, sizeof text - n, " mispredicted_by_port=");
        for (int port = 0; port < rt.players; ++port)
            n += std::snprintf(text + n, sizeof text - n, "%s%u", port ? "/" : "", s.peer_mispredicted[port]);
        if (s.desync) std::snprintf(text + n, sizeof text - n, " desync_player=%d", s.desync_player + 1);
    }
    return text;
}

void MeleeNativeNetplayMenuEnter(void) { lobby.enter(); }
void MeleeNativeNetplayMenuLeave(void) { lobby.leave(); }
void MeleeNativeNetplayHost(void) { lobby.host(); }
int MeleeNativeNetplayHosting(void) { return lobby.hosting(); }
int MeleeNativeNetplayJoinedCount(void) { return lobby.joined(); }
int MeleeNativeNetplayHostCount(void) { return static_cast<int>(lobby.hosts().size()); }
const char* MeleeNativeNetplayHostLabel(int index) {
    const auto hosts = lobby.hosts();
    host_labels_cache.resize(hosts.size());
    if (index < 0 || index >= static_cast<int>(hosts.size())) return "";
    host_labels_cache[index] = hosts[index].name + " " + hosts[index].ip + (hosts[index].build == build_digest() ? "" : " (other release)");
    return host_labels_cache[index].c_str();
}
void MeleeNativeNetplayJoin(int index) { lobby.join(index); }

// ---- Lobby page (src/melee/mn/mnonline.c, MELEE_LOBBY_STYLE=melee) ----------------------------------
static std::string seat_cache[4], host_name_cache;
const char* MeleeNativeNetplayHostName(int index) {
    const auto hosts = lobby.hosts();
    host_name_cache = index >= 0 && index < static_cast<int>(hosts.size()) ? hosts[index].name : std::string();
    return host_name_cache.c_str();
}
const char* MeleeNativeNetplaySeatName(int seat) {
    if (seat < 0 || seat > 3) return "";
    const auto seats = lobby.seats();
    seat_cache[seat] = seat < static_cast<int>(seats.size()) ? seats[seat] : std::string();
    if (seat == 0 && seat_cache[0].empty()) seat_cache[0] = device_name();
    return seat_cache[seat].c_str();
}
int MeleeNativeNetplayGuestWaiting(void) { return lobby.guest_waiting(); }
void MeleeNativeNetplayStopHosting(void) { lobby.stop_hosting(); }
// Leaving a host's lobby as a guest: stop the lobby thread (closing the connection tells the host),
// then keep looking for hosts.
void MeleeNativeNetplayGuestLeave(void) { lobby.leave(); lobby.enter(); }
const char* MeleeNativeNetplayMenuStatus(void) { menu_status_cache = lobby.status(); return menu_status_cache.c_str(); }
const char* MeleeNativeNetplayLocalAddress(void) { local_address_cache = local_address(); return local_address_cache.c_str(); }

void MeleeNativeNetplayMenuTick(void) {
    const SessionPlan plan = lobby.take_plan();
    if (!plan.valid) return;
    lobby.leave();
    // Both sides restart into the session: the same seed (the game's boot seed comes from
    // MELEE_TEST_SEED), the same delay, the host's save on the guest, lockstep from the first poll.
    setenv("MELEE_ONLINE_ROLE", plan.host ? "host" : "join", 1);
    setenv("MELEE_ONLINE_PEER", plan.peer.c_str(), 1);
    setenv("MELEE_ONLINE_PORT", std::to_string(plan.port).c_str(), 1);
    if (plan.players > 2) {
        setenv("MELEE_ONLINE_PLAYERS", std::to_string(plan.players).c_str(), 1);
        setenv("MELEE_ONLINE_PEERS", plan.peers.c_str(), 1);
    } else {
        unsetenv("MELEE_ONLINE_PLAYERS");
        unsetenv("MELEE_ONLINE_PEERS");
    }
    setenv("MELEE_ONLINE_DELAY", std::to_string(plan.delay).c_str(), 1);
    setenv("MELEE_ONLINE_PICTURE_FPS", std::to_string(plan.picture_fps).c_str(), 1);
    setenv("MELEE_TEST_SEED", std::to_string(plan.seed).c_str(), 1);
    setenv("MELEE_DEBUG_OVERLAYS", plan.debug_overlays ? "1" : "0", 1);
    setenv("MELEE_DEBUG_LEVEL", std::to_string(plan.debug_level).c_str(), 1);
    setenv("MELEE_DEBUG_MENU", "0", 1);
    if (!plan.card_dir.empty()) setenv("AURORA_CARD_PATH_A", plan.card_dir.c_str(), 1);
    else unsetenv("AURORA_CARD_PATH_A");
    // Test harness: a scripted run that navigated the menu to start the session continues with the
    // session's own script after the relaunch.
    if (const char* next = std::getenv("MELEE_INPUT_SCRIPT_ONLINE"); next && *next) setenv("MELEE_INPUT_SCRIPT", next, 1);
    // The relaunched games walk themselves to the character select screen.
    setenv("MELEE_ONLINE_AUTOPILOT", "1", 1);
    logf("relaunching into the session as %s with %s", plan.host ? "host" : "guest", plan.peer.c_str());
    relaunch_pending = true;
    OSResetSystem(0, 0, 0);
}

// called by MeleeNativeQuit and the SIGTERM/SIGINT/SIGHUP handler (runtime_main.cpp).
extern "C" void MeleeNativeNetplayByeOnExit(void) {
    if (rt.active && rt.opened && !relaunch_pending) rt.session.send_bye_on_exit();
}

// A reset requested by the game itself leaves the session: the next boot is offline again.
void MeleeNativeNetplayClearEnvironment(void) {
    if (relaunch_pending) return;
    if (rt.active && rt.opened) rt.session.send_bye();
    for (const char* name : {"MELEE_ONLINE_ROLE", "MELEE_ONLINE_PEER", "MELEE_ONLINE_PORT", "MELEE_ONLINE_DELAY", "MELEE_ONLINE_AUTOPILOT",
                             "AURORA_CARD_PATH_A", "MELEE_ONLINE_PLAYERS", "MELEE_ONLINE_PEERS", "MELEE_ONLINE_PICTURE_FPS"})
        unsetenv(name);
    if (rt.active) for (const char* name : {"MELEE_TEST_SEED", "MELEE_DEBUG_OVERLAYS", "MELEE_DEBUG_LEVEL", "MELEE_DEBUG_MENU"}) unsetenv(name);
}

// ---- in-game lobby: Z on the character select screen ---------------------------------------------
// An ImGui overlay over the CSS with Host / Join <host> / Input delay / Close, driven by port 0 (whose
// input the CSS does not see while the overlay is open). A completed handshake relaunches both games,
// the autopilot brings them back here, and from then on the CSS is the online lobby.
namespace {
struct LobbyUi {
    bool open = false;
    int cursor = 0;
    uint16_t prev_buttons = 0;
    int8_t prev_stick_y = 0;
    std::vector<std::string> rows;
    std::vector<int> row_action; // 0 host, 1.. join index+1, -1 delay, -2 close
    std::string status;
} ui;

void rebuild_lobby_rows() {
    ui.rows.clear();
    ui.row_action.clear();
    if (lobby.hosting() && lobby.joined() > 0)
        ui.rows.push_back("Start the match: " + std::to_string(lobby.joined() + 1) + " players");
    else
        ui.rows.push_back(lobby.hosting() ? "Hosting: waiting for players at " + local_address() : "Host a match");
    ui.row_action.push_back(0);
    const auto hosts = lobby.hosts();
    for (size_t i = 0; i < hosts.size() && i < 4; ++i) {
        ui.rows.push_back("Join " + hosts[i].name + "  " + hosts[i].ip + (hosts[i].build == build_digest() ? "" : "  (other release)"));
        ui.row_action.push_back(static_cast<int>(i) + 1);
    }
    const int delay = MeleeNativeSettingsData.online_input_delay;
    ui.rows.push_back(delay == 0 ? "Input delay: Auto" : "Input delay: " + std::to_string(delay) + " frames");
    ui.row_action.push_back(-1);
    ui.rows.push_back("Close");
    ui.row_action.push_back(-2);
    if (ui.cursor >= static_cast<int>(ui.rows.size())) ui.cursor = static_cast<int>(ui.rows.size()) - 1;
    ui.status = lobby.status();
}

void close_lobby() {
    ui.open = false;
    lobby.leave();
    MeleeNativeSettingsSave();
}
} // namespace

void MeleeNativeNetplayScene(int scene) {
    if (scene != rt.scene) rt.polls_in_scene = 0;
    rt.scene = scene;
    if (ui.open && scene != kSceneCss && scene != -1) close_lobby(); // the screen went away
}

// Lobby page (MELEE_LOBBY_STYLE=melee): the lobby is a page of Melee's own main menu
// (src/melee/mn/mnonline.c). On the character select screen, Z or Select (released without Start;
// Select+Start quits) asks the screen to go there; the ImGui overlay is not used.
static bool lobby_style_melee() {
    static const bool on = std::strcmp(env_or("MELEE_LOBBY_STYLE", ""), "melee") == 0;
    return on;
}
static std::atomic_bool css_lobby_request{false};
extern "C" int MeleeNativeSelectState(void) __attribute__((weak));
int MeleeNativeNetplayCssLobbyRequest(void) { return css_lobby_request.exchange(false) ? 1 : 0; }

void MeleeNativeNetplayLobbyInput(void* pads) {
    if (rt.active) return; // in a session the CSS is the lobby already
    netplay::Pad* p = static_cast<netplay::Pad*>(pads);
    const uint16_t buttons = p[0].button;
    const uint16_t pressed = buttons & static_cast<uint16_t>(~ui.prev_buttons);
    if (lobby_style_melee()) {
        static bool select_held = false, start_seen = false;
        const int state = MeleeNativeSelectState ? MeleeNativeSelectState() : 0;
        bool select_released = false;
        if (state & 1) { select_held = true; if (state & 2) start_seen = true; }
        else if (select_held) { select_released = !start_seen; select_held = false; start_seen = false; }
        ui.prev_buttons = buttons;
        if (rt.scene == kSceneCss && ((pressed & kPadZ) || select_released)) {
            css_lobby_request = true;
            logf("lobby page requested from the character select screen");
        }
        return;
    }
    const int8_t y = p[0].stick_y;
    const bool up = (pressed & kPadUp) || (y > 60 && ui.prev_stick_y <= 60);
    const bool down = (pressed & kPadDown) || (y < -60 && ui.prev_stick_y >= -60);
    ui.prev_buttons = buttons;
    ui.prev_stick_y = y;
    if (!ui.open) {
        if (rt.scene == kSceneCss && (pressed & kPadZ)) {
            ui.open = true;
            ui.cursor = 0;
            lobby.enter();
            rebuild_lobby_rows();
            logf("lobby opened from the character select screen");
        }
        return;
    }
    // Open: the overlay owns port 0.
    rebuild_lobby_rows();
    if (down) ui.cursor = (ui.cursor + 1) % static_cast<int>(ui.rows.size());
    if (up) ui.cursor = (ui.cursor + static_cast<int>(ui.rows.size()) - 1) % static_cast<int>(ui.rows.size());
    const int action = ui.row_action[ui.cursor];
    if (pressed & kPadB) { close_lobby(); }
    else if (pressed & kPadA) {
        if (action == 0) lobby.host();
        else if (action > 0) lobby.join(action - 1);
        else if (action == -2) close_lobby();
    } else if (action == -1) {
        int& delay = MeleeNativeSettingsData.online_input_delay;
        const int8_t x = p[0].stick_x;
        static int8_t prev_x = 0;
        if (x > 60 && prev_x <= 60 && delay < 15) ++delay;
        if (x < -60 && prev_x >= -60 && delay > 0) --delay;
        prev_x = x;
    }
    MeleeNativeNetplayMenuTick(); // relaunches when the handshake completed
    p[0] = netplay::Pad{};
    p[0].err = 0;
}

void MeleeNativeNetplayDrawLobby(void) {
    if (!ui.open) return;
    auto* list = ImGui::GetForegroundDrawList();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float scale = display.y / 480.0f;
    const float line = 22.0f * scale, pad = 12.0f * scale, font = 18.0f * scale;
    const float height = pad * 2 + line * (static_cast<float>(ui.rows.size()) + 2.5f);
    const float width = display.x * 0.82f;
    const ImVec2 origin((display.x - width) * 0.5f, (display.y - height) * 0.5f);
    list->AddRectFilled(origin, ImVec2(origin.x + width, origin.y + height), IM_COL32(8, 12, 32, 235), 6.0f * scale);
    list->AddRect(origin, ImVec2(origin.x + width, origin.y + height), IM_COL32(255, 208, 64, 255), 6.0f * scale, 0, 2.0f);
    ImFont* f = ImGui::GetFont();
    float yy = origin.y + pad;
    list->AddText(f, font, ImVec2(origin.x + pad, yy), IM_COL32(255, 224, 96, 255), "ONLINE PLAY   (same Wi-Fi; A select, B close)");
    yy += line * 1.3f;
    for (size_t i = 0; i < ui.rows.size(); ++i) {
        const bool selected = static_cast<int>(i) == ui.cursor;
        if (selected) list->AddRectFilled(ImVec2(origin.x + pad * 0.5f, yy - 2.0f), ImVec2(origin.x + width - pad * 0.5f, yy + line - 4.0f), IM_COL32(255, 208, 32, 60));
        list->AddText(f, font, ImVec2(origin.x + pad, yy), selected ? IM_COL32(255, 232, 128, 255) : IM_COL32(230, 230, 230, 255),
                      ((selected ? "> " : "  ") + ui.rows[i]).c_str());
        yy += line;
    }
    yy += line * 0.2f;
    list->AddText(f, font * 0.85f, ImVec2(origin.x + pad, yy), IM_COL32(170, 200, 255, 255), ui.status.c_str());
}

} // extern "C"
