// Rollback: state snapshots, resimulation, sync test and timing.
//
// What a rollback needs from the port, and what this file checks on the device before any netplay:
//  1. A snapshot of the whole simulation: MEM1 (the game's heaps) plus every global and static of the
//     game code and the game-side runtime, which rollback_sections.h gathers into the sections
//     melee_rb_data / melee_rb_bss. Host state (Aurora, SDL, renderer, sockets) is never touched.
//  2. Re-running frames without drawing them: gmscene.c's loop body is MeleeNativeRollbackRunFrame.
//  3. Proof that 1 + 2 reproduce the game exactly: the sync test (the idea of GGPO's SyncTest and of
//     godot-rollback-netcode's debug_rollback_ticks): every PERIOD frames of a match, save, play K
//     frames normally, load the save, play the same K frames again from the recorded pad polls, and
//     compare each frame's state digest. A mismatch = something the snapshot misses or a draw-side
//     coupling (the port's notes: an active fight reads state set up while drawing).
//  4. The CPU budget: sim-only milliseconds per frame vs render milliseconds, save and load times.
//
// Environment (all off by default; nothing here runs unless one is set):
//   MELEE_SIM_TIMING=1          "[sim-timing]" line every 300 logic frames: sim ms vs render ms.
//   MELEE_ROLLBACK_SYNCTEST=K   sync test with K re-simulated frames (1..8). Needs deterministic
//                               mode (MELEE_DETERMINISTIC_IO=1). Implies MELEE_SIM_TIMING.
//   MELEE_ROLLBACK_PERIOD=N     frames between sync-test cycles (default 20, at least K + 1).
//   MELEE_ROLLBACK_DIAG=1       also compare all snapshot memory after each resim and log where it
//                               differs (slow; to locate a mismatch).
//   MELEE_ROLLBACK_PAGESTAT=1   per cycle: how many 4 KB pages of each region the K normal frames
//                               changed, and where (sizes the incremental snapshot).
//   MELEE_ROLLBACK_SNAP=hot|full  how MEM1 is saved (default hot): "hot" write-protects MEM1 and copies
//                               only pages the game has written in this scene (a page's first write
//                               saves its old content); "full" copies all 24 MB every time.
//   MELEE_ROLLBACK_MEM1=0       leave MEM1 out of the snapshot (measures the static part alone;
//                               the sync test will then fail, by design).
#include <dolphin/os.h>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <atomic>
#include <csignal>
#include <dlfcn.h>
#include <sys/mman.h>
#include <malloc.h>
#include <unistd.h>
#include <vector>
#include <execinfo.h>
#include <ucontext.h>
#include <thread>
#include <sys/syscall.h>

extern void* MEM1Start; // Aurora OSMemory.cpp
extern void* MEM1End;

extern "C" {
extern char __start_melee_rb_data[] __attribute__((weak));
extern char __stop_melee_rb_data[] __attribute__((weak));
extern char __start_melee_rb_bss[] __attribute__((weak));
extern char __stop_melee_rb_bss[] __attribute__((weak));

int MeleeNativeDeterministicIO(void);
void MeleeNativePumpCardsLogic(void);
unsigned MeleeNativeStateHash(void);
int MeleeNativeRollbackRunFrame(const void* raw_poll);
int MeleeNativeRollbackPollSize(void);
void* MeleeNativeRollbackNextPoll(void);
extern unsigned melee_native_logic_frames;
// netplay.cpp (weak: tools that link without netplay)
unsigned MeleeNativeNetplayRollbackFrames(void) __attribute__((weak));
void MeleeNativeNetplaySetPrediction(int) __attribute__((weak));
int MeleeNativeNetplayRemotePort(void) __attribute__((weak));
int MeleeNativeNetplayRemotePad(unsigned poll, void* pad12) __attribute__((weak));
int MeleeNativeNetplayRemotePortMask(void) __attribute__((weak));
int MeleeNativeNetplayRemotePadPort(int port, unsigned poll, void* pad12) __attribute__((weak));
long long MeleeNativeNetplayFirstMispredict(void) __attribute__((weak));
int MeleeNativeNetplayAnyUnconfirmed(void) __attribute__((weak));
void MeleeNativeNetplayWaitRemote(unsigned poll) __attribute__((weak));
void MeleeNativeNetplayNoteRollback(unsigned depth) __attribute__((weak));
void MeleeNativeNetplayFrameHash(unsigned frame, unsigned hash) __attribute__((weak));
size_t MeleeNativeRollbackPadQueueSave(void* out, size_t cap);
void MeleeNativeRollbackPadQueueRestore(const void* in);
int MeleeNativeRollbackSceneEnding(void);
int MeleeNativeDeferredIOPending(void);
unsigned MeleeNativeDeferredIODiscard(void);
unsigned MeleeNativeAlarmSave(OSAlarm** ptrs, OSAlarm* copies, unsigned cap);
void MeleeNativeAlarmRestore(OSAlarm* const* ptrs, const OSAlarm* copies, unsigned n);
unsigned MeleeNativeAudioTickPhase(void) __attribute__((weak));
void MeleeNativeAudioSetTickPhase(unsigned) __attribute__((weak));
size_t MeleeNativeArchiveJournalMark(void);
unsigned MeleeNativeFObjArenaUsed(void);
void* MeleeNativeFObjArena(unsigned* used);
void* MeleeNativeGameCamera(unsigned* size);
extern "C" int MeleeNativeDescribeAddr(const void* p, char* out, int cap);
void MeleeNativeArchiveJournalStats(size_t* journal_entries, size_t* live_archives, size_t* storage);
void MeleeNativeArchiveStats(size_t* count, size_t* bytes);
extern char player_slots[];
extern char __executable_start[];
// Aurora's deferred disc-handle close (zalo/aurora-arm "dvd, card: hooks for a game runtime that restores saved
// state"). Weak: with an older Aurora a disc handle closed between a snapshot and its restore is not kept alive.
extern void (*aurora_dvd_close_hook)(void* handle) __attribute__((weak));
void aurora_dvd_delete_handle(void* handle) __attribute__((weak));
int MeleeNativeRollbackQueueCount(void);
unsigned MeleeNativeNetplayPolls(void);
int MeleeNativeArchiveJournalUndo(size_t mark);
void MeleeNativeArchiveJournalTrim(size_t mark, int keep_on);

int melee_native_resimulating = 0;
int melee_native_frame_unconfirmed = 0;
}

