// Controls profile (native/controls_profile.cpp): the game-side reads it needs
// for Ultimate's "jump + A = short-hop aerial", so the aerial comes out on the
// fighter's first airborne frame whatever its jumpsquat length. Read only; it
// changes nothing in the game.
#ifdef MELEE_NATIVE
#include <melee/ft/fighter.h>
#include <melee/ft/inlines.h>
#include <melee/ft/types.h>
#include <melee/pl/player.h>

int MeleeNativeControlsAirborne(int port)
{
    HSD_GObj* gobj;
    Fighter* fp;
    if (port < 0 || port > 3) {
        return -1;
    }
    gobj = Player_GetEntity(port);
    if (gobj == NULL) {
        return -1;
    }
    fp = GET_FIGHTER(gobj);
    if (fp == NULL) {
        return -1;
    }
    return fp->ground_or_air == GA_Air ? 1 : 0;
}
#endif

#ifdef MELEE_NATIVE
// For the input trace only: the fighter's vertical speed and its short-hop /
// full-hop start speeds, so the trace can say which jump came out. Returns 0
// when there is no fighter.
int MeleeNativeControlsJumpSpeeds(int port, float* vy, float* hop_v,
                                  float* jump_v)
{
    HSD_GObj* gobj;
    Fighter* fp;
    if (port < 0 || port > 3) {
        return 0;
    }
    gobj = Player_GetEntity(port);
    if (gobj == NULL) {
        return 0;
    }
    fp = GET_FIGHTER(gobj);
    if (fp == NULL) {
        return 0;
    }
    *vy = fp->self_vel.y;
    *hop_v = fp->co_attrs.hop_v_initial_velocity;
    *jump_v = fp->co_attrs.jump_v_initial_velocity;
    return 1;
}
#endif

#ifdef MELEE_NATIVE
// Tap short hop: this port's jumpsquat length in frames
// (co_attrs.jump_startup_time), or -1 with no fighter. Read only.
int MeleeNativeControlsJumpSquat(int port)
{
    HSD_GObj* gobj;
    Fighter* fp;
    if (port < 0 || port > 3) {
        return -1;
    }
    gobj = Player_GetEntity(port);
    if (gobj == NULL) {
        return -1;
    }
    fp = GET_FIGHTER(gobj);
    if (fp == NULL) {
        return -1;
    }
    return (int) (fp->co_attrs.jump_startup_time + 0.5f);
}
#endif
