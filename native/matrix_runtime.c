#include <melee/mn/types.h>
#include <melee/ft/forward.h>
#include <melee/pl/forward.h>
#include <melee/lb/lbdvd.h>
#include <melee/lb/types.h>
#include <dolphin/os.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sysdolphin/baselib/random.h>
#include <melee_archive.h>

static int setting(const char* name, int maximum, int current)
{
    const char* value = getenv(name);
    if (!value) return current;
    char* end;
    long parsed = strtol(value, &end, 0);
    if (!*value || *end || parsed < 0 || parsed > maximum)
        OSPanic(__FILE__, __LINE__, "Invalid matrix setting %s", name);
    return (int) parsed;
}

void MeleeNativeCheckBrinstarDamage(void);

/* 3-4 players: MELEE_ONLINE_PLAYERS=3|4 with MELEE_ONLINE_ROLE seats ports 3-4 too
 * (characters MELEE_TEST_P3 / MELEE_TEST_P4, default Falco / Marth); offline, MELEE_TEST_PLAYERS=3|4 seats
 * them as level-9 CPUs (a one-device 4-fighter rollback sync test). Otherwise 2. */
static int online_players(void)
{
    const char* v = getenv(getenv("MELEE_ONLINE_ROLE") ? "MELEE_ONLINE_PLAYERS" : "MELEE_TEST_PLAYERS");
    int n = v ? atoi(v) : 2;
    if (n < 2 || n > 4) n = 2;
    return n;
}

static int extra_character(int slot)
{
    int ckind = slot == 2 ? setting("MELEE_TEST_P3", 32, CKind_Falco) : setting("MELEE_TEST_P4", 32, CKind_Mars);
    return ckind == CKind_Seak ? CKind_Zelda : ckind;
}

void MeleeNativeTestConfigureVs(VsModeData* vs)
{
    if (!getenv("MELEE_MATRIX_TEST")) return;
    MeleeNativeCheckBrinstarDamage();
    // Menu and preload timing must not change the combat random sequence.
    const char* test_seed = getenv("MELEE_TEST_SEED");
    *HSD_RandSeedPtr = test_seed ? (u32) strtoul(test_seed, NULL, 10) : 1;
    fprintf(stderr, "[matrix] match seed=%u\n", *HSD_RandSeedPtr);
    vs->start.rules.time_limit = 30;
    vs->start.players[0].ckind = setting("MELEE_TEST_CHARACTER", 32, CKind_Fox);
    vs->start.players[1].ckind = setting("MELEE_TEST_OPPONENT", 32, CKind_Mario);
    for (unsigned i = 0; i < 2; ++i) {
        vs->start.players[i].color = 0;
        /* Rollback test: online with MELEE_ONLINE_TEST_PLAY every player is a human whose pad plays
         * itself (netplay.cpp), so real inputs cross the network. */
        vs->start.players[i].slot_type =
            (getenv("MELEE_ONLINE_ROLE") && getenv("MELEE_ONLINE_TEST_PLAY") &&
             strcmp(getenv("MELEE_ONLINE_TEST_PLAY"), "0") != 0) ? Gm_PKind_Human : Gm_PKind_Cpu;
        vs->start.players[i].cpu_level = 9;
    }
    /* 3-4 players: ports 3-4 are other devices' players too. */
    for (int i = 2; i < online_players(); ++i) {
        vs->start.players[i].ckind = extra_character(i);
        vs->start.players[i].color = 0;
        vs->start.players[i].slot_type =
            (getenv("MELEE_ONLINE_ROLE") && getenv("MELEE_ONLINE_TEST_PLAY") &&
             strcmp(getenv("MELEE_ONLINE_TEST_PLAY"), "0") != 0) ? Gm_PKind_Human : Gm_PKind_Cpu;
        vs->start.players[i].cpu_level = 9;
    }
    fprintf(stderr, "[matrix] stage=%u character=%d opponent=%d\n",
            setting("MELEE_TEST_STAGE", 328, vs->start.rules.stkind), vs->start.players[0].ckind,
            vs->start.players[1].ckind);
}