static void release_heap(); // (defined below)
namespace {

double now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

struct Region {
    const char* name;
    char* base;
    size_t size;
    char* hot_lo = nullptr; // [hot_lo, hot_hi) is tracked by hotpages; only the rest is copied
    char* hot_hi = nullptr;
};

struct Snapshot {
    std::vector<std::vector<char>> data; // per region (MEM1's entry stays empty in hot mode)
    char* hot = nullptr;                 // hot mode: copies of hot pages 0..hot_count-1
    size_t hot_count = 0;
    unsigned audio_phase = 0;
    size_t archive_mark = 0;             // host archive journal position (archive_runtime.cpp)
    uint64_t seq = 0;                    // capture order (closed DVD handles, below)
    static constexpr unsigned kAlarms = 32;
    OSAlarm* alarm_ptrs[kAlarms] = {};   // the OS alarm list (os_runtime.c), in order
    OSAlarm alarm_copies[kAlarms] = {};
    unsigned alarm_count = 0;
    std::vector<char> fobj;              // used part of the FObj bytecode arena (fobj.c)
    bool valid = false;
};
void trim_archive_journal();

// ---- MELEE_ROLLBACK_WATCH=1 (diagnostic): who writes the camera / player / two MEM1 spots during drawing? ----
// The Venom sync-test mismatch differs only in game_camera, player_slots[0] and two MEM1 heap spots.
// While a frame draws, those pages are read-only; each distinct writer is logged once ("[rb-watch]") and its
// page is opened until the drawing ends. Needs MELEE_ROLLBACK_SNAP=full (hot pages also use page protection).
namespace watch {
constexpr size_t kPage = 4096;
bool on = false;
std::atomic<bool> armed{false};
constexpr int kMaxPages = 32, kMaxRanges = 16;
uintptr_t pages[kMaxPages];
int npages = 0, nranges = 4;
uintptr_t lo[kMaxRanges], hi[kMaxRanges];
char names[kMaxRanges][24] = {"game_camera", "player_slots", "mem1+6f81f8", "mem1+6f8568"};
uintptr_t seen_pc[64];
int nseen = 0;
void add_range(int i, uintptr_t a, size_t len) {
    lo[i] = a; hi[i] = a + len;
    for (uintptr_t p = a & ~(kPage - 1); p < a + len && npages < kMaxPages; p += kPage) {
        bool dup = false;
        for (int k = 0; k < npages; ++k) dup |= pages[k] == p;
        if (!dup) pages[npages++] = p;
    }
}
void hex(char*& o, uintptr_t v) {
    char t[20]; int n = 0;
    do { t[n++] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    while (n) *o++ = t[--n];
}
// From the SIGSEGV handler: true if it was ours.
bool fault(const void* addr, void* ctx) {
    if (!armed.load(std::memory_order_relaxed)) return false;
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    const uintptr_t page = a & ~(kPage - 1);
    int k = 0;
    while (k < npages && pages[k] != page) ++k;
    if (k == npages) return false;
    const uintptr_t pc = static_cast<ucontext_t*>(ctx)->uc_mcontext.pc;
    bool known = false;
    for (int i = 0; i < nseen; ++i) known |= seen_pc[i] == pc;
    int which = -1;
    for (int i = 0; i < nranges; ++i) if (a >= lo[i] && a < hi[i]) which = i;
    if (!known && nseen < 64 && which >= 0) {
        seen_pc[nseen++] = pc;
        char line[160]; char* o = line;
        const char head[] = "[rb-watch] render-time write to ";
        for (const char* c = head; *c; ) *o++ = *c++;
        for (const char* c = names[which]; *c; ) *o++ = *c++;
        *o++ = '+'; *o++ = '0'; *o++ = 'x'; hex(o, a - lo[which]);
        const char mid[] = " pc=+0x";
        for (const char* c = mid; *c; ) *o++ = *c++;
        hex(o, pc - reinterpret_cast<uintptr_t>(__executable_start));
        *o++ = '\n';
        (void) !write(2, line, o - line);
    }
    mprotect(reinterpret_cast<void*>(page), kPage, PROT_READ | PROT_WRITE);
    return true;
}
// MELEE_ROLLBACK_WATCH=REGION+HEXOFF:LEN[,...] (REGION mem1, bss or data; up to 16 ranges) watches the
// given spots instead, e.g. the ones a MELEE_ROLLBACK_DIAG run listed. "1" keeps the old Venom set.
bool init_list(const char* v, char* mem1, char* bss, char* data) {
    nranges = 0;
    while (*v && nranges < kMaxRanges) {
        char* base = nullptr;
        const char* name = v;
        if (!std::strncmp(v, "mem1+", 5)) { base = mem1; v += 5; }
        else if (!std::strncmp(v, "bss+", 4)) { base = bss; v += 4; }
        else if (!std::strncmp(v, "data+", 5)) { base = data; v += 5; }
        else return false;
        char* end = nullptr;
        unsigned long off = std::strtoul(v, &end, 16);
        unsigned long len = 1;
        if (*end == ':') len = std::strtoul(end + 1, &end, 0);
        if (!base || len == 0 || len > 4096) return false;
        std::snprintf(names[nranges], sizeof names[0], "%.*s", int(end - name), name);
        add_range(nranges, reinterpret_cast<uintptr_t>(base) + off, len);
        ++nranges;
        v = *end == ',' ? end + 1 : end;
        if (*end && *end != ',') return false;
    }
    return nranges > 0;
}
void init(char* mem1, char* bss, char* data) {
    const char* v = std::getenv("MELEE_ROLLBACK_WATCH");
    if (!v || !*v || *v == '0') return;
    if (*v != '1') {
        if (!init_list(v, mem1, bss, data)) { std::fprintf(stderr, "[rb-watch] bad MELEE_ROLLBACK_WATCH list; off\n"); npages = 0; return; }
        on = true;
        return;
    }
    unsigned size = 0;
    char* cam = static_cast<char*>(MeleeNativeGameCamera(&size));
    add_range(0, reinterpret_cast<uintptr_t>(cam), size);
    add_range(1, reinterpret_cast<uintptr_t>(player_slots), 0x200);
    if (mem1) {
        add_range(2, reinterpret_cast<uintptr_t>(mem1) + 0x6f81f8, 46);
        add_range(3, reinterpret_cast<uintptr_t>(mem1) + 0x6f8568, 23);
    }
    on = true;
}
void arm() {
    if (!on) return;
    for (int k = 0; k < npages; ++k) mprotect(reinterpret_cast<void*>(pages[k]), kPage, PROT_READ);
    armed = true;
}
void disarm() {
    if (!on) return;
    armed = false;
    for (int k = 0; k < npages; ++k) mprotect(reinterpret_cast<void*>(pages[k]), kPage, PROT_READ | PROT_WRITE);
}
} // namespace watch

// ---- MELEE_ROLLBACK_PROCTRACE=lo-hi (diagnostic) -----------------------------------------------
// For logic frames lo..hi, after every GObj proc (and once before the first), one line with the proc's
// code address and small hashes of the state the Venom / YS mismatches differ in: fighters + RNG
// (MeleeNativeStateHash), game_camera, player_slots[0..0x200) and the two MEM1 spots. Live and re-run
// lines of the same frame should be identical; the first proc where they part is the culprit.
namespace proctrace {
unsigned lo = 0, hi = 0;
char* mem1 = nullptr;
unsigned idx = 0;
unsigned scene_base = 0; // melee_native_logic_frames when the scene began: lo..hi count scene frames like the sync test
unsigned fnv(const void* p, size_t n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    unsigned h = 2166136261u;
    for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 16777619u;
    return h;
}
void init(char* m) {
    if (const char* v = std::getenv("MELEE_ROLLBACK_PROCTRACE")) std::sscanf(v, "%u-%u", &lo, &hi);
    mem1 = m;
}
} // namespace proctrace
extern "C" int melee_native_proc_trace = 0;
extern "C" unsigned melee_native_game_rand_draws __attribute__((weak));
extern "C" unsigned* HSD_RandSeedPtr;
extern "C" void MeleeNativeProcTracePoint(const char* label);
extern "C" void MeleeNativeStateHashParts(unsigned* out);
extern "C" unsigned melee_native_game_renders;
extern "C" void MeleeNativeProcTrace(void* fn, int p_link) {
    using namespace proctrace;
    unsigned size = 0;
    const void* cam = MeleeNativeGameCamera(&size);
    const unsigned hc = fnv(cam, size), hp = fnv(player_slots, 0x200);
    const unsigned hm = mem1 ? fnv(mem1 + 0x6f81f8, 46) ^ (fnv(mem1 + 0x6f8568, 23) * 31u) : 0;
    const uintptr_t off = fn ? reinterpret_cast<uintptr_t>(fn) - reinterpret_cast<uintptr_t>(__executable_start) : 0;
    char line[200];
    std::snprintf(line, sizeof line, "[proc-trace] %s sf=%u i=%u fn=+0x%lx link=%d state=%08x cam=%08x slots=%08x mem1=%08x",
                  melee_native_resimulating ? "resim" : "live", melee_native_logic_frames + 1 - scene_base, idx++,
                  static_cast<unsigned long>(off), p_link, MeleeNativeStateHash(), hc, hp, hm);
    unsigned parts[8];
    MeleeNativeStateHashParts(parts);
    std::fprintf(stderr, "%s seed=%08x draws=%u parts=%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x\n", line,
                 HSD_RandSeedPtr ? *HSD_RandSeedPtr : 0u, &melee_native_game_rand_draws ? melee_native_game_rand_draws : 0u,
                 parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], parts[7]);
}
// the same hashes at named points between and around frames (live only, after a traced frame).
extern "C" int melee_native_slow_on = 0;            // (MELEE_SLOW_FRAME_MS)
extern "C" void MeleeNativeSlowMark(const char* label);
extern "C" void MeleeNativeProcTracePoint(const char* label) {
    if (melee_native_slow_on) MeleeNativeSlowMark(label);
    if (!melee_native_proc_trace) return;
    using namespace proctrace;
    unsigned size = 0;
    const void* cam = MeleeNativeGameCamera(&size);
    const unsigned hm = mem1 ? fnv(mem1 + 0x6f81f8, 46) ^ (fnv(mem1 + 0x6f8568, 23) * 31u) : 0;
    unsigned parts[8];
    MeleeNativeStateHashParts(parts);
    char raw[2 * 46 + 1] = "";
    if (mem1) for (int b = 0; b < 46; ++b) std::snprintf(raw + 2 * b, 3, "%02x", static_cast<unsigned char>(mem1[0x6f81f8 + b]));
    std::fprintf(stderr, "[proc-trace] %s sf=%u at=%s parts=%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x mem1raw=%s\n",
                 melee_native_resimulating ? "resim" : "live", melee_native_logic_frames + 1 - scene_base, label,
                 parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], parts[7], raw);
    std::fprintf(stderr, "[proc-trace] %s sf=%u at=%s state=%08x cam=%08x slots=%08x mem1=%08x seed=%08x draws=%u\n",
                 melee_native_resimulating ? "resim" : "live", melee_native_logic_frames + 1 - scene_base, label,
                 MeleeNativeStateHash(), fnv(cam, size), fnv(player_slots, 0x200), hm,
                 HSD_RandSeedPtr ? *HSD_RandSeedPtr : 0u, &melee_native_game_rand_draws ? melee_native_game_rand_draws : 0u);
}
// Called at the start of every logic frame (live or re-run) to switch the trace on for frames lo..hi.
extern "C" void MeleeNativeSlowFrameBegin(void);
extern "C" void MeleeNativeProcTraceFrame(void) {
    using namespace proctrace;
    if (melee_native_slow_on) MeleeNativeSlowFrameBegin();
    const unsigned f = melee_native_logic_frames + 1 - scene_base;
    MeleeNativeProcTracePoint("frame-start"); // still on from the previous traced frame
    melee_native_proc_trace = (hi && f >= lo && f <= hi) ? 1 : 0;
    idx = 0;
}

