#include "fobj.h"

#include <string.h>
#ifdef MELEE_NATIVE
#include <stdlib.h>
#endif

#include "debug.h"
#include "spline.h"

HSD_ObjAllocData fobj_alloc_data;

HSD_ObjAllocData* HSD_FObjGetAllocData(void)
{
    return &fobj_alloc_data;
}

void HSD_FObjInitAllocData(void)
{
    HSD_ObjAllocInit(HSD_FObjGetAllocData(), sizeof(HSD_FObj), 4);
}

void HSD_FObjRemove(HSD_FObj* fobj)
{
    if (!fobj) {
        return;
    }

    HSD_FObjFree(fobj);
}

void HSD_FObjRemoveAll(HSD_FObj* fobj)
{
    if (fobj == NULL) {
        return;
    }
    HSD_FObjRemoveAll(fobj->next);
    HSD_FObjRemove(fobj);
}

u32 HSD_FObjSetState(HSD_FObj* fobj, u32 state)
{
    if (fobj) {
        fobj->flags = (state & 0xF) | (fobj->flags & 0xF0);
    }
    return state;
}

u32 HSD_FObjGetState(HSD_FObj* fobj)
{
    if (!fobj) {
        return 0;
    }
    return fobj->flags & 0xF;
}

static inline void HSD_FObjReqAnim(HSD_FObj* fobj, f32 startframe)
{
    if (fobj == NULL) {
        return;
    }

    fobj->ad = fobj->ad_head;
    fobj->time = (f32) fobj->startframe + startframe;
    fobj->op = 0;
    fobj->op_intrp = 0;
    fobj->flags &= ~0x40;
    fobj->nb_pack = 0;
    fobj->fterm = 0;
    fobj->p0 = 0.f;
    fobj->p1 = 0.f;
    fobj->d0 = 0.f;
    fobj->d1 = 0.f;
    HSD_FObjSetState(fobj, 1);
}

void HSD_FObjReqAnimAll(HSD_FObj* fobj, f32 startframe)
{
    HSD_FObj* fp;

    if (fobj == NULL) {
        return;
    }

    for (fp = fobj; fp != NULL; fp = fp->next) {
        HSD_FObjReqAnim(fp, startframe);
    }
}

static inline void FObj_FlushKeyData(HSD_FObj* fobj, void* obj,
                                     HSD_ObjUpdateFunc obj_update, f32 rate)
{
    if (fobj->op_intrp == HSD_A_OP_KEY) {
        HSD_FObjInterpretAnim(fobj, obj, obj_update, rate);
    }
}

void HSD_FObjStopAnim(HSD_FObj* fobj, void* obj, HSD_ObjUpdateFunc obj_update,
                      f32 rate)
{
    if (fobj == NULL) {
        return;
    }

    FObj_FlushKeyData(fobj, obj, obj_update, rate);
    HSD_FObjSetState(fobj, 0);
}

void HSD_FObjStopAnimAll(HSD_FObj* fobj, void* obj,
                         HSD_ObjUpdateFunc obj_update, f32 rate)
{
    for (; fobj != NULL; fobj = fobj->next) {
        HSD_FObjStopAnim(fobj, obj, obj_update, rate);
    }
}

union parseFloat_u {
    f32 f;
    u32 d;
};

static f32 parseFloat(u8** pos, u8 frac)
{
    union parseFloat_u u;
    f32 numer;
    s32 denom;

    if (frac == HSD_A_FRAC_FLOAT) {
        u.d = (s32) ((*pos)++)[0];
        u.d |= ((*pos)++)[0] << 8;
        u.d |= ((*pos)++)[0] << 16;
        #ifdef MELEE_NATIVE
        u.d |= (u32) ((*pos)++)[0] << 24;
#else
        u.d |= ((*pos)++)[0] << 24;
#endif
        return u.f;
    }

    denom = (1 << (frac & 0x1F));
    switch (frac & 0xE0) {
    case HSD_A_FRAC_S8:
        numer = (s8) (*pos)[0];
        *pos += 1;
        break;
    case HSD_A_FRAC_U8:
        numer = (*pos)[0];
        *pos += 1;
        break;
    case HSD_A_FRAC_S16:
        #ifdef MELEE_NATIVE
        numer = (s16) (((u16) (*pos)[1] << 8) | (*pos)[0]);
#else
        numer = ((s8) (*pos)[1] << 8) | (*pos)[0];
#endif
        *pos += 2;
        break;
    case HSD_A_FRAC_U16:
        numer = ((*pos)[1] << 8) | (*pos)[0];
        *pos += 2;
        break;
    default:
        return 0.0f;
    }
    return numer / denom;
}

