// Controls profile for handhelds: remaps this device's own buttons for fights.
// The online lobby's Controls page edits it; pad_bridge.cpp applies it to this device's own pad (port 0, before the
// netplay capture), during fights only. Menus keep the plain layout so nobody can lock themselves out.
//
// Online safety: everything here only changes which GameCube presses this device produces. The other players receive
// the result like any other input, so two devices with different layouts cannot desync, and nothing here is part of
// the online settings digest (rumble off only skips this device's motor).
//
// Buttons (as a PortMaster-style launcher maps them, nintendo layout): A, B, X, Y -> GameCube A, B, X, Y; R1 -> Z;
// L2 -> L; R2 -> R; L1 is not a GameCube button, read from SDL here (when a gptokeyb2 walk key sits on L1, it keeps
// working). MELEE_BUTTONS=xbox swaps the face buttons back, so A/B and X/Y trade sources then.
//
// Profile: $XDG_CONFIG_HOME/melee-native/controls.txt (key=value). Missing file = defaults (the plain layout).
#include <dolphin/pad.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {
struct MeleePadStatus {
    u16 button;
    s8 stickX, stickY, substickX, substickY;
    u8 triggerLeft, triggerRight, analogA, analogB;
    s8 err;
};

enum Action {
    Act_Attack, Act_Special, Act_Jump, Act_ShortHop, Act_Shield, Act_Grab, Act_Smash, Act_Walk, Act_Run, Act_Taunt, Act_None,
    Act_Count
};
const char* const kActionNames[Act_Count] = {
    "Attack", "Special", "Jump", "Short hop", "Shield", "Grab", "Smash", "Walk", "Run", "Taunt", "None",
};
const char* const kActionKeys[Act_Count] = {
    "attack", "special", "jump", "shorthop", "shield", "grab", "smash", "walk", "run", "taunt", "none",
};

enum Button { Btn_A, Btn_B, Btn_X, Btn_Y, Btn_R1, Btn_L1, Btn_L2, Btn_R2, Btn_Count };
const char* const kButtonNames[Btn_Count] = { "A", "B", "X", "Y", "R1", "L1", "L2", "R2" };
const char* const kButtonKeys[Btn_Count] = { "a", "b", "x", "y", "r1", "l1", "l2", "r2" };
// Defaults = the plain layout: A attack, B special, X/Y jump, R1 grab (Z), L1 walk, L2/R2 shield.
const u8 kDefaults[Btn_Count] = { Act_Attack, Act_Special, Act_Jump, Act_Jump, Act_Grab, Act_Walk, Act_Shield, Act_Shield };

// Items the menu reads and writes: 0-7 buttons, then the toggles.
// Item_HopAerial: Ultimate's jump + A = short-hop aerial.
// Item_TapHop: the jump button does both: quick tap = short hop, hold = full hop (off by default: it delays a
// ground jump by up to tap_hop_ms, profile key taphop=on).
enum Item { Item_TapJump = Btn_Count, Item_ABSmash, Item_Rumble, Item_HopAerial, Item_TapHop, Item_Count };

struct Profile {
    u8 action[Btn_Count];
    u8 tap_jump = 1, ab_smash = 0, rumble = 1, hop_aerial = 0, tap_hop = 0;
    int tap_hop_ms = 100; // tap window: a jump released within this time after the press is a short hop
};
Profile g_profile;
bool g_loaded = false;

// Light tilt for "Walk (hold)": Melee dashes past 0.8 (64 of 80 raw) and walks below it.
constexpr s8 kWalkTilt = 54;
// Tap jump off: up stays under Melee's jump threshold (0.6625) unless an attack, special or grab is pressed
// on that frame (so up-tilt, up-smash with A+B / the smash button, and up-B still work).
constexpr s8 kNoTapJumpY = 44;

std::string profile_path() {
    const char* base = std::getenv("XDG_CONFIG_HOME");
    std::string dir;
    if (base && *base) dir = std::string(base) + "/melee-native";
    else if (const char* home = std::getenv("HOME")) dir = std::string(home) + "/.config/melee-native";
    else dir = ".";
    return dir + "/controls.txt";
}

void set_defaults(Profile& p) {
    p = Profile{};
    std::memcpy(p.action, kDefaults, sizeof p.action);
}