// ---- hot-page MEM1 snapshots ---------------------------------------------------------------------
// MEM1 is 24 MB but a match writes only part of it (heaps of live objects; loaded files mostly stay
// as loaded). At the first snapshot of a scene all of MEM1 is made read-only. A page's first write
// faults once: the handler copies its current content (its "pre-image", which is also its content at
// every earlier snapshot of this scene, since it was never written) and opens the page for good.
// A snapshot copies only the open ("hot") pages; restoring puts back the hot pages it holds and the
// pre-images of pages that turned hot after it. Kernel writes into a read-only page would fail
// (EFAULT) instead of faulting, so disc reads announce their destination first (WillWrite).
namespace hotpages {
// several page ranges share one hot set: MEM1 (always) and, with MELEE_ROLLBACK_HOT_GLOBALS=1,
// the whole pages inside the game's data/bss sections (their partial edge pages are copied every time).
constexpr size_t kPage = 4096;
struct Range { char* base; size_t pages; size_t first; };
Range ranges[4];
int nranges = 0;
size_t pages = 0;                // total over all ranges
char* base = nullptr;            // MEM1 range base (will_write, diagnostics)
size_t mem1_pages = 0;
bool active = false;             // ranges protected this scene
std::vector<uint8_t> is_hot;
uint32_t* order = nullptr;       // hot page indices (global) in the order they turned hot
std::atomic<size_t> count{0};
char* pre = nullptr;             // pre-image of hot page k at pre + k * kPage
std::atomic_flag lock = ATOMIC_FLAG_INIT;
struct sigaction previous{};
unsigned long faults = 0;

inline char* addr(size_t idx) {
    for (int r = 0; r < nranges; ++r)
        if (idx >= ranges[r].first && idx < ranges[r].first + ranges[r].pages)
            return ranges[r].base + (idx - ranges[r].first) * kPage;
    return nullptr;
}
inline bool index_of(const char* a, size_t& idx) {
    for (int r = 0; r < nranges; ++r) {
        const Range& R = ranges[r];
        if (a >= R.base && a < R.base + R.pages * kPage) { idx = R.first + size_t(a - R.base) / kPage; return true; }
    }
    return false;
}

void make_hot_locked(size_t idx) {
    if (is_hot[idx]) return;
    char* a = addr(idx);
    const size_t i = count.load(std::memory_order_relaxed);
    std::memcpy(pre + i * kPage, a, kPage); // readable: protection is PROT_READ
    order[i] = static_cast<uint32_t>(idx);
    is_hot[idx] = 1;
    mprotect(a, kPage, PROT_READ | PROT_WRITE);
    count.store(i + 1, std::memory_order_release);
    ++faults;
}

void on_fault(int sig, siginfo_t* info, void* ctx) {
    const char* a = static_cast<const char*>(info->si_addr);
    size_t idx = 0;
    if (active && index_of(a, idx)) {
        while (lock.test_and_set(std::memory_order_acquire)) {}
        // A fault on a page that is already hot means it is still protected: fix it (and say so)
        // instead of faulting forever.
        if (is_hot[idx]) {
            static const char msg[] = "[rollback] fault on a hot page; reopening it\n";
            (void) !write(2, msg, sizeof msg - 1);
            mprotect(addr(idx), kPage, PROT_READ | PROT_WRITE);
        }
        make_hot_locked(idx);
        lock.clear(std::memory_order_release);
        return;
    }
    if (watch::fault(a, ctx)) return;
    // Not ours: hand over to the previous handler (the crash reporter), else default.
    if (previous.sa_flags & SA_SIGINFO) { if (previous.sa_sigaction) { previous.sa_sigaction(sig, info, ctx); return; } }
    else if (previous.sa_handler != SIG_DFL && previous.sa_handler != SIG_IGN && previous.sa_handler) { previous.sa_handler(sig); return; }
    signal(sig, SIG_DFL);
    raise(sig);
}

bool handler_installed = false;
void install_handler() {
    if (handler_installed) return;
    handler_installed = true;
    struct sigaction action{};
    action.sa_sigaction = on_fault;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &previous);
}

// Adds the whole pages of [p, p+size) (rounded inward, or outward for MEM1 which is page aligned).
// Returns the byte span covered, so the caller copies what is left (edges) itself.
void add_range(char* p, size_t size, bool inward, char** lo_out, char** hi_out) {
    uintptr_t lo = reinterpret_cast<uintptr_t>(p), hi = lo + size;
    if (inward) { lo = (lo + kPage - 1) & ~(kPage - 1); hi &= ~(kPage - 1); }
    else { lo &= ~(kPage - 1); hi = (hi + kPage - 1) & ~(kPage - 1); }
    if (hi <= lo || nranges == 4) { if (lo_out) *lo_out = *hi_out = p; return; }
    ranges[nranges++] = {reinterpret_cast<char*>(lo), (hi - lo) / kPage, pages};
    pages += (hi - lo) / kPage;
    if (lo_out) { *lo_out = reinterpret_cast<char*>(lo); *hi_out = reinterpret_cast<char*>(hi); }
}

bool setup(char* mem1, size_t size) {
    add_range(mem1, size, false, nullptr, nullptr);
    base = ranges[0].base;
    mem1_pages = ranges[0].pages;
    install_handler();
    return true;
}
// Called once after every range is added: size the bookkeeping.
bool finish() {
    is_hot.assign(pages, 0);
    order = static_cast<uint32_t*>(std::calloc(pages, sizeof(uint32_t)));
    void* p = mmap(nullptr, pages * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED || !order) return false;
    pre = static_cast<char*>(p);
    return true;
}

// First snapshot of a scene: protect everything that is not hot (nothing is, after a reset).
void arm() {
    if (active) return;
    while (lock.test_and_set(std::memory_order_acquire)) {}
    active = true;
    for (int r = 0; r < nranges; ++r) mprotect(ranges[r].base, ranges[r].pages * kPage, PROT_READ);
    lock.clear(std::memory_order_release);
}

// Scene change: open everything again and forget the hot set (no snapshot survives a scene).
void disarm() {
    if (!active) return;
    while (lock.test_and_set(std::memory_order_acquire)) {}
    for (int r = 0; r < nranges; ++r) mprotect(ranges[r].base, ranges[r].pages * kPage, PROT_READ | PROT_WRITE);
    active = false;
    std::fill(is_hot.begin(), is_hot.end(), 0);
    count.store(0);
    lock.clear(std::memory_order_release);
}

// Disc reads into MEM1 announce their destination first (kernel writes would get EFAULT).
void will_write(const void* ptr, size_t len) {
    if (!active || !len || !base) return;
    const char* a = static_cast<const char*>(ptr);
    if (a + len <= base || a >= base + mem1_pages * kPage) return;
    const size_t first = a < base ? 0 : static_cast<size_t>(a - base) / kPage;
    const size_t last = std::min(mem1_pages - 1, static_cast<size_t>(a + len - 1 - base) / kPage);
    while (lock.test_and_set(std::memory_order_acquire)) {}
    for (size_t pg = first; pg <= last; ++pg) make_hot_locked(ranges[0].first + pg);
    lock.clear(std::memory_order_release);
}
} // namespace hotpages

// Rolling statistics printed as one line.
struct Series {
    std::vector<float> v;
    void add(double x) { v.push_back(static_cast<float>(x)); }
    void clear() { v.clear(); }
    double avg() const {
        if (v.empty()) return 0;
        double s = 0;
        for (float x : v) s += x;
        return s / v.size();
    }
    double pct(double p) const {
        if (v.empty()) return 0;
        std::vector<float> c(v);
        size_t k = std::min(c.size() - 1, static_cast<size_t>(p * c.size()));
        std::nth_element(c.begin(), c.begin() + k, c.end());
        return c[k];
    }
    double max() const { return v.empty() ? 0 : *std::max_element(v.begin(), v.end()); }
};

struct State {
    bool init = false;
    bool timing = false;
    int synctest = 0; // K
    int period = 20;
    bool diag = false;
    unsigned perturb = 0; // MELEE_ROLLBACK_SYNCTEST_PERTURB=port mask
    bool mem1 = true;
    bool pagestat = false;
    bool hot = true; // MEM1 snapshot mode
    bool online = false;
    std::vector<Region> regions;
    size_t total_bytes = 0;

    int scene = -1;
    unsigned frames_in_scene = 0;

    // per-frame timing
    double t_pre = 0, t_render = 0;
    bool pre_pending = false;
    Series sim, render, save, load, resim, diffcmp;
    unsigned timing_frames = 0;

    // sync-test cycle
    bool active = false;
    Snapshot start, live;
    std::vector<std::vector<char>> polls;
    std::vector<unsigned> hashes;
    std::vector<char> pad_queue;
    unsigned cycles = 0, cycles_ok = 0, cycles_bad = 0, aborted = 0;
    unsigned io_skips = 0, io_discards = 0;
    unsigned frames_checked = 0, frames_bad = 0;
} g;

bool in_match() { return g.scene == 2 || g.scene == 4; }

void alloc_snapshot(Snapshot& s);
void log_line(const char* text) { std::fprintf(stderr, "%s\n", text); }

