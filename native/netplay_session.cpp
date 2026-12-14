#include "netplay_session.h"
#include <algorithm>
#include <cstdio>

#include <arpa/inet.h>
#include <chrono>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace netplay {
namespace {
using Clock = std::chrono::steady_clock;
const auto kEpoch = Clock::now();
} // namespace

Session::~Session() { close(); }

uint32_t Session::now_ms() const {
    return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - kEpoch).count()) + 1;
}

bool Session::open(const Config& config) {
    close();
    config_ = config;
    stats_ = {};
    next_poll_ = 0;
    latest_local_ = 0;
    latest_hash_frame_ = latest_hash_ = 0;
    prediction_allowed_ = false;
    lead_sum_ = 0;
    lead_n_ = sync_waits_ = sync_gap_ = 0;
    vi_holds_ = 0;
    for (auto& s : local_) s = {};
    for (auto& h : my_hash_) h = {};
    for (Peer& peer : peer_) {
        delete peer.addr;
        peer = Peer{};
    }
    remote_mask_ = 0;
    if (config_.delay + kRedundancy + 8 >= kRing) {
        log("netplay: input delay too large");
        return false;
    }
    // 3-4 players: the other players. Two players without a peer list = the original session.
    players_ = config_.players < 2 ? 2 : config_.players;
    std::vector<PeerConfig> peers = config_.peers;
    if (peers.empty() && players_ == 2)
        peers.push_back({config_.local_player == 0 ? 1 : 0, config_.peer_ip, config_.peer_udp_port});
    if (players_ > kMaxPlayers || config_.local_player < 0 || config_.local_player >= kMaxPlayers ||
        static_cast<int>(peers.size()) != players_ - 1) {
        log("netplay: " + std::to_string(players_) + " players need " + std::to_string(players_ - 1) +
            " other players, got " + std::to_string(peers.size()));
        return false;
    }
    wire_players_ = players_ > 2 ? static_cast<uint8_t>(players_) : 0;
    // Polls 0..delay-1 have no sampled input behind them: both sides apply (and send) neutral pads,
    // so the peer's first polls can complete without waiting for inputs that will never exist.
    for (uint32_t i = 0; i < config_.delay; ++i) local_[i % kRing] = {i, true, Pad{}};
    if (config_.delay > 0) latest_local_ = config_.delay - 1;
    socket_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (socket_ < 0) {
        log(std::string("netplay: socket: ") + strerror(errno));
        return false;
    }
    int one = 1;
    setsockopt(socket_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(config_.local_udp_port);
    if (bind(socket_, reinterpret_cast<sockaddr*>(&local), sizeof local) < 0) {
        log(std::string("netplay: bind ") + std::to_string(config_.local_udp_port) + ": " + strerror(errno));
        close();
        return false;
    }
    fcntl(socket_, F_SETFL, fcntl(socket_, F_GETFL) | O_NONBLOCK);
    std::string peer_text;
    for (const PeerConfig& pc : peers) {
        if (pc.port < 0 || pc.port >= kMaxPlayers || pc.port == config_.local_player || peer_[pc.port].active) {
            log("netplay: bad or repeated player port " + std::to_string(pc.port + 1) + " in the peer list");
            close();
            return false;
        }
        Peer& peer = peer_[pc.port];
        peer.addr = new sockaddr_in{};
        peer.addr->sin_family = AF_INET;
        peer.addr->sin_port = htons(pc.udp_port);
        if (inet_pton(AF_INET, pc.ip.c_str(), &peer.addr->sin_addr) != 1) {
            log("netplay: bad peer address " + pc.ip);
            close();
            return false;
        }
        peer.active = true;
        peer.port = pc.port;
        peer.ip = pc.ip;
        remote_mask_ |= 1u << pc.port;
        if (!peer_text.empty()) peer_text += ", ";
        if (players_ > 2) peer_text += "P" + std::to_string(pc.port + 1) + "=";
        peer_text += pc.ip + ":" + std::to_string(pc.udp_port);
    }
    first_remote_ = peers.front().port;
    for (int port = 0; port < kMaxPlayers; ++port)
        if (peer_[port].active) { first_remote_ = port; break; }
    if (players_ == 2)
        log("netplay: player " + std::to_string(config_.local_player + 1) + ", delay " + std::to_string(config_.delay) +
            ", peer " + peer_text + ", local port " + std::to_string(config_.local_udp_port));
    else
        log("netplay: " + std::to_string(players_) + " players, this is player " + std::to_string(config_.local_player + 1) +
            ", delay " + std::to_string(config_.delay) + ", peers " + peer_text + ", local port " +
            std::to_string(config_.local_udp_port));
    keepalive_running_ = true;
    keepalive_thread_ = std::thread([this] {
        while (keepalive_running_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (keepalive_running_) send_keepalive();
        }
    });
    return true;
}

void Session::close() {
    keepalive_running_ = false;
    if (keepalive_thread_.joinable()) keepalive_thread_.join();
    if (socket_ >= 0) ::close(socket_);
    socket_ = -1;
    for (Peer& peer : peer_) {
        delete peer.addr;
        peer.addr = nullptr;
        peer.active = false;
    }
}

// Leaving by the exit hotkey (SIGTERM) or Start+Select (_exit) used to send nothing, so the other
// player froze until the stall timeout before "connection lost". Built like a
// keepalive (header only), type kBye; only sendto and clock_gettime, both async-signal-safe.
void Session::send_bye_on_exit() const {
    if (socket_ < 0) return;
    Packet packet{};
    packet.magic = kMagic;
    packet.version = kProtocolVersion;
    packet.type = kBye;
    packet.lead_q4 = kNoLead;
    packet.player = static_cast<uint8_t>(config_.local_player);
    packet.delay = static_cast<uint8_t>(config_.delay);
    packet.reserved[0] = wire_players_;
    packet.reserved[1] = static_cast<uint8_t>(config_.settings & 0xFF);
    packet.reserved[2] = static_cast<uint8_t>(config_.settings >> 8);
    packet.build = config_.build;
    packet.send_ms = now_ms();
    for (int i = 0; i < 3; ++i)
        for (const Peer& peer : peer_)
            if (peer.active && peer.addr)
                sendto(socket_, &packet, offsetof(Packet, pads), 0, reinterpret_cast<sockaddr*>(peer.addr), sizeof *peer.addr);
}

void Session::send_keepalive() {
    if (socket_ < 0) return;
    Packet packet{};
    packet.magic = kMagic;
    packet.version = kProtocolVersion;
    packet.type = kKeepalive;
    packet.lead_q4 = kNoLead;
    packet.player = static_cast<uint8_t>(config_.local_player);
    packet.delay = static_cast<uint8_t>(config_.delay);
    packet.reserved[0] = wire_players_;
    packet.reserved[1] = static_cast<uint8_t>(config_.settings & 0xFF);
    packet.reserved[2] = static_cast<uint8_t>(config_.settings >> 8);
    packet.build = config_.build;
    packet.send_ms = now_ms();
    for (const Peer& peer : peer_)
        if (peer.active && peer.addr)
            sendto(socket_, &packet, offsetof(Packet, pads), 0, reinterpret_cast<sockaddr*>(peer.addr), sizeof *peer.addr);
}

void Session::send_packet(uint8_t type) {
    if (socket_ < 0) return;
    Packet packet{};
    packet.magic = kMagic;
    packet.version = kProtocolVersion;
    packet.type = type;
    packet.player = static_cast<uint8_t>(config_.local_player);
    packet.delay = static_cast<uint8_t>(config_.delay);
    packet.reserved[0] = wire_players_;
    packet.reserved[1] = static_cast<uint8_t>(config_.settings & 0xFF);
    packet.reserved[2] = static_cast<uint8_t>(config_.settings >> 8);
    packet.build = config_.build;
    packet.hash_frame = latest_hash_frame_;
    packet.hash = latest_hash_;
    packet.send_ms = now_ms();
    const bool have_inputs = type == kInput && (latest_local_ != 0 || local_[0].valid);
    // Full mesh: the same inputs go to every other player; ack and echo are that player's own.
    for (Peer& peer : peer_) {
        if (!peer.active || !peer.addr) continue;
        unsigned count = 0;
        if (have_inputs) {
            // The last kRedundancy scheduled polls, oldest first, ending at latest_local_ ...
            uint32_t first = latest_local_ + 1 >= kRedundancy ? latest_local_ + 1 - kRedundancy : 0;
            uint32_t last = latest_local_;
            // ... unless this peer still lacks an older one (its ack is behind that window):
            // then the kRedundancy polls after its ack. Before, a pad lost while one side ran up to
            // the rollback window ahead was never sent again, and both sides waited on each other
            // forever with packets still flowing (seen in a pair test: ack stuck at 7084, polls 7112).
            if (peer.acked + 1 < first && latest_local_ - peer.acked < kRing - 8) {
                first = peer.acked; // (its ack itself too: 0 also means "nothing yet")
                last = first + kRedundancy - 1;
            }
            uint32_t sent_last = first;
            for (uint32_t i = first; i <= last && count < kRedundancy; ++i) {
                const Slot& s = local_[i % kRing];
                if (!s.valid || s.index != i) break; // contiguous only: pads[i] maps to last_index - ...
                packet.pads[count++] = s.pad;
                sent_last = i;
            }
            packet.last_index = count ? sent_last : latest_local_;
        }
        packet.count = static_cast<uint8_t>(count);
        const size_t length = offsetof(Packet, pads) + count * sizeof(Pad);
        packet.ack = peer.any_remote ? peer.remote_ack : 0;
        packet.echo_ms = peer.last_send_ms;
        packet.lead_q4 = peer.my_lead_q4;
        if (config_.test_loss_percent) {
            // Deterministic pseudo-random drop so a test run is repeatable; keepalives are not dropped.
            static uint32_t x = 0x9E3779B9u;
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            if (x % 100 < config_.test_loss_percent) { ++stats_.sent; continue; }
        }
        if (sendto(socket_, &packet, length, 0, reinterpret_cast<sockaddr*>(peer.addr), sizeof *peer.addr) >= 0) ++stats_.sent;
        last_send_ms_ = packet.send_ms;
    }
}

void Session::receive() {
    if (socket_ < 0) return;
    const auto now_ms = [] {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    for (;;) {
        Packet packet{};
        sockaddr_in from{};
        socklen_t from_length = sizeof from;
        const ssize_t length = recvfrom(socket_, &packet, sizeof packet, 0, reinterpret_cast<sockaddr*>(&from), &from_length);
        if (length < 0) break;
        if (config_.test_lag_ms) { // added latency for demos and tests
            held_.push_back({packet, static_cast<size_t>(length), from, now_ms() + config_.test_lag_ms});
            continue;
        }
        consume(packet, static_cast<size_t>(length), from);
    }
    if (!held_.empty()) {
        const uint64_t now = now_ms();
        while (!held_.empty() && held_.front().due_ms <= now) {
            const Held h = held_.front();
            held_.pop_front();
            consume(h.packet, h.length, h.from);
        }
    }
}

void Session::consume(const Packet& packet_in, size_t length, const ::sockaddr_in& from) {
    const Packet& packet = packet_in;
    if (static_cast<size_t>(length) < offsetof(Packet, pads) || packet.magic != kMagic) { ++stats_.rejected; return; }
    // Two players: the one peer. More: the sender's own port, which must come from that player's address.
    Peer* peer = nullptr;
    if (players_ == 2) peer = &peer_[first_remote_];
    else if (packet.player < kMaxPlayers) peer = &peer_[packet.player];
    if (!peer || !peer->active || !peer->addr || from.sin_addr.s_addr != peer->addr->sin_addr.s_addr) { ++stats_.rejected; return; }
    if (packet.version != kProtocolVersion || packet.build != config_.build || packet.reserved[0] != wire_players_) {
        if (!stats_.connected) {
            if (packet.reserved[0] != wire_players_ && packet.version == kProtocolVersion && packet.build == config_.build)
                log("netplay: a peer expects a different number of players; every device needs the same player count");
            else
                log("netplay: peer runs a different build; both devices need the same release");
        }
        ++stats_.rejected;
        return;
    }
    {
        // same build but different settings (a stage cut, prewarm, items...) desyncs later
        // with no other sign; say so once per player as soon as their first packet arrives.
        const uint16_t theirs = static_cast<uint16_t>(packet.reserved[1] | (packet.reserved[2] << 8));
        const unsigned who = packet.player < kMaxPlayers ? packet.player : 0;
        if (theirs && config_.settings && theirs != config_.settings && !(settings_warned_ & (1u << who))) {
            settings_warned_ |= 1u << who;
            char line[160];
            std::snprintf(line, sizeof line, "netplay: WARNING settings differ from player %u (ours %04x, theirs %04x): "
                          "the match may desync; compare the [netplay] settings lines", who + 1, config_.settings, theirs);
            log(line);
        }
    }
    if (packet.player == config_.local_player) { ++stats_.rejected; return; } // our own echo or a misconfigured peer
    // Adopt the peer's source port: a NAT or an ephemeral bind on the other side moves it.
    peer->addr->sin_port = from.sin_port;
    handle(*peer, packet, static_cast<size_t>(length));
}

void Session::update_connected() {
    bool all = true;
    for (const Peer& peer : peer_) if (peer.active && !peer.connected) all = false;
    stats_.connected = all;
}

void Session::handle(Peer& peer, const Packet& packet, size_t length) {
    ++stats_.received;
    peer.last_receive_ms = now_ms();
    if (!peer.connected) {
        peer.connected = true;
        update_connected();
        log("netplay: peer connected (player " + std::to_string(packet.player + 1) + ")");
    }
    if (packet.type == kKeepalive) {
        ++stats_.keepalives;
        return;
    }
    peer.last_send_ms = packet.send_ms;
    if (packet.type == kInput && packet.lead_q4 != kNoLead) peer.their_lead_q4 = packet.lead_q4;
    if (packet.echo_ms != 0) {
        const uint32_t now = now_ms();
        if (now >= packet.echo_ms) {
            stats_.peer_ping_ms[peer.port] = now - packet.echo_ms;
            unsigned worst = 0;
            for (const Peer& other : peer_) if (other.active && stats_.peer_ping_ms[other.port] > worst) worst = stats_.peer_ping_ms[other.port];
            stats_.ping_ms = worst; // the slowest link sets the pace
        }
    }
    if (packet.type == kBye) {
        log(players_ == 2 ? std::string("netplay: peer left the session")
                          : "netplay: player " + std::to_string(peer.port + 1) + " left the session");
        stats_.lost = true;
        return;
    }
    if (packet.ack > peer.acked) {
        peer.acked = packet.ack;
        uint32_t lowest = UINT32_MAX;
        for (const Peer& other : peer_) if (other.active && other.acked < lowest) lowest = other.acked;
        if (lowest != UINT32_MAX && lowest > stats_.remote_ack) stats_.remote_ack = lowest;
    }
    if (packet.type == kInput && packet.count > 0 && packet.count <= kRedundancy &&
        length >= offsetof(Packet, pads) + packet.count * sizeof(Pad)) {
        for (unsigned i = 0; i < packet.count; ++i) {
            const uint32_t index = packet.last_index - (packet.count - 1 - i);
            if (packet.last_index + 1 < packet.count) continue; // underflow guard
            // Only inputs we still need and that fit the ring (the peer cannot run further ahead
            // than the ring allows because it waits for our inputs too).
            if (peer.any_remote && index <= peer.remote_ack) continue;
            if (index >= next_poll_ + kRing / 2) { ++stats_.rejected; continue; }
            if (index > peer.remote_latest) peer.remote_latest = index;
            Slot& s = peer.remote[index % kRing];
            s.index = index;
            s.pad = packet.pads[i];
            s.valid = true;
        }
        // Advance the contiguous mark.
        while (peer_has(peer, peer.any_remote ? peer.remote_ack + 1 : 0)) {
            peer.remote_ack = peer.any_remote ? peer.remote_ack + 1 : 0;
            peer.any_remote = true;
        }
    }
    if (packet.hash_frame != 0) {
        stats_.last_remote_hash_frame = packet.hash_frame;
        const HashSlot& mine = my_hash_[packet.hash_frame % kRing];
        if (mine.valid && mine.frame == packet.hash_frame) {
            compare_hash(peer.port, packet.hash_frame, mine.hash, packet.hash);
        } else if (packet.hash_frame >= latest_hash_frame_) {
            HashSlot& pending = peer.hash[packet.hash_frame % kRing];
            pending = {packet.hash_frame, true, packet.hash};
        }
    }
}

void Session::compare_hash(int port, uint32_t frame, uint32_t local, uint32_t remote) {
    if (local == remote || stats_.desync) return;
    stats_.desync = true;
    stats_.desync_frame = frame;
    stats_.desync_local = local;
    stats_.desync_remote = remote;
    stats_.desync_player = port;
    char text[160];
    if (players_ == 2)
        snprintf(text, sizeof text, "netplay: DESYNC at frame %u: local %08x remote %08x", frame, local, remote);
    else
        snprintf(text, sizeof text, "netplay: DESYNC at frame %u: local %08x player %d %08x", frame, local, port + 1, remote);
    log(text);
}

void Session::frame_hash(uint32_t frame, uint32_t hash) {
    if (frame == 0) return;
    my_hash_[frame % kRing] = {frame, true, hash};
    latest_hash_frame_ = frame;
    latest_hash_ = hash;
    for (Peer& peer : peer_) {
        if (!peer.active) continue;
        HashSlot& pending = peer.hash[frame % kRing];
        if (pending.valid && pending.frame == frame) {
            compare_hash(peer.port, frame, hash, pending.hash);
            pending.valid = false;
        }
    }
}

bool Session::wait_ready() {
    if (socket_ < 0) return false;
    const auto start = Clock::now();
    uint32_t last_ready_ms = 0;
    log(players_ == 2 ? "netplay: waiting for the other player..." : "netplay: waiting for the other players...");
    while (!stats_.connected) {
        receive();
        if (stats_.connected) break;
        const uint32_t now = now_ms();
        if (now - last_ready_ms >= 100) { send_packet(kReady); last_ready_ms = now; }
        if (std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count() >
            static_cast<long>(config_.ready_timeout_ms)) {
            if (players_ == 2) {
                log("netplay: nobody connected in time");
            } else {
                std::string missing;
                for (const Peer& peer : peer_)
                    if (peer.active && !peer.connected) missing += " P" + std::to_string(peer.port + 1) + " (" + peer.ip + ")";
                log("netplay: not every player connected in time; missing" + missing);
            }
            stats_.lost = true;
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    // Let the peer learn we are here too, so its own wait ends quickly.
    send_packet(kReady);
    return true;
}

bool Session::poll(const Pad& local, Pad out[4]) {
    for (int i = 0; i < 4; ++i) { out[i] = Pad{}; out[i].err = -1; }
    if (socket_ < 0 || stats_.lost) {
        out[config_.local_player] = local;
        return false;
    }
    if (!stats_.connected && !wait_ready()) {
        out[config_.local_player] = local;
        return false;
    }
    const uint32_t p = next_poll_++;
    ++stats_.polls;
    const uint32_t scheduled = p + config_.delay;
    local_[scheduled % kRing] = {scheduled, true, local};
    latest_local_ = scheduled;
    send_packet(kInput);

    Pad mine{};
    if (p >= config_.delay) {
        const Slot& s = local_[p % kRing];
        if (s.valid && s.index == p) mine = s.pad;
    }
    // Rollback: inside the window, don't wait; hand the game a prediction now and let
    // the runtime roll back if the real pad differs (rollback.cpp patches the pad at the frame that
    // consumes this poll, with whatever is known by then).
    if (config_.rollback_frames > 0 && prediction_allowed_) {
        receive();
        // Time sync: our lead = our poll minus the remote's current poll (its newest scheduled
        // index minus its delay); with more players, the one furthest behind.
        uint32_t behind = UINT32_MAX;
        for (const Peer& peer : peer_) if (peer.active && peer.remote_latest < behind) behind = peer.remote_latest;
        if (behind == UINT32_MAX) behind = 0;
        const double lead = double(p) - (double(behind) - double(config_.delay));
        lead_sum_ += lead; ++lead_n_;
        // also the lead over each peer on its own, for the frame-advantage exchange.
        for (Peer& peer : peer_)
            if (peer.active) peer.lead_sum += double(p) - (double(peer.remote_latest) - double(config_.delay));
        if (lead_n_ == 30) {
            const double avg = lead_sum_ / lead_n_;
            if (config_.time_sync == 0) {
                // one-sided. Our measured lead also holds the one-way latency and the phase
                // between the two frame clocks, so on Wi-Fi BOTH sides often see 1.5+ and take turns
                // holding (about 116 holds per 3 minutes in testing).
                if (avg >= 1.5) sync_waits_ = static_cast<unsigned>(avg / 2 + 0.5);
            } else {
                // GGPO/Slippi frame advantage. Each side sends its own lead over the other;
                // latency and phase appear in both and cancel in the difference, so only a real
                // drift between the two clocks makes a side hold. Hold for half the difference.
                double adv = 0;
                for (Peer& peer : peer_) {
                    if (!peer.active) continue;
                    const double mine = peer.lead_sum / lead_n_;
                    peer.my_lead_q4 = static_cast<int16_t>(std::max(-2000.0, std::min(2000.0, mine * 16)));
                    if (peer.their_lead_q4 != kNoLead) adv = std::max(adv, (mine - peer.their_lead_q4 / 16.0) / 2);
                }
                if (adv >= 1.0) sync_waits_ = static_cast<unsigned>(adv + 0.5);
                stats_.frame_advantage = adv;
            }
            for (Peer& peer : peer_) peer.lead_sum = 0;
            lead_sum_ = 0; lead_n_ = 0;
        }
    }
    // give the lead back one frame at a time, at most one wait every 8 polls, so it shows as
    // single repeated frames spread out instead of a 2-3 frame hitch.
    if (sync_gap_ > 0) --sync_gap_;
    if (config_.rollback_frames > 0 && prediction_allowed_ && sync_waits_ > 0 && sync_gap_ == 0) {
        --sync_waits_;
        sync_gap_ = 8;
        ++stats_.sync_waits;
        if (config_.time_sync != 0) {
            // sleeping here did not shift anything: the VI clock (vi_runtime.cpp) is a wall-clock
            // deadline, so the next wait came in late and catch-up delivered two polls, undoing the hold
            // (one dropped presented frame, same lead, hold again). Ask the VI loop to push its next
            // retrace back one period instead; this poll runs on with predictions as usual.
            ++vi_holds_;
        } else {
        // Hold exactly one frame (it used to fall through to the lockstep wait for this poll's remote
        // pad, which lasts as long as the lead plus the network jitter: a multi-frame hitch).
        std::this_thread::sleep_for(std::chrono::microseconds(16667));
        receive();
        }
    }
    if (config_.rollback_frames > 0 && prediction_allowed_ && !has_remote(p)) {
        // Every player whose pad is missing must still be inside the window.
        bool fits = true;
        for (const Peer& peer : peer_) {
            if (!peer.active || peer_has(peer, p)) continue;
            const uint32_t confirmed_next = peer.any_remote ? peer.remote_ack + 1 : 0;
            if (p - confirmed_next >= config_.rollback_frames) fits = false;
        }
        if (!has_remote(p) && fits) {
            out[config_.local_player] = mine;
            for (Peer& peer : peer_) {
                if (!peer.active) continue;
                Pad pad;
                remote_pad(peer.port, p, pad); // the real pad where it is in, else a remembered guess
                out[peer.port] = pad;
            }
            return true;
        }
        if (!has_remote(p)) ++stats_.full_stalls;
    }
    const auto wait_start = Clock::now();
    bool waited = false;
    uint32_t last_resend = now_ms();
    // with rollback on, the pad for this poll is not enough: every player's confirmed pads
    // must also reach back inside the window, or a lost older pad stays a guess that can no longer be
    // rolled back (its snapshot is gone) while this side runs on in "lockstep" on later pads.
    auto ready = [&]() {
        if (!has_remote(p)) return false;
        if (config_.rollback_frames == 0 || !prediction_allowed_) return true;
        for (const Peer& peer : peer_) {
            if (!peer.active) continue;
            const uint32_t confirmed_next = peer.any_remote ? peer.remote_ack + 1 : 0;
            if (confirmed_next <= p && p - confirmed_next >= config_.rollback_frames) return false;
        }
        return true;
    };
    while (!ready()) {
        receive();
        if (ready() || stats_.lost) break;
        waited = true;
        const uint32_t now = now_ms();
        if (now - last_resend >= 30) { send_packet(kInput); last_resend = now; }
        // A peer in a loading screen sends no inputs for a long time but keeps sending keepalives;
        // only silence ends the session (from any player we are still waiting for).
        const uint32_t waited_ms = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - wait_start).count());
        if (waited_ms > config_.stall_timeout_ms) {
            for (const Peer& peer : peer_) {
                if (!peer.active || peer_has(peer, p) || now - peer.last_receive_ms <= config_.stall_timeout_ms) continue;
                if (players_ == 2)
                    log("netplay: connection lost (nothing from the other player for " +
                        std::to_string(now - peer.last_receive_ms) + " ms)");
                else
                    log("netplay: connection lost (nothing from player " + std::to_string(peer.port + 1) + " for " +
                        std::to_string(now - peer.last_receive_ms) + " ms)");
                stats_.lost = true;
                break;
            }
            if (stats_.lost) break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    if (waited) {
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - wait_start).count();
        if (ms > 2.0) { ++stats_.stalls; stats_.stall_ms += ms; if (ms > stats_.worst_stall_ms) stats_.worst_stall_ms = ms; }
    }
    out[config_.local_player] = mine;
    for (const Peer& peer : peer_) {
        if (!peer.active) continue;
        if (peer_has(peer, p)) out[peer.port] = peer.remote[p % kRing].pad;
        else if (stats_.lost) { out[peer.port] = Pad{}; out[peer.port].err = -1; }
    }
    return !stats_.lost;
}

bool Session::remote_pad(int port, uint32_t p, Pad& pad) {
    pad = Pad{};
    if (port < 0 || port >= kMaxPlayers || !peer_[port].active) return false;
    Peer& peer = peer_[port];
    if (peer_has(peer, p)) {
        pad = peer.remote[p % kRing].pad;
        Slot& done = peer.predicted[p % kRing];
        if (done.valid && done.index == p) done.valid = false; // the real pad replaces the guess
        return true;
    }
    // Prediction: repeat the newest real pad we have (the remote player usually holds inputs).
    if (peer.any_remote) pad = peer.remote[peer.remote_ack % kRing].pad;
    Slot& g = peer.predicted[p % kRing];
    if (!(g.valid && g.index == p)) ++stats_.predicted;
    g = {p, true, pad};
    if (peer.pred_lo == peer.pred_hi) peer.pred_lo = p;
    if (p < peer.pred_lo) peer.pred_lo = p;
    if (p + 1 > peer.pred_hi) peer.pred_hi = p + 1;
    return false;
}

int64_t Session::first_mispredict(Peer& peer) {
    while (peer.pred_lo < peer.pred_hi) {
        Slot& g = peer.predicted[peer.pred_lo % kRing];
        if (!(g.valid && g.index == peer.pred_lo)) { ++peer.pred_lo; continue; } // never predicted
        if (!peer_has(peer, peer.pred_lo)) return -1;                            // not known yet
        if (!same(g.pad, peer.remote[peer.pred_lo % kRing].pad)) {
            ++stats_.mispredicted;
            ++stats_.peer_mispredicted[peer.port];
            return peer.pred_lo;
        }
        g.valid = false; // the guess was right
        ++peer.pred_lo;
    }
    return -1;
}

int64_t Session::first_mispredict() {
    receive();
    // The earliest wrong guess over every other player: one rollback re-runs from there with all the
    // real pads known by then, which also fixes later wrong guesses of the other players.
    int64_t first = -1;
    for (Peer& peer : peer_) {
        if (!peer.active) continue;
        const int64_t q = first_mispredict(peer);
        if (q >= 0 && (first < 0 || q < first)) first = q;
    }
    return first;
}

bool Session::any_unconfirmed() const {
    for (const Peer& peer : peer_) if (peer.active && peer.pred_lo < peer.pred_hi) return true;
    return false;
}

void Session::wait_remote(uint32_t p) {
    const auto start = Clock::now();
    uint32_t last_resend = now_ms();
    while (!has_remote(p) && !stats_.lost) {
        receive();
        if (has_remote(p)) break;
        const uint32_t now = now_ms();
        if (now - last_resend >= 30) { send_packet(kInput); last_resend = now; }
        const uint32_t waited_ms = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
        if (waited_ms > config_.stall_timeout_ms) {
            for (const Peer& peer : peer_) {
                if (!peer.active || peer_has(peer, p) || now - peer.last_receive_ms <= config_.stall_timeout_ms) continue;
                log("netplay: connection lost while confirming predicted inputs");
                stats_.lost = true;
                break;
            }
            if (stats_.lost) break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
}

void Session::send_bye() {
    if (socket_ < 0) return;
    for (int i = 0; i < 3; ++i) send_packet(kBye);
}

} // namespace netplay