void load() {
    if (g_loaded) return;
    g_loaded = true;
    set_defaults(g_profile);
    std::FILE* f = std::fopen(profile_path().c_str(), "r");
    if (!f) return;
    char line[128];
    while (std::fgets(line, sizeof line, f)) {
        char key[32], value[32];
        if (std::sscanf(line, " %31[^= ] = %31s", key, value) != 2) continue;
        for (int b = 0; b < Btn_Count; ++b)
            if (std::strcmp(key, kButtonKeys[b]) == 0)
                for (int a = 0; a < Act_Count; ++a)
                    if (std::strcmp(value, kActionKeys[a]) == 0) g_profile.action[b] = (u8) a;
        const int on = std::strcmp(value, "on") == 0;
        if (std::strcmp(key, "tapjump") == 0) g_profile.tap_jump = (u8) on;
        if (std::strcmp(key, "absmash") == 0) g_profile.ab_smash = (u8) on;
        if (std::strcmp(key, "hopaerial") == 0) g_profile.hop_aerial = (u8) on;
        if (std::strcmp(key, "rumble") == 0) g_profile.rumble = (u8) on;
        if (std::strcmp(key, "taphop") == 0) g_profile.tap_hop = (u8) on;
        if (std::strcmp(key, "taphopms") == 0) {
            const int ms = std::atoi(value);
            if (ms >= 50 && ms <= 250) g_profile.tap_hop_ms = ms;
        }
    }
    std::fclose(f);
    std::fprintf(stderr, "[controls] profile loaded from %s\n", profile_path().c_str());
}

void save() {
    const std::string path = profile_path(), tmp = path + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) {
        std::fprintf(stderr, "[controls] could not write %s\n", tmp.c_str());
        return;
    }
    std::fprintf(f, "# Melee controls profile (edited in Online Play > Controls)\n");
    for (int b = 0; b < Btn_Count; ++b) std::fprintf(f, "%s=%s\n", kButtonKeys[b], kActionKeys[g_profile.action[b]]);
    std::fprintf(f, "tapjump=%s\nabsmash=%s\nrumble=%s\nhopaerial=%s\ntaphop=%s\ntaphopms=%d\n",
                 g_profile.tap_jump ? "on" : "off", g_profile.ab_smash ? "on" : "off", g_profile.rumble ? "on" : "off",
                 g_profile.hop_aerial ? "on" : "off", g_profile.tap_hop ? "on" : "off", g_profile.tap_hop_ms);
    std::fclose(f);
    std::rename(tmp.c_str(), path.c_str());
}

bool xbox_layout() {
    static const bool x = [] {
        const char* v = std::getenv("MELEE_BUTTONS");
        return v && std::strcmp(v, "xbox") == 0;
    }();
    return x;
}

s8 full(s8 v) { return v > 10 ? 127 : v < -10 ? -127 : 0; }
s8 tilt(s8 v) { return v > 10 ? kWalkTilt : v < -10 ? (s8) -kWalkTilt : 0; }

bool is_default() {
    if (!g_profile.tap_jump || g_profile.ab_smash || g_profile.hop_aerial || g_profile.tap_hop) return false;
    return std::memcmp(g_profile.action, kDefaults, sizeof kDefaults) == 0;
}
} // namespace

extern "C" int MeleeNativeSelectState(void) __attribute__((weak));
// src/melee/mn/mncontrols.c: 1 if that port's fighter is in the air, 0 on the ground, -1 none.
extern "C" int MeleeNativeControlsAirborne(int port) __attribute__((weak));
extern "C" int MeleeNativeControlsJumpSpeeds(int port, float* vy, float* hop_v, float* jump_v) __attribute__((weak));
extern "C" int MeleeNativeControlsJumpSquat(int port) __attribute__((weak));
extern "C" int MeleeNativeNetplayActive(void) __attribute__((weak));
extern "C" int MeleeNativeNetplayLocalPort(void) __attribute__((weak));
static int local_port() {
    // Online, this device plays on its session port; offline on port 1 (0).
    if (MeleeNativeNetplayActive && MeleeNativeNetplayActive() && MeleeNativeNetplayLocalPort) return MeleeNativeNetplayLocalPort();
    return 0;
}

extern "C" int MeleeNativeControlsItemCount(void) { return Item_Count; }
extern "C" int MeleeNativeControlsButtonCount(void) { return Btn_Count; }
extern "C" int MeleeNativeControlsActionCount(void) { return Act_Count; }
extern "C" const char* MeleeNativeControlsButtonName(int b) { return b >= 0 && b < Btn_Count ? kButtonNames[b] : ""; }
extern "C" const char* MeleeNativeControlsActionName(int a) { return a >= 0 && a < Act_Count ? kActionNames[a] : ""; }