// ---- MELEE_SLOW_FRAME_MS=N --------------------------------------------------------------------------
// For a live logic frame that takes N ms or more, one [slow-frame] line: time between the named points
// of gm_SceneLogicFrame (input, on_frame, audio, procs, logic syncs) and the 4 slowest GObj procs, so a
// one-off 100 ms frame on both devices (seen ~twice per match) can be pinned to code. Off: one branch.
namespace slowframe {
double ms = 0;
double t0 = 0, last = 0, proc_last = 0;
struct Seg { const char* label; double t; };
Seg segs[24]; int nseg = 0;
struct Proc { void* fn; int link; double t; };
Proc top[4]; int ntop = 0;
unsigned long faults0 = 0;
unsigned logged = 0;
} // namespace slowframe
extern "C" void MeleeNativeSlowFrameBegin(void) {
    using namespace slowframe;
    t0 = last = proc_last = now_ms();
    nseg = ntop = 0;
    faults0 = hotpages::faults;
}
extern "C" void MeleeNativeSlowMark(const char* label) {
    using namespace slowframe;
    if (melee_native_resimulating || t0 == 0) return;
    const double t = now_ms();
    if (nseg < 24) segs[nseg++] = {label, t - last};
    last = proc_last = t;
}
// gobj.c, after each proc (time since the previous proc or mark).
extern "C" void MeleeNativeSlowProc(void* fn, int link) {
    using namespace slowframe;
    if (melee_native_resimulating || t0 == 0) return;
    const double t = now_ms(), d = t - proc_last;
    proc_last = t;
    int at = ntop;
    while (at > 0 && top[at - 1].t < d) --at;
    if (at >= 4) return;
    for (int k = std::min(ntop, 3); k > at; --k) top[k] = top[k - 1];
    top[at] = {fn, link, d};
    if (ntop < 4) ++ntop;
}
// rollback PostFrame (live frames): log the frame if it was slow.
void slow_frame_end(double sim_ms) {
    using namespace slowframe;
    if (!melee_native_slow_on || t0 == 0) return;
    const double t = now_ms();
    if (sim_ms >= ms && logged < 200) {
        ++logged;
        char line[1024];
        int n = std::snprintf(line, sizeof line, "[slow-frame] sf=%u sim=%.1f ms faults=%lu |",
                              melee_native_logic_frames - proctrace::scene_base, sim_ms, hotpages::faults - faults0);
        for (int k = 0; k < nseg && n < int(sizeof line) - 40; ++k)
            n += std::snprintf(line + n, sizeof line - n, " %s=%.1f", segs[k].label, segs[k].t);
        n += std::snprintf(line + n, sizeof line - n, " tail=%.1f | procs", t - last);
        for (int k = 0; k < ntop && n < int(sizeof line) - 60; ++k) {
            const uintptr_t off = top[k].fn ? reinterpret_cast<uintptr_t>(top[k].fn) -
                                                  reinterpret_cast<uintptr_t>(__executable_start) : 0;
            n += std::snprintf(line + n, sizeof line - n, " +0x%lx/link%d=%.1f", static_cast<unsigned long>(off),
                               top[k].link, top[k].t);
        }
        log_line(line);
    }
    t0 = 0;
}

// MELEE_ROLLBACK_WATCHDOG (on by default whenever rollback runs): if the game thread makes no progress
// (no frame, no render) for 8 s, log where rollback was and the game thread's stack, once.
namespace watchdog {
std::atomic<unsigned long> beat{0};
std::atomic<int> phase{0};
const char* const kPhase[] = {"game", "capture", "restore", "resim", "check", "online-pre", "online-post", "render"};
pid_t game_tid = 0;
void on_dump(int) {
    void* frames[64];
    const int n = backtrace(frames, 64);
    static const char head[] = "[rollback-watchdog] game thread stack:\n";
    (void) !write(2, head, sizeof head - 1);
    backtrace_symbols_fd(frames, n, 2);
}
void start() {
    const char* v = std::getenv("MELEE_ROLLBACK_WATCHDOG");
    if (v && *v == '0') return;
    game_tid = static_cast<pid_t>(syscall(SYS_gettid));
    struct sigaction a{};
    a.sa_handler = on_dump;
    sigemptyset(&a.sa_mask);
    sigaction(SIGUSR2, &a, nullptr);
    std::thread([] {
        unsigned long last = beat.load();
        int still = 0;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(1));
            const unsigned long now = beat.load();
            if (now != last) { last = now; still = 0; continue; }
            if (++still != 8) continue;
            std::fprintf(stderr, "[rollback-watchdog] no progress for 8 s: phase=%s hot_pages=%zu faults=%lu lock=%d frames_in_scene=%u cycles=%u\n",
                         kPhase[phase.load()], hotpages::count.load(), hotpages::faults,
                         hotpages::lock.test() ? 1 : 0, g.frames_in_scene, g.cycles);
            syscall(SYS_tgkill, getpid(), game_tid, SIGUSR2);
            std::this_thread::sleep_for(std::chrono::seconds(2));
            std::fprintf(stderr, "[rollback-watchdog] (dump done; the game is left as it is)\n");
            return;
        }
    }).detach();
}
} // namespace watchdog
// Anything that holds the game thread for seconds without logic frames (a loading screen) beats here.
extern "C" void MeleeNativeRollbackBeat(void) { watchdog::beat.fetch_add(1); }

void init() {
    if (g.init) return;
    g.init = true;
    const char* v;
    if ((v = std::getenv("MELEE_SIM_TIMING")) && *v && *v != '0') g.timing = true;
    if ((v = std::getenv("MELEE_ROLLBACK_SYNCTEST")) && *v) {
        g.synctest = std::max(0, std::min(8, std::atoi(v)));
        if (g.synctest) g.timing = true;
    }
    if ((v = std::getenv("MELEE_ROLLBACK_PERIOD")) && *v) g.period = std::atoi(v);
    if (g.period < g.synctest + 1) g.period = g.synctest + 1;
    if ((v = std::getenv("MELEE_ROLLBACK_DIAG")) && *v && *v != '0') g.diag = true;
    // each sync-test cycle first re-runs its frames with other pads on these ports (a wrong
    // guess, as online), restores again, then re-runs with the real pads and compares. State the
    // snapshot misses but the wrong-input run changed then shows up as a mismatch; a plain sync test
    // replays the same input and cannot see it.
    if ((v = std::getenv("MELEE_ROLLBACK_SYNCTEST_PERTURB")) && *v) g.perturb = unsigned(std::strtoul(v, nullptr, 0)) & 0xF;
    if ((v = std::getenv("MELEE_ROLLBACK_MEM1")) && *v == '0') g.mem1 = false;
    if ((v = std::getenv("MELEE_ROLLBACK_PAGESTAT")) && *v && *v != '0') g.pagestat = true;
    if ((v = std::getenv("MELEE_ROLLBACK_SNAP")) && std::strcmp(v, "full") == 0) g.hot = false;

    if (+__start_melee_rb_data && +__stop_melee_rb_data > +__start_melee_rb_data)
        g.regions.push_back({"data", __start_melee_rb_data, size_t(__stop_melee_rb_data - __start_melee_rb_data)});
    if (+__start_melee_rb_bss && +__stop_melee_rb_bss > +__start_melee_rb_bss)
        g.regions.push_back({"bss", __start_melee_rb_bss, size_t(__stop_melee_rb_bss - __start_melee_rb_bss)});
    if (g.mem1 && MEM1Start && MEM1End > MEM1Start)
        g.regions.push_back({"mem1", static_cast<char*>(MEM1Start),
                             size_t(static_cast<char*>(MEM1End) - static_cast<char*>(MEM1Start))});
    for (const Region& r : g.regions) g.total_bytes += r.size;
    if (g.hot && g.mem1 && MEM1Start && (g.pagestat || g.diag)) g.hot = false; // those compare all of MEM1
    if (g.hot && g.mem1 && MEM1Start) {
        const char* want = std::getenv("MELEE_ROLLBACK_SYNCTEST");
        const char* online = std::getenv("MELEE_ONLINE_ROLLBACK");
        const bool needed = (want && *want && *want != '0') || (online && *online && *online != '0');
        if (needed && !hotpages::setup(static_cast<char*>(MEM1Start),
                                       size_t(static_cast<char*>(MEM1End) - static_cast<char*>(MEM1Start)))) g.hot = false;
        if (!needed) g.hot = false;
        if (g.hot) {
            // on by default (device qualification: ~4000 sync cycles, 0 bad); =0 turns it off.
            const char* hg_env = std::getenv("MELEE_ROLLBACK_HOT_GLOBALS");
            const char* hg = (hg_env && *hg_env == '0') ? "0" : "1";
            if (*hg == '1')
                for (Region& r : g.regions)
                    if (!std::strcmp(r.name, "data") || !std::strcmp(r.name, "bss"))
                        hotpages::add_range(r.base, r.size, true, &r.hot_lo, &r.hot_hi);
            if (!hotpages::finish()) g.hot = false;
            else if (*hg == '1') log_line("[rollback] hot globals: data/bss pages tracked like MEM1");
        }
    }

    {
        char* bss = nullptr; char* data = nullptr;
        for (Region& r : g.regions) {
            if (!std::strcmp(r.name, "bss")) bss = r.base;
            if (!std::strcmp(r.name, "data")) data = r.base;
        }
        watch::init(g.mem1 && MEM1Start ? static_cast<char*>(MEM1Start) : nullptr, bss, data);
    }
    proctrace::init(MEM1Start ? static_cast<char*>(MEM1Start) : nullptr);
    if (const char* v = std::getenv("MELEE_SLOW_FRAME_MS")) {
        slowframe::ms = std::atof(v);
        melee_native_slow_on = slowframe::ms > 0;
        if (melee_native_slow_on) std::fprintf(stderr, "[slow-frame] logging live logic frames of %.1f ms or more\n", slowframe::ms);
    }
    if (watch::on) {
        if (g.hot) log_line("[rb-watch] needs MELEE_ROLLBACK_SNAP=full; off");
        if (g.hot) watch::on = false; else { hotpages::install_handler(); log_line("[rb-watch] on"); }
    }
    if (g.synctest && !MeleeNativeDeterministicIO()) {
        log_line("[rollback] sync test needs deterministic mode (MELEE_DETERMINISTIC_IO=1); off");
        g.synctest = 0;
    }
    if (g.timing || g.synctest) {
        char line[512];
        int n = std::snprintf(line, sizeof line, "[rollback] init: synctest=%d period=%d diag=%d timing=%d mem1=%s snapshot=%.2f MB (",
                              g.synctest, g.period, g.diag ? 1 : 0, g.timing ? 1 : 0, g.hot ? "hot" : "full",
                              g.total_bytes / 1048576.0);
        for (size_t i = 0; i < g.regions.size() && n < (int) sizeof line - 40; ++i)
            n += std::snprintf(line + n, sizeof line - n, "%s%s %.2f MB", i ? ", " : "", g.regions[i].name,
                               g.regions[i].size / 1048576.0);
        std::snprintf(line + n, sizeof line - n, ")");
        log_line(line);
    }
    {
        const char* online = std::getenv("MELEE_ONLINE_ROLLBACK");
        if (g.synctest || (online && *online && *online != '0')) watchdog::start();
    }
    if (g.synctest) {
        alloc_snapshot(g.start);
        if (g.diag) alloc_snapshot(g.live);
        g.polls.assign(g.synctest, std::vector<char>(MeleeNativeRollbackPollSize()));
        g.hashes.assign(g.synctest, 0);
        g.pad_queue.resize(MeleeNativeRollbackPadQueueSave(nullptr, 0) + 1024);
    }
}

