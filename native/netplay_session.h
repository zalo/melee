// Fixed-delay lockstep input exchange between two native Melee builds over UDP.
//
// Both peers run the same binary from the same seed and save, so the game state is a pure function
// of the sequence of pad polls. Every PADRead is one poll: the local pad sampled at poll p is
// scheduled for poll p + delay and sent to the peer; poll p can only complete once the peer's pad
// for p has arrived, so both games apply identical inputs at identical polls. Each packet repeats
// the last kRedundancy inputs, so a lost datagram costs nothing unless several in a row vanish.
// A per-frame digest of the simulation travels in the same packets; a mismatch is a desync.
//
// 3-4 players: with Config::players 3 or 4 the same session runs as a full mesh, the
// way Slippi's doubles and godot-rollback-netcode do it: every side sends its inputs to every other side,
// keeps an input ring, ack, ping, digest queue and prediction list per other player, waits (lockstep) or
// predicts (rollback) per player, times itself against the player furthest behind, and reports the
// earliest wrong guess over all of them. A silent or leaving player ends the session for everyone.
// Two players without a peer list is the original session, unchanged on the wire.
//
// Single-threaded by design: poll() and frame_hash() are called from the game thread only.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <netinet/in.h>
#include <functional>
#include <string>
#include <thread>
#include <vector>

struct sockaddr_in; // <netinet/in.h> stays out of this header

namespace netplay {

// Melee's 12-byte PADStatus; err 0 = connected, -1 = no controller.
struct Pad {
    uint16_t button = 0;
    int8_t stick_x = 0, stick_y = 0, substick_x = 0, substick_y = 0;
    uint8_t trigger_left = 0, trigger_right = 0, analog_a = 0, analog_b = 0;
    int8_t err = 0;
    uint8_t reserved = 0;
};
static_assert(sizeof(Pad) == 12);

constexpr uint32_t kMagic = 0x504E4C4Du; // "MLNP"
constexpr uint8_t kProtocolVersion = 2; // 2: lead_q4 added (frame-advantage exchange)
constexpr int16_t kNoLead = INT16_MIN;   // lead_q4 when the sender has no measurement yet
constexpr unsigned kRedundancy = 8;
constexpr unsigned kRing = 1024; // polls and frames remembered; must exceed delay + redundancy

// kKeepalive is sent by a helper thread four times a second whatever the game thread is doing, so a
// peer that spends half a minute in a loading screen (no pad polls, no input packets) is still known
// to be alive; the session is lost only after stall_timeout_ms without any packet at all.
enum PacketType : uint8_t { kReady = 1, kInput = 2, kBye = 3, kKeepalive = 4 };

#pragma pack(push, 1)
struct Packet {
    uint32_t magic;
    uint8_t version, type, player, count;
    uint8_t delay, reserved[3]; // reserved[0] = player count when more than 2 (3-4 players), else 0;
                                // reserved[1..2] = settings digest
    uint32_t build;      // 32-bit digest of the running binary; both sides must match
    uint32_t last_index; // poll index of pads[count - 1]; pads[i] is for last_index - (count - 1 - i)
    uint32_t ack;        // highest poll index received from the peer so far
    uint32_t hash_frame; // logic frame the digest below belongs to (0 = none yet)
    uint32_t hash;
    uint32_t send_ms;    // sender's clock, echoed back for the round-trip estimate
    uint32_t echo_ms;    // the last send_ms received from the peer (0 = none)
    int16_t lead_q4;     // sender's average lead over THIS receiver, in 1/16 polls (kNoLead = none)
    Pad pads[kRedundancy];
};
#pragma pack(pop)

// 3-4 players: one other player of an N-player session (full mesh: every side
// sends its inputs to every other side, so no device relays anyone's input).
struct PeerConfig {
    int port = 1;               // the GameCube port that player plays on
    std::string ip;             // dotted quad
    uint16_t udp_port = 0;      // send there
};

constexpr int kMaxPlayers = 4;

struct Config {
    uint16_t settings = 0;     // 16-bit digest of the game-affecting settings (warn on mismatch, 0 = unknown)
    int local_player = 0;         // GameCube port this side plays on (0 = host, 1 = guest)
    unsigned delay = 3;           // polls of input delay
    std::string peer_ip;          // dotted quad (2 players; ignored when peers is set)
    uint16_t local_udp_port = 0;  // bind here
    uint16_t peer_udp_port = 0;   // send there (2 players; ignored when peers is set)
    // 3-4 players: 3 or 4 players = one entry per other player (all sides must agree on
    // `players`; it travels in every packet). Empty with players 2 = the original two-player session
    // with peer_ip / peer_udp_port, byte for byte the same on the wire.
    int players = 2;
    std::vector<PeerConfig> peers;
    uint32_t build = 0;
    unsigned ready_timeout_ms = 90000; // waiting for the peer to appear at start
    unsigned stall_timeout_ms = 10000; // waiting for one remote poll before giving up
    unsigned test_loss_percent = 0;    // tests only: drop this share of outgoing datagrams
    unsigned test_lag_ms = 0;          // demo/tests: hold every received datagram this long (added latency)
    // Rollback: up to this many polls may run on a predicted remote pad
    // instead of waiting (0 = plain lockstep). Only while the runtime allows it (in a match).
    unsigned rollback_frames = 0;
    int time_sync = 1;            // 1 = frame-advantage exchange, 0 = older one-sided lead
    std::function<void(const std::string&)> log;
};

struct Stats {
    bool connected = false;
    bool lost = false;      // stall timeout: the session is over, the game keeps running locally
    bool desync = false;
    uint32_t desync_frame = 0;
    uint32_t desync_local = 0, desync_remote = 0;
    uint32_t polls = 0;
    unsigned stalls = 0;    // polls that had to wait for the remote input
    double stall_ms = 0;    // total time spent waiting
    double worst_stall_ms = 0;
    unsigned ping_ms = 0;   // last round-trip estimate
    unsigned sent = 0, received = 0, rejected = 0, keepalives = 0;
    uint32_t remote_ack = 0; // highest of our polls the peer acknowledged
    uint32_t last_remote_hash_frame = 0;
    // rollback
    unsigned predicted = 0;     // polls handed to the game with a guessed remote pad
    unsigned mispredicted = 0;  // guesses that turned out wrong (each one triggers a rollback)
    unsigned rollbacks = 0, resim_frames = 0, max_depth = 0;
    unsigned full_stalls = 0;   // rollback window full: waited like lockstep
    unsigned sync_waits = 0;    // polls held back by time sync (this side ran ahead)
    double frame_advantage = 0; // last measured half-difference of the two leads (polls)
    // 3-4 players: per GameCube port (the local port and unused ports stay 0)
    unsigned peer_ping_ms[kMaxPlayers] = {};
    unsigned peer_stalls[kMaxPlayers] = {};   // lockstep waits that this player's input ended
    unsigned peer_mispredicted[kMaxPlayers] = {};
    int desync_player = -1;                   // the port whose digest disagreed first
};

class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    bool open(const Config& config);
    void close();
    bool is_open() const { return socket_ >= 0; }