extern "C" int MeleeNativeControlsGet(int item) {
    load();
    if (item >= 0 && item < Btn_Count) return g_profile.action[item];
    if (item == Item_TapJump) return g_profile.tap_jump;
    if (item == Item_ABSmash) return g_profile.ab_smash;
    if (item == Item_Rumble) return g_profile.rumble;
    if (item == Item_HopAerial) return g_profile.hop_aerial;
    if (item == Item_TapHop) return g_profile.tap_hop;
    return 0;
}

extern "C" void MeleeNativeControlsSet(int item, int value) {
    load();
    if (item >= 0 && item < Btn_Count) {
        g_profile.action[item] = (u8) (((value % Act_Count) + Act_Count) % Act_Count);
    } else if (item == Item_TapJump) {
        g_profile.tap_jump = value != 0;
    } else if (item == Item_ABSmash) {
        g_profile.ab_smash = value != 0;
    } else if (item == Item_HopAerial) {
        g_profile.hop_aerial = value != 0;
    } else if (item == Item_Rumble) {
        g_profile.rumble = value != 0;
    } else if (item == Item_TapHop) {
        g_profile.tap_hop = value != 0;
    } else {
        return;
    }
    save();
    std::fprintf(stderr, "[controls] item %d = %d (saved)\n", item, MeleeNativeControlsGet(item));
}

extern "C" void MeleeNativeControlsReset(void) {
    load();
    set_defaults(g_profile);
    save();
    std::fprintf(stderr, "[controls] reset to defaults (saved)\n");
}

/// Output only: rumble.c asks before starting a motor (stops always go through).
extern "C" int MeleeNativeControlsRumbleAllowed(void) {
    load();
    return g_profile.rumble;
}