static u8 parseOpCode(u8** curr_parse)
{
    return (**curr_parse) & 0xF;
}

static u32 parsePackInfo(u8** adp)
{
    u8 d;
    u32 nb_pack;
    s32 shift;

    d = *(*adp)++;
    nb_pack = ((d >> 4) & 7) + 1;
    shift = 3;
    if (!(d & 0x80)) {
        return nb_pack;
    }
    do {
        d = *(*adp)++;
        nb_pack += (d & 0x7F) << shift;
        shift += 7;
    } while (d & 0x80);
    return nb_pack;
}

static void FObjLaunchKeyData(HSD_FObj* fobj)
{
    if ((fobj->flags & 0x40) != 0) {
        fobj->op_intrp = fobj->op;
        fobj->flags &= ~0x40;
        fobj->flags |= 0x80;
        fobj->p0 = fobj->p1;
    }
}

static s32 parseWait(u8** adp)
{
    u8 d;
    s32 wait = 0;
    s32 shift = 0;

    do {
        d = *(*adp)++;
        wait |= (d & 0x7f) << shift;
        shift += 7;
    } while (d & 0x80);

    return wait;
}

static u32 FObjLoadWait(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x16C, st == FOBJ_LOAD_WAIT);

    if ((unsigned) (fobj->ad - fobj->ad_head) >= fobj->length) {
        return 6;
    } else {
        fobj->fterm = parseWait(&fobj->ad);
        fobj->flags |= 0x20;
        return HSD_FObjSetState(fobj, 2);
    }
}

static u32 FObjAnimCON(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x17F, st == FOBJ_LOAD_DATA0 || st == FOBJ_LOAD_DATA);

    fobj->p0 = fobj->p1;
    fobj->p1 = parseFloat(&fobj->ad, fobj->frac_value);
    if (fobj->op_intrp != 5) {
        fobj->d0 = fobj->d1;
        fobj->d1 = 0.0F;
    }

    return HSD_FObjSetState(fobj, st == FOBJ_LOAD_DATA0 ? 3 : 4);
}

static u32 FObjAnimLinear(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x193, st == FOBJ_LOAD_DATA0 || st == FOBJ_LOAD_DATA);

    fobj->p0 = fobj->p1;
    fobj->p1 = parseFloat(&fobj->ad, fobj->frac_value);
    if (fobj->op_intrp != 5) {
        fobj->d0 = fobj->d1;
        fobj->d1 = 0.0F;
    }

    return HSD_FObjSetState(fobj, st == FOBJ_LOAD_DATA0 ? 3 : 4);
}

static u32 FObjAnimSPL0(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x1A7, st == FOBJ_LOAD_DATA0 || st == FOBJ_LOAD_DATA);

    fobj->p0 = fobj->p1;
    fobj->d0 = fobj->d1;
    fobj->p1 = parseFloat(&fobj->ad, fobj->frac_value);
    fobj->d1 = 0.0F;

    return HSD_FObjSetState(fobj, st == FOBJ_LOAD_DATA0 ? 3 : 4);
}

static u32 FObjAnimSPL(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x1B9, st == FOBJ_LOAD_DATA0 || st == FOBJ_LOAD_DATA);

    fobj->p0 = fobj->p1;
    fobj->p1 = parseFloat(&fobj->ad, fobj->frac_value);
    fobj->d0 = fobj->d1;
    fobj->d1 = parseFloat(&fobj->ad, fobj->frac_slope);

    return HSD_FObjSetState(fobj, st == FOBJ_LOAD_DATA0 ? 3 : 4);
}

