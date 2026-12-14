#include "gobj.h"

#include "fog.h"
#include "gobjplink.h"
#include "gobjproc.h"
#include "lobj.h"

HSD_GObjProc** HSD_GObj_ProcList;
HSD_GObjProc** HSD_GObj_GObjProcHead;
s32 HSD_GObj_804D783C;
HSD_GObjProc* HSD_GObj_CurrentInvokedProc;
s32 HSD_GObj_CurrentInvokedSLink;
HSD_GObjProc* HSD_GObj_NextInvokedProc;
HSD_GObj** HSD_GObjPLinkHead;
HSD_GObj** plinklow_gobjs;
HSD_GObj** HSD_GObjGXLinkHead;
HSD_GObj** HSD_GObj_804D7820;
HSD_GObj* HSD_GObj_CurrentInvokedProcGObj;
HSD_GObj* HSD_GObj_804D7818;
HSD_GObj* HSD_GObj_804D7814;
GObjFunc* HSD_GObj_804D7810;

int HSD_GObj_804085F0[] = { 1, 4, 2, 0 };

static inline void GObj_SetFlag1_inline(HSD_GObjProc* proc, u8 value)
{
    while (proc != NULL) {
        proc->flags_1 = value;
        proc = proc->child;
    }
}

static inline void GObj_SetFlag2_inline(HSD_GObjProc* proc, u8 value)
{
    while (proc != NULL) {
        proc->flags_2 = value;
        proc = proc->child;
    }
}

void HSD_GObj_80390C5C(HSD_GObj* gobj)
{
    GObj_SetFlag1_inline(gobj->proc, 1);
}

void HSD_GObj_80390C84(HSD_GObj* gobj)
{
    GObj_SetFlag1_inline(gobj->proc, 0);
}

void HSD_GObj_80390CAC(HSD_GObj* gobj)
{
    GObj_SetFlag2_inline(gobj->proc, 0);
}

void HSD_GObj_80390CD4(HSD_GObj* gobj)
{
    HSD_GObjProc* p = gobj->proc;

    while (p != NULL) {
        p->flags_3 = HSD_GObj_804D783C;
        p = p->child;
    }
}

/// GObj_RunProcs
void HSD_GObj_RunProcs(void)
{
    s32 i;
    HSD_GObjProc* proc;
    HSD_GObj* gobj;

    u64 var_r31 =
        HSD_GObjLibInitData.unk_2 != NULL ? *HSD_GObjLibInitData.unk_2 : 0;
    HSD_GObj_804D783C += 1;
    if (HSD_GObj_804D783C > 2) {
        HSD_GObj_804D783C = 0;
    }

#ifdef MELEE_NATIVE
    {
        extern int melee_native_proc_trace;
        void MeleeNativeProcTrace(void* fn, int p_link);
        if (melee_native_proc_trace) {
            MeleeNativeProcTrace(NULL, -1);
        }
    }
#endif
    for (i = 0; i <= HSD_GObjLibInitData.gproc_pri_max; i++) {
        HSD_GObj_CurrentInvokedSLink = i;
        proc = HSD_GObj_GObjProcHead[i];
        while (proc != NULL) {
            HSD_GObj_NextInvokedProc = proc->next;
            if (proc->flags_3 != HSD_GObj_804D783C) {
                proc->flags_3 = HSD_GObj_804D783C;
                gobj = proc->gobj;
                if (!(var_r31 & (1LL << gobj->p_link)) && !(proc->flags_1) &&
                    !(proc->flags_2))
                {
                    HSD_GObj_CurrentInvokedProcGObj = gobj;
                    HSD_GObj_CurrentInvokedProc = proc;
                    proc->on_invoke(proc->gobj);
#ifdef MELEE_NATIVE
                    {
                        extern int melee_native_proc_trace;
                        void MeleeNativeProcTrace(void* fn, int p_link);
                        if (melee_native_proc_trace) {
                            MeleeNativeProcTrace((void*) proc->on_invoke,
                                                 gobj->p_link);
                        }
                        {
                            extern int melee_native_slow_on;
                            void MeleeNativeSlowProc(void* fn, int link);
                            if (melee_native_slow_on) {
                                MeleeNativeSlowProc((void*) proc->on_invoke,
                                                    gobj->p_link);
                            }
                        }
                    }
#endif
                    HSD_GObj_NextInvokedProc = proc->next;
                    if (HSD_GObj_DelayedProcInfo.x0.flags != 0) {
                        HSD_GObj_DelayedProcInfo.x0.x0.in_delayed_proc = 1;
                        if (HSD_GObj_DelayedProcInfo.x0.x0.delay_remove_gobj) {
                            HSD_GObjFree(proc->gobj);
                        } else {
                            if (HSD_GObj_DelayedProcInfo.x0.x0
                                    .delay_change_gobj_pri)
                            {
                                HSD_GObjPLink_ChangeGObjPri_Unk(
                                    HSD_GObj_DelayedProcInfo.type, proc->gobj,
                                    HSD_GObj_DelayedProcInfo.p_link,
                                    HSD_GObj_DelayedProcInfo.p_prio,
                                    HSD_GObj_DelayedProcInfo.gobj);
                            }
                            if (HSD_GObj_DelayedProcInfo.x0.x0
                                    .delay_remove_proc)
                            {
                                HSD_GObjProc_RemoveProc(proc);
                            }
                        }
                        HSD_GObj_DelayedProcInfo.x0.flags = 0;
                    }
                    HSD_GObj_CurrentInvokedProcGObj = NULL;
                    HSD_GObj_CurrentInvokedProc = NULL;
                }
            }
            proc = HSD_GObj_NextInvokedProc;
        }
    }
}