void MeleeNativeTestMatchRules(struct StartMeleeRules* rules)
{
    if (!getenv("MELEE_MATRIX_TEST") || !getenv("MELEE_TEST_RESULTS")) return;
    // EnterVs reapplies menu rules after CSS/SSS. Configure the actual timed
    // match here so the Results test exercises the normal timeout path.
    rules->time_limit = 30;
    rules->timer_enabled = 1;
    rules->timer_counts_up = 0;
    rules->match_kind = 0;
    rules->is_stock = 0;
    fprintf(stderr, "[matrix] timed Results test: %u seconds\n", rules->time_limit);
}

void MeleeNativeTestStage(VsModeData* vs)
{
    if (getenv("MELEE_MATRIX_TEST"))
        vs->start.rules.stkind = setting("MELEE_TEST_STAGE", 328, vs->start.rules.stkind);
}

/* puppet_runtime.c: a mode playlist (MELEE_TEST_MODES) seats its own players. */
int MeleeNativePuppetPrepareVsCss(CSSData* css);
int MeleeNativePuppetDirects(void);
void MeleeNativePuppetTick(void);
void MeleeNativePuppetScene(void);

void MeleeNativeTestPrepareCss(CSSData* css)
{
    if (MeleeNativePuppetPrepareVsCss(css)) return;
    if (!getenv("MELEE_MATRIX_TEST")) return;
    css->vs.start.players[0].ckind = setting("MELEE_TEST_CHARACTER", 32, CKind_Fox);
    if (css->vs.start.players[0].ckind == CKind_Seak)
        css->vs.start.players[0].ckind = CKind_Zelda;
    css->vs.start.players[0].color = 0;
    css->vs.start.players[0].slot_type = Gm_PKind_Human;
    css->vs.start.players[1].ckind = setting("MELEE_TEST_OPPONENT", 32, CKind_Mario);
    if (css->vs.start.players[1].ckind == CKind_Seak)
        css->vs.start.players[1].ckind = CKind_Zelda;
    css->vs.start.players[1].color = 0;
    /* Online test runs: the second port is the other device's player, not a CPU. */
    css->vs.start.players[1].slot_type = getenv("MELEE_ONLINE_ROLE") ? Gm_PKind_Human : Gm_PKind_Cpu;
    for (int i = 2; i < online_players(); ++i) {
        css->vs.start.players[i].ckind = extra_character(i);
        css->vs.start.players[i].color = 0;
        css->vs.start.players[i].slot_type = getenv("MELEE_ONLINE_ROLE") ? Gm_PKind_Human : Gm_PKind_Cpu;
    }
}

#include <melee/pl/player.h>
#include <melee/gr/stage.h>
#include <melee/gr/ground.h>
#include <melee/gm/gmvs.h>
#include <melee/gm/gm_1A3F.h>
#include <melee/ft/types.h>
#include <melee/it/itspawn.h>
#include <sysdolphin/baselib/gobj.h>
#include <sysdolphin/baselib/jobj.h>
#include <sysdolphin/baselib/dobj.h>
#include <sysdolphin/baselib/pobj.h>

/* Tool (MELEE_STAGE_POINT_DUMP=1): walk every stage-part JObj tree and report the PObjs whose display
 * list draws GX_POINTS - point sprites like Fountain of Dreams' fountains, which are stage geometry in
 * a display list, not psDispParticles. Each hit prints the stage part, the JObj's tree index and the
 * point count, so the heavy fountain PObj can be identified and targeted. The DL is GameCube format:
 * the first byte is the GXBegin opcode (primitive in the top 5 bits; GX_POINTS = 0xB8) followed by a
 * big-endian u16 vertex count. Static, one-shot at match start; no per-frame cost. */