bool is_mem1(size_t i) { return std::strcmp(g.regions[i].name, "mem1") == 0; }

void alloc_snapshot(Snapshot& s) {
    s.data.resize(g.regions.size());
    for (size_t i = 0; i < g.regions.size(); ++i)
        if (!(g.hot && is_mem1(i))) s.data[i].resize(g.regions[i].size);
    if (g.hot && !s.hot) {
        void* p = mmap(nullptr, hotpages::pages * hotpages::kPage, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        s.hot = p == MAP_FAILED ? nullptr : static_cast<char*>(p);
    }
}

// DVD handles (Aurora's per-open command data) live on the host heap, but the DVDFileInfo that points to one
// is game state. A file closed in frames a restore undoes comes back open (R3 crash: a second
// DVDClose deleted a freed handle). Closed handles wait here until no snapshot taken before the close can
// still be restored.
namespace dvd_graveyard {
uint64_t capture_seq = 0;
std::vector<std::pair<void*, uint64_t>> closed; // handle, capture_seq when closed
void on_close(void* handle) {
    for (auto& e : closed)
        if (e.first == handle) { e.second = capture_seq; return; } // closed again after a restore
    closed.emplace_back(handle, capture_seq);
}
// Delete handles closed after every snapshot that can still be restored (oldest_seq = that oldest one).
void flush(uint64_t oldest_seq) {
    size_t k = 0;
    for (auto& e : closed) {
        if (e.second < oldest_seq && aurora_dvd_delete_handle) aurora_dvd_delete_handle(e.first);
        else closed[k++] = e;
    }
    closed.resize(k);
}
} // namespace dvd_graveyard

void capture(Snapshot& s) {
    watchdog::phase = 1;
    for (size_t i = 0; i < g.regions.size(); ++i) {
        if (s.data[i].empty()) continue;
        const Region& r = g.regions[i];
        if (g.hot && r.hot_hi > r.hot_lo) { // only the partial edge pages
            std::memcpy(s.data[i].data(), r.base, size_t(r.hot_lo - r.base));
            std::memcpy(s.data[i].data() + (r.hot_hi - r.base), r.hot_hi, size_t(r.base + r.size - r.hot_hi));
        } else {
            std::memcpy(s.data[i].data(), r.base, r.size);
        }
    }
    if (g.hot) {
        hotpages::arm();
        const size_t n = hotpages::count.load(std::memory_order_acquire);
        for (size_t k = 0; k < n; ++k)
            std::memcpy(s.hot + k * hotpages::kPage, hotpages::addr(hotpages::order[k]), hotpages::kPage);
        s.hot_count = n;
    }
    s.audio_phase = MeleeNativeAudioTickPhase ? MeleeNativeAudioTickPhase() : 0;
    {
        unsigned used = 0;
        const char* arena = static_cast<const char*>(MeleeNativeFObjArena(&used));
        if (arena) s.fobj.assign(arena, arena + used); else s.fobj.clear();
    }
    s.archive_mark = MeleeNativeArchiveJournalMark();
    s.alarm_count = MeleeNativeAlarmSave(s.alarm_ptrs, s.alarm_copies, Snapshot::kAlarms);
    s.seq = ++dvd_graveyard::capture_seq;
    if (&aurora_dvd_close_hook != nullptr && !aurora_dvd_close_hook) aurora_dvd_close_hook = dvd_graveyard::on_close;
    watchdog::phase = 0;
    s.valid = true;
    trim_archive_journal();
}

void restore(const Snapshot& s) {
    watchdog::phase = 2;
    for (size_t i = 0; i < g.regions.size(); ++i) {
        if (s.data[i].empty()) continue;
        const Region& r = g.regions[i];
        if (g.hot && r.hot_hi > r.hot_lo) {
            std::memcpy(r.base, s.data[i].data(), size_t(r.hot_lo - r.base));
            std::memcpy(r.hot_hi, s.data[i].data() + (r.hot_hi - r.base), size_t(r.base + r.size - r.hot_hi));
        } else {
            std::memcpy(r.base, s.data[i].data(), r.size);
        }
    }
    if (g.hot) {
        const size_t n = hotpages::count.load(std::memory_order_acquire);
        for (size_t k = 0; k < n; ++k) {
            char* dst = hotpages::addr(hotpages::order[k]);
            const char* src = k < s.hot_count ? s.hot + k * hotpages::kPage : hotpages::pre + k * hotpages::kPage;
            std::memcpy(dst, src, hotpages::kPage);
        }
    }
    if (MeleeNativeAudioSetTickPhase) MeleeNativeAudioSetTickPhase(s.audio_phase);
    MeleeNativeAlarmRestore(s.alarm_ptrs, s.alarm_copies, s.alarm_count);
    if (!s.fobj.empty()) {
        unsigned used = 0;
        char* arena = static_cast<char*>(MeleeNativeFObjArena(&used)); // used = the restored top now
        if (arena) std::memcpy(arena, s.fobj.data(), s.fobj.size());
    }
    if (const unsigned dropped = MeleeNativeDeferredIODiscard()) {
        ++g.io_discards;
        if (g.io_discards <= 5) std::fprintf(stderr, "[rollback] restore dropped %u pending I/O completions of undone frames\n", dropped);
    }
    watchdog::phase = 0;
    if (MeleeNativeArchiveJournalUndo(s.archive_mark) != 0)
        std::fprintf(stderr, "[rollback] archive journal already trimmed past this snapshot\n");
}

// Diag: where does the re-simulated state differ from the state the normal frames produced?
void compare_with_live() {
    double t0 = now_ms();
    size_t diff_bytes = 0;
    unsigned runs = 0, printed = 0;
    Dl_info info{};
    const char* fbase = nullptr;
    if (dladdr(reinterpret_cast<void*>(&init), &info)) fbase = static_cast<const char*>(info.dli_fbase);
    for (size_t i = 0; i < g.regions.size(); ++i) {
        const char* a = g.live.data[i].data();
        const char* b = g.regions[i].base;
        size_t n = g.regions[i].size, j = 0;
        while (j < n) {
            // fast skip of equal 4 KB blocks
            if ((j & 4095) == 0 && j + 4096 <= n && std::memcmp(a + j, b + j, 4096) == 0) { j += 4096; continue; }
            if (a[j] == b[j]) { ++j; continue; }
            size_t s = j, last = j;
            while (j < n && j - last < 16) { if (a[j] != b[j]) { last = j; ++diff_bytes; } ++j; }
            ++runs;
            if (printed < 40) {
                ++printed;
                char line[384];
                int ln = std::snprintf(line, sizeof line, "[rollback-diff] %s +0x%zx len %zu (image 0x%zx)", g.regions[i].name, s,
                              last - s + 1, i < 2 && fbase ? size_t(g.regions[i].base + s - fbase) : size_t(0));
                // name the game object a MEM1 difference sits in (GObj / JObj / DObj / user data).
                if (!std::strcmp(g.regions[i].name, "mem1") && ln > 0 && ln < (int) sizeof line - 8) {
                    char desc[200];
                    if (MeleeNativeDescribeAddr(b + s, desc, sizeof desc))
                        std::snprintf(line + ln, sizeof line - ln, " = %s", desc);
                }
                log_line(line);
            }
        }
    }
    g.diffcmp.add(now_ms() - t0);
    char line[160];
    std::snprintf(line, sizeof line, "[rollback-diff] cycle %u: %zu bytes differ in %u runs", g.cycles, diff_bytes, runs);
    log_line(line);
}

// PAGESTAT: pages the K normal frames changed since the cycle's snapshot (before any restore).
void page_stat() {
    char line[900];
    int n = std::snprintf(line, sizeof line, "[rollback-pages] cycle %u K=%d:", g.cycles, g.synctest);
    for (size_t i = 0; i < g.regions.size(); ++i) {
        const char* a = g.start.data[i].data();
        const char* b = g.regions[i].base;
        const size_t pages = (g.regions[i].size + 4095) / 4096;
        size_t dirty = 0;
        for (size_t pg = 0; pg < pages; ++pg) {
            const size_t off = pg * 4096, len = std::min<size_t>(4096, g.regions[i].size - off);
            if (std::memcmp(a + off, b + off, len) != 0) ++dirty;
        }
        n += std::snprintf(line + n, sizeof line - n, " %s %zu/%zu", g.regions[i].name, dirty, pages);
    }
    log_line(line);
    // Every 10th cycle: the changed MEM1 ranges in 64 KB blocks (where the game writes).
    if (g.cycles % 10 != 1) return;
    for (size_t i = 0; i < g.regions.size(); ++i) {
        if (std::strcmp(g.regions[i].name, "mem1") != 0) continue;
        n = std::snprintf(line, sizeof line, "[rollback-pages] mem1 64K blocks with changes:");
        const size_t blocks = (g.regions[i].size + 65535) / 65536;
        for (size_t bl = 0; bl < blocks && n < (int) sizeof line - 24; ++bl) {
            const size_t off = bl * 65536, len = std::min<size_t>(65536, g.regions[i].size - off);
            size_t d = 0;
            for (size_t o = 0; o < len; o += 4096)
                if (std::memcmp(g.start.data[i].data() + off + o, g.regions[i].base + off + o, std::min<size_t>(4096, len - o)) != 0) ++d;
            if (d) n += std::snprintf(line + n, sizeof line - n, " %zx:%zu", bl, d);
        }
        log_line(line);
    }
}

void run_cycle_check() {
    ++g.cycles;
    if (g.pagestat) page_stat();
    if (g.diag) capture(g.live);
    MeleeNativeRollbackPadQueueSave(g.pad_queue.data(), g.pad_queue.size());

    double t0 = now_ms();
    restore(g.start);
    g.load.add(now_ms() - t0);

    int bad_at = -1;
    unsigned got_bad = 0, want_bad = 0;
    melee_native_resimulating = 1;
    if (g.perturb) {
        std::vector<char> poll;
        for (int j = 0; j < g.synctest; ++j) {
            poll = g.polls[j];
            for (int port = 0; port < 4; ++port) {
                if (!(g.perturb & (1u << port)) || 12 * port + 11 > int(poll.size())) continue;
                char* p = poll.data() + 12 * port;
                p[0] ^= 0x01;                                    // toggle A
                p[2] = static_cast<char>(p[2] == 0 ? 0x60 : -p[2]); // stick x the other way
                p[3] = static_cast<char>(-p[3]);
            }
            watchdog::phase = 3;
            MeleeNativeRollbackRunFrame(poll.data());
        }
        watchdog::phase = 0;
        restore(g.start);
    }
    for (int j = 0; j < g.synctest; ++j) {
        double t1 = now_ms();
        watchdog::phase = 3;
        MeleeNativeRollbackRunFrame(g.polls[j].data());
        watchdog::phase = 4;
        g.resim.add(now_ms() - t1);
        unsigned h = MeleeNativeStateHash();
        ++g.frames_checked;
        if (h != g.hashes[j]) {
            ++g.frames_bad;
            if (bad_at < 0) { bad_at = j; got_bad = h; want_bad = g.hashes[j]; }
        }
    }
    melee_native_resimulating = 0;
    watchdog::phase = 0;
    MeleeNativeRollbackPadQueueRestore(g.pad_queue.data());

    if (bad_at < 0) ++g.cycles_ok; else ++g.cycles_bad;
    if (bad_at >= 0 || g.cycles <= 3 || g.cycles % 50 == 0) {
        char line[256];
        std::snprintf(line, sizeof line, "[rollback] cycle %u scene-frame %u: %s (resim %d frames, first bad %d: %08x vs %08x)",
                      g.cycles, g.frames_in_scene, bad_at < 0 ? "OK" : "MISMATCH", g.synctest, bad_at, got_bad, want_bad);
        log_line(line);
    }
    if (g.diag) compare_with_live();
}

void online_report(char* out, size_t cap);

void timing_report() {
    if (!g.timing || ++g.timing_frames < 300) return;
    char line[1024];
    int n = std::snprintf(line, sizeof line,
                          "[sim-timing] scene=%d frames=%u sim avg=%.2f p95=%.2f max=%.2f | render avg=%.2f p95=%.2f max=%.2f",
                          g.scene, g.timing_frames, g.sim.avg(), g.sim.pct(0.95), g.sim.max(), g.render.avg(),
                          g.render.pct(0.95), g.render.max());
    if (g.synctest || g.online)
        n += std::snprintf(line + n, sizeof line - n,
                           " | rb cycles=%u ok=%u bad=%u aborted=%u frames-bad=%u/%u save avg=%.2f max=%.2f load avg=%.2f max=%.2f"
                           " resim/frame avg=%.2f p95=%.2f max=%.2f",
                           g.cycles, g.cycles_ok, g.cycles_bad, g.aborted, g.frames_bad, g.frames_checked, g.save.avg(),
                           g.save.max(), g.load.avg(), g.load.max(), g.resim.avg(), g.resim.pct(0.95), g.resim.max());
    if (g.hot) n += std::snprintf(line + n, sizeof line - n, " hot_pages=%zu faults=%lu", hotpages::count.load(),
                                  hotpages::faults);
    if (g.synctest || g.online) n += std::snprintf(line + n, sizeof line - n, " fobj_arena=%uK io_skips=%u io_discards=%u",
                                                   MeleeNativeFObjArenaUsed() / 1024, g.io_skips, g.io_discards);
    if (g.online && n < int(sizeof line)) online_report(line + n, sizeof line - n);
    if (g.diag) std::snprintf(line + n, sizeof line - n, " diffcmp avg=%.2f", g.diffcmp.avg());
    log_line(line);
    g.timing_frames = 0;
    g.sim.clear(); g.render.clear(); g.save.clear(); g.load.clear(); g.resim.clear(); g.diffcmp.clear();
}

void abort_cycle() {
    if (g.active) ++g.aborted;
    g.active = false;
}

// ---- online rollback (MELEE_ONLINE_ROLLBACK=N on both devices) -----------------------------------
// The netplay session hands the game a predicted remote pad instead of waiting (inside a match, at
// most N polls ahead of the last real one). Each frame that consumes a guessed poll is preceded by a
// snapshot. After every frame the session reports the earliest wrong guess; then the snapshot of
// that frame is restored and the frames up to now are re-run with the real pads (and fresh guesses
// for polls still unknown), without drawing, inside this one frame.
constexpr unsigned kRawRing = 64;
struct Online {
    unsigned window = 0;
    bool allowed = false;
    int remote_port = 1;
    unsigned remote_mask = 0;            // 3-4 players: every other device's port (bit n = port n)
    bool multi = false;                  // more than one remote port
    std::vector<Snapshot> ring;          // window + 1 snapshots
    std::vector<int64_t> ring_poll;      // which poll each snapshot precedes (-1 = free)
    std::vector<std::vector<char>> raw;  // the raw poll each frame consumed, by poll index
    std::vector<int64_t> raw_poll;
    int64_t cur_poll = -1;
    bool cur_real = false;
    unsigned rollbacks = 0, impossible = 0;
    unsigned guessed_frames = 0, future_mispredicts = 0, queue_n = 0, lag_n = 0;
    uint64_t queue_sum = 0;
    int64_t lag_sum = 0;
    Series depth_ms;
} on;

uint32_t poll_tag(const char* raw) {
    // byte 11 of each of the four 12-byte PADStatus entries (netplay.cpp writes it)
    return uint32_t(uint8_t(raw[11])) | uint32_t(uint8_t(raw[23])) << 8 | uint32_t(uint8_t(raw[35])) << 16 |
           uint32_t(uint8_t(raw[47])) << 24;
}

// once the session ends (peer lost: the game plays on offline), no snapshot can ever be restored.
// Before, the ring kept its last snapshots and nothing trimmed after them, so the archive journal and the
// closed-DVD-handle graveyard grew for the rest of the run (a joiner after its peer left: journal 79 -> 2098,
// graveyard 5 -> 260, heap +26 MB). Drop the ring, stop journaling, delete waiting handles, let closes
// delete at once again, and give the heap back.
void online_teardown() {
    std::fill(on.ring_poll.begin(), on.ring_poll.end(), -1);
    for (Snapshot& sn : on.ring) sn.valid = false;
    melee_native_frame_unconfirmed = 0;
    if (!g.synctest) {
        MeleeNativeArchiveJournalTrim(SIZE_MAX, 0);
        dvd_graveyard::flush(UINT64_MAX);
        if (&aurora_dvd_close_hook != nullptr) aurora_dvd_close_hook = nullptr;
        if (g.hot) hotpages::disarm();
    }
    g.online = false;
    log_line("[rollback] online session ended: rollback state freed");
    ::release_heap();
}

bool online_init() {
    if (!MeleeNativeNetplayRollbackFrames || MeleeNativeRollbackPollSize() != 48) return false;
    const unsigned n = MeleeNativeNetplayRollbackFrames();
    if (n == 0) {
        if (on.window != 0) online_teardown(); // connection lost (or rollback ended): free its state
        on.window = 0;
        return false;
    }
    if (on.window == n) return true;
    on.window = n;
    g.online = true;
    g.timing = true;
    on.remote_port = MeleeNativeNetplayRemotePort();
    on.remote_mask = MeleeNativeNetplayRemotePortMask ? unsigned(MeleeNativeNetplayRemotePortMask()) & 0xFu : 0u;
    if (on.remote_mask == 0 || !MeleeNativeNetplayRemotePadPort) on.remote_mask = 1u << on.remote_port;
    on.multi = (on.remote_mask & (on.remote_mask - 1)) != 0;
    on.ring.assign(n + 1, Snapshot{});
    for (Snapshot& sn : on.ring) alloc_snapshot(sn);
    on.ring_poll.assign(n + 1, -1);
    on.raw.assign(kRawRing, std::vector<char>(48));
    on.raw_poll.assign(kRawRing, -1);
    if (g.pad_queue.empty()) g.pad_queue.resize(MeleeNativeRollbackPadQueueSave(nullptr, 0) + 1024);
    char line[200];
    if (on.multi)
        std::snprintf(line, sizeof line, "[rollback] online: window %u frames, %u snapshots of %.2f MB, remote ports%s%s%s%s", n,
                      n + 1, g.total_bytes / 1048576.0, (on.remote_mask & 1) ? " 1" : "", (on.remote_mask & 2) ? " 2" : "",
                      (on.remote_mask & 4) ? " 3" : "", (on.remote_mask & 8) ? " 4" : "");
    else
        std::snprintf(line, sizeof line, "[rollback] online: window %u frames, %u snapshots of %.2f MB, remote port %d", n,
                      n + 1, g.total_bytes / 1048576.0, on.remote_port + 1);
    log_line(line);
    return true;
}

// MELEE_ROLLBACK_TRACE=lo-hi (logic frames): one line per frame run in that range, live or re-run, with the
// poll it consumed, both players' pads as used and the state hash after it, to diff two devices after a desync.
// Only lines with real=1 (both pads known) must match between the devices.
struct Trace { unsigned lo = 0, hi = 0; bool init = false; } trace;
bool tracing() {
    if (!trace.init) {
        trace.init = true;
        if (const char* v = std::getenv("MELEE_ROLLBACK_TRACE")) std::sscanf(v, "%u-%u", &trace.lo, &trace.hi);
    }
    return trace.hi && melee_native_logic_frames + 1 >= trace.lo && melee_native_logic_frames + 1 <= trace.hi;
}
void trace_frame(const char* kind, uint32_t poll, const char* raw, bool real) {
    char line[420];
    int n = std::snprintf(line, sizeof line, "[rb-trace] %s f=%u poll=%u real=%d pads=", kind, melee_native_logic_frames, poll,
                          real ? 1 : 0);
    const int ports = on.multi ? 4 : 2; // 4-player sessions trace all four pads
    for (int port = 0; port < ports; ++port) {
        for (int b = 0; b < 11 && n < (int) sizeof line - 4; ++b)
            n += std::snprintf(line + n, sizeof line - n, "%02x", uint8_t(raw[12 * port + b]));
        if (port + 1 < ports) n += std::snprintf(line + n, sizeof line - n, "/");
    }
    // what the hash is made of, the game RNG and the render count, so two devices' traces show
    // which part split first and whether one side drew a frame the other skipped.
    unsigned parts[8];
    MeleeNativeStateHashParts(parts);
    std::snprintf(line + n, sizeof line - n, " hash=%08x seed=%08x rd=%u r=%u parts=%08x,%08x,%08x,%08x/%08x,%08x,%08x,%08x",
                  MeleeNativeStateHash(), HSD_RandSeedPtr ? *HSD_RandSeedPtr : 0u,
                  &melee_native_game_rand_draws ? melee_native_game_rand_draws : 0u, melee_native_game_renders,
                  parts[0], parts[1], parts[2], parts[3], parts[4], parts[5], parts[6], parts[7]);
    log_line(line);
}

// Put the best-known remote pad for this poll into the raw entry; true when it is the real one.
bool patch_remote(char* raw, uint32_t poll) {
    char pad[12];
    if (!on.multi) {
        const bool real = MeleeNativeNetplayRemotePad(poll, pad) != 0;
        std::memcpy(raw + 12 * on.remote_port, pad, 11); // byte 11 keeps the tag
        return real;
    }
    // 3-4 players: every remote port; the frame is real only when all of them are.
    bool real = true;
    for (int port = 0; port < 4; ++port) {
        if (!(on.remote_mask & (1u << port))) continue;
        if (MeleeNativeNetplayRemotePadPort(port, poll, pad) == 0) real = false;
        std::memcpy(raw + 12 * port, pad, 11);
    }
    return real;
}

void save_before(uint32_t poll) {
    const size_t slot = poll % on.ring.size();
    double t0 = now_ms();
    capture(on.ring[slot]);
    g.save.add(now_ms() - t0);
    on.ring_poll[slot] = poll;
}

void online_pre() {
    // Prediction only inside a match, where the rollback hooks own the loop.
    // ...and never while a disc read or ARAM copy is due to complete: those are host events that a
    // rollback could not replay.
    const bool allow = in_match() && g.frames_in_scene >= 2 && !MeleeNativeDeferredIOPending();
    if (allow != on.allowed) { on.allowed = allow; MeleeNativeNetplaySetPrediction(allow ? 1 : 0); }
    on.cur_poll = -1;
    melee_native_frame_unconfirmed = 0;
    char* raw = static_cast<char*>(MeleeNativeRollbackNextPoll());
    if (!raw) return;
    const uint32_t p = poll_tag(raw);
    // forget snapshots too old to ever be restored (a rollback only goes back inside the window;
    // netplay waits before a guess can fall out of it). A slot is reused only by a later guessed frame,
    // so without this an old snapshot could pin archive journal entries and closed DVD handles (trim).
    for (size_t i = 0; i < on.ring_poll.size(); ++i)
        if (on.ring_poll[i] >= 0 && int64_t(p) - on.ring_poll[i] > int64_t(2 * on.window + 2)) on.ring_poll[i] = -1;
    const bool real = patch_remote(raw, p);
    if (!real) { save_before(p); ++on.guessed_frames; }
    on.queue_sum += MeleeNativeRollbackQueueCount(); ++on.queue_n;
    if (on.lag_n < 64) { on.lag_sum += int64_t(MeleeNativeNetplayPolls()) - 1 - int64_t(p); ++on.lag_n; }
    melee_native_frame_unconfirmed = (!real || MeleeNativeNetplayAnyUnconfirmed()) ? 1 : 0;
    std::memcpy(on.raw[p % kRawRing].data(), raw, 48);
    on.raw_poll[p % kRawRing] = p;
    on.cur_poll = p;
    on.cur_real = real && !MeleeNativeNetplayAnyUnconfirmed();
}

void online_rollback(uint32_t q, uint32_t last) {
    const size_t slot = q % on.ring.size();
    if (on.ring_poll[slot] != int64_t(q)) {
        ++on.impossible;
        char line[160];
        std::snprintf(line, sizeof line, "[rollback] no snapshot for poll %u (have %lld): cannot roll back, expect a desync",
                      q, (long long) on.ring_poll[slot]);
        log_line(line);
        return;
    }
    double t0 = now_ms();
    MeleeNativeRollbackPadQueueSave(g.pad_queue.data(), g.pad_queue.size());
    restore(on.ring[slot]);
    melee_native_resimulating = 1;
    bool all_real = true;
    for (uint32_t r = q; r <= last; ++r) {
        std::vector<char>& raw = on.raw[r % kRawRing];
        if (on.raw_poll[r % kRawRing] != int64_t(r)) { log_line("[rollback] lost a recorded poll; stopping resim"); break; }
        const bool real = patch_remote(raw.data(), r);
        if (!real) { all_real = false; if (r != q) save_before(r); } // q's snapshot is the one just loaded
        melee_native_frame_unconfirmed = all_real ? 0 : 1;
        watchdog::phase = 3;
        MeleeNativeRollbackRunFrame(raw.data());
        watchdog::phase = 6;
        if (trace.hi && melee_native_logic_frames >= trace.lo && melee_native_logic_frames <= trace.hi)
            trace_frame("resim", r, raw.data(), all_real);
        if (all_real && MeleeNativeNetplayFrameHash)
            MeleeNativeNetplayFrameHash(melee_native_logic_frames, MeleeNativeStateHash());
    }
    melee_native_resimulating = 0;
    watchdog::phase = 0;
    MeleeNativeRollbackPadQueueRestore(g.pad_queue.data());
    const unsigned depth = last - q + 1;
    ++on.rollbacks;
    if (MeleeNativeNetplayNoteRollback) MeleeNativeNetplayNoteRollback(depth);
    const double ms = now_ms() - t0;
    on.depth_ms.add(ms);
    g.resim.add(ms / depth);
    if (on.rollbacks <= 5 || on.rollbacks % 100 == 0) {
        char line[160];
        std::snprintf(line, sizeof line, "[rollback] #%u: polls %u..%u (%u frames) in %.2f ms", on.rollbacks, q, last, depth, ms);
        log_line(line);
    }
}

void online_post() {
    if (on.cur_poll < 0) return;
    const uint32_t last = uint32_t(on.cur_poll);
    if (tracing() || (trace.hi && melee_native_logic_frames >= trace.lo && melee_native_logic_frames <= trace.hi))
        trace_frame("live", last, on.raw[last % kRawRing].data(), on.cur_real);
    int64_t q = MeleeNativeNetplayFirstMispredict();
    // Never leave the scene on a guess: wait for the real pads first (end of the match, pause to menu).
    if (q < 0 && MeleeNativeRollbackSceneEnding() && MeleeNativeNetplayAnyUnconfirmed()) {
        MeleeNativeNetplayWaitRemote(last);
        q = MeleeNativeNetplayFirstMispredict();
    }
    if (q >= 0 && uint64_t(q) > last) ++on.future_mispredicts; // not consumed yet: fixed at its frame
    if (q >= 0 && uint64_t(q) <= last) online_rollback(uint32_t(q), last);
}

void online_report(char* out, size_t cap) {
    if (g.online) { // where online memory goes (rss growth on long online sessions)
        size_t je = 0, la = 0, st = 0;
        MeleeNativeArchiveJournalStats(&je, &la, &st);
        size_t ac = 0, ab = 0;
        MeleeNativeArchiveStats(&ac, &ab);
        struct mallinfo2 mi = mallinfo2();
        long rss_kb = 0;
        if (FILE* f = std::fopen("/proc/self/statm", "r")) { long a, b; if (std::fscanf(f, "%ld %ld", &a, &b) == 2) rss_kb = b * 4; std::fclose(f); }
        unsigned ring_live = 0;
        int64_t oldest = INT64_MAX;
        for (size_t i = 0; i < on.ring_poll.size(); ++i)
            if (on.ring_poll[i] >= 0) { ++ring_live; oldest = std::min<int64_t>(oldest, on.ring_poll[i]); }
        std::fprintf(stderr, "[rb-mem] rss_kb=%ld heap_used_kb=%zu heap_arena_kb=%zu mmap_kb=%zu free_kb=%zu journal=%zu archives=%zu storage=%zu"
                             " archive_kb=%zu graveyard=%zu ring_live=%u oldest_age=%lld\n",
                     rss_kb, mi.uordblks / 1024, mi.arena / 1024, mi.hblkhd / 1024, mi.fordblks / 1024, je, la, st, ab / 1024,
                     dvd_graveyard::closed.size(), ring_live,
                     oldest == INT64_MAX ? -1LL : (long long) (on.cur_poll - oldest));
    }
    std::snprintf(out, cap,
                  " | online guessed_frames=%u future_mispredicts=%u rollbacks=%u impossible=%u queue avg=%.2f poll_lag avg=%.1f",
                  on.guessed_frames, on.future_mispredicts, on.rollbacks, on.impossible,
                  on.queue_n ? double(on.queue_sum) / on.queue_n : 0.0, on.lag_n ? double(on.lag_sum) / on.lag_n : 0.0);
    on.queue_sum = 0; on.queue_n = 0; on.lag_sum = 0; on.lag_n = 0;
}

// Old host archives may be freed once no snapshot that can still be restored goes back before them.
void trim_archive_journal() {
    size_t oldest = SIZE_MAX;
    if (g.active && g.start.valid) oldest = std::min(oldest, g.start.archive_mark);
    for (size_t i = 0; i < on.ring.size(); ++i)
        if (on.ring_poll[i] >= 0 && on.ring[i].valid) oldest = std::min(oldest, on.ring[i].archive_mark);
    if (oldest == SIZE_MAX) oldest = MeleeNativeArchiveJournalMark(); // only the snapshot just taken
    MeleeNativeArchiveJournalTrim(oldest, 1);
    uint64_t oldest_seq = dvd_graveyard::capture_seq;
    if (g.active && g.start.valid) oldest_seq = std::min(oldest_seq, g.start.seq);
    for (size_t i = 0; i < on.ring.size(); ++i)
        if (on.ring_poll[i] >= 0 && on.ring[i].valid) oldest_seq = std::min(oldest_seq, on.ring[i].seq);
    dvd_graveyard::flush(oldest_seq);
}

} // namespace

