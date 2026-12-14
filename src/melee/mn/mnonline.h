#ifndef MELEE_MN_MNONLINE_H
#define MELEE_MN_MNONLINE_H

#include <Runtime/platform.h>

#ifdef MELEE_NATIVE
#include <melee/mn/forward.h>
#include <sysdolphin/baselib/forward.h>

/// The online lobby as a real main-menu page.
/// MELEE_LOBBY_STYLE=melee turns it on; without it everything stays as it was
/// (Port Settings text page, Z overlay on the character select screen).
///
/// The page is one more MenuKind driven by mnmain.c's own code: the bars,
/// cursor, panel, NEXT SCREEN preview, lights, sounds and every animation are
/// Melee's (MnMaAll from the disc). Only the words are ours: each bar uses the
/// blank label texture that Options keeps for its hidden fourth slot, with SIS
/// text laid over it, as the Port Settings label already does.
#define MENU_KIND_ONLINE ((MenuKind) 34)
#define MN_ONLINE_MAX_ROWS 6

/// 1 when MELEE_LOBBY_STYLE=melee.
int mnOnline_Enabled(void);

/// Main-menu bar pages call this right after reading their input: a Select
/// press (released without Start) opens the lobby from wherever the player
/// is. Returns 1 when it switched pages; the caller returns at once.
int mnOnline_CheckSelect(HSD_GObj* think_gobj);

/// Opens the lobby page from the current main-menu page (or from Port
/// Settings, via_port_settings = 1). Same calling rules as mn_80229894.
void mnOnline_Open(int via_port_settings);

/// The menu scene starts on the lobby page (the player pressed Select or Z on
/// the character select screen): prepares the rows before mnmain builds them.
void mnOnline_EnterFromScene(void);

/// Character select screen: 1 once when the player asked for the lobby there.
int mnOnline_CssWantsLobby(void);
/// The menu scene's enter data should open the lobby (set by the CSS exit).
int mnOnline_TakeSceneRequest(void);
void mnOnline_SetSceneRequest(void);

/// The bars GObj of a page (mnmain's MainMenuData) each frame and when it is
/// freed: our labels follow the bars and the seats follow the preview panel.
void mnOnline_Follow(HSD_GObj* bars_gobj);
void mnOnline_Release(HSD_GObj* bars_gobj);

/// Description box text for the lobby page (mn_80229A7C's slot).
HSD_Text* mnOnline_MakeDescription(u8 canvas);

/// Label texture frame for a bar of this page (blank label).
f32 mnOnline_LabelFrame(void);

/// mnmain.c: each page creation hands its bars GObj here.
void mnOnline_NoteBars(HSD_GObj* bars_gobj);

void mnOnline_Think(HSD_GObj* gobj);
#endif

#endif
