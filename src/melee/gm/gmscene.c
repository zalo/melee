#include "gmscene.h"
#ifdef MELEE_NATIVE
#include <string.h>

#include <dolphin/vi.h>
void MeleeNativeGameFrame(void);
void MeleeNativeProcTracePoint(const char* label);
#endif

#include "gm_1A36.h"
#include "gm_unsplit.h"
#include "gmmain_lib.h"
#include "gmscdata.h"
#include <dolphin/os/OSThread.h>
#include <melee/db/db.h>
#include <melee/if/ifcoget.h>
#include <melee/lb/lb_013B.h>
#include <melee/lb/lb_0195.h>
#include <melee/lb/lbaudio_ax.h>
#include <melee/lb/lbcardgame.h>
#include <melee/lb/lbheap.h>
#include <sysdolphin/baselib/class.h>
#include <sysdolphin/baselib/controller.h>
#include <sysdolphin/baselib/gobjproc.h>
#include <sysdolphin/baselib/hsd_3924.h>
#include <sysdolphin/baselib/hsd_392C.h>
#include <sysdolphin/baselib/initialize.h>
#include <sysdolphin/baselib/leak.h>
#include <sysdolphin/baselib/perf.h>
#include <sysdolphin/baselib/sobjlib.h>

/* 479D30 */ static HSD_GObjLibInitDataType gobj_init_data;
/* 479D58 */ static struct gm_80479D58_t gm_80479D58;
/* 4D672C */ HSD_GObj* gm_804D672C;
/* 4D6728 */ UNK_T gm_804D6728;
/* 4D6724 */ void (*gm_804D6724)(void);
/* 4D6720 */ struct GameSceneInfo* gm_804D6720;

static u64 gm_803DA888[8] = {
    0, 0x82FFFA, 0, 0x8EFFFA, 0x800FFA, 0x808FFA, 0x800FFA, 0,
};

u64 gm_803DA8C8[2] = { -1, -1 };

bool gm_GetDbPauseFlag(int bit)
{
    return gm_80479D58.unk_10.x0 & (1ULL << bit);
}

int gm_801A4624(void)
{
    return gm_80479D58.unk_10.x0;
}

void gm_SetDbPauseFlag(int bit)
{
    gm_80479D58.unk_10.x0 |= 1ULL << bit;
}

void gm_ClearDbPauseFlag(int bit)
{
    gm_80479D58.unk_10.x0 &= ~(1ULL << bit);
}

bool gm_801A46B8(int bit)
{
    return gm_80479D58.unk_10.x2 & (1ULL << bit);
}

bool fn_801A46F4(void)
{
    int i;
    for (i = 0; i < PAD_MAX_CONTROLLERS; i++) {
        HSD_PadStatus* pad = &HSD_PadMasterStatus[(u8) i];
        if (pad->err == 0 && (pad->trigger & HSD_PAD_DPADUP) &&
            (pad->button & HSD_PAD_X))
        {
            return true;
        }
    }
    return false;
}

bool fn_801A47E4(void)
{
    int i;
    for (i = 0; i < PAD_MAX_CONTROLLERS; i++) {
        HSD_PadStatus* pad = &HSD_PadMasterStatus[(u8) i];
        if (pad->err == 0 && (pad->trigger & HSD_PAD_Z)) {
            return true;
        }
    }
    return false;
}

u64 gm_801A48A4(u8 arg0)
{
    int i;
    u64 result = 0;

    for (i = 0; i < ARRAY_SIZE(gm_803DA888); i++) {
        if (arg0 & 1) {
            result |= gm_803DA888[i];
        }
        arg0 >>= 1;
    }

    return result;
}