static u32 FObjAnimSLP(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x1CC, st == FOBJ_LOAD_DATA0 || st == FOBJ_LOAD_DATA);

    fobj->d0 = fobj->d1;
    fobj->d1 = parseFloat(&fobj->ad, fobj->frac_slope);

    return HSD_FObjGetState(fobj);
}

static u32 FObjAnimKey(HSD_FObj* fobj)
{
    u32 st = HSD_FObjGetState(fobj);
    HSD_ASSERT(0x1E9, st == FOBJ_LOAD_DATA0 || st == FOBJ_LOAD_DATA);

    FObjLaunchKeyData(fobj);
    fobj->p1 = parseFloat(&fobj->ad, fobj->frac_value);
    fobj->flags |= 0x40;

    return HSD_FObjSetState(fobj, st == FOBJ_LOAD_DATA0 ? 3 : 4);
}

static inline u32 FObjLoadData(HSD_FObj* fobj)
{
    if ((unsigned) (fobj->ad - fobj->ad_head) >= fobj->length) {
        return 6;
    } else {
        fobj->op_intrp = fobj->op;
        if (fobj->nb_pack == 0) {
            fobj->op = parseOpCode(&fobj->ad);
            fobj->nb_pack = parsePackInfo(&fobj->ad);
        }

        fobj->nb_pack -= 1;

        switch (fobj->op) {
        case HSD_A_OP_CON:
            return FObjAnimCON(fobj);

        case HSD_A_OP_LIN:
            return FObjAnimLinear(fobj);

        case HSD_A_OP_SPL0:
            return FObjAnimSPL0(fobj);

        case HSD_A_OP_SPL:
            return FObjAnimSPL(fobj);

        case HSD_A_OP_SLP:
            return FObjAnimSLP(fobj);

        case HSD_A_OP_KEY:
            return FObjAnimKey(fobj);

        default:
            return 0;
        }
    }
}

void FObjUpdateAnim(HSD_FObj* fobj, void* obj, HSD_ObjUpdateFunc obj_update)
{
    f32 phi_f0;
    HSD_ObjData fobjdata;

    if (obj_update == NULL) {
        return;
    }
    switch (fobj->op_intrp) {
    case HSD_A_OP_KEY:
        if (fobj->flags & 0x80) {
            fobjdata.fv = fobj->p0;
            fobj->flags &= 0xFFFFFF7F;
        } else {
            return;
        }
        break;
    case HSD_A_OP_CON:
        if (fobj->time >= fobj->fterm) {
            phi_f0 = fobj->p1;
        } else {
            phi_f0 = fobj->p0;
        }
        fobjdata.fv = phi_f0;
        break;
    case HSD_A_OP_LIN:
        if (fobj->flags & 0x20) {
            fobj->flags = fobj->flags & 0xFFFFFFDF;
            if (fobj->fterm != 0) {
                fobj->d0 = (fobj->p1 - fobj->p0) / fobj->fterm;
            } else {
                fobj->d0 = 0;
                fobj->p0 = fobj->p1;
            }
        }
        fobjdata.fv = fobj->d0 * fobj->time + fobj->p0;
        break;
    case HSD_A_OP_SPL0:
    case HSD_A_OP_SPL:
    case HSD_A_OP_SLP:
        if (fobj->fterm != 0) {
            fobjdata.fv =
                splGetHelmite(1.0 / fobj->fterm, fobj->time, fobj->p0,
                              fobj->p1, fobj->d0, fobj->d1);
        } else {
            fobjdata.fv = fobj->p1;
        }
        break;
    default:
        break;
    }
    obj_update(obj, fobj->obj_type, &fobjdata);
}