struct StagePointScan {
    unsigned jobjs, dobjs, pobjs, point_pobjs, point_verts;
    unsigned prim_hist[8]; /* by (opcode>>3)&7: 0 quads..7 points */
};
static void dump_jobj_points(HSD_JObj* jobj, int part, int* index, struct StagePointScan* s)
{
    for (; jobj != NULL; jobj = HSD_JObjGetNext(jobj)) {
        int idx = (*index)++;
        s->jobjs++;
        if (union_type_dobj(jobj) && jobj->u.dobj != NULL) {
            HSD_DObj* dobj;
            int dobj_idx = 0;
            for (dobj = jobj->u.dobj; dobj != NULL; dobj = dobj->next, dobj_idx++) {
                HSD_PObj* pobj;
                s->dobjs++;
                for (pobj = dobj->pobj; pobj != NULL; pobj = pobj->next) {
                    const u8* dl = pobj->display;
                    s->pobjs++;
                    if (dl == NULL || pobj->n_display == 0) continue;
                    if (dl[0] & 0x80) s->prim_hist[(dl[0] >> 3) & 7]++;
                    /* Top 5 bits of the opcode are the primitive; GX_POINTS = 0xB8. */
                    if ((dl[0] & 0xF8) == 0xB8) {
                        unsigned count = ((unsigned) dl[1] << 8) | dl[2];
                        s->point_pobjs++;
                        s->point_verts += count;
                        fprintf(stderr,
                                "[stage-points] part=%d jobj=%d dobj=%d pobj=%p points=%u dl_bytes=%u\n",
                                part, idx, dobj_idx, (void*) pobj, count,
                                (unsigned) pobj->n_display * 32u);
                    }
                }
            }
        }
        dump_jobj_points(HSD_JObjGetChild(jobj), part, index, s);
    }
}

void MeleeNativeDumpStagePoints(void)
{
    int part;
    struct StagePointScan total = {0};
    if (!getenv("MELEE_STAGE_POINT_DUMP")) return;
    fprintf(stderr, "[stage-points] current stage=%d: scanning stage + map JObj trees for GX_POINTS\n",
            Stage_80225194());
    for (part = 0; part < 16; part++) {
        struct StagePointScan s = {0};
        Ground_GObj* stage_gobj = Ground_GetStageGObj(part);
        Ground_GObj* map_gobj = Ground_GetMapGObj(part);
        int index = 0;
        if (stage_gobj != NULL && GET_JOBJ(stage_gobj) != NULL)
            dump_jobj_points(GET_JOBJ(stage_gobj), part, &index, &s);
        if (map_gobj != NULL && map_gobj != stage_gobj && GET_JOBJ(map_gobj) != NULL)
            dump_jobj_points(GET_JOBJ(map_gobj), part, &index, &s);
        if (s.jobjs == 0) continue;
        fprintf(stderr, "[stage-points] part=%d jobjs=%u dobjs=%u pobjs=%u point_pobjs=%u point_verts=%u "
                        "prims[quad/tri/tristrip/fan/line/linestrip/?/point]=%u/%u/%u/%u/%u/%u/%u/%u\n",
                part, s.jobjs, s.dobjs, s.pobjs, s.point_pobjs, s.point_verts,
                s.prim_hist[0], s.prim_hist[2], s.prim_hist[3], s.prim_hist[4],
                s.prim_hist[5], s.prim_hist[6], s.prim_hist[1], s.prim_hist[7]);
        total.jobjs += s.jobjs; total.pobjs += s.pobjs;
        total.point_pobjs += s.point_pobjs; total.point_verts += s.point_verts;
    }
    fprintf(stderr, "[stage-points] done: jobjs=%u pobjs=%u point_pobjs=%u point_verts=%u (0 point_verts => fountains are runtime particles, not static geometry)\n",
            total.jobjs, total.pobjs, total.point_pobjs, total.point_verts);
}