    // Blocks until a packet from the peer arrives or ready_timeout_ms passes. True when connected.
    bool wait_ready();
    // One pad poll: stores/sends the local pad, waits for the remote one, fills out[4]
    // (every port err = -1 except the players). Returns false once the connection is lost;
    // out then carries the local pad only.
    bool poll(const Pad& local, Pad out[4]);
    // Simulation digest for a logic frame, from the game thread after the frame's update.
    void frame_hash(uint32_t frame, uint32_t hash);
    void send_bye();
    // the same goodbye from a signal handler or _exit path: sendto only, no state written.
    void send_bye_on_exit() const;
    // Drains the socket; poll() does this itself, this is for idle screens.
    void pump() { receive(); }

    const Stats& stats() const { return stats_; }

    // ---- Rollback: ------------------------------------------------------------------
    // The runtime allows prediction only where it can roll back (inside a match).
    void set_prediction_allowed(bool allowed) { prediction_allowed_ = allowed; }
    // 1 when time sync wants the VI loop to delay its next retrace by one period (consumes it).
    int take_vi_hold() { if (!vi_holds_) return 0; --vi_holds_; return 1; }
    bool rollback_enabled() const { return config_.rollback_frames > 0; }
    // The remote pad for poll p: true with the real pad once it arrived, else false with the
    // prediction (the last real pad, as Slippi and GGPO do), which is remembered for the check.
    bool remote_pad(uint32_t p, Pad& pad) { return remote_pad(remote_player(), p, pad); }
    // 3-4 players: the same for one remote port (any port in remote_port_mask()).
    bool remote_pad(int port, uint32_t p, Pad& pad);
    // Bit n set = GameCube port n is another device's player.
    unsigned remote_port_mask() const { return remote_mask_; }
    int players() const { return players_; }
    // Drains the socket and returns the earliest poll whose real remote pad differs from the
    // prediction the game used (-1 = none). Correct guesses are retired on the way.
    int64_t first_mispredict();
    bool any_unconfirmed() const;
    // Blocks until the real remote pad for poll p is in (or the session is lost).
    void wait_remote(uint32_t p);
    void note_rollback(unsigned depth) {
        ++stats_.rollbacks; stats_.resim_frames += depth; if (depth > stats_.max_depth) stats_.max_depth = depth;
    }
    static bool same(const Pad& a, const Pad& b) { return std::memcmp(&a, &b, 11) == 0; }
    const Config& config() const { return config_; }
    int local_player() const { return config_.local_player; }
    // The first other player (two players: the other one). Kept for the 2-player callers.
    int remote_player() const { return first_remote_; }

private:
    struct Slot { uint32_t index = 0; bool valid = false; Pad pad; };
    struct HashSlot { uint32_t frame = 0; bool valid = false; uint32_t hash = 0; };
    // Everything the session keeps about one other player (2 players = exactly one of these, used
    // the way the original single-peer fields were).
    struct Peer {
        bool active = false;
        int port = 0;
        std::string ip;
        ::sockaddr_in* addr = nullptr;
        bool connected = false;
        Slot remote[kRing];
        uint32_t remote_ack = 0;      // highest contiguous remote poll index received
        bool any_remote = false;
        uint32_t remote_latest = 0;   // highest scheduled remote poll index received
        uint32_t last_send_ms = 0;    // the last send_ms received from this peer (echoed back)
        uint32_t last_receive_ms = 0; // any valid packet from this peer
        uint32_t acked = 0;           // highest of our polls this peer acknowledged
        HashSlot hash[kRing];         // digests from this peer we could not compare yet
        Slot predicted[kRing];        // the guess handed to the game for each predicted poll
        uint32_t pred_lo = 0, pred_hi = 0; // polls [pred_lo, pred_hi) may hold unconfirmed guesses
        // time sync: our lead over this peer (averaged every 30 polls) and the peer's lead over us.
        double lead_sum = 0;
        int16_t my_lead_q4 = kNoLead, their_lead_q4 = kNoLead;
    };
    Peer peer_[kMaxPlayers];           // by GameCube port; peer_[local_player] stays inactive
    unsigned remote_mask_ = 0;
    int first_remote_ = 1;
    int players_ = 2;
    uint8_t wire_players_ = 0;         // reserved[0] of every packet: 0 for the 2-player session
    bool prediction_allowed_ = false;
    // Time sync (the idea of Slippi's and GGPO's frame advantage): a side that runs ahead of the
    // other predicts on every frame and rolls back all the time. Every 30 polls the average lead
    // over the remote's latest poll is measured; a lead of 1.5 polls or more makes the next few
    // polls wait for the real input (like lockstep) so the other side catches up. With more than
    // two players the lead is measured against the player furthest behind.
    double lead_sum_ = 0;
    unsigned lead_n_ = 0, sync_waits_ = 0, sync_gap_ = 0;
    unsigned settings_warned_ = 0;
    unsigned vi_holds_ = 0; // retrace delays requested by time sync, taken by the VI loop