static unsigned cycle_n = 0;

// give freed heap back to the system at every scene change. Long online play grew rss by
// ~15-20 MB per match: glibc kept the memory the old scene freed (arena 151 -> 164 MB, 29 -> 40 MB free
// inside it), not a leak. malloc_trim(0) returns free pages of every arena (a few ms, during a load).
// MELEE_MALLOC_TRIM=0 turns it off; MELEE_MALLOC_ARENAS=N caps glibc's per-thread arenas (default: glibc's).
static void release_heap() {
    static int on = -1;
    if (on < 0) {
        const char* v = std::getenv("MELEE_MALLOC_TRIM");
        on = !(v && *v == '0');
        if (const char* a = std::getenv("MELEE_MALLOC_ARENAS")) {
            const int n = std::atoi(a);
            if (n > 0) mallopt(M_ARENA_MAX, n);
        }
    }
    if (!on) return;
    // the trim took 17-36 ms on the game thread at every scene change on an H700, right in
    // the match-start / match-end windows. It now runs on a short-lived detached thread (one at a time;
    // game memory lives in MEM1, so nothing the game simulates depends on it). MELEE_MALLOC_TRIM=sync = old.
    static const bool sync = [] { const char* v = std::getenv("MELEE_MALLOC_TRIM"); return v && std::strcmp(v, "sync") == 0; }();
    static std::atomic<bool> busy{false};
    auto trim = [] {
        const double t0 = now_ms();
        struct mallinfo2 before = mallinfo2();
        malloc_trim(0);
        struct mallinfo2 after = mallinfo2();
        char line[220];
        std::snprintf(line, sizeof line, "[rb-mem] scene change: malloc_trim %.1f ms%s, heap used %zu kB, arena %zu -> %zu kB, free %zu -> %zu kB",
                      now_ms() - t0, sync ? "" : " (background)", after.uordblks / 1024, before.arena / 1024, after.arena / 1024,
                      before.fordblks / 1024, after.fordblks / 1024);
        log_line(line);
    };
    if (sync) { trim(); return; }
    if (busy.exchange(true)) return; // the previous trim is still running
    std::thread([trim] { trim(); busy.store(false); }).detach();
}

