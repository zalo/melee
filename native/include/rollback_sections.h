/* Rollback: every global and static variable of the game code (src/melee,
 * src/sysdolphin) and of the game-side native runtime (audio engine, matrix hooks, UCF) is placed in
 * two named sections, melee_rb_data and melee_rb_bss, so rollback.cpp can save and restore exactly
 * the simulation's static state (plus MEM1, where the game's heaps live) without touching the host's
 * own state (Aurora, SDL, the netplay session, the renderer). Files that hold host state but share
 * these compile options define MELEE_ROLLBACK_NO_SECTIONS (CMakeLists.txt). */
#ifndef MELEE_ROLLBACK_NO_SECTIONS
#pragma clang section bss = "melee_rb_bss" data = "melee_rb_data"
#endif