/// GObj_GetFlagFromArray
u32 HSD_GObj_80390EB8(s32 i)
{
    return HSD_GObj_804085F0[i];
}

static inline void render_gobj(HSD_GObj* cur, int i)
{
    HSD_GObj* saved = HSD_GObj_804D7814;
    HSD_GObj_804D7814 = cur;
    cur->render_cb(cur, i);
#ifdef MELEE_NATIVE
    {
        extern int melee_native_proc_trace;
        void MeleeNativeProcTrace(void* fn, int p_link);
        if (melee_native_proc_trace) {
            MeleeNativeProcTrace((void*) cur->render_cb, -100 - i);
        }
    }
#endif
    HSD_GObj_804D7814 = saved;
}

/// GObj_SetTextureCamera
void HSD_GObj_80390ED0(HSD_GObj* gobj, u32 mask)
{
    s32 i = 0;
    while (mask) {
        if (mask & 1) {
            u64 prios = gobj->gxlink_prios;
            s32 j = 0;
            while (prios) {
                if (prios & 1) {
                    HSD_GObj* cur;
                    for (cur = HSD_GObjGXLinkHead[j]; cur != NULL;
                         cur = cur->next_gx)
                    {
                        if (cur->render_cb != NULL) {
                            render_gobj(cur, i);
                        }
                    }
                }
                j++;
                prios >>= 1;
            }
        }
        i++;
        mask >>= 1;
    }
}

/// GObj_RunGXLinkMaxCallbacks
void HSD_GObj_80390FC0(void)
{
    HSD_GObj* saved;
    HSD_GObj* cur = HSD_GObjGXLinkHead[HSD_GObjLibInitData.gx_link_max + 1];
    while (cur != NULL) {
        if (cur->render_cb != NULL) {
            saved = HSD_GObj_804D7818;
            HSD_GObj_804D7818 = cur;
            cur->render_cb(cur, 0);
#ifdef MELEE_NATIVE
            {
                extern int melee_native_proc_trace;
                void MeleeNativeProcTrace(void* fn, int p_link);
                if (melee_native_proc_trace) {
                    MeleeNativeProcTrace((void*) cur->render_cb, -2);
                }
            }
#endif
            HSD_GObj_804D7818 = saved;
        }
        cur = cur->next_gx;
    }
}

struct _unk_gobj_struct HSD_GObj_DelayedProcInfo;
HSD_ObjAllocData gobjproc_alloc_data;
HSD_ObjAllocData gobj_alloc_data;
HSD_GObjLibInitDataType HSD_GObjLibInitData;

#ifdef MELEE_NATIVE
#include <stdio.h>
#include <stdlib.h>

#include "jobj.h"
/* Rollback: JObj world matrices are computed lazily (HSD_JObjSetupMatrix only
 * when dirty, and a child reads its parent's matrix as it stands). Drawing
 * walks every visible tree top-down and refreshes them; game logic that reads
 * a joint without a draw in between sees matrices left from an older frame, or
 * a child computed from a stale parent. So a frame skipped by catch-up (or
 * re-run by rollback, which never draws) computed hit/hurt positions
 * differently from a drawn one: a Fountain of Dreams trace split at frame 1203
 * with identical inputs, one device registering a hit (8 more RNG draws, P2's
 * percent changed) the other did not. After every match logic frame, refresh
 * every JObj tree top-down as a draw would, so logic sees the same matrices
 * whether or not the frame is drawn. MELEE_JOBJ_MTX_SYNC=0 turns it off. */
static void native_jobj_sync_tree(HSD_JObj* jobj, int depth)
{
    for (; jobj != NULL; jobj = jobj->next) {
        HSD_JObjSetupMatrix(jobj);
        if (depth < 64 && !(jobj->flags & 0x1000) && jobj->child != NULL) {
            native_jobj_sync_tree(jobj->child, depth + 1);
        }
    }
}
/* Rollback (diagnostic): name the game object a MEM1 address belongs to, for
 * the MELEE_ROLLBACK_DIAG diff lines. Walks every GObj, its JObj tree (with
 * each joint's DObj/MObj) and its user data. Returns 0 when nothing matched.
 */