void gm_801A4970(struct gm_DbPauseInputHandlers* db_input)
{
    HSD_PadStatus* temp_r3;
    s8 var_r26;
    s8* temp_r4;
    u64 temp_ret;
    int i;
    PAD_STACK(8);

    var_r26 = 0;
    for (i = 0; i < PAD_MAX_CONTROLLERS; i++) {
        temp_r3 = &HSD_PadMasterStatus[(u8) i];
        if ((temp_r3->trigger & HSD_PAD_DPADRIGHT) &&
            (temp_r3->button & HSD_PAD_X))
        {
            lbHeap_80015DF8();
            OSReport("[hsdDumpClassStat] -- Report --\n");
            hsdDumpClassStat(NULL, 0, 1);
            OSReport("\n");
            OSReport("[HSD_ObjDumpStat] -- Report --\n");
            HSD_ObjDumpStat();
            OSReport("\n");
            db_PrintEntityCounts();
            db_PrintThreadInfo();
            HSD_Leak_80387DF8(0);
            if (gm_804D6728 != NULL) {
                gm_801653C8(gm_804D6728);
                gm_804D6728 = NULL;
            } else {
                gm_804D6728 = gm_80165388(0x19, 0x3F, 0, 0xFE);
                if (gm_804D6724 != NULL) {
                    gm_804D6724();
                }
            }
        }
    }

    if (db_input->check_pause != NULL && db_input->check_pause()) {
        if (gm_GetDbPauseFlag(0)) {
            gm_80479D58.unk_10.x0 &= ~1;
        } else {
            gm_80479D58.unk_10.x0 |= 1;
        }
    }
    if (gm_GetDbPauseFlag(0)) {
        if (db_input->check_framestep != NULL && db_input->check_framestep()) {
            gm_80479D58.unk_10.x2 |= 1;
        }
    }
}

void gm_SetDbPauseInputHandlers(Predicate check_db_pause,
                                Predicate check_db_framestep)
{
    gm_80479D58.unk_10.db_input.check_pause = check_db_pause;
    gm_80479D58.unk_10.db_input.check_framestep = check_db_framestep;
}

void gm_801A4B1C(void)
{
    gm_SetDbPauseInputHandlers(fn_801A46F4, fn_801A47E4);
}

void gm_SetPreGObjProcCallback(Event cb)
{
    gm_80479D58.unk_10.pre_gobj_proc = cb;
}

void gm_801A4B50(int arg0)
{
    gm_80479D58.unk_10.unk_34 = arg0;
}

void gm_801A4B60(void)
{
    gm_80479D58.unk_C = 1;
}

void gm_801A4B74(void)
{
    gm_80479D58.unk_C = 2;
}

void gm_801A4B88(struct GameSceneInfo* info)
{
    gm_804D6720 = info;
}

/// @brief returns a pointer to the current scenes enter data
void* gm_GetCurrentSceneEnterData(void)
{
    return gm_804D6720->enter_data;
}

/// @brief returns a pointer to the current scenes exit data
void* gm_GetCurrentSceneExitData(void)
{
    return gm_804D6720->exit_data;
}

u32 gm_801A4BA8(void)
{
    return gm_80479D58.unk_0;
}

u32 gm_801A4BB8(void)
{
    return gm_80479D58.unk_8;
}

HSD_GObj* gm_801A4BC8(void)
{
    return gm_804D672C;
}

void fn_801A4BD0(HSD_GObj* gobj) {}

void gm_801A4BD4(void)
{
    PAD_STACK(0x18);

    gm_SetDbPauseInputHandlers(fn_801A46F4, fn_801A47E4);
    gm_SetPreGObjProcCallback(NULL);
    gm_801A4B50(0);

    lb_80019880(OSSecondsToTicks(1.0F / GM_FPS));
    HSD_GObjSetInitDefaults(&gobj_init_data);
    gobj_init_data.gproc_pri_max = 0x18;
    HSD_SObjLib_804D7960 =
        HSD_GObj_803912A8(&gobj_init_data, &HSD_SObjLib_8040C3A4);
    HSD_SObjLib_803A44A4();
    gobj_init_data.unk_2 = &gm_80479D58.unk_10.unk_28;
    HSD_GObjInit(&gobj_init_data);
    hsd_80392474();
    un_802FF78C();
    gm_804D672C = GObj_Create(14, 0, 0);
    if (gm_804D672C != NULL) {
        HSD_GObj_SetupProc(gm_804D672C, fn_801A4BD0, 0);
    }
    gm_804D6728 = NULL;
    gm_804D6724 = NULL;
    gm_801A3E88();
    lbAudioAx_8002835C();
    lb_80014534();
}

GameScene* gm_FindGameSceneHandler(u8 kind)
{
    GameScene* cur;
    for (cur = gm_GetAllGameScenes(); cur->kind != GS_COUNT; cur++) {
        if (cur->kind == kind) {
            return cur;
        }
    }
    return NULL;
}

