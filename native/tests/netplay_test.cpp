// Two lockstep sessions on the loopback interface (plus three- and four-player meshes in
// lockstep and with rollback prediction): inputs arrive at the scheduled poll on both
// sides, dropped datagrams are covered by the redundancy, hashes detect a desync, and a silent
// peer ends the session instead of hanging the game.
#include "../netplay_session.h"

#include <array>
#include <chrono>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <random>
#include <cstdlib>
#include <thread>
#include <vector>

#define CHECK(cond)                                                                                        \
    do {                                                                                                   \
        if (!(cond)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); std::exit(1); } \
    } while (0)

using netplay::Pad;
using netplay::Session;

static netplay::Config config(int player, uint16_t local, uint16_t peer) {
    netplay::Config c;
    c.local_player = player;
    c.delay = 3;
    c.peer_ip = "127.0.0.1";
    c.local_udp_port = local;
    c.peer_udp_port = peer;
    c.build = 0xC0FFEE;
    c.ready_timeout_ms = 5000;
    c.stall_timeout_ms = 800;
    c.log = [](const std::string& text) { std::fprintf(stderr, "  %s\n", text.c_str()); };
    return c;
}

static Pad pad_for(int player, uint32_t poll) {
    Pad p;
    p.button = static_cast<uint16_t>(0x100 * (player + 1) + (poll & 0xFF));
    p.stick_x = static_cast<int8_t>(poll % 100);
    p.err = 0;
    return p;
}

// Each side runs its polls on its own thread, as two games would; returns the pads it saw.
struct Run {
    std::vector<std::array<Pad, 4>> seen;
    netplay::Stats stats;
    bool ok = true;
};

static Run play(int player, uint16_t local, uint16_t peer, unsigned polls, unsigned hash_every_frame_from, bool diverge_hash) {
    Run run;
    Session session;
    CHECK(session.open(config(player, local, peer)));
    for (unsigned p = 0; p < polls; ++p) {
        std::array<Pad, 4> out{};
        const bool alive = session.poll(pad_for(player, p), out.data());
        run.seen.push_back(out);
        // One logic frame per poll here; the digest differs on one side from a chosen frame on.
        const uint32_t frame = p + 1;
        uint32_t hash = 0x1000 + frame;
        if (diverge_hash && frame >= hash_every_frame_from) hash ^= 0xBAD;
        session.frame_hash(frame, hash);
        if (!alive) { run.ok = false; break; }
    }
    run.stats = session.stats();
    // No BYE here: the other side may still be completing its last polls (a BYE ends its session,
    // which is right in the game and wrong for this comparison). The destructor closes the socket.
    return run;
}


// ---- 3-4 players: ----------------------------------------------------------------
// Four sessions in a full mesh on the loopback interface, one thread each, as four games would run.
static netplay::Config config4(int player, uint16_t base, unsigned rollback, int players = 4) {
    netplay::Config c;
    c.local_player = player;
    c.delay = 3;
    c.players = players;
    for (int port = 0; port < players; ++port)
        if (port != player) c.peers.push_back({port, "127.0.0.1", static_cast<uint16_t>(base + port)});
    c.local_udp_port = static_cast<uint16_t>(base + player);
    c.build = 0xC0FFEE;
    c.ready_timeout_ms = 5000;
    c.stall_timeout_ms = 2000;
    c.rollback_frames = rollback;
    c.log = [](const std::string& text) { std::fprintf(stderr, "  %s\n", text.c_str()); };
    return c;
}

// A pad that changes now and then (held 1-6 polls) so a repeat-the-last-pad guess is sometimes wrong.
static Pad pad4(int player, uint32_t poll) {
    Pad p;
    const uint32_t block = poll / (1 + (player * 2 + 1) % 6);
    p.button = static_cast<uint16_t>(0x100 * (player + 1) + (block & 0xFF));
    p.stick_x = static_cast<int8_t>((block * 7 + player) % 100);
    p.err = 0;
    return p;
}

// Lockstep, or with rollback: polls run on guesses; after each poll the earliest wrong guess is found and
// the polls from there are "re-run" (their pads fetched again), as rollback.cpp does with real frames.
// `final` is what the game ended up simulating for every poll.
struct Run4 {
    std::vector<std::array<Pad, 4>> final;
    netplay::Stats stats;
    bool ok = true;
    unsigned rollbacks = 0;
};