/* Fountain of Dreams (St_Kind_Izumi) sprays its fountains as runtime point-sprite particles (the
 * stage has no static point geometry - MeleeNativeDumpStagePoints confirmed it). Their GPU fill is
 * the stage's wall on higher-resolution devices, so psDispParticles skips the particle DRAW there by
 * default (the update still runs, so gameplay and online determinism are untouched). Only on FoD;
 * MELEE_FOD_PARTICLES=1 keeps the fountains for anyone who prefers the look. */
int MeleeNativeSkipParticles(void)
{
    static int keep = -1;
    if (keep < 0) {
        const char* v = getenv("MELEE_FOD_PARTICLES");
        keep = v && v[0] != '\0' && strcmp(v, "0") != 0;
    }
    return !keep && Stage_80225194() == St_Kind_Izumi;
}

/* MELEE_TEST_NO_RUMBLE=1: the game's rumble logic runs as usual but never reaches the motor, so an
 * unattended soak does not vibrate the device for hours. */
int MeleeNativeMotorMuted(void)
{
    static int muted = -1;
    if (muted < 0) muted = setting("MELEE_TEST_NO_RUMBLE", 1, 0);
    return muted;
}

/* MELEE_TEST_P1_CPU=<1..9>: player 1's fighter takes its inputs from the CPU AI at that level. The
 * slot stays human to the game mode (ftCo_IsCpuControlled is the only thing that changes), so 1-P
 * modes keep their rules, scoring and continue screens. Once an input script has entered a mode, the
 * script layer (keyboard_input.cpp) clears the screens between matches, which turns a whole Classic
 * run into an unattended soak test. Returns 0 for every other slot and when unset. */
int MeleeNativePuppetLevel(int slot)
{
    static int level = -1;
    if (level < 0) level = setting("MELEE_TEST_P1_CPU", 9, 0);
    return slot == 0 ? level : 0;
}

/* The match scene also hosts the 1-P stage-clear score screen (state 2 of its state machine), which
 * waits for START; in every other state of that scene START would pause the match. */
int MeleeNativePuppetStageClear(void)
{
    return gmVs_GetSceneController()->state.unk_0 == 2;
}

static int matrix_scene = -1;
static unsigned matrix_frames;
static unsigned freeze_frames;
void MeleeNativeMatrixScene(int scene)
{
    matrix_scene = scene;
    matrix_frames = 0;
    freeze_frames = 0;
    MeleeNativePuppetScene();
    if (scene == 2) MeleeNativeDumpStagePoints();
    /* Training runs its match in its own scene (4). */
    if ((scene == 2 || scene == 4) && MeleeNativePuppetLevel(0)) {
        static unsigned matches;
        size_t archives = 0, archive_bytes = 0;
        MeleeNativeArchiveStats(&archives, &archive_bytes);
        fprintf(stderr, "[puppet] match %u stage=%d character=%d stocks=%d level=%d archives=%zu/%zukB mode=%d\n",
                ++matches, Stage_80225194(), Player_GetPlayerCharacter(0), Player_GetStocks(0),
                MeleeNativePuppetLevel(0), archives, archive_bytes / 1024, gm_GetCurrentGameMode());
    }
    if (scene == 2 && getenv("MELEE_MATRIX_TEST")) {
        int expected = setting("MELEE_TEST_CHARACTER", 32, CKind_Fox);
        int actual = Player_GetPlayerCharacter(0);
        int stage = setting("MELEE_TEST_STAGE", 328, 9);
        fprintf(stderr, "[matrix-ready] character=%d stage=%d loaded-stage=%d\n", actual, stage, Stage_80225194());
        int expected_opponent = setting("MELEE_TEST_OPPONENT", 32, CKind_Mario);
        int actual_opponent = Player_GetPlayerCharacter(1);
        fprintf(stderr, "[matrix-ready] opponent=%d expected-opponent=%d\n", actual_opponent, expected_opponent);
        // Modes that pick their own fighters and stage (Event, Multi-Man, Target Test,
        // Home-Run) run without MELEE_TEST_FORCE_STAGE; only forced selections are checked.
        if (getenv("MELEE_TEST_FORCE_STAGE") &&
            (actual != expected || actual_opponent != expected_opponent || Stage_80225194() != stage))
            OSPanic(__FILE__, __LINE__, "Matrix selection mismatch");
    }
}
// Diagnostic fixed simulation state; real GX display callbacks still run.
int MeleeNativeTestFreeze(void)
{
    if (!getenv("MELEE_MATRIX_TEST") || matrix_scene != 2 ||
        !getenv("MELEE_TEST_FREEZE_AFTER")) return 0;
    unsigned limit = setting("MELEE_TEST_FREEZE_AFTER", 36000, 60);
    if (freeze_frames++ < limit) return 0;
    if (freeze_frames == limit + 1)
        fprintf(stderr, "[matrix-freeze] simulation frozen after %u updates\n", limit);
    return 1;
}