static inline u64 maybe_gm_801A48A4(u8 i)
{
    u64 temp_ret = gm_801A48A4(i);
    if (gm_80479D58.unk_10.unk_38_0) {
        return temp_ret;
    } else {
        return -1ULL;
    }
}

#ifdef MELEE_NATIVE
/* Rollback: one logic frame of the scene loop below, unchanged, as a function
 * so rollback.cpp can re-run frames without drawing them (resimulation).
 * Returns 1 when the test freeze skipped the frame, else 0; the caller checks
 * gm_80479D58.unk_C for a scene change. */
static void (*gm_scene_on_frame)(void);
static int gm_SceneLogicFrame(void)
{
    struct gm_80479D58_t* temp_r25 = &gm_80479D58;
    void (*on_frame)(void) = gm_scene_on_frame;
    HSD_PerfSetStartTime();
#ifdef MELEE_NATIVE
    {
        void MeleeNativeProcTraceFrame(void);
        MeleeNativeProcTraceFrame();
    }
#endif
    lb_800198E0();
    {
        int MeleeNativeTestFreeze(void);
        if (MeleeNativeTestFreeze()) {
            return 1;
        }
    }
    if (db_HasOverlays()) {
        gm_801A4970(&temp_r25->unk_10.db_input);
    }
    if (gm_801A46B8(0) || !gm_GetDbPauseFlag(0)) {
        temp_r25->unk_10.unk_38_0 = true;
    } else {
        temp_r25->unk_10.unk_38_0 = false;
    }
    if (gm_80479D58.unk_10.unk_38_0) {
        lb_80019900();
        if (lb_80019A30(0)) {
            gm_EvaluateAllControllerInputs();
        }
#ifdef MELEE_NATIVE
        MeleeNativeProcTracePoint("after-input");
#endif
        if (lb_80019A30(0) && on_frame != NULL) {
            on_frame();
        }
#ifdef MELEE_NATIVE
        MeleeNativeProcTracePoint("after-onframe");
#endif
    }
    if (gm_80479D58.unk_10.x0 != gm_80479D58.unk_10.x1 ||
        temp_r25->unk_10.x2 != temp_r25->unk_10.x3)
    {
        temp_r25->unk_10.unk_20 = maybe_gm_801A48A4(temp_r25->unk_10.x0);
        temp_r25->unk_10.x1 = temp_r25->unk_10.x0;
        temp_r25->unk_10.x3 = temp_r25->unk_10.x2;
        temp_r25->unk_10.x2 = 0;
    }
    temp_r25->unk_10.unk_28 = temp_r25->unk_10.unk_20;
    if (!lb_80019A30(0)) {
        temp_r25->unk_10.unk_28 |= gm_803DA8C8[temp_r25->unk_10.unk_34];
    }
    if (!lb_80019A30(1)) {
        temp_r25->unk_10.unk_28 |= ~gm_803DA8C8[temp_r25->unk_10.unk_34];
    }
    if (DbLevel >= DbLKind_DebugRom) {
        db_CheckScreenshot();
    }
#ifdef MELEE_NATIVE
    MeleeNativeProcTracePoint("before-audio");
#endif
    lbAudioAx_80027DF8();
    if (temp_r25->unk_10.pre_gobj_proc != NULL) {
        temp_r25->unk_10.pre_gobj_proc();
    }
    HSD_GObj_RunProcs();
#ifdef MELEE_NATIVE
    MeleeNativeProcTracePoint("after-procs");
    void MeleeNativeMatrixTick(void);
    MeleeNativeMatrixTick();
    MeleeNativeProcTracePoint("after-matrixtick");
    {
        int MeleeNativeRollbackInMatch(void);
        void MeleeNativeCameraLogicSync(void);
        void MeleeNativeFighterKoSync(void);
        void MeleeNativeJObjMatrixSync(void);
        if (MeleeNativeRollbackInMatch()) {
            MeleeNativeCameraLogicSync();
            MeleeNativeFighterKoSync();
            MeleeNativeJObjMatrixSync(); /* logic sees the same joint matrices
                                            drawn or not */
            {
                void MeleeNativeFighterScreenSync(void);
                void MeleeNativeMagnifySync(void);
                MeleeNativeFighterScreenSync(); /* off-screen flags in logic,
                                                   not draw */
                MeleeNativeMagnifySync();
            }
        }
        MeleeNativeProcTracePoint("after-logicsync");
    }
#endif
    if (temp_r25->unk_0 != -2) {
        temp_r25->unk_0++;
    }
    if (gm_80479D58.unk_10.unk_38_0 && lb_80019A30(0)) {
        if (temp_r25->unk_8 != -2) {
            temp_r25->unk_8++;
        }
    }
    HSD_PerfSetCPUTime();
    if (DbLevel >= DbLKind_DebugRom) {
        OSCheckActiveThreads();
    }
    gmMainLib_8046B0F0.xC = false;
    return 0;
}