extern "C" int MeleeNativeRollbackInMatch(void) { return in_match() ? 1 : 0; }

extern "C" void MeleeNativeRollbackScene(int scene) {
    init();
    if (scene != g.scene) {
        proctrace::scene_base = melee_native_logic_frames;
        g.frames_in_scene = 0;
        abort_cycle();
        std::fill(on.ring_poll.begin(), on.ring_poll.end(), -1);
        MeleeNativeArchiveJournalTrim(SIZE_MAX, 0); // no snapshot of the old scene can come back
        dvd_graveyard::flush(UINT64_MAX);
        if (g.hot) hotpages::disarm();
        release_heap();
    }
    g.scene = scene;
}

extern "C" void MeleeNativeRollbackPreFrame(void) {
    init();
    watchdog::beat.fetch_add(1, std::memory_order_relaxed);
    if (melee_native_resimulating) return;
    MeleeNativePumpCardsLogic(); // card completions on a logic-frame boundary in deterministic mode
    if (online_init()) online_pre();
    if (!g.timing && !g.synctest) return;
    if (g.pre_pending) abort_cycle(); // the previous frame was skipped (test freeze)
    g.pre_pending = true;
    g.t_pre = now_ms();
    if (!g.synctest) return;
    if (!g.active) {
        if (!in_match() || g.frames_in_scene < 120 || g.frames_in_scene % g.period != 0) return;
        // A disc read or ARAM copy waiting to complete is host state a snapshot can't hold: restoring
        // it would leave the game waiting for a completion that already happened (R3/R4 freeze).
        if (MeleeNativeDeferredIOPending()) { ++g.io_skips; return; }
        double t0 = now_ms();
        capture(g.start);
        g.save.add(now_ms() - t0);
        g.active = true;
        cycle_n = 0;
        g.t_pre = now_ms(); // keep the save out of the sim time
    }
    const void* poll = MeleeNativeRollbackNextPoll();
    if (!poll) { abort_cycle(); return; }
    std::memcpy(g.polls[cycle_n].data(), poll, g.polls[cycle_n].size());
}