void HSD_FObjInterpretAnim(HSD_FObj* fobj, void* obj,
                           HSD_ObjUpdateFunc obj_update, f32 rate)
{
    f32 fterm;
    u32 state;

    fterm = 0.0F;
    state = fobj != NULL ? HSD_FObjGetState(fobj) : 0;
    if (state != 0 && !(fobj->time += rate, (fobj->time < 0.0))) {
        for (;;) {
            switch (state) {
            case 6: {
                fobj->time += fterm;
                FObjLaunchKeyData(fobj);
                FObjUpdateAnim(fobj, obj, obj_update);
                return;
            }
            case 1:
            case 2: {
                state = FObjLoadData(fobj);
                break;
            }
            case 3: {
                if ((fobj->flags & 0x80) != 0) {
                    FObjUpdateAnim(fobj, obj, obj_update);
                }
                state = FObjLoadWait(fobj);
                break;
            }
            case 4: {
                if (fobj->fterm <= fobj->time) {
                    u8 _[8];
                    state =
#ifdef MUST_MATCH
                        state =
#endif
                            3;

                    fterm = fobj->fterm;
                    fobj->time -= fobj->fterm;
                    HSD_FObjSetState(fobj, state);
                    break;
                }
                FObjUpdateAnim(fobj, obj, obj_update);
                state =
#ifdef MUST_MATCH
                    state =
#endif
                        5;
                HSD_FObjSetState(fobj, state);
                return;
            }
            case 5: {
                state =
#ifdef MUST_MATCH
                    state =
#endif
                        4;
                HSD_FObjSetState(fobj, state);
                break;
            }
            case 0:
                return;
            }
        }
    }
}

void HSD_FObjInterpretAnimAll(void* fobj, void* obj,
                              HSD_ObjUpdateFunc obj_update, f32 rate)
{
    HSD_FObj* fobjNew = (HSD_FObj*) fobj;
    while (fobjNew != NULL) {
        HSD_FObjInterpretAnim(fobjNew, obj, obj_update, rate);
        fobjNew = fobjNew->next;
    }
}

HSD_FObj* HSD_FObjLoadDesc(HSD_FObjDesc* desc)
{
    if (desc != NULL) {
        HSD_FObj* fobj = HSD_FObjAlloc();
        fobj->next = HSD_FObjLoadDesc(desc->next);
        fobj->startframe = desc->startframe;
        fobj->obj_type = desc->type;
        fobj->frac_value = desc->frac_value;
        fobj->frac_slope = desc->frac_slope;
#ifdef MELEE_NATIVE
        HSD_FObjCopyBytecode(fobj, desc->ad, desc->length);
#else
        fobj->ad_head = desc->ad;
        fobj->length = desc->length;
#endif
        fobj->flags = 0;
        return fobj;
    }
    return NULL;
}

HSD_FObj* HSD_FObjAlloc(void)
{
    HSD_FObj* new = HSD_ObjAlloc(HSD_FObjGetAllocData());
    HSD_ASSERT(0x2F3, new);
    memset(new, 0, sizeof(HSD_FObj));
    return new;
}

#ifdef MELEE_NATIVE
#include <stdio.h>
/* Rollback: the bytecode copies used to come from the host heap, outside the
 * game state a rollback snapshot holds, so a restore brought back FObjs whose
 * copies were already freed (double frees, heap corruption on the handheld).
 * They now come from this arena, which is game data (it sits in the
 * snapshotted bss with its free lists), so a restore puts copies and allocator
 * back together. Power-of-two size classes, 16-byte header; the host heap is
 * only a fallback when the arena is full. */
#define FOBJ_ARENA_SIZE (4 * 1024 * 1024)
#define FOBJ_ARENA_CLASSES 13 /* 16 B .. 64 KB */
#define FOBJ_ARENA_MAGIC 0x46424131u
typedef struct FObjArenaBlock {
    u32 magic;
    u32 cls;
    struct FObjArenaBlock* next;
} FObjArenaBlock;
static u8* fobj_arena;
static u32 fobj_arena_top;
static FObjArenaBlock* fobj_arena_free[FOBJ_ARENA_CLASSES];
static int fobj_arena_warned;

void* MeleeNativeFObjArena(unsigned* used)
{
    *used = fobj_arena_top;
    return fobj_arena;
}
static u32 fobj_arena_live; /* blocks handed out; at 0 the whole arena is free
                               again */

/* Take a free block of class cls, splitting a larger free block if that class
 * is empty. */