/// pad_bridge.cpp, port 0 (this device), after the keyboard merge and before the lobby / netplay capture.
extern "C" void MeleeNativeControlsApply(void* pad_ptr, int in_fight) {
    auto& p = *static_cast<MeleePadStatus*>(pad_ptr);
    load();
    if (!in_fight || p.err != PAD_ERR_NONE) return;
    const bool l1 = MeleeNativeSelectState && (MeleeNativeSelectState() & 4);
    if (is_default() && !(l1 && g_profile.action[Btn_L1] != Act_Walk)) return;

    const u16 in = p.button;
    bool held[Btn_Count];
    const bool sw = xbox_layout();
    held[Btn_A] = in & (sw ? PAD_BUTTON_B : PAD_BUTTON_A);
    held[Btn_B] = in & (sw ? PAD_BUTTON_A : PAD_BUTTON_B);
    held[Btn_X] = in & (sw ? PAD_BUTTON_Y : PAD_BUTTON_X);
    held[Btn_Y] = in & (sw ? PAD_BUTTON_X : PAD_BUTTON_Y);
    held[Btn_R1] = in & PAD_TRIGGER_Z;
    held[Btn_L1] = l1;
    held[Btn_L2] = (in & PAD_TRIGGER_L) || p.triggerLeft > 100;
    held[Btn_R2] = (in & PAD_TRIGGER_R) || p.triggerRight > 100;

    static bool was[Btn_Count];
    static bool ab_was;
    u16 out = in & ~(PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_X | PAD_BUTTON_Y | PAD_TRIGGER_Z | PAD_TRIGGER_L | PAD_TRIGGER_R);
    u8 trig_l = 0, trig_r = 0;
    bool walk = false, smash = false, run_held = false;
    bool run_mode = false; // a button set to Run: the d-pad walks, that button runs (like a "hold L1 to run" key)
    for (int b = 0; b < Btn_Count; ++b) run_mode = run_mode || g_profile.action[b] == Act_Run;
    // MELEE_TRACE_INPUT=1 logs each press the profile changes ("[controls] r1 -> smash").
    static const bool trace = [] { const char* v = std::getenv("MELEE_TRACE_INPUT"); return v && *v && *v != '0'; }();
    for (int b = 0; b < Btn_Count; ++b) {
        if (!held[b]) continue;
        const bool edge = !was[b];
        if (trace && edge && g_profile.action[b] != kDefaults[b])
            std::fprintf(stderr, "[controls] %s -> %s\n", kButtonKeys[b], kActionKeys[g_profile.action[b]]);
        switch (g_profile.action[b]) {
        case Act_Attack: out |= PAD_BUTTON_A; break;
        case Act_Special: out |= PAD_BUTTON_B; break;
        case Act_Jump: out |= PAD_BUTTON_X; break;
        case Act_ShortHop: if (edge) out |= PAD_BUTTON_X; break; // one frame of jump = short hop
        case Act_Shield:
            if (b == Btn_L2) { out |= PAD_TRIGGER_L; trig_l = 255; } else { out |= PAD_TRIGGER_R; trig_r = 255; }
            break;
        case Act_Grab: out |= PAD_TRIGGER_Z; break;
        case Act_Smash: if (edge) smash = true; break;
        case Act_Walk: if (b != Btn_L1) walk = true; break; // L1: a gptokeyb2 walk key already gives the light tilt
        case Act_Run: run_held = true; break;
        case Act_Taunt: out |= PAD_BUTTON_UP; break; // GameCube d-pad up = taunt (optional, not a default)
        default: break;
        }
    }
    std::memcpy(was, held, sizeof was);
    // L1 is often gptokeyb2's walk key: while it is held the d-pad gives only half travel. When L1 does something
    // else, give the full tilt back; another button set to Walk gives the light tilt instead.
    if (l1 && g_profile.action[Btn_L1] != Act_Walk) { p.stickX = full(p.stickX); p.stickY = full(p.stickY); }
    if (run_mode && !run_held) walk = true;
    if (run_held) { p.stickX = full(p.stickX); p.stickY = full(p.stickY); walk = false; }
    if (walk) { p.stickX = tilt(p.stickX); p.stickY = tilt(p.stickY); }
    // A+B smash (Ultimate): attack and special together = a smash attack in the held direction.
    const bool ab = g_profile.ab_smash && (out & PAD_BUTTON_A) && (out & PAD_BUTTON_B);
    if (ab && !ab_was) smash = true;
    ab_was = ab;
    if (ab) out &= ~(PAD_BUTTON_A | PAD_BUTTON_B);
    if (smash) {
        // No C-stick on most handhelds: the smash button flicks the C-stick toward the held direction
        // (no direction = a plain attack).
        if (p.stickX || p.stickY) {
            p.substickX = full(p.stickX);
            p.substickY = full(p.stickY);
        } else {
            out |= PAD_BUTTON_A;
        }
    }
    // Tap short hop. Melee makes a short hop when the jump button is let go before jumpsquat ends (3 frames for
    // Fox, up to 8): faster than a tap on most handheld buttons. On a jump pressed on the ground, the jump is held back
    // until jumpsquat would end tap_hop_ms after the press (no wait for slow jumpers). Let go during the wait = a
    // one-frame jump now (short hop); still held = the jump goes out held (full hop unless let go in jumpsquat).
    // Input only, read from this device's own fighter: safe online like Hop aerial. Air jumps are never delayed.
    {
        static bool prev_x;
        static int wait = -1;
        static int waited = 0;
        const bool x_in = (out & PAD_BUTTON_X) != 0;
        const bool x_edge = x_in && !prev_x;
        prev_x = x_in;
        if (g_profile.tap_hop && x_edge && wait < 0) {
            const int port = local_port();
            const int air = MeleeNativeControlsAirborne ? MeleeNativeControlsAirborne(port) : -1;
            const int squat = MeleeNativeControlsJumpSquat ? MeleeNativeControlsJumpSquat(port) : -1;
            const int window = (g_profile.tap_hop_ms * 60 + 500) / 1000;
            if (air == 0 && squat > 0 && window > squat) {
                wait = window - squat;
                waited = 0;
            }
        }
        if (wait >= 0) {
            static bool a_was;
            const bool a_now = (out & PAD_BUTTON_A) != 0;
            const bool a_edge = a_now && !a_was;
            a_was = a_now;
            if (!x_in || (g_profile.hop_aerial && a_edge) || wait == 0) {
                if (trace)
                    std::fprintf(stderr, "[controls] tap hop: jump sent after %d frame(s) (%s)\n", waited,
                                 !x_in ? "let go: short hop" : wait == 0 ? "still held: full hop" : "jump+A");
                out |= PAD_BUTTON_X; // fires this frame; a let-go jump is down for this one frame only
                wait = -1;
            } else {
                out &= ~PAD_BUTTON_X;
                --wait;
                ++waited;
            }
        }
    }
    // Jump + A = short-hop aerial (Ultimate): A pressed on the jump's frame or up to 2 frames after it. The jump
    // becomes a one-frame press (a short hop whatever the tap length), A is held back through jumpsquat and sent on
    // the fighter's first airborne frame (read from the game, so it fits every character's jumpsquat), with the
    // d-pad direction of that frame. The jump button then stays quiet until it is let go (no double jump).
    {
        static u16 prev_out;
        static int jump_age = 99, hop = 0;
        static bool hush_jump;
        static int air_at_jump = -1;
        const bool x_edge = (out & PAD_BUTTON_X) && !(prev_out & PAD_BUTTON_X);
        const bool a_edge = (out & PAD_BUTTON_A) && !(prev_out & PAD_BUTTON_A);
        prev_out = out;
        jump_age = x_edge ? 0 : (jump_age < 99 ? jump_age + 1 : 99);
        // Ground or air when the jump was pressed (read before the game handles this frame). Only a jump from the
        // ground is a short hop; in the air jump + A stays Melee's own double jump and aerial, untouched.
        if (x_edge && g_profile.hop_aerial)
            air_at_jump = MeleeNativeControlsAirborne ? MeleeNativeControlsAirborne(local_port()) : -1;
        if (g_profile.hop_aerial && hop == 0 && a_edge && jump_age <= 2 && air_at_jump == 1) {
            if (trace) std::fprintf(stderr, "[controls] jump+A in the air: normal double jump and aerial\n");
        } else if (g_profile.hop_aerial && hop == 0 && a_edge && jump_age <= 2) {
            hop = 1;
            hush_jump = true;
            if (trace) std::fprintf(stderr, "[controls] jump+A -> short-hop aerial (A %d frame(s) after the jump)\n", jump_age);
            if (jump_age > 0) out &= ~PAD_BUTTON_X; // already pressed: let go now, inside jumpsquat
            out &= ~PAD_BUTTON_A;
        } else if (hop > 0) {
            const int air = MeleeNativeControlsAirborne ? MeleeNativeControlsAirborne(local_port()) : -1;
            out &= ~(PAD_BUTTON_X | PAD_BUTTON_A);
            if (air == 1 || (air < 0 && hop >= 9) ) {
                out |= PAD_BUTTON_A; // the aerial
                if (trace) {
                    float vy = 0, hv = 0, jv = 0;
                    const bool sp = MeleeNativeControlsJumpSpeeds &&
                                    MeleeNativeControlsJumpSpeeds(local_port(), &vy, &hv, &jv);
                    const char* kind = !sp || air != 1 ? "unknown"
                                       : (vy > 0 && vy - hv < jv - vy ? "short hop" : vy > 0 ? "full hop" : "falling");
                    std::fprintf(stderr, "[controls] aerial sent %d frame(s) after the jump (%s; %s, up speed %.2f, "
                                 "short %.2f / full %.2f)\n", hop, air == 1 ? "first airborne frame" : "fallback delay",
                                 kind, vy, hv, jv);
                }
                hop = 0;
            } else if (++hop > 15) {
                hop = 0; // never left the ground (hit out of jumpsquat): drop it
                if (trace) std::fprintf(stderr, "[controls] short-hop aerial dropped: still on the ground\n");
            }
        }
        if (hush_jump) {
            bool jump_held = false;
            for (int b = 0; b < Btn_Count; ++b)
                jump_held = jump_held || (held[b] && (g_profile.action[b] == Act_Jump || g_profile.action[b] == Act_ShortHop));
            if (!jump_held && hop == 0) hush_jump = false;
            else if (!(hop == 1 && jump_age == 0)) out &= ~PAD_BUTTON_X;
        }
    }
    static bool capped_was;
    const bool capped = !g_profile.tap_jump && !(out & (PAD_BUTTON_A | PAD_BUTTON_B | PAD_TRIGGER_Z)) && !smash &&
                        p.stickY > kNoTapJumpY;
    if (capped) p.stickY = kNoTapJumpY;
    if (trace && capped && !capped_was) std::fprintf(stderr, "[controls] tap jump off: stick-up capped\n");
    if (trace && ab && smash) std::fprintf(stderr, "[controls] A+B -> smash\n");
    capped_was = capped;
    p.button = out;
    p.triggerLeft = trig_l;
    p.triggerRight = trig_r;
}