extern "C" void MeleeNativeRollbackPostFrame(int skipped) {
    if (melee_native_resimulating) return;
    if (on.window) online_post();
    if (!g.timing && !g.synctest) return;
    g.pre_pending = false;
    g.sim.add(now_ms() - g.t_pre);
    slow_frame_end(now_ms() - g.t_pre);
    ++g.frames_in_scene;
    if (g.active) {
        if (skipped || MeleeNativeRollbackSceneEnding()) {
            abort_cycle();
        } else {
            g.hashes[cycle_n] = MeleeNativeStateHash();
            if (++cycle_n == static_cast<unsigned>(g.synctest)) {
                run_cycle_check();
                g.active = false;
            }
        }
    }
    timing_report();
}

extern "C" void MeleeNativeRollbackRenderBegin(void) {
    if (watch::on && in_match()) watch::arm();
    if (g.timing) g.t_render = now_ms();
}

extern "C" void MeleeNativeRollbackRenderEnd(void) {
    watch::disarm();
    watchdog::beat.fetch_add(1, std::memory_order_relaxed);
    if (g.timing) g.render.add(now_ms() - g.t_render);
}

// Disc reads and other kernel writes into MEM1 announce their destination first (dvd_bridge.cpp).
extern "C" void MeleeNativeRollbackWillWrite(const void* ptr, unsigned long len) {
    if (g.hot) hotpages::will_write(ptr, len);
}