unsigned melee_native_logic_frames; // game updates, read by the VI timing line

/* Render phase bracket: MeleeNativeEnterRenderPhase/ExitRenderPhase wrap the scene loop's draw
 * section (gmscene.c), and while the depth is non-zero random.c routes HSD_Rand/HSD_Randf to a
 * separate visual seed so nothing a draw callback pulls perturbs the game seed. This is what lets
 * catch-up frame pacing run in online play: a device may render fewer frames than it simulates
 * without its RNG stream diverging from the peer's. A counter (not a flag) keeps nested draws, such
 * as an offscreen shadow pass rendered from a camera callback, inside the render phase. */
static int render_phase_depth;
void MeleeNativeEnterRenderPhase(void) { ++render_phase_depth; }
void MeleeNativeExitRenderPhase(void) { if (render_phase_depth > 0) --render_phase_depth; }
int MeleeNativeInRenderPhase(void) { return render_phase_depth > 0; }

/* Deterministic I/O: disc reads and ARAM transfers complete at the next VI pump instead of on
 * their worker threads, so the frame a load finishes on no longer depends on SD-card speed. Online
 * play needs it (both peers must spend the same number of frames in every loading screen); the
 * determinism test asks for it with MELEE_DETERMINISTIC_IO=1. */
int MeleeNativeDeterministicIO(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char* v = getenv("MELEE_DETERMINISTIC_IO");
        cached = (v && *v && *v != '0') || getenv("MELEE_ONLINE_ROLE") != NULL;
    }
    return cached;
}

/* Per-frame digest of the simulation state that matters for a match: the RNG seed and, for every
 * player slot with a fighter, its position, velocity, facing, damage and motion. Pointers are left
 * out on purpose (two devices load at different addresses). Two builds of the same binary fed the
 * same inputs must agree on every frame; online play exchanges it to detect a desync, and
 * MELEE_STATE_HASH_LOG=N prints every Nth frame for the two-device determinism test. */
static u32 hash_mix(u32 h, u32 v)
{
    h ^= v;
    return h * 16777619u;
}
static u32 hash_f32(u32 h, float f)
{
    u32 bits;
    memcpy(&bits, &f, sizeof bits);
    return hash_mix(h, bits);
}
/* Player_GetEntity returns player_slots[].player_entity, a stored pointer that goes stale when the
 * fighter is freed on scene teardown. What it points at afterwards is whatever reuses the memory: a
 * recycled gobj of another kind, or plain data once the next scene has laid out its heap - the Classic
 * credits left a block there whose first halfword read as the fighter classifier and whose "user_data"
 * was no pointer at all, which faulted. So a slot only counts while its gobj is on the scene's fighter list.
 * Determinism-safe: in a live match every peer finds the fighter there, and peers leave the match in
 * lockstep, so the placeholder branch is taken on the same frames on both sides. */