/* rollback.cpp's view of the scene loop: run one frame with a given raw pad
 * poll (resimulation), and save / put back the live pad queue around a
 * rollback (the queue holds polls the device made after the restored frame;
 * they belong to the present, not to the restored past). */
int MeleeNativeRollbackRunFrame(const void* raw_poll)
{
    PadLibData* p = &HSD_PadLibData;
    if (raw_poll != NULL && p->queue != NULL) {
        memcpy(&p->queue[p->qread], raw_poll, sizeof(HSD_PadData));
        p->qcount = 1;
    }
    return gm_SceneLogicFrame();
}
int MeleeNativeRollbackPollSize(void)
{
    return (int) sizeof(HSD_PadData);
}
int MeleeNativeRollbackSceneEnding(void)
{
    return gm_80479D58.unk_C != 0;
}
/* The raw poll the next frame will consume, or NULL when the queue is empty.
 */
int MeleeNativeRollbackQueueCount(void)
{
    return HSD_PadLibData.qcount;
}
void* MeleeNativeRollbackNextPoll(void)
{
    PadLibData* p = &HSD_PadLibData;
    return (p->queue != NULL && p->qcount > 0) ? (void*) &p->queue[p->qread]
                                               : NULL;
}
size_t MeleeNativeRollbackPadQueueSave(void* out, size_t cap)
{
    PadLibData* p = &HSD_PadLibData;
    size_t need =
        sizeof(PadLibData) + (p->queue ? p->qnum * sizeof(HSD_PadData) : 0);
    if (out == NULL || cap < need) {
        return need;
    }
    memcpy(out, p, sizeof(PadLibData));
    if (p->queue) {
        memcpy((char*) out + sizeof(PadLibData), p->queue,
               p->qnum * sizeof(HSD_PadData));
    }
    return need;
}
void MeleeNativeRollbackPadQueueRestore(const void* in)
{
    /* Only the poll queue is live (host) data: the rumble lists in rumble_info
     * belong to the game state the re-run frames just produced. Putting the
     * whole struct back crossed them (online freeze in HSD_PadRumbleFree: a
     * free list from before the rewind with rumble entries from after). */
    PadLibData* p = &HSD_PadLibData;
    const PadLibData* saved = (const PadLibData*) in;
    p->qread = saved->qread;
    p->qwrite = saved->qwrite;
    p->qcount = saved->qcount;
    p->reset_switch_status = saved->reset_switch_status;
    p->reset_switch = saved->reset_switch;
    if (p->queue) {
        memcpy(p->queue, (const char*) in + sizeof(PadLibData),
               p->qnum * sizeof(HSD_PadData));
    }
}
#endif

