## Notes

Thanks to the [doldecomp/melee](https://github.com/doldecomp/melee) contributors, whose
decompilation turned Melee's game code back into C that compiles for any CPU, and to
[encounter/aurora](https://github.com/encounter/aurora) and
[encounter/dawn](https://github.com/encounter/dawn), which render the GameCube graphics calls on
OpenGL ES. Thanks also to the PortMaster team and the Dusklight porters whose launcher this one
follows.

This is a native AArch64 build of *Super Smash Bros. Melee* (US 1.02) that runs on the device's
own OpenGL ES driver. It includes no game data. You need your own dump of a Super Smash Bros.
Melee disc (US, version 1.02, `GALE01`). Port source:
[zalo/melee, branch `portmaster`](https://github.com/zalo/melee/tree/portmaster). The newest build is
always at <https://github.com/zalo/melee/releases/latest/download/melee.zip> (release notes:
<https://github.com/zalo/melee/releases/latest>); `melee/version.txt` names the one installed.

Mali-G52 devices (RK3566: Miyoo Flip, RGB30, RG353) need libmali g2p0 (stock Miyoo Flip firmware,
spruceOS) or g29p1 (ROCKNIX 20260901 and newer, dArkOS). g13p0 (Knulli) and g24p0 (ROCKNIX
nightlies before about August 2026) draw stale tiles; on ROCKNIX, update, or switch the GPU driver
setting to Panfrost, which renders correctly at 40-50 FPS. During the first menus the port
renders a few frames offscreen, with and without a per-draw texture-fetch barrier, and compares
them. If they differ, the barrier stays on, and a "GPU driver update needed" notice shows the
driver version for 20 seconds. Rendering is then correct but runs at about 9-12 FPS.
`AURORA_GLES_DRIVER_PROBE=0` disables the check.

Display, sound and pads go through the CFW's own SDL 2. The game links SDL 3 (Aurora renders
through it) as a shared library, and `melee/libs.aarch64/libSDL3.so.0` is the
[SDL3-over-SDL2 shim](https://github.com/bmdhacks/SDL/tree/sdl2-backend) that Dusklight also ships:
an SDL 3 whose video, audio and joystick drivers hand everything to the `libSDL2-2.0.so.0` already
on the device. So whatever the CFW's SDL 2 was patched for (KMSDRM with the RG351P/RG552 rotation,
fbdev on muOS and H700 Knulli, Wayland on ROCKNIX, the CFW's audio server) applies to Melee as well,
and nothing on the device is replaced. The launcher hands the CFW's `SDL_VIDEODRIVER` and
`SDL_AUDIODRIVER` to that inner SDL 2 unchanged. Dawn renders into a pbuffer-backed swapchain and
the port's present thread copies each frame into SDL's window surface. When the display cannot be
opened, `melee/log.txt` lists the video drivers in the build, the `/dev/dri` nodes and SDL's reason
for rejecting each driver.

## Installation

1. Dump your disc following the
   [Dolphin ripping guide](https://wiki.dolphin-emu.org/index.php?title=Ripping_Games).
   `.iso`, `.gcm`, `.ciso` and `.rvz` all work.
2. Copy the image into `melee/assets/`.
3. Answer **Yes** at the memory-card prompt on first boot. Saves live in `melee/runtime/config`.

The first matches after installing stutter while shaders compile; later runs use the
pipeline cache in `melee/runtime/cache`.

When a device cannot draw 60 frames a second, single-player still runs at full speed: it simulates
every frame and draws fewer of them, as the GameCube does under load, so a 20 FPS picture is not a
slow-motion match. `log.txt` shows both rates on its `[perf]` lines (`presented_fps` and
`logic_fps`), and Port Settings > Show Frame Rate (below) puts the drawn rate on screen. Exporting `MELEE_VI_CATCHUP=0` in `Melee.sh` restores the old behaviour, one game
frame per drawn frame. Online play keeps that one-to-one pacing so both consoles stay in step, so an
online match runs at the slower device's frame rate.

## Controls

| Handheld | Game |
| --- | --- |
| Left stick | Control stick |
| D-pad | D-pad (taunt) |
| Right stick | C-stick |
| A / B | A / B |
| X, Y | Jump |
| R1 | Z (grab) |
| L2 / R2 | L / R (shield) |
| Start | Start |
| Start + Select | Exit |

## Performance tips (H700 handhelds such as the Anbernic RG SP)

- If your CFW lets you set the CPU/GPU governor to performance for this port, do it: the game runs
  noticeably smoother. The launcher leaves clocks to the CFW and to you.
- At stock clocks, a smaller render size helps a lot: add `export MELEE_FLIP_RENDER_SCALE=40` to
  `Melee.sh` (percent of the screen, 10-100; needs the matching aurora-arm build). Together with a
  30 fps picture (the lobby's Frame rate row online, or `MELEE_PICTURE_FPS=30` offline, where
  available) this kept online play steady and under 66 C on an RG SP.

## Online play (two devices on the same Wi-Fi)

Both devices must run the same release of this port. In VS Mode > Melee, on the character select
screen, press **Z** (R1): an overlay offers **Host a match**, a **Join** row for every other device
hosting on the network, and the input delay (**Auto** measures the connection). One player hosts,
the other joins; both games restart together (about ten seconds, with the host's save so unlocks
agree) and return to the character select screen, where the host is player 1 and the guest player 2.
Pick fighters and a stage as usual. A status line along the top shows the connection; a desync or a
lost connection turns it red, and the game continues offline from there. The match runs at the pace
of the slower device. The same options are in Options > Port Settings > Online Play.

## Soak test

**Melee Soak Test**, the second entry this port adds to Ports, checks stability without anyone
holding the device. A CPU-controlled player plays through Classic, Adventure, All-Star, Event
matches, the Stadium modes, Training, VS and Special Melee for 30 minutes with rumble off. It plays
on a copy of the save (`melee/runtime/soak-config`), so records, unlocks and settings are untouched;
start the game normally once first so that a save exists. Start + Select stops the test early.

Either way it ends by writing `melee/soak-report.txt.gz`: `log.txt` plus the release, device, CFW,
kernel, the matches played and the memory use each minute. If the device froze or lost power, the
next soak test saves the interrupted run as `melee/soak-report-unfinished.txt.gz` before it starts.

The soak test is the only part of the port that uses the network, and it works without one:

- **Report.** When the device is online the report is posted to the address in
  `melee/soak/report-url.txt` (`https://melee-reports.sels.tech/report`, the port's collector) and the
  screen shows the id it was stored under. Offline, the message asks you to share the file yourself.
  The collector stores the report and a salted hash of the sender's address (to limit reports per
  device and day); only the port's maintainers can read reports back.
- **Update.** A release build (`melee/version.txt` names its release) first asks
  `melee/soak/update-url.txt` (the port's GitHub releases) whether a newer release exists. If so it
  downloads `melee.zip`, checks its SHA-256, replaces the launchers and the `melee/` files (never
  `assets/` or `runtime/`), keeps the replaced files in `melee/update/previous` and starts again on
  the new build. A new build that crashes before its first match is rolled back and not fetched again.
  The check gives up after a few seconds without a network.
- **Off switch.** An empty file `melee/soak/offline` (or `MELEE_SOAK_OFFLINE=1`) disables both.

`MELEE_SOAK_MINUTES` and `MELEE_TEST_MODES` (a comma-separated playlist such as
`adventure,event:5,vs`) in the launcher environment change the length and the modes.

Maintainers: the collector is the Cloudflare Worker in `native/tools/soak_report_worker`
(`wrangler.toml` lists the deploy steps); `native/tools/soak_reports.py list|show|pull` queries it.

## Port Settings

Main menu > **Options** > the fourth, unlabelled-on-disc row (it reads **Port Settings** here)
opens this port's own options screen. Left and right change a value, A activates a row, B saves
and returns. Values live in `melee/runtime/config/melee-native/settings.cfg`.

| Row | Effect |
| --- | --- |
| Show Frame Rate | On: the frames drawn a second in the top right corner, refreshed twice a second. When the game itself runs slower than real time, its speed follows (`41 fps, speed 85%`). |
| Speed and Controls | Opens the page below. |
| Debug Options | Opens a page with **Debug Menu, Y on title** (On: Y on the title screen opens the game's developer menu, below) and **Debug Overlays** (On: matches gain the development tools under [Debug overlay chords](#debug-overlay-chords) while gameplay stays retail). Both off by default. |
| Unlock All Characters and Stages | Sets every character and stage unlock (and the game's own "special message" bonuses) in the current save and writes the memory card. On the next visit to the main menu the game hands out the trophies it awards for those unlocks, one pop-up each; press A through them once. |
| Online Play | Opens the LAN lobby: host a match, join a host found on the network, input delay (see [Online play](#online-play-two-devices-on-the-same-wi-fi)). |

**Speed and Controls**

| Row | Effect |
| --- | --- |
| Low Detail Fighters | On: every fighter is drawn with the low-polygon model the game keeps for reflections and the magnifier. Gameplay is unchanged. Off by default. |
| Fighter Shadows | Off: fighters cast no shadow on the stage, which saves the shadow passes. On by default. |
| Controller Fix, UCF | On: the Universal Controller Fix 0.84 stick rules (dash back, shield drop, 1.0 cardinals, SDI, tumble wiggle, crouch reversal) for pad-controlled fighters. This changes gameplay, so it is off by default and always off during online play. |

The two fighter rows take effect immediately. Measured in a two-fighter Battlefield match (frames
drawn a second, one run each):

| Device | Default | Low Detail | No Shadows | Both |
| --- | --- | --- | --- | --- |
| RG35XX SP (H700) | 44 | 51 | 51 | 53 |
| RG351P (RK3326) | 22 | 25 | 24 | 27 |

## Developer menu

With Debug Menu on, press **Y on the title screen** to open the game's own developer menu (the
retail game ignores Y there). Its first row, **Port Settings**, mirrors the screen above and adds:

| Row | Effect |
| --- | --- |
| DbLevel (next launch) | Forces a development debug level at the next launch (Debug-Rom is the full development build: stale-move decay off, self-destruct chords, live asserts). Leave on Retail unless you know the debug build. |

## Debug overlay chords

With Debug Overlays on, every VS-style match listens for the game's development chords (handheld
buttons below). They are on the D-pad, so a taunt with X, Y or R2 held sets one off: if a match
suddenly freezes, loses its HUD or shows boxes and text, that is what happened. Repeat the same
chord until it is gone (some tools cycle through several steps), and leave the setting off for
normal play.

| Chord | Tool |
| --- | --- |
| R2 + D-pad up | Cycle the collision-bubble view for every fighter (three steps; the second draws hurtboxes and hitboxes in place of the models) |
| R2 + D-pad left | Cycle extra ranges (ledge grab, throws, item pickup, coin pickup) |
| Y (hold) + D-pad down | Toggle the action-state / animation info panel |
| X (hold) + D-pad down | Cycle the HUD off and on |
| X (hold) + D-pad up | Debug pause, and again to resume (the retail Start pause keeps working) |
| R1 (Z) while debug-paused | Advance one frame |
| Y (hold) + D-pad left/right | Camera info and free camera (C-stick moves it) |

The launcher environment can force any of these for one run: `MELEE_DEBUG_MENU=1`,
`MELEE_DEBUG_OVERLAYS=1`, `MELEE_DEBUG_LEVEL=3`, `MELEE_SHOW_FPS=1`, `MELEE_LOW_DETAIL_FIGHTERS=1`,
`MELEE_FIGHTER_SHADOWS=0`, `MELEE_UCF=1`.

## Building

The port is cross-compiled on an x86_64 Linux host with the Bootlin
`aarch64--glibc--stable-2023.08-1` toolchain for `-mcpu=cortex-a35`, so one binary runs on every
supported SoC. The C++ runtime is the device's own `libstdc++.so.6` (neither bundled nor linked
statically; see below). SDL 3 is linked as a shared library and the
only bundled library is the SDL3-over-SDL2 shim (`native/tools/build_sdl3_shim.sh` builds it from
bmdhacks' SDL fork with the same toolchain; `MELEE_SDL=shim`, the default of
`build_portmaster.sh`). `MELEE_SDL=static` instead builds SDL 3 in with its own KMSDRM and Wayland
drivers and ALSA/PulseAudio/PipeWire backends (the Flip development flow; it cannot run on fbdev
CFWs). Either way `native/platform/flip/check_sdl_backends.sh` verifies the result: the shim mode
needs a dynamically linked `libSDL3.so.0` and a shim that carries the `sdl2` driver, the static mode
every backend in SDL's generated configuration and in the binary (SDL drops a backend silently when
its pkg-config module is missing at configure time, which once shipped a build without KMSDRM).

The release binary needs at most `GLIBC_2.30` (`min_glibc` in `port.json`), so that it also starts on
ArkOS (glibc 2.30) and CrossMix (2.33). The SDK's own glibc is 2.37, so `build_portmaster.sh` links
against a copy of the SDK whose sysroot is swapped for Bootlin `stable-2020.02-2`'s glibc 2.30
(`native/tools/glibc230_toolchain.sh build`; it downloads that toolchain once, keeps the SDK's
compiler, gcc 12 runtime and device libraries, and adds `native/tools/glibc_compat.c` to
`libstdc++.a` for the two symbols glibc 2.30 lacks).

The same toolchain decides which `libstdc++.so.6` the binary can run with. The sources are compiled
with gcc 12's headers, and a plain link against gcc 12's library would need `GLIBCXX_3.4.30`, newer
than ArkOS (3.4.28) has. The toolchain script therefore fetches libstdc++ 6.0.28 (GCC 10, from
Debian bullseye's `libstdc++6` package, pinned by checksum) into `libstdcxx-link/`, and the game is
linked against that library; the few functions gcc 12's headers use that it does not have come from
objects of gcc 12's `libstdc++.a`, linked in after it and kept out of the dynamic symbol table
(`--exclude-libs`, and `hide-stdcxx.ver` for the inline `std::` code in the game's own objects, so
the executable never overrides a symbol of the device's library). The result needs
`GLIBCXX_3.4.26` and `CXXABI_1.3.9`, that is libstdc++ from GCC 9 or newer.

The build ends with a check (`glibc230_toolchain.sh verify`) that the binary imports nothing newer
than `GLIBC_2.30`, links `libstdc++.so.6` dynamically with nothing newer than `GLIBCXX_3.4.28`, and
exports no C++ runtime symbol. Set `MELEE_MIN_GLIBC=sdk` to skip the swap and link against the plain
SDK (the result then needs glibc 2.34 or newer on the device and links the C++ runtime statically).

1. Get the source:

   ```sh
   git clone -b portmaster https://github.com/sh1ftmaker/melee-native-miyoo-flip.git melee
   cd melee
   ```

2. Install host Rust under the build tools directory:

   ```sh
   export RUSTUP_HOME=$PWD/build/flip-tools/rustup CARGO_HOME=$PWD/build/flip-tools/cargo
   curl -sSf https://sh.rustup.rs | sh -s -- -y --no-modify-path --default-toolchain stable
   ```

3. Connect a supported device over ADB once. `prepare_flip.py` downloads the toolchain, pulls
   the device's GLES/GBM/DRM/ALSA libraries into it (only to generate link stubs; none of them
   ship in the port) and builds Dawn.

4. Build and package:

   ```sh
   sh native/platform/portmaster/build_portmaster.sh
   ```

   The zip and the unpacked port are written to `dist/portmaster/`.