static Fighter* live_fighter(int slot)
{
    HSD_GObj* gobj = Player_GetEntity(slot);
    HSD_GObj* cur;
    if (gobj == NULL || HSD_GObjPLinkHead == NULL) return NULL;
    for (cur = HSD_GObjPLinkHead[HSD_GOBJ_PLINK_FIGHTER]; cur != NULL; cur = cur->next) {
        if (cur == gobj) {
            Fighter* fp = cur->user_data;
            return cur->classifier == HSD_GOBJ_CLASS_FIGHTER && fp != NULL && fp->gobj == cur ? fp : NULL;
        }
    }
    return NULL;
}
Fighter* MeleeNativeLiveFighter(int slot) { return live_fighter(slot); }

u32 MeleeNativeStateHash(void)
{
    u32 h = 2166136261u;
    int slot;
    h = hash_mix(h, *HSD_RandSeedPtr);
    for (slot = 0; slot < 4; slot++) {
        Fighter* fp = live_fighter(slot);
        if (fp == NULL) {
            h = hash_mix(h, 0xF0000000u | (u32) slot);
            continue;
        }
        h = hash_mix(h, (u32) fp->kind);
        h = hash_mix(h, (u32) fp->motion_id);
        h = hash_f32(h, fp->cur_pos.x);
        h = hash_f32(h, fp->cur_pos.y);
        h = hash_f32(h, fp->cur_pos.z);
        h = hash_f32(h, fp->self_vel.x);
        h = hash_f32(h, fp->self_vel.y);
        h = hash_f32(h, fp->facing_dir);
        h = hash_f32(h, fp->dmg.x1830_percent);
        h = hash_mix(h, (u32) Player_GetStocks(slot));
    }
    return h;
}

/* Rollback diagnostic (MELEE_ROLLBACK_TRACE): which fighter field changed. out[0..7] = slot 0/1 x {pos, vel+facing, motion, percent}. */
void MeleeNativeStateHashParts(u32* out)
{
    int slot;
    for (slot = 0; slot < 2; slot++) {
        Fighter* fp = live_fighter(slot);
        u32* o = out + slot * 4;
        if (fp == NULL) { o[0] = o[1] = o[2] = o[3] = 0; continue; }
        o[0] = hash_f32(hash_f32(hash_f32(2166136261u, fp->cur_pos.x), fp->cur_pos.y), fp->cur_pos.z);
        o[1] = hash_f32(hash_f32(hash_f32(2166136261u, fp->self_vel.x), fp->self_vel.y), fp->facing_dir);
        o[2] = hash_mix(hash_mix(2166136261u, (u32) fp->kind), (u32) fp->motion_id);
        o[3] = hash_f32(2166136261u, fp->dmg.x1830_percent);
    }
}

/* Provided by netplay.cpp / audio_host.cpp in the game binary; tools that link this file alone leave
 * them null. */
void MeleeNativeNetplayFrameHash(unsigned frame, u32 hash) __attribute__((weak));
void MeleeNativeAudioTick(void) __attribute__((weak));
void MeleeNativeRunPhaseRunning(void) __attribute__((weak));
/* Sorts the particle list once per simulated frame so its order (and the RNG the particles draw) is
 * a pure function of the frames simulated rather than of how often the frame was drawn (psdisp.c). */
void MeleeNativePsSortForUpdate(void) __attribute__((weak));

