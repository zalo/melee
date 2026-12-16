#include "os_runtime.h"
#include "vi_pacing.h"
#include "include/melee_netplay.h"
#include "include/melee_settings.h"
#include <aurora/aurora.h>
#include <aurora/event.h>
#include <dolphin/vi.h>
#include <dolphin/os.h>
#include <dolphin/pad.h>
#include <imgui.h>
#include <chrono>
#include <thread>
#include <cstdlib>
#include <cfloat>
#include <cstdio>
#include <unistd.h>
#include <vector>
#include <algorithm>

uint64_t last_drain_ns, last_fifo_ns, last_render_ns, last_pipe_ns, last_pipe_count;
extern "C" void MeleeNativeQuit(void);
extern "C" uint64_t aurora_render_stats_fifo_wait_ns(void);
extern "C" uint64_t aurora_render_stats_fifo_process_ns(void);
extern "C" uint64_t aurora_render_stats_render_worker_busy_ns(void);
extern "C" uint64_t aurora_render_stats_pipeline_wait_ns(void);
extern "C" uint64_t aurora_render_stats_pipeline_wait_count(void);
extern "C" uint64_t aurora_render_stats_created_pipelines(void);
extern "C" uint64_t aurora_render_stats_live_pipelines(void);
extern "C" uint64_t aurora_render_stats_evicted_pipelines(void);