    void send_packet(uint8_t type);
    void send_keepalive(); // helper thread; touches only the socket and constant fields
    void receive();
    void handle(Peer& peer, const Packet& packet, size_t length);
    void compare_hash(int port, uint32_t frame, uint32_t local, uint32_t remote);
    void update_connected();
    static bool peer_has(const Peer& peer, uint32_t index) {
        const Slot& s = peer.remote[index % kRing];
        return s.valid && s.index == index;
    }
    bool has_remote(uint32_t index) const { // every other player's pad for this poll is in
        for (const Peer& peer : peer_) if (peer.active && !peer_has(peer, index)) return false;
        return true;
    }
    int64_t first_mispredict(Peer& peer);
    uint32_t now_ms() const;
    void log(const std::string& text) { if (config_.log) config_.log(text); }

    Config config_;
    Stats stats_;
    // datagrams held back for config_.test_lag_ms (MELEE_ONLINE_TEST_LAG_MS)
    struct Held { Packet packet; size_t length; ::sockaddr_in from; uint64_t due_ms; };
    std::deque<Held> held_;
    void consume(const Packet& packet, size_t length, const ::sockaddr_in& from);
    int socket_ = -1;
    uint32_t next_poll_ = 0;
    uint32_t latest_local_ = 0;   // highest local poll index stored (scheduled)
    uint32_t latest_hash_frame_ = 0, latest_hash_ = 0;
    uint32_t last_send_ms_ = 0;
    std::thread keepalive_thread_;
    std::atomic_bool keepalive_running_{false};
    Slot local_[kRing];
    HashSlot my_hash_[kRing];
};

} // namespace netplay
