// Stage pre-warm hooks: build a stage's (and this match's fighters') shader pipelines behind a loading screen before
// the fight's first frame. See aurora-arm lib/gfx/pipeline_cache.cpp, "Stage pre-warm" (AURORA_STAGE_PREWARM).
// gmvs.c's match setup calls MeleeNativeStagePrewarm(stage) once the stage is loaded and before the first frame;
// every scene change goes through MeleeNativeStageSceneChange. Pipelines are noted with the stage only while its
// fight scene runs, so menus never count as a stage. The Aurora calls are weak: with an Aurora that lacks them
// (or AURORA_STAGE_PREWARM unset, where they do nothing) fights start as before.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
void aurora_pipeline_set_tag(uint32_t tag) __attribute__((weak));
size_t aurora_pipeline_prewarm(uint32_t tag) __attribute__((weak));
void aurora_pipeline_prewarm_queue_only(bool on) __attribute__((weak));
bool aurora_pipeline_prewarm_step(double budget_ms, size_t* done, size_t* total) __attribute__((weak));
void aurora_pipeline_prewarm_fighters(uint64_t prewarm_bits, uint64_t record_bits) __attribute__((weak));
int Player_GetPlayerState(int slot);
int Player_GetPlayerCharacter(int slot);
void MeleeNativeStartHold(void);
}

// The prewarm also builds every pipeline noted for the fighters in this match, from any stage (a recording that
// played each fighter's moves), before the stage-only ones. Fighter bit = 38 + CSS kind (0..25); Zelda and Sheik
// bring each other. MELEE_PREWARM_FIGHTERS=0 = stage only.
// Recording: MELEE_PREWARM_FIGHTER_TAG=p1 tags new pipelines with player 1's fighter (a moveset tour; the CPU
// opponent's pipelines get it too, harmless), =all with every fighter in the match; unset = stage tag only.
static uint64_t fighter_bit(int kind) {
    return kind >= 0 && kind <= 25 ? 1ull << (38 + kind) : 0;
}
static uint64_t match_fighters(bool p1_only) {
    constexpr int kZelda = 18, kSheik = 19;
    uint64_t bits = 0;
    for (int slot = 0; slot < 6; ++slot) {
        if (!Player_GetPlayerState(slot)) continue;
        const int kind = Player_GetPlayerCharacter(slot);
        bits |= fighter_bit(kind);
        if (!p1_only && (kind == kZelda || kind == kSheik)) bits |= fighter_bit(kZelda) | fighter_bit(kSheik);
        if (p1_only) break;
    }
    return bits;
}
static void set_prewarm_fighters() {
    if (!aurora_pipeline_prewarm_fighters) return;
    static const bool on = [] { const char* v = std::getenv("MELEE_PREWARM_FIGHTERS"); return !(v && v[0] == '0'); }();
    static const int record = [] {
        const char* v = std::getenv("MELEE_PREWARM_FIGHTER_TAG");
        return !v ? 0 : std::strcmp(v, "p1") == 0 ? 1 : std::strcmp(v, "all") == 0 ? 2 : 0;
    }();
    const uint64_t pre = on ? match_fighters(false) : 0;
    const uint64_t rec = record == 1 ? match_fighters(true) : record == 2 ? match_fighters(false) : 0;
    aurora_pipeline_prewarm_fighters(pre, rec);
    if (record) std::fprintf(stderr, "[stage-prewarm] recording fighter tags 0x%llx\n", static_cast<unsigned long long>(rec >> 38));
}

// MELEE_LOAD_SCREEN (default 1): the stage prewarm only queues here; vi_runtime.cpp's next retrace wait builds the
// queue behind a loading screen before the fight's first logic frame (the fight clock waits).
// 0 = a blocking build inside the setup frame.
static bool load_screen_on() {
    static const bool on = [] { const char* v = std::getenv("MELEE_LOAD_SCREEN"); return !v || v[0] != '0'; }();
    return on;
}
static bool g_loadingPending = false;
extern "C" int MeleeNativeLoadingPending(void) { return g_loadingPending ? 1 : 0; }
extern "C" int MeleeNativeLoadingStep(double budget_ms, unsigned* done, unsigned* total) {
    size_t d = 0, t = 0;
    const bool more = aurora_pipeline_prewarm_step && aurora_pipeline_prewarm_step(budget_ms, &d, &t);
    if (done) *done = static_cast<unsigned>(d);
    if (total) *total = static_cast<unsigned>(t);
    if (!more) g_loadingPending = false;
    return more ? 1 : 0;
}

static bool g_fightSceneStarting = false;

extern "C" void MeleeNativeStagePrewarm(int stkind) {
    // The first seconds of every fight run without catch-up, prewarm or not (MELEE_START_HOLD_FRAMES).
    MeleeNativeStartHold();
    if (stkind <= 0 || stkind >= 38 || !aurora_pipeline_prewarm || !aurora_pipeline_set_tag) return;
    set_prewarm_fighters();
    if (aurora_pipeline_prewarm_queue_only) aurora_pipeline_prewarm_queue_only(load_screen_on());
    aurora_pipeline_prewarm(static_cast<uint32_t>(stkind));
    if (load_screen_on() && aurora_pipeline_prewarm_queue_only) g_loadingPending = true;
    aurora_pipeline_set_tag(static_cast<uint32_t>(stkind));
    g_fightSceneStarting = true;
}

extern "C" void MeleeNativeStageSceneChange(int scene) {
    if (!aurora_pipeline_set_tag) return;
    // The fight scene's own "ready" call comes right after its setup (which set the tag): keep it then.
    if (scene >= 0 && g_fightSceneStarting) {
        g_fightSceneStarting = false;
        return;
    }
    // The results screen records under pseudo stage 1 (StKind 1 = the unused test stage), and every fight's loading
    // screen also builds those, so the results screen does not compile ~14 pipelines at its first frame.
    aurora_pipeline_set_tag(scene == 5 ? 1u : 0u);
}