extern int melee_native_resimulating __attribute__((weak));
extern int melee_native_frame_unconfirmed __attribute__((weak));
static void state_hash_tick(void)
{
    static int log_every = -1;
    u32 h;
    if (log_every < 0) {
        const char* v = getenv("MELEE_STATE_HASH_LOG");
        log_every = v ? atoi(v) : 0;
        if (log_every < 0) log_every = 0;
    }
    if (!log_every && !MeleeNativeNetplayFrameHash) return;
    /* Rollback: re-simulated frames report their digests through rollback.cpp instead. */
    if (&melee_native_resimulating && melee_native_resimulating) return;
    /* Rollback: a frame that ran on a guessed remote input may still be rolled back;
     * its digest is sent once the inputs are confirmed (rollback.cpp). */
    if (&melee_native_frame_unconfirmed && melee_native_frame_unconfirmed && MeleeNativeNetplayFrameHash) {
        if (!log_every) return;
    }
    h = MeleeNativeStateHash();
    if (MeleeNativeNetplayFrameHash && !(&melee_native_frame_unconfirmed && melee_native_frame_unconfirmed))
        MeleeNativeNetplayFrameHash(melee_native_logic_frames, h);
    if (log_every && melee_native_logic_frames % (unsigned) log_every == 0) {
        extern unsigned melee_native_game_rand_draws __attribute__((weak));
        fprintf(stderr, "[state-hash] frame=%u hash=%08x seed=%u draws=%u\n", melee_native_logic_frames, h,
                *HSD_RandSeedPtr, &melee_native_game_rand_draws ? melee_native_game_rand_draws : 0u);
    }
}

void MeleeNativeProcTracePoint(const char* label);
void MeleeNativeMatrixTick(void)
{
    ++melee_native_logic_frames;
    /* Start-up is over once the game simulates: the crash-loop guard (runtime_main.cpp) only sets
     * the pipeline cache aside for runs that died before this point. */
    if (melee_native_logic_frames == 1 && MeleeNativeRunPhaseRunning) MeleeNativeRunPhaseRunning();
    /* Deterministic mode: re-sort the particle list here, once per simulated frame (right after the
     * particle update proc ran in HSD_GObj_RunProcs), instead of leaving it to the draw. This is what
     * lets catch-up frame pacing run online - a device may draw fewer frames than it simulates and
     * still keep the same particle order, and the same RNG stream, as its peer. */
    if (MeleeNativeDeterministicIO() && MeleeNativePsSortForUpdate) MeleeNativePsSortForUpdate();
    MeleeNativeProcTracePoint("mt-pssort");
    /* Deterministic mode: the audio engine advances here, a fixed number of AX frames per logic
     * frame, before the digest is taken. */
    if (MeleeNativeAudioTick) MeleeNativeAudioTick();
    MeleeNativeProcTracePoint("mt-audio");
    state_hash_tick();
    MeleeNativeProcTracePoint("mt-hash");
    MeleeNativePuppetTick();
    MeleeNativeProcTracePoint("mt-puppet");
    if (!getenv("MELEE_MATRIX_TEST") || matrix_scene != 2 ||
        !getenv("MELEE_TEST_ITEM")) return;
    ++matrix_frames;
    if (matrix_frames % 180 != 90) return;
    Fighter* fighter = live_fighter(0);
    if (!fighter) return;
    Vec3 position = fighter->cur_pos;
    position.y += 12;
    int kind = setting("MELEE_TEST_ITEM", 34, 0);
    bool spawned = it_8026D258(&position, kind);
    fprintf(stderr, "[matrix-item] kind=%d spawned=%d frame=%u\n",
            kind, spawned, matrix_frames);
}

void MeleeNativeTestPrepareSss(SSSData* sss)
{
    // A mode playlist can pin its versus stage too (MELEE_TEST_FORCE_STAGE without MELEE_MATRIX_TEST).
    if ((getenv("MELEE_MATRIX_TEST") || MeleeNativePuppetDirects()) && getenv("MELEE_TEST_FORCE_STAGE"))
        sss->force_stage_id = setting("MELEE_TEST_STAGE", 328, 9);
}

int MeleeNativeMatrixUnlocks(void)
{
    /* A mode playlist cycles through the whole cast whatever the save has unlocked. */
    return getenv("MELEE_MATRIX_TEST") != NULL || MeleeNativePuppetDirects();
}