#include "dobj.h"
#include "mobj.h"
static int native_desc_jobj(HSD_JObj* jobj, const char* a, char* out, int cap,
                            HSD_GObj* g, int* idx, int depth)
{
    for (; jobj != NULL; jobj = jobj->next) {
        int my = (*idx)++;
        if (a >= (const char*) jobj &&
            a < (const char*) jobj + sizeof(HSD_JObj))
        {
            snprintf(out, cap, "gobj cls %u plink %u jobj#%d +0x%x (flags %x)",
                     g->classifier, g->p_link, my,
                     (unsigned) (a - (const char*) jobj),
                     (unsigned) jobj->flags);
            return 1;
        }
        if (!(jobj->flags & (0x20 | 0x4000)))
        { /* not particle / spline: u is a DObj list */
            HSD_DObj* d;
            int dn = 0;
            for (d = jobj->u.dobj; d != NULL && dn < 64; d = d->next, dn++) {
                if (a >= (const char*) d &&
                    a < (const char*) d + sizeof(HSD_DObj))
                {
                    snprintf(out, cap,
                             "gobj cls %u plink %u jobj#%d dobj#%d +0x%x",
                             g->classifier, g->p_link, my, dn,
                             (unsigned) (a - (const char*) d));
                    return 1;
                }
                if (d->mobj && a >= (const char*) d->mobj &&
                    a < (const char*) d->mobj + sizeof(HSD_MObj))
                {
                    snprintf(out, cap,
                             "gobj cls %u plink %u jobj#%d dobj#%d mobj +0x%x",
                             g->classifier, g->p_link, my, dn,
                             (unsigned) (a - (const char*) d->mobj));
                    return 1;
                }
            }
        }
        if (depth < 64 && jobj->child != NULL &&
            native_desc_jobj(jobj->child, a, out, cap, g, idx, depth + 1))
        {
            return 1;
        }
    }
    return 0;
}

int MeleeNativeDescribeAddr(const void* p, char* out, int cap)
{
    const char* a = (const char*) p;
    int link;
    const char* best_ud = NULL;
    HSD_GObj* best_g = NULL;
    for (link = 0; link < HSD_GOBJ_PLINK_MAX; link++) {
        HSD_GObj* gobj;
        for (gobj = HSD_GObjPLinkHead[link]; gobj != NULL; gobj = gobj->next) {
            if (a >= (const char*) gobj &&
                a < (const char*) gobj + sizeof(HSD_GObj))
            {
                snprintf(out, cap, "gobj cls %u plink %u itself +0x%x",
                         gobj->classifier, gobj->p_link,
                         (unsigned) (a - (const char*) gobj));
                return 1;
            }
            if (gobj->obj_kind == HSD_GObj_JObjKind && gobj->hsd_obj != NULL) {
                int idx = 0;
                HSD_JObj* root = gobj->hsd_obj;
                /* the root alone (its next is not this object's), then its
                 * children */
                if (a >= (const char*) root &&
                    a < (const char*) root + sizeof(HSD_JObj))
                {
                    snprintf(out, cap,
                             "gobj cls %u plink %u jobj#0 +0x%x (flags %x)",
                             gobj->classifier, gobj->p_link,
                             (unsigned) (a - (const char*) root),
                             (unsigned) root->flags);
                    return 1;
                }
                idx = 1;
                if (root->child != NULL &&
                    native_desc_jobj(root->child, a, out, cap, gobj, &idx, 1))
                {
                    return 1;
                }
            }
            /* user data: size unknown here, so take the closest one below the
             * address (within 0x2400, a Fighter's size) and check the rest
             * first */
            if (gobj->user_data != NULL &&
                a >= (const char*) gobj->user_data &&
                a < (const char*) gobj->user_data + 0x2400 &&
                (best_ud == NULL || (const char*) gobj->user_data > best_ud))
            {
                best_ud = gobj->user_data;
                best_g = gobj;
            }
        }
    }
    if (best_g != NULL) {
        snprintf(out, cap, "gobj cls %u plink %u user_data +0x%x?",
                 best_g->classifier, best_g->p_link, (unsigned) (a - best_ud));
        return 1;
    }
    return 0;
}

void MeleeNativeJObjMatrixSync(void)
{
    static int on = -1;
    int link;
    if (on < 0) {
        const char* v = getenv("MELEE_JOBJ_MTX_SYNC");
        on = !(v != NULL && v[0] == '0');
        fprintf(stderr, "[jobj-mtx-sync] %s\n", on ? "on" : "off");
    }
    if (!on) {
        return;
    }
    for (link = 0; link < HSD_GOBJ_PLINK_MAX; link++) {
        HSD_GObj* gobj;
        for (gobj = HSD_GObjPLinkHead[link]; gobj != NULL; gobj = gobj->next) {
            if (gobj->obj_kind == HSD_GObj_JObjKind && gobj->hsd_obj != NULL) {
                /* The root only: its next is not part of this object's tree.
                 */
                HSD_JObj* root = gobj->hsd_obj;
                HSD_JObjSetupMatrix(root);
                if (!(root->flags & 0x1000) && root->child != NULL) {
                    native_jobj_sync_tree(root->child, 1);
                }
            }
        }
    }
}
#endif