// Resident set size in MiB from /proc/self/statm (resident pages * page size). Cheap; read once per
// [perf] line so a log.txt shows memory growth over a session - the low-RAM out-of-memory kill
// (signal 9) shows up here as rss_mb climbing, and pipelines= (created this session) with
// live_pipelines=/evicted_pipelines= alongside says whether the render pipeline cache is what is growing.
static unsigned melee_native_rss_mb() {
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (!f) return 0;
    unsigned long size_pages = 0, resident_pages = 0;
    const int n = std::fscanf(f, "%lu %lu", &size_pages, &resident_pages);
    std::fclose(f);
    if (n < 2) return 0;
    return static_cast<unsigned>((resident_pages * (unsigned long) sysconf(_SC_PAGESIZE)) >> 20);
}
extern "C" const char* aurora_gl_driver_notice(void);
extern "C" unsigned melee_native_logic_frames;
namespace {
using Clock = std::chrono::steady_clock;
VIRetraceCallback before_retrace, after_retrace;
u32 retraces;
void* next_buffer;
void* current_buffer;
bool black = true;
bool frame_active;
bool frame_ready;
bool presented_black = true;
unsigned held_retraces;
unsigned measured_frames;
unsigned measured_game_frames;
auto measurement_start = Clock::now();
auto previous_present = Clock::now();
std::vector<double> present_intervals;
auto next_retrace = Clock::now();
// MELEE_TEST_SPEED=<2..16> (test runs): retraces arrive that many times faster than 60 Hz, so an
// unattended soak plays a whole mode in a fraction of the time on a host that can render that fast.
const auto frame_period = [] {
    const char* v = std::getenv("MELEE_TEST_SPEED");
    const long n = v ? std::strtol(v, nullptr, 10) : 1;
    return vi_pacing::kPeriod / (n < 1 ? 1 : n > 16 ? 16 : n);
}();
// Catch-up: retraces (pad polls) delivered per wait when the game thread is late, so the game keeps
// real time and drops displayed frames instead of slowing down. MELEE_VI_CATCHUP=N caps the burst
// (default 3); 0 or 1 turns it off.
//
// Off in deterministic mode (online play, MELEE_DETERMINISTIC_IO): reproducible simulation still
// needs one render per logic frame there. Two of the render-cadence couplings that break catch-up
// online have been removed - the particle list is now sorted once per simulated frame (psdisp.c /
// matrix_runtime.c) and draw-time RNG goes to a separate visual seed (random.c) - and a quiet match
// is byte-identical across frame rates. But an active fight still draws a cadence-dependent number of
// game-seed randoms (a hit/effect path reading render-computed state), so a peer that skipped frames
// would desync; until that is found, online keeps one render per logic frame. gmscene.c enforces the
// matching one-update-per-iteration clamp there; this keeps the wait from queuing several polls.
extern "C" int MeleeNativeDeterministicIO(void);
const unsigned max_retraces_per_wait = [] {
    if (MeleeNativeDeterministicIO()) return 1u;
    const char* v = std::getenv("MELEE_VI_CATCHUP");
    if (!v || !*v) return vi_pacing::kDefaultMaxRetraces;
    const long n = std::strtol(v, nullptr, 10);
    return n < 1 ? 1u : n > 4 ? 4u : static_cast<unsigned>(n);
}();
// For the first MELEE_START_HOLD_FRAMES retrace waits after a fight starts (default 180 = 3 s, covers Ready/GO;
// 0 = off), catch-up is off, so first-use shader compiles slow the game down instead of skipping frames: the fight
// waits for them. Offline only in effect (deterministic/online mode already runs one retrace per wait).
unsigned start_hold_left;
const unsigned start_hold_frames = [] {
    const char* v = std::getenv("MELEE_START_HOLD_FRAMES");
    if (!v || !*v) return 180u;
    const long n = std::strtol(v, nullptr, 10);
    return n < 0 ? 0u : n > 1200 ? 1200u : static_cast<unsigned>(n);
}();
unsigned start_hold_waits; // [perf]: waits held this window
unsigned catchup_retraces;   // extra retraces delivered by catch-up in the current measurement window
unsigned dropped_periods;    // missed periods beyond the cap (the game ran slower than real time)
unsigned last_logic_frames;  // melee_native_logic_frames at the last [perf] line
unsigned xfb_late, xfb_stuck; // latch guard (VIWaitForRetrace): XFB copy still awaiting draw-done at a retrace
unsigned poll_locks;         // pad-alarm phase moves (MeleeNativeLockPollPhase)
// Critical-path breakdown for the [perf] line: MELEE_FLIP_PROFILE (with Aurora's render statistics) or
// MELEE_VI_TIMING (game-thread timers only, cheap enough for the RG351P).
const bool breakdown = [] {
    const char* v = std::getenv("MELEE_FLIP_PROFILE");
    const char* t = std::getenv("MELEE_VI_TIMING");
    return (v && v[0] != '0') || (t && t[0] != '0');
}();
double sum_game_ms, sum_end_ms, sum_sleep_ms, sum_begin_ms;
auto segment_start = Clock::now(); // time VIWaitForRetrace last returned to the game
double ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
// Frame-rate display (Port Settings > Show Frame Rate, or MELEE_SHOW_FPS=1): frames presented a second
// over the last half second, top right. With catch-up the game can run at full speed while fewer
// frames are drawn, so when the game itself falls behind real time its speed is shown beside it.
// The speed is taken over the last two seconds: game updates arrive in bursts between presents, and a
// half-second count of them is a frame or two off either way, which would flicker the figure at 100%.
struct FpsOverlay {
    static constexpr int kSpeedWindows = 4;
    Clock::time_point start = Clock::now();
    unsigned frames = 0;
    unsigned logic_at_start = 0;
    unsigned logic[kSpeedWindows] = {};
    double seconds[kSpeedWindows] = {};
    int window = 0;
    char text[40] = "";
    void presented(Clock::time_point now) {
        ++frames;
        const double elapsed = std::chrono::duration<double>(now - start).count();
        if (elapsed < 0.5) return;
        if (elapsed > 1.5) {
            // Nothing was presented for a while (a loading screen): not a frame rate, start over.
            for (int i = 0; i < kSpeedWindows; ++i) { logic[i] = 0; seconds[i] = 0.0; }
            start = now; frames = 0; logic_at_start = melee_native_logic_frames;
            return;
        }
        logic[window] = melee_native_logic_frames - logic_at_start;
        seconds[window] = elapsed;
        window = (window + 1) % kSpeedWindows;
        unsigned updates = 0;
        double span = 0.0;
        for (int i = 0; i < kSpeedWindows; ++i) { updates += logic[i]; span += seconds[i]; }
        const double target = 1.0 / std::chrono::duration<double>(frame_period).count();
        const double speed = span > 0.0 ? updates / span / target : 1.0;
        if (speed < 0.95) std::snprintf(text, sizeof(text), "%.0f fps, speed %.0f%%", frames / elapsed, speed * 100.0);
        else std::snprintf(text, sizeof(text), "%.0f fps", frames / elapsed);
        start = now; frames = 0; logic_at_start = melee_native_logic_frames;
    }
    void draw() const {
        if (!text[0]) return;
        // Sized like the online lobby: relative to a 480-line screen, so it reads the same on a 1080p panel.
        auto* list = ImGui::GetForegroundDrawList();
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float scale = display.y / 480.0f, font_size = 16.0f * scale;
        ImFont* font = ImGui::GetFont();
        const ImVec2 size = font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, text);
        const ImVec2 origin(display.x - size.x - 8.0f * scale, 6.0f * scale);
        list->AddRectFilled(ImVec2(origin.x - 4.0f * scale, origin.y - 2.0f * scale),
                            ImVec2(origin.x + size.x + 4.0f * scale, origin.y + size.y + 2.0f * scale), IM_COL32(0, 0, 0, 170));
        list->AddText(font, font_size, origin, IM_COL32(230, 230, 230, 255), text);
    }
} fps_overlay;
}
extern "C" {
int MeleeNativeLoadingPending(void);
int MeleeNativeLoadingStep(double budget_ms, unsigned* done, unsigned* total);
void MeleeNativeDrawLoading(float progress, double seconds);
void MeleeNativeRollbackBeat(void) __attribute__((weak)); // rollback.cpp (online PR), if linked
void MeleeNativeStartHold(void) { start_hold_left = start_hold_frames; }
void MeleeNativeGameFrame(void) { ++measured_game_frames; }
void MeleeNativeCheckFrame(void);
void MeleeNativeFrameReady(void) { frame_ready = true; }
void MeleeNativePumpCards(void);
void MeleeNativePumpDvd(void);
void MeleeNativePumpArq(void);
void MeleeNativeSampleKeyboard(void);
void MeleeNativeKeyboardEvent(const SDL_Event*);
void GXWaitDrawDone(void);
void AuroraGXSync(void);
int MeleeNativeXfbAwaitingDrawDone(void);
u32 VIGetRetraceCount(void) { return retraces; }
u32 VIGetNextField(void) { return 0; } // Native presentation is progressive.
u32 VIGetDTVStatus(void) { return 1; }
void VISetBlack(BOOL value) { black = value != 0; }
void VISetNextFrameBuffer(void* framebuffer) { next_buffer = framebuffer; }
void* VIGetCurrentFrameBuffer(void) { return current_buffer; }
void* VIGetNextFrameBuffer(void) { return next_buffer; }
VIRetraceCallback VISetPreRetraceCallback(VIRetraceCallback callback) {
    auto previous = before_retrace; before_retrace = callback; return previous;
}
VIRetraceCallback VISetPostRetraceCallback(VIRetraceCallback callback) {
    auto previous = after_retrace; after_retrace = callback; return previous;
}
static void run_loading_screen() {
    // Close the open setup frame first (it holds no copy yet; presenting it shows the last image or black).
    if (frame_active) { aurora_end_frame(); frame_active = false; }
    // A rumble the game started before the fight (stage select) kept the motor running for the whole loading
    // screen, because the game's rumble timer does not tick while we hold it here. Stop every motor now; once the
    // fight runs the game drives rumble as usual. Output only.
    for (u32 chan = 0; chan < PAD_CHANMAX; ++chan) PADControlMotor(chan, PAD_MOTOR_STOP_HARD);
    const auto start = Clock::now();
    unsigned done = 0, total = 0, shown = 0;
    for (;;) {
        // The first 0.3 s build without drawing: a warm cache finishes before any loading picture would flash.
        const double since = std::chrono::duration<double>(Clock::now() - start).count();
        const int more = MeleeNativeLoadingStep(since < 0.3 ? 300.0 - since * 1000.0 : 80.0, &done, &total);
        if (MeleeNativeRollbackBeat) MeleeNativeRollbackBeat(); // its watchdog must not read loading as a hang
        for (auto event = aurora_update(); event && event->type != AURORA_NONE; ++event)
            if (event->type == AURORA_EXIT) MeleeNativeQuit();
        if (!more) break;
        if (std::chrono::duration<double>(Clock::now() - start).count() >= 0.3 && aurora_begin_frame()) {
            ImGui::GetForegroundDrawList()->AddRectFilled(ImVec2(0, 0), ImGui::GetIO().DisplaySize, IM_COL32(0, 0, 0, 255));
            MeleeNativeDrawLoading(total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f,
                                   std::chrono::duration<double>(Clock::now() - start).count());
            aurora_end_frame();
            ++shown;
        }
    }
    std::fprintf(stderr, "[loading] fight held %.0f ms for %u pipelines, %u loading frames shown\n",
                 std::chrono::duration<double, std::milli>(Clock::now() - start).count(), total, shown);
}
void VIWaitForRetrace(void) {
    const auto entered = Clock::now();
    if (breakdown) sum_game_ms += ms(entered - segment_start);
    // A VI tick can occur while the game waits for input or a free XFB.
    // Keep the recording frame open until an EFB copy finishes; submitting
    // an empty Aurora frame clears the displayed image and causes a flash.
    if (frame_active && (frame_ready || black != presented_black)) {
        // Composite blanking after GX drawing without mutating game GX state.
        if (black) ImGui::GetForegroundDrawList()->AddRectFilled(
            ImVec2(0,0), ImGui::GetIO().DisplaySize, IM_COL32(0,0,0,255));
        // Online lobby (host / join list), opened with Z on the character select screen.
        MeleeNativeNetplayDrawLobby();
        // Online play status (connection, delay, ping, stalls; desync and loss in red) along the top.
        if (const char* status = MeleeNativeNetplayOverlayText()) {
            auto* list = ImGui::GetForegroundDrawList();
            const ImVec2 origin(6.0f, 4.0f);
            const ImVec2 size = ImGui::CalcTextSize(status);
            list->AddRectFilled(ImVec2(origin.x - 3.0f, origin.y - 2.0f), ImVec2(origin.x + size.x + 3.0f, origin.y + size.y + 2.0f),
                                IM_COL32(0, 0, 0, 170));
            list->AddText(origin, MeleeNativeNetplayOverlayIsWarning() ? IM_COL32(255, 96, 96, 255) : IM_COL32(230, 230, 230, 255), status);
        }
        if (MeleeNativeShowFps()) fps_overlay.draw();
        aurora_end_frame(); frame_active = false;
        if (breakdown) sum_end_ms += ms(Clock::now() - entered);
        MeleeNativeCheckFrame();
        frame_ready = false;
        presented_black = black;
        ++measured_frames;
        const auto measured_now = Clock::now();
        present_intervals.push_back(std::chrono::duration<double, std::milli>(measured_now - previous_present).count());
        previous_present = measured_now;
        fps_overlay.presented(measured_now);
        const double seconds = std::chrono::duration<double>(measured_now - measurement_start).count();
        if (seconds >= 5.0) {
            // The GL driver probe fell back to per-draw texture barriers (a driver that drops draws): the game
            // renders correctly but several times slower. Say so once, and tag every perf line after it, so a
            // log.txt with low frame rates explains itself.
            static bool driver_workaround_announced = false;
            const bool driver_workaround = aurora_gl_driver_notice() != nullptr;
            if (driver_workaround && !driver_workaround_announced) {
                driver_workaround_announced = true;
                std::fprintf(stderr, "[perf] GPU driver workaround active: per-draw texture barriers because this GPU driver drops "
                                     "draws without them; expect low frame rates until the GPU driver is updated (notice shown on screen)\n");
            }
            // logic_fps is the game's own update rate: with catch-up it stays near 60 while presented_fps
            // falls on a slow renderer; catchup_retraces counts the extra polls that made up the
            // difference and dropped_periods the time the game could not make up (it ran slow).
            const unsigned logic_frames = melee_native_logic_frames - last_logic_frames;
            last_logic_frames = melee_native_logic_frames;
            std::fprintf(stderr, "[perf] presented_fps=%.2f game_render_fps=%.2f logic_fps=%.2f frames=%u seconds=%.3f held_retraces=%u "
                                 "catchup_retraces=%u dropped_periods=%u rss_mb=%u pipelines=%llu live_pipelines=%llu evicted_pipelines=%llu "
                                 "xfb_late=%u xfb_stuck=%u poll_locks=%u start_hold=%u target_hz=60%s\n",
                         measured_frames / seconds, measured_game_frames / seconds, logic_frames / seconds, measured_frames, seconds,
                         held_retraces, catchup_retraces, dropped_periods, melee_native_rss_mb(),
                         (unsigned long long) aurora_render_stats_created_pipelines(),
                         (unsigned long long) aurora_render_stats_live_pipelines(),
                         (unsigned long long) aurora_render_stats_evicted_pipelines(),
                         xfb_late, xfb_stuck, poll_locks, start_hold_waits,
                         driver_workaround ? " driver_workaround=per-draw-barrier" : "");
            catchup_retraces = dropped_periods = xfb_late = xfb_stuck = poll_locks = start_hold_waits = 0;
            if (const char* netplay = MeleeNativeNetplayStatsLine()) std::fprintf(stderr, "%s\n", netplay);
            if (breakdown) {
                // Per presented frame, game-thread wall time: outside VI (simulation + GX recording),
                // aurora_end_frame (the FIFO join unless asyncFrames is on), the 60 Hz sleep, and
                // begin_frame (frame-slot wait). Worker figures are busy time per presented frame on
                // their own threads from Aurora's render statistics (AuroraConfig::renderStats).
                const double n = measured_frames ? measured_frames : 1;
                const uint64_t drain = aurora_render_stats_fifo_wait_ns(), fifo = aurora_render_stats_fifo_process_ns(),
                               render = aurora_render_stats_render_worker_busy_ns();
                const uint64_t pipeWait = aurora_render_stats_pipeline_wait_ns(), pipeCount = aurora_render_stats_pipeline_wait_count();
                std::fprintf(stderr, "[perf-breakdown] game_ms=%.3f end_ms=%.3f drain_wait_ms=%.3f sleep_ms=%.3f begin_ms=%.3f fifo_busy_ms=%.3f render_busy_ms=%.3f pipeline_wait_ms=%.3f pipeline_waits=%u updates_per_frame=%.2f\n",
                             sum_game_ms / n, sum_end_ms / n, (drain - last_drain_ns) / 1e6 / n, sum_sleep_ms / n, sum_begin_ms / n,
                             (fifo - last_fifo_ns) / 1e6 / n, (render - last_render_ns) / 1e6 / n, (pipeWait - last_pipe_ns) / 1e6 / n,
                             unsigned(pipeCount - last_pipe_count), logic_frames / n);
                last_drain_ns = drain; last_fifo_ns = fifo; last_render_ns = render; last_pipe_ns = pipeWait; last_pipe_count = pipeCount;
                sum_game_ms = sum_end_ms = sum_sleep_ms = sum_begin_ms = 0;
            }
            std::sort(present_intervals.begin(), present_intervals.end());
            const auto percentile = [&](double p) { return present_intervals[static_cast<size_t>((present_intervals.size()-1)*p)]; };
            std::fprintf(stderr, "[pacing] samples=%zu median_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f\n",
                         present_intervals.size(), percentile(0.5), percentile(0.95), percentile(0.99), present_intervals.back());
            present_intervals.clear();
            measured_frames = 0;
            measured_game_frames = 0;
            held_retraces = 0;
            measurement_start = measured_now;
        }
    } else if (frame_active) ++held_retraces;
    // A fight's stage prewarm is queued (stage_prewarm.cpp): build it here, before the fight's first logic frame, so
    // Ready/GO and the clock wait for it. Frames shown meanwhile hold only a black clear and the loading picture
    // (MeleeNativeDrawLoading); game logic, alarms and pads are not pumped.
    if (MeleeNativeLoadingPending()) {
        run_loading_screen();
        next_retrace = Clock::now() - frame_period; // no catch-up burst for the time spent loading
    }
    next_retrace += frame_period;
    const auto now = Clock::now();
    // Late by whole periods: deliver one retrace per missed period below (each polls the pads, and
    // Melee's scene loop runs one update per queued poll before it draws), forgive the rest.
    const vi_pacing::Plan pacing = vi_pacing::plan(std::chrono::duration_cast<std::chrono::nanoseconds>(now - next_retrace),
                                                   start_hold_left ? 1u : max_retraces_per_wait);
    if (start_hold_left) { --start_hold_left; ++start_hold_waits; }
    next_retrace += frame_period * (pacing.retraces - 1);
    catchup_retraces += pacing.retraces - 1;
    dropped_periods += pacing.dropped_periods;
    if (pacing.dropped_periods) next_retrace = now;
    std::this_thread::sleep_until(next_retrace);
    const auto woke = Clock::now();
    if (breakdown) sum_sleep_ms += ms(woke - now);
    for (;;) {
        for (auto event = aurora_update(); event && event->type != AURORA_NONE; ++event) {
            if (event->type == AURORA_SDL_EVENT) MeleeNativeKeyboardEvent(&event->sdl);
            if (event->type == AURORA_EXIT) MeleeNativeQuit();
        }
        MeleeNativePumpAlarms();
        MeleeNativePumpCards();
        MeleeNativePumpDvd();
        MeleeNativePumpArq();
        if (frame_active || aurora_begin_frame()) { frame_active = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (breakdown) sum_begin_ms += ms(Clock::now() - woke);
    // Keep the pad-poll alarm's phase away from the retrace wake (see MeleeNativeLockPollPhase).
    poll_locks += MeleeNativeLockPollPhase(std::chrono::duration_cast<std::chrono::nanoseconds>(
        next_retrace + frame_period - Clock::now()).count());
    MeleeNativeSampleKeyboard();
    // Melee has two XFBs, and an XFB only becomes NEXT when Aurora's FIFO thread reaches the frame's
    // draw-done token. If that lands after this retrace, the game waits a whole tick for a free XFB, runs
    // two logic frames before the next render and misses the following retrace too: a latched 30 Hz.
    // Letting the translator finish the last frame before the retrace keeps the phase at 60 Hz.
    static const bool wait_draw_done = [] { const char* v = std::getenv("MELEE_VI_DRAWDONE_WAIT"); return !v || v[0] != '0'; }();
    if (wait_draw_done) GXWaitDrawDone();
    // Latch guard: handheld runs showed ~70 s stretches at 33 fps presented with logic at 60 and every other
    // retrace held: the last copied XFB was still waiting for its draw-done when the retrace ran, so the XFBs
    // never rotated in time. If that is the case here, drain the GX FIFO (runs the draw-done callback) before the
    // retrace. MELEE_VI_XFB_SYNC=0 turns it off; xfb_late / xfb_stuck in the [perf] line count how often it fired /
    // did not help.
    static const bool xfb_sync = [] { const char* v = std::getenv("MELEE_VI_XFB_SYNC"); return !v || v[0] != '0'; }();
    if (MeleeNativeXfbAwaitingDrawDone()) {
        ++xfb_late;
        if (xfb_sync) {
            AuroraGXSync();
            if (MeleeNativeXfbAwaitingDrawDone()) ++xfb_stuck;
        }
    }
    // One retrace normally; several when catching up. HSD's own pre/post callbacks only rotate the
    // XFBs when a new frame is pending, so the extra ones just poll the pads (lb_0195.c) into the
    // queue the scene loop drains.
    for (unsigned i = 0; i < pacing.retraces; ++i) {
        ++retraces;
        const auto enabled = OSDisableInterrupts();
        if (before_retrace) before_retrace(retraces);
        current_buffer = next_buffer;
        if (after_retrace) after_retrace(retraces);
        OSRestoreInterrupts(enabled);
    }
    segment_start = Clock::now();
}
}