static Run4 play4(int player, uint16_t base, unsigned polls, unsigned rollback, unsigned jitter_us,
                  std::atomic<int>* finished, bool diverge_hash = false, int players = 4) {
    Run4 run;
    Session session;
    CHECK(session.open(config4(player, base, rollback, players)));
    CHECK(session.players() == players);
    CHECK(session.remote_port_mask() == (((1u << players) - 1) & ~(1u << player)));
    std::mt19937 rng(1234 + player);
    run.final.resize(polls);
    for (unsigned p = 0; p < polls; ++p) {
        if (rollback && p == 20) session.set_prediction_allowed(true); // "the match starts"
        std::array<Pad, 4> out{};
        const bool alive = session.poll(pad4(player, p), out.data());
        if (!alive) { run.ok = false; break; }
        run.final[p] = out;
        if (rollback) {
            const int64_t q = session.first_mispredict();
            if (q >= 0 && q <= p) {
                ++run.rollbacks;
                for (uint32_t r = static_cast<uint32_t>(q); r <= p; ++r)
                    for (int port = 0; port < players; ++port)
                        if (port != player) session.remote_pad(port, r, run.final[r][port]);
            }
        }
        const uint32_t frame = p + 1;
        if (!rollback) session.frame_hash(frame, (diverge_hash && player == 2 && frame >= 60) ? 0xBAD : 0x1000 + frame);
        // Uneven pacing per side, so some sides run ahead and must guess.
        if (jitter_us) std::this_thread::sleep_for(std::chrono::microseconds(rng() % jitter_us));
    }
    if (run.ok && rollback) {
        // The end of the "match": every guess is settled before leaving (rollback.cpp waits the same way).
        session.wait_remote(polls - 1);
        for (int64_t q; (q = session.first_mispredict()) >= 0;) {
            ++run.rollbacks;
            for (uint32_t r = static_cast<uint32_t>(q); r < polls; ++r)
                for (int port = 0; port < players; ++port)
                    if (port != player) session.remote_pad(port, r, run.final[r][port]);
        }
        CHECK(!session.any_unconfirmed());
    }
    run.stats = session.stats();
    // Stay reachable until every side is done (no BYE: see play()).
    finished->fetch_add(1);
    while (finished->load() < players) { session.pump(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    return run;
}

static void check_mesh_inputs(const std::array<Run4, 4>& runs, unsigned polls, int players = 4) {
    for (unsigned p = 0; p < polls; ++p) {
        for (int side = 1; side < players; ++side)
            for (int port = 0; port < 4; ++port)
                CHECK(Session::same(runs[0].final[p][port], runs[side].final[p][port]));
        for (int port = players; port < 4; ++port) CHECK(runs[0].final[p][port].err == -1); // nobody plays there
        for (int port = 0; port < players; ++port) {
            const Pad& got = runs[0].final[p][port];
            CHECK(got.err == 0);
            if (p < 3) CHECK(got.button == 0);
            else CHECK(Session::same(got, pad4(port, p - 3)));
        }
    }
}

// time sync: each side paced by a wall-clock deadline like vi_runtime.cpp (late polls catch up),
// honouring the session's VI holds by pushing its deadline back one period.
struct SyncRun { netplay::Stats stats; bool ok = true; unsigned holds = 0; };
static SyncRun play_paced(int player, uint16_t base, unsigned polls, std::chrono::microseconds period,
                          std::chrono::microseconds start_offset, std::atomic<int>* finished, unsigned loss = 0,
                          unsigned lag_ms = 0) {
    SyncRun run;
    Session session;
    netplay::Config c = config4(player, base, 7, 2);
    c.delay = 1;
    c.test_loss_percent = loss;
    c.test_lag_ms = lag_ms;
    CHECK(session.open(c));
    std::this_thread::sleep_for(start_offset);
    auto next = std::chrono::steady_clock::now();
    for (unsigned p = 0; p < polls; ++p) {
        if (p == 20) session.set_prediction_allowed(true);
        std::array<Pad, 4> out{};
        if (!session.poll(pad4(player, p), out.data())) { run.ok = false; break; }
        const int64_t q = session.first_mispredict();
        if (q >= 0 && q <= p)
            for (uint32_t r = static_cast<uint32_t>(q); r <= p; ++r) session.remote_pad(1 - player, r, out[1 - player]);
        next += period;
        if (session.take_vi_hold()) { next += period; ++run.holds; }
        const auto now = std::chrono::steady_clock::now();
        if (now > next + 3 * period) next = now; // forgive long debts, as vi_pacing does
        std::this_thread::sleep_until(next);
    }
    run.stats = session.stats();
    if (run.ok) { // settle before leaving, as play4 does
        for (int i = 0; i < 300 && session.first_mispredict() >= 0; ++i) { session.pump(); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    }
    finished->fetch_add(1);
    while (finished->load() < 2) { session.pump(); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
    return run;
}

int main() {
    // 1. Plain exchange: every poll sees the local pad from delay polls ago and the remote one for
    //    the same poll; the first `delay` polls are neutral on both.
    {
        Run a, b;
        std::thread ta([&] { a = play(0, 40001, 40002, 120, 0, false); });
        std::thread tb([&] { b = play(1, 40002, 40001, 120, 0, false); });
        ta.join(); tb.join();
        CHECK(a.ok && b.ok);
        CHECK(a.seen.size() == 120 && b.seen.size() == 120);
        for (unsigned p = 0; p < 120; ++p) {
            const auto& pa = a.seen[p];
            const auto& pb = b.seen[p];
            // Both sides saw identical four-port input at poll p.
            for (int port = 0; port < 4; ++port) CHECK(std::memcmp(&pa[port], &pb[port], sizeof(Pad)) == 0);
            CHECK(pa[2].err == -1 && pa[3].err == -1);
            if (p < 3) {
                CHECK(pa[0].button == 0 && pa[1].button == 0 && pa[0].err == 0 && pa[1].err == 0);
            } else {
                CHECK(pa[0].button == pad_for(0, p - 3).button);
                CHECK(pa[1].button == pad_for(1, p - 3).button);
                CHECK(pa[1].stick_x == pad_for(1, p - 3).stick_x);
            }
        }
        CHECK(!a.stats.desync && !b.stats.desync);
        CHECK(a.stats.polls == 120 && b.stats.polls == 120);
        std::fprintf(stderr, "exchange ok: a stalls %u (%.1f ms) b stalls %u (%.1f ms) ping %u/%u ms\n", a.stats.stalls,
                     a.stats.stall_ms, b.stats.stalls, b.stats.stall_ms, a.stats.ping_ms, b.stats.ping_ms);
    }
    // 2. Desync detection: side B's digest diverges from frame 50; both sides report frame 50.
    {
        Run a, b;
        std::thread ta([&] { a = play(0, 40003, 40004, 90, 50, false); });
        std::thread tb([&] { b = play(1, 40004, 40003, 90, 50, true); });
        ta.join(); tb.join();
        CHECK(a.ok && b.ok);
        CHECK(a.stats.desync && b.stats.desync);
        CHECK(a.stats.desync_frame == 50 && b.stats.desync_frame == 50);
        CHECK(a.stats.desync_local == 0x1000 + 50 && a.stats.desync_remote == ((0x1000 + 50) ^ 0xBAD));
        std::fprintf(stderr, "desync detection ok at frame %u\n", a.stats.desync_frame);
    }
    // 3. A peer that never shows up: wait_ready gives up and the game continues offline with the
    //    local pad on the local port.
    {
        Session lonely;
        auto c = config(0, 40005, 40006);
        c.ready_timeout_ms = 300;
        CHECK(lonely.open(c));
        Pad out[4];
        CHECK(!lonely.poll(pad_for(0, 0), out));
        CHECK(lonely.stats().lost && !lonely.stats().connected);
        CHECK(out[0].button == pad_for(0, 0).button && out[1].err == -1);
        std::fprintf(stderr, "absent peer ok\n");
    }
    // 4. A peer that vanishes mid-session: the stall times out, the session reports loss and the
    //    remaining polls return the local pad instead of hanging.
    {
        Run a;
        Session b;
        std::thread ta([&] { a = play(0, 40007, 40008, 200, 0, false); });
        CHECK(b.open(config(1, 40008, 40007)));
        for (unsigned p = 0; p < 30; ++p) { Pad out[4]; b.poll(pad_for(1, p), out); }
        b.close(); // silently gone
        ta.join();
        CHECK(!a.ok);
        CHECK(a.stats.lost);
        CHECK(a.seen.size() > 30 && a.seen.size() < 200);
        std::fprintf(stderr, "lost peer ok after %zu polls (worst stall %.0f ms)\n", a.seen.size(), a.stats.worst_stall_ms);
    }
    // 5. A peer that stops polling for longer than the stall timeout but stays alive (a loading
    //    screen): its keepalives keep the session open, and the poll completes when it returns.
    {
        Run a;
        Session b;
        CHECK(b.open(config(1, 40009, 40010)));
        std::thread ta([&] { a = play(0, 40010, 40009, 40, 0, false); });
        for (unsigned p = 0; p < 20; ++p) { Pad out[4]; b.poll(pad_for(1, p), out); }
        std::this_thread::sleep_for(std::chrono::milliseconds(2000)); // 2.5x the stall timeout, no polls
        for (unsigned p = 20; p < 40; ++p) { Pad out[4]; b.poll(pad_for(1, p), out); }
        ta.join();
        CHECK(a.ok);
        CHECK(!a.stats.lost && a.seen.size() == 40);
        CHECK(a.stats.worst_stall_ms > 1500);
        CHECK(a.stats.keepalives >= 4);
        std::fprintf(stderr, "loading peer ok: worst stall %.0f ms, %u keepalives\n", a.stats.worst_stall_ms, a.stats.keepalives);
    }
    // 6. Four players, lockstep: every side sees the same four pads at every poll, each the right
    //    player's pad from `delay` polls ago.
    {
        std::array<Run4, 4> runs;
        std::atomic<int> finished{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { runs[i] = play4(i, 41000, 150, 0, 300, &finished); });
        for (auto& t : threads) t.join();
        for (const auto& r : runs) CHECK(r.ok && !r.stats.desync && r.stats.polls == 150 && r.stats.connected);
        check_mesh_inputs(runs, 150);
        std::fprintf(stderr, "4-player lockstep ok: stalls %u/%u/%u/%u\n", runs[0].stats.stalls, runs[1].stats.stalls,
                     runs[2].stats.stalls, runs[3].stats.stalls);
    }
    // 7. Four players, one digest goes wrong: every other side flags the desync at that frame and names player 3.
    {
        std::array<Run4, 4> runs;
        std::atomic<int> finished{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { runs[i] = play4(i, 41010, 100, 0, 0, &finished, true); });
        for (auto& t : threads) t.join();
        for (int i = 0; i < 4; ++i) {
            CHECK(runs[i].ok && runs[i].stats.desync && runs[i].stats.desync_frame == 60);
            if (i != 2) CHECK(runs[i].stats.desync_player == 2);
        }
        std::fprintf(stderr, "4-player desync detection ok at frame %u\n", runs[0].stats.desync_frame);
    }
    // 8. Four players with rollback (window 6) and uneven pacing: sides run on guesses, roll back when
    //    a guess was wrong, and after settling all four simulated exactly the same, correct pads.
    {
        std::array<Run4, 4> runs;
        std::atomic<int> finished{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i) threads.emplace_back([&, i] { runs[i] = play4(i, 41020, 600, 6, 4000, &finished); });
        for (auto& t : threads) t.join();
        unsigned predicted = 0, mispredicted = 0, rollbacks = 0;
        for (const auto& r : runs) {
            CHECK(r.ok && !r.stats.lost);
            predicted += r.stats.predicted; mispredicted += r.stats.mispredicted; rollbacks += r.rollbacks;
        }
        check_mesh_inputs(runs, 600);
        CHECK(predicted > 0 && mispredicted > 0 && rollbacks > 0);
        std::fprintf(stderr, "4-player rollback ok: predicted %u, mispredicted %u, rollbacks %u, sync waits %u/%u/%u/%u, window full %u/%u/%u/%u\n",
                     predicted, mispredicted, rollbacks, runs[0].stats.sync_waits, runs[1].stats.sync_waits,
                     runs[2].stats.sync_waits, runs[3].stats.sync_waits, runs[0].stats.full_stalls, runs[1].stats.full_stalls,
                     runs[2].stats.full_stalls, runs[3].stats.full_stalls);
    }
    // 9. A 4-player side and a 2-player side never talk: the player count travels in every packet.
    {
        Session four, two;
        auto c4 = config4(0, 41030, 0);
        c4.ready_timeout_ms = 400;
        auto c2 = config(1, 41031, 41030);
        c2.ready_timeout_ms = 400;
        CHECK(four.open(c4));
        CHECK(two.open(c2));
        std::thread t2([&] { Pad out[4]; two.poll(pad_for(1, 0), out); });
        Pad out[4];
        CHECK(!four.poll(pad_for(0, 0), out));
        t2.join();
        CHECK(!four.stats().connected && !two.stats().connected && two.stats().rejected > 0);
        std::fprintf(stderr, "player-count mismatch rejected ok\n");
    }
    // 10. A bad peer list is refused at open (3 others needed for 4 players, no repeats, not ourselves).
    {
        Session s;
        auto c = config4(1, 41040, 0);
        c.peers.pop_back();
        CHECK(!s.open(c));
        c = config4(1, 41040, 0);
        c.peers[0].port = 1;
        CHECK(!s.open(c));
        std::fprintf(stderr, "bad peer lists refused ok\n");
    }
    // 11. Three players (ports 1-3, port 4 empty), lockstep then rollback.
    for (unsigned rollback : {0u, 6u}) {
        std::array<Run4, 4> runs;
        std::atomic<int> finished{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < 3; ++i)
            threads.emplace_back([&, i] { runs[i] = play4(i, rollback ? 41060 : 41050, 400, rollback, rollback ? 4000 : 300, &finished, false, 3); });
        for (auto& t : threads) t.join();
        unsigned predicted = 0, mispredicted = 0;
        for (int i = 0; i < 3; ++i) {
            CHECK(runs[i].ok && !runs[i].stats.lost && !runs[i].stats.desync);
            predicted += runs[i].stats.predicted; mispredicted += runs[i].stats.mispredicted;
        }
        check_mesh_inputs(runs, 400, 3);
        if (rollback) CHECK(predicted > 0 && mispredicted > 0);
        std::fprintf(stderr, "3-player %s ok: predicted %u, mispredicted %u\n", rollback ? "rollback" : "lockstep", predicted, mispredicted);
    }
    // 12. A late player: player 4 starts 2 s after the others. Nobody's first poll may
    //     complete before every player is connected, so no game gets ahead into the menus without it.
    {
        std::array<Run4, 4> runs;
        std::atomic<int> finished{0};
        std::atomic<long long> first_done_ms[4] = {};
        const auto t0 = std::chrono::steady_clock::now();
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i)
            threads.emplace_back([&, i] {
                if (i == 3) std::this_thread::sleep_for(std::chrono::milliseconds(2000));
                runs[i] = play4(i, 41070, 120, 0, 300, &finished);
                first_done_ms[i] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            });
        for (auto& t : threads) t.join();
        for (const auto& r : runs) CHECK(r.ok && r.stats.connected && !r.stats.desync && r.stats.polls == 120);
        check_mesh_inputs(runs, 120);
        for (int i = 0; i < 3; ++i) CHECK(first_done_ms[i] >= 2000); // the early three waited for the late one
        std::fprintf(stderr, "late 4th player ok: early sides finished at %lld/%lld/%lld ms\n", (long long) first_done_ms[0],
                     (long long) first_done_ms[1], (long long) first_done_ms[2]);
    }
    // 13. Time sync. Same clocks, sides started half a frame apart: the phase between the clocks
    //     must not cause holds (an older one-sided lead counted it). Then side 0 runs 3% fast: only
    //     side 0 holds, and enough to keep pace.
    {
        SyncRun a, b;
        std::atomic<int> finished{0};
        std::thread ta([&] { a = play_paced(0, 41090, 600, std::chrono::microseconds(16667), std::chrono::microseconds(0), &finished); });
        std::thread tb([&] { b = play_paced(1, 41090, 600, std::chrono::microseconds(16667), std::chrono::microseconds(8000), &finished); });
        ta.join(); tb.join();
        CHECK(a.ok && b.ok && !a.stats.desync && !b.stats.desync);
        std::fprintf(stderr, "time sync equal clocks: holds %u/%u adv %.2f/%.2f\n", a.holds, b.holds, a.stats.frame_advantage, b.stats.frame_advantage);
        CHECK(a.holds + b.holds <= 2);
    }
    {
        SyncRun a, b;
        std::atomic<int> finished{0};
        std::thread ta([&] { a = play_paced(0, 41095, 900, std::chrono::microseconds(16167), std::chrono::microseconds(0), &finished); });
        std::thread tb([&] { b = play_paced(1, 41095, 900, std::chrono::microseconds(16667), std::chrono::microseconds(0), &finished); });
        ta.join(); tb.join();
        CHECK(a.ok && b.ok && !a.stats.desync && !b.stats.desync);
        std::fprintf(stderr, "time sync fast side: holds %u/%u adv %.2f/%.2f full %u/%u\n", a.holds, b.holds, a.stats.frame_advantage,
                     b.stats.frame_advantage, a.stats.full_stalls, b.stats.full_stalls);
        CHECK(a.holds >= 10 && b.holds <= 2); // 3% of 880 polls = ~26 frames to give back
    }
    // 14. 75% loss while one side runs ahead. A pad lost behind the 8-pad redundancy used to
    //     never be sent again: both sides then waited on each other forever. Must finish.
    {
        SyncRun a, b;
        std::atomic<int> finished{0};
        std::thread ta([&] { a = play_paced(0, 41100, 900, std::chrono::microseconds(15500), std::chrono::microseconds(0), &finished, 75); });
        std::thread tb([&] { b = play_paced(1, 41100, 900, std::chrono::microseconds(16667), std::chrono::microseconds(0), &finished, 75); });
        ta.join(); tb.join();
        std::fprintf(stderr, "loss 75%%: ok %d/%d lost %d/%d stalls %u/%u worst %.0f/%.0f ms\n", a.ok, b.ok, a.stats.lost, b.stats.lost,
                     a.stats.stalls, b.stats.stalls, a.stats.worst_stall_ms, b.stats.worst_stall_ms);
        CHECK(a.ok && b.ok && !a.stats.desync && !b.stats.desync);
    }
    // 15. Added latency (MELEE_ONLINE_TEST_LAG_MS): +60 ms on every received packet on both sides (~120 ms added round trip).
    //     Must stay in sync with delay 1 + rollback, ping must show the added latency, and guesses get
    //     corrected by rollback instead of stalling.
    {
        SyncRun a, b;
        std::atomic<int> finished{0};
        std::thread ta([&] { a = play_paced(0, 41105, 600, std::chrono::microseconds(16667), std::chrono::microseconds(0), &finished, 0, 60); });
        std::thread tb([&] { b = play_paced(1, 41105, 600, std::chrono::microseconds(16667), std::chrono::microseconds(0), &finished, 0, 60); });
        ta.join(); tb.join();
        std::fprintf(stderr, "lag 60+60 ms: ok %d/%d ping %u/%u ms predicted %u/%u stalls %u/%u\n", a.ok, b.ok, a.stats.ping_ms,
                     b.stats.ping_ms, a.stats.predicted, b.stats.predicted, a.stats.stalls, b.stats.stalls);
        CHECK(a.ok && b.ok && !a.stats.desync && !b.stats.desync);
        CHECK(a.stats.ping_ms >= 100 && b.stats.ping_ms >= 100);
        CHECK(a.stats.predicted > 100 && b.stats.predicted > 100);
    }
    // 16. A peer that quits (exit hotkey / Start+Select) says bye, so the other side ends the
    //     session at once instead of freezing for the whole stall timeout.
    {
        Session a, b;
        auto ca = config(0, 41110, 41111);
        ca.stall_timeout_ms = 30000;
        CHECK(a.open(ca));
        CHECK(b.open(config(1, 41111, 41110)));
        std::thread tb([&] { for (unsigned p = 0; p < 30; ++p) { Pad out[4]; b.poll(pad_for(1, p), out); } });
        for (unsigned p = 0; p < 30; ++p) { Pad out[4]; a.poll(pad_for(0, p), out); }
        tb.join();
        b.send_bye_on_exit();
        const auto t0 = std::chrono::steady_clock::now();
        bool alive = true;
        for (unsigned p = 30; p < 200 && alive; ++p) { Pad out[4]; alive = a.poll(pad_for(0, p), out); }
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "bye on exit: lost %d after %.0f ms\n", a.stats().lost, ms);
        CHECK(!alive && a.stats().lost);
        CHECK(ms < 2000);
        b.close();
    }
    std::fprintf(stderr, "netplay_test: all ok\n");
    return 0;
}