static FObjArenaBlock* fobj_arena_take(u32 cls)
{
    u32 c = cls;
    FObjArenaBlock* b;
    while (c < FOBJ_ARENA_CLASSES && fobj_arena_free[c] == NULL) {
        c++;
    }
    if (c >= FOBJ_ARENA_CLASSES) {
        return NULL;
    }
    b = fobj_arena_free[c];
    fobj_arena_free[c] = b->next;
    while (c > cls) { /* give the upper half back one class down */
        FObjArenaBlock* half;
        c--;
        half = (FObjArenaBlock*) ((u8*) b + (16u << c));
        half->magic = 0;
        half->cls = c;
        half->next = fobj_arena_free[c];
        fobj_arena_free[c] = half;
    }
    return b;
}

static void* fobj_arena_alloc(u32 length)
{
    u32 cls = 0;
    u32 need = length + 16;
    while (cls < FOBJ_ARENA_CLASSES && (16u << cls) < need) {
        cls++;
    }
    if (cls < FOBJ_ARENA_CLASSES) {
        FObjArenaBlock* b = NULL;
        if (fobj_arena == NULL) {
            fobj_arena = calloc(
                1, FOBJ_ARENA_SIZE); /* lazily touched; most of it never is */
            HSD_ASSERT(0, fobj_arena != NULL);
        }
        if (fobj_arena_live == 0) { /* nothing live: start over (no
                                       fragmentation carried between scenes) */
            int i;
            fobj_arena_top = 0;
            for (i = 0; i < FOBJ_ARENA_CLASSES; i++) {
                fobj_arena_free[i] = NULL;
            }
        }
        if (fobj_arena_free[cls] != NULL) {
            b = fobj_arena_free[cls];
            fobj_arena_free[cls] = b->next;
        } else if (fobj_arena_top + (16u << cls) <= FOBJ_ARENA_SIZE) {
            b = (FObjArenaBlock*) (fobj_arena + fobj_arena_top);
            fobj_arena_top += 16u << cls;
        } else {
            b = fobj_arena_take(cls);
        }
        if (b != NULL) {
            fobj_arena_live++;
            b->magic = FOBJ_ARENA_MAGIC;
            b->cls = cls;
            b->next = NULL;
            return (u8*) b + 16;
        }
    }
    if (!fobj_arena_warned) {
        fobj_arena_warned = 1;
        fprintf(stderr,
                "[fobj-arena] full (%u bytes used), host heap fallback: "
                "rollback unsafe\n",
                fobj_arena_top);
    }
    return malloc(length);
}

unsigned MeleeNativeFObjArenaUsed(void)
{
    return fobj_arena_top;
}

static void fobj_arena_free_ptr(void* p)
{
    u8* q = p;
    FObjArenaBlock* b;
    if (q == NULL) {
        return;
    }
    if (fobj_arena == NULL || q < fobj_arena ||
        q >= fobj_arena + FOBJ_ARENA_SIZE)
    {
        free(p);
        return;
    }
    b = (FObjArenaBlock*) (q - 16);
    HSD_ASSERT(0, b->magic == FOBJ_ARENA_MAGIC && b->cls < FOBJ_ARENA_CLASSES);
    b->magic = 0;
    fobj_arena_live--;
    b->next = fobj_arena_free[b->cls];
    fobj_arena_free[b->cls] = b;
}
#endif

void HSD_FObjFree(HSD_FObj* fobj)
{
#ifdef MELEE_NATIVE
    fobj_arena_free_ptr(fobj->ad_head);
#endif
    HSD_ObjFree(HSD_FObjGetAllocData(), fobj);
}

#ifdef MELEE_NATIVE
// Animation scratch archives can be replaced while an earlier track is still
// playing. A live native track owns its bytecode until HSD_FObjFree.
void HSD_FObjCopyBytecode(HSD_FObj* fobj, const u8* data, u32 length)
{
    fobj->length = length;
    fobj->ad_head = length ? fobj_arena_alloc(length) : NULL;
    HSD_ASSERT(0, !length || fobj->ad_head);
    if (length) memcpy(fobj->ad_head, data, length);
}
#endif