void gm_801A4D34(void (*on_frame)(void), UNUSED GameSceneInfo* info)
{
    int pad_queue_count;
    int i;
    struct gm_80479D58_t* temp_r25;

    PAD_STACK(28);

    temp_r25 = &gm_80479D58;
    gm_801677C0(&temp_r25->unk_10);
    gm_80479D58.unk_0 = 0;
    gm_80479D58.unk_4 = 0;
    gm_80479D58.unk_8 = 0;
    gm_80479D58.unk_C = 0;
#ifdef MELEE_NATIVE
    {
        // Reproducible simulation: never discard polls. The flush drops all but the newest queued
        // poll at scene entry, a device-dependent count; the stale polls are harmless frames instead.
        extern int MeleeNativeDeterministicIO(void);
        if (!MeleeNativeDeterministicIO()) {
            HSD_PadFlushQueue(HSD_PAD_FLUSH_QUEUE_LEAVE1);
        }
    }
#else
    HSD_PadFlushQueue(HSD_PAD_FLUSH_QUEUE_LEAVE1);
#endif
    lbCardGame_InitScene();

    while (temp_r25->unk_C == 0) {
        hsd_80392E80();
        gmMainLib_8046B0F0.xC = false;

        while ((pad_queue_count = lb_80019894()) == 0) {
#ifdef MELEE_NATIVE
            VIWaitForRetrace();
#endif
            lb_800195D0();
        }
        lb_800195D0();
#ifdef MELEE_NATIVE
        {
            // Reproducible simulation (online play, MELEE_DETERMINISTIC_IO): one logic frame per loop
            // iteration, so exactly one render happens per update on every device. Draining several
            // queued polls between renders lets a device update more times than it renders, and an
            // active fight then draws a render-cadence-dependent number of game-seed randoms (a hit or
            // effect path that reads state computed during the draw), which desyncs two devices at
            // different frame rates. The particle-sort and visual-seed fixes removed the couplings a
            // quiet match hit, but not this one yet, so online still holds to one render per logic
            // frame. Single-player leaves this off and drains the queue, so catch-up frame pacing
            // (vi_runtime.cpp) keeps real time by rendering less often. MELEE_FORCE_1_1 forces the
            // clamp on for anyone (a stable 1:1 reference cadence when isolating the remaining
            // coupling against a catch-up run).
            extern int MeleeNativeDeterministicIO(void);
            static int force_1_1 = -1;
            if (force_1_1 < 0) { const char* v = getenv("MELEE_FORCE_1_1"); force_1_1 = v && *v && *v != '0'; }
            /* MELEE_CATCHUP_DET=1 lifts the clamp in deterministic/online mode
             * (test only): the rollback sync test re-runs frames without
             * drawing and checks they match, which is the same question. Off
             * by default until those tests pass over whole matches. */
            static int catchup_det = -1;
            if (catchup_det < 0) {
                const char* v = getenv("MELEE_CATCHUP_DET");
                catchup_det = v && *v && *v != '0';
            }
            if ((MeleeNativeDeterministicIO() || force_1_1) && !catchup_det &&
                pad_queue_count > 1)
            {
                pad_queue_count = 1;
            }
        }
#endif

        if (HSD_PadGetResetSwitch()) {
            gmMainLib_8046B0F0.resetting = true;
            break;
        }

#ifdef MELEE_NATIVE
        gm_scene_on_frame = on_frame;
        for (i = 0; i < pad_queue_count; i++) {
            /* Rollback: hooks: Pre saves state / records the poll when a
             * rollback or the sync test needs it; Post may restore an earlier
             * state and re-run frames. Both do nothing unless MELEE_ROLLBACK*
             * is set or an online rollback session is active. */
            void MeleeNativeRollbackPreFrame(void);
            void MeleeNativeRollbackPostFrame(int skipped);
            int skipped;
            MeleeNativeProcTracePoint("before-prehook");
            MeleeNativeRollbackPreFrame();
            MeleeNativeProcTracePoint("after-prehook");
            skipped = gm_SceneLogicFrame();
            if (skipped) {
                continue;
            }
            MeleeNativeRollbackPostFrame(skipped);
            MeleeNativeProcTracePoint("after-posthook");
            if (temp_r25->unk_C != 0) {
                break;
            }
        }
#else
        for (i = 0; i < pad_queue_count; i++) {
            HSD_PerfSetStartTime();
            lb_800198E0();
#ifdef MELEE_NATIVE
            {
                int MeleeNativeTestFreeze(void);
                if (MeleeNativeTestFreeze()) continue;
            }
#endif
            if (db_HasOverlays()) {
                gm_801A4970(&temp_r25->unk_10.db_input);
            }
            if (gm_801A46B8(0) || !gm_GetDbPauseFlag(0)) {
                temp_r25->unk_10.unk_38_0 = true;
            } else {
                temp_r25->unk_10.unk_38_0 = false;
            }
            if (gm_80479D58.unk_10.unk_38_0) {
                lb_80019900();
                if (lb_80019A30(0)) {
                    gm_EvaluateAllControllerInputs();
                }
                if (lb_80019A30(0) && on_frame != NULL) {
                    on_frame();
                }
            }
            if (gm_80479D58.unk_10.x0 != gm_80479D58.unk_10.x1 ||
                temp_r25->unk_10.x2 != temp_r25->unk_10.x3)
            {
                temp_r25->unk_10.unk_20 =
                    maybe_gm_801A48A4(temp_r25->unk_10.x0);
                temp_r25->unk_10.x1 = temp_r25->unk_10.x0;
                temp_r25->unk_10.x3 = temp_r25->unk_10.x2;
                temp_r25->unk_10.x2 = 0;
            }
            temp_r25->unk_10.unk_28 = temp_r25->unk_10.unk_20;
            if (!lb_80019A30(0)) {
                temp_r25->unk_10.unk_28 |=
                    gm_803DA8C8[temp_r25->unk_10.unk_34];
            }
            if (!lb_80019A30(1)) {
                temp_r25->unk_10.unk_28 |=
                    ~gm_803DA8C8[temp_r25->unk_10.unk_34];
            }
            if (DbLevel >= DbLKind_DebugRom) {
                db_CheckScreenshot();
            }
            lbAudioAx_80027DF8();
            if (temp_r25->unk_10.pre_gobj_proc != NULL) {
                temp_r25->unk_10.pre_gobj_proc();
            }
            HSD_GObj_RunProcs();
#ifdef MELEE_NATIVE
            void MeleeNativeMatrixTick(void);
            MeleeNativeMatrixTick();
#endif
            if (temp_r25->unk_0 != -2) {
                temp_r25->unk_0++;
            }
            if (gm_80479D58.unk_10.unk_38_0 && lb_80019A30(0)) {
                if (temp_r25->unk_8 != -2) {
                    temp_r25->unk_8++;
                }
            }
            HSD_PerfSetCPUTime();
            if (DbLevel >= DbLKind_DebugRom) {
                OSCheckActiveThreads();
            }
            gmMainLib_8046B0F0.xC = false;
            if (temp_r25->unk_C != 0) {
                break;
            }
        }
#endif
        if (temp_r25->unk_C == 2) {
            break;
        }

#ifdef MELEE_NATIVE
        MeleeNativeProcTracePoint("before-lb195");
#endif
        lb_800195D0();
#ifdef MELEE_NATIVE
        MeleeNativeProcTracePoint("after-lb195");
        {
            /* Picture cap (MELEE_PICTURE_FPS / the lobby's Frame rate): in a
             * fight, skip this iteration's draw on some frames. The logic
             * frames above already ran; the next loop pass waits for the next
             * 60 Hz poll as usual, and the open video frame stays held until
             * the next drawn frame. */
            int MeleeNativePictureSkip(int logic_frames);
            if (temp_r25->unk_C == 0 &&
                MeleeNativePictureSkip(pad_queue_count))
            {
                continue;
            }
        }
#endif
        GXInvalidateVtxCache();
        GXInvalidateTexAll();
#ifdef MELEE_NATIVE
        // Any random number the draw callbacks below pull goes to a separate visual seed instead of
        // the game seed (random.c), so drawing the frame never advances the simulation's RNG. That is
        // what lets a device draw fewer frames than it simulates (catch-up pacing) and still stay in
        // step with a peer that draws every frame.
        void MeleeNativeEnterRenderPhase(void);
        void MeleeNativeExitRenderPhase(void);
        MeleeNativeEnterRenderPhase();
        {
            void MeleeNativeRollbackRenderBegin(void);
            MeleeNativeRollbackRenderBegin();
        }
#endif
        HSD_StartRender(HSD_RP_SCREEN);
        HSD_GObj_80390FC0();
        HSD_Init_803755A8();
        HSD_PerfSetDrawTime();
        HSD_VICopyXFBAsync(HSD_RP_SCREEN);
#ifdef MELEE_NATIVE
        MeleeNativeExitRenderPhase();
        {
            void MeleeNativeRollbackRenderEnd(void);
            MeleeNativeRollbackRenderEnd();
        }
        MeleeNativeGameFrame();
        MeleeNativeProcTracePoint("after-render");
#endif
        if (temp_r25->unk_4 != -2U) {
            temp_r25->unk_4++;
        }
        db_TakeScreenshotIfPending();
        HSD_PerfSetTotalTime();
        HSD_PerfInitStat();
    }
    HSD_VIWaitXFBFlush();
}
