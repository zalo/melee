/// The online lobby as a real main-menu page. See
/// mnonline.h. Off unless MELEE_LOBBY_STYLE=melee.
#include "mnonline.h"

#ifdef MELEE_NATIVE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "inlines.h"
#include "melee_settings.h"
#include "mnmain.h"
#include "mnportsettings.h"
#include "types.h"
#include <dolphin/os.h>
#include <melee/gm/gm_1A3F.h>
#include <melee/gm/gmscene.h>
#include <melee/gm/types.h>
#include <melee/lb/lb_00B0.h>
#include <melee/lb/lbspdisplay.h>
#include <sysdolphin/baselib/gobj.h>
#include <sysdolphin/baselib/gobjplink.h>
#include <sysdolphin/baselib/gobjproc.h>
#include <sysdolphin/baselib/jobj.h>
#include <sysdolphin/baselib/sislib.h>

extern MenuKindData mn_803EB6B0[];

// ---- netplay.cpp (weak: test and probe builds link without it)
// -----------------------------
#define WEAK __attribute__((weak))
void MeleeNativeNetplayMenuEnter(void) WEAK;
void MeleeNativeNetplayMenuLeave(void) WEAK;
void MeleeNativeNetplayHost(void) WEAK;
void MeleeNativeNetplayJoin(int index) WEAK;
int MeleeNativeNetplayHosting(void) WEAK;
int MeleeNativeNetplayJoinedCount(void) WEAK;
int MeleeNativeNetplayHostCount(void) WEAK;
void MeleeNativeNetplayMenuTick(void) WEAK;
const char* MeleeNativeNetplayMenuStatus(void) WEAK;
const char* MeleeNativeNetplayLocalAddress(void) WEAK;
int MeleeNativeNetplayActive(void) WEAK;
// Added for this page (netplay.cpp, lobby-ui patch).
const char* MeleeNativeNetplayHostName(int index) WEAK;
const char* MeleeNativeNetplaySeatName(int seat) WEAK;
int MeleeNativeNetplayGuestWaiting(void) WEAK;
void MeleeNativeNetplayStopHosting(void) WEAK;
void MeleeNativeNetplayGuestLeave(void) WEAK;
int MeleeNativeNetplayCssLobbyRequest(void) WEAK;
// keyboard_input.cpp: bit 0 = Select held on any pad, bit 1 = Start held.
int MeleeNativeSelectState(void) WEAK;
// native/controls_profile.cpp: this device's controls profile (Controls page).
int MeleeNativeControlsGet(int item) WEAK;
void MeleeNativeControlsSet(int item, int value) WEAK;
void MeleeNativeControlsReset(void) WEAK;
int MeleeNativeControlsActionCount(void) WEAK;
const char* MeleeNativeControlsButtonName(int button) WEAK;
const char* MeleeNativeControlsActionName(int action) WEAK;

#define CALL(fn, ...) ((fn) ? fn(__VA_ARGS__) : 0)
#define CALLV(fn, ...)                                                        \
    do {                                                                      \
        if (fn) {                                                             \
            fn(__VA_ARGS__);                                                  \
        }                                                                     \
    } while (0)

int mnOnline_Enabled(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char* v = getenv("MELEE_LOBBY_STYLE");
        enabled = v != NULL && strcmp(v, "melee") == 0;
    }
    return enabled;
}

/// The lobby's Frame rate (settings.cfg online_frame_rate): 60, 45 or 30.
static int lobby_frame_rate(void)
{
    int v = MeleeNativeSettingsData.online_frame_rate;
    return v <= 30 ? 30 : v <= 45 ? 45 : 60;
}

static void set_lobby_frame_rate(int v)
{
    MeleeNativeSettingsData.online_frame_rate = v;
    MeleeNativeSettingsSave();
}

// ---- rows
// ------------------------------------------------------------------------------------
enum RowKind {
    Row_Host,  ///< "Host a match"
    Row_Start, ///< host with players: "Start: N players" (none yet: waiting)
    Row_Join,  ///< "Join <name>"
    Row_Delay, ///< "Input delay  Auto / N"
    Row_Stop,  ///< host: "Close lobby"
    Row_Leave, ///< guest waiting: "Leave lobby"
    Row_Controls,  ///< "Controls": opens this device's controls page
    Row_FrameRate, ///< host: "Frame rate  60 / 45 / 30" for every player's
                   ///< match picture
    // Controls page: this device's button profile, saved as it changes.
    Row_Buttons,   ///< A: edit the button list on the right panel
    Row_TapJump,   ///< "Tap jump  On / Off"
    Row_ABSmash,   ///< "A+B smash  On / Off"
    Row_HopAerial, ///< "Hop aerial  On / Off": jump + A = short-hop aerial
                   ///< (Ultimate)
    Row_TapHop,    ///< "Tap short hop  On / Off": a quick jump tap = short hop
    Row_Rumble,    ///< "Rumble  On / Off"
    Row_Reset,     ///< "Reset to default"
};
/// Controls profile items (controls_profile.cpp): 0-7 buttons, then the
/// toggles.
enum {
    Ctl_Buttons = 8,
    Ctl_TapJump = 8,
    Ctl_ABSmash = 9,
    Ctl_Rumble = 10,
    Ctl_HopAerial = 11,
    Ctl_TapHop = 12
};

typedef struct OnlineRow {
    u8 kind;
    u8 arg; ///< Row_Join: host index
    char text[40];
} OnlineRow;

static OnlineRow rows[MN_ONLINE_MAX_ROWS];
static int row_count;
static u32 row_signature;

/// Where Back goes.
enum Origin {
    From_Menu,
    From_PortSettings,
    From_Css
};
static u8 origin = From_Menu;
static u8 origin_kind = MENU_KIND_VS;
static u16 origin_selection;
static HSD_GObj* bars_gobj; ///< the page's current bars (MainMenuData)
static int scene_request;
/// 0 = lobby rows, 1 = Controls page. edit_button >= 0: the right panel's
/// button list has the cursor (Up/Down pick a button, Left/Right its action).
static u8 page;
static s8 edit_button = -1;
static u8 want_controls_row;

/// The disc font draws space, digits, letters, comma, period, hyphen, colon
/// and quotes (mnportsettings.c); anything else becomes a space.
static void clean_copy(char* out, size_t size, const char* in,
                       size_t max_chars)
{
    size_t n = 0;
    if (in == NULL) {
        in = "";
    }
    for (; *in != '\0' && n + 1 < size && n < max_chars; in++) {
        char c = *in;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == ' ' || c == ',' || c == '.' ||
                 c == '-' || c == ':' || c == '\'' || c == '"';
        out[n++] = ok ? c : (c == '_' ? '-' : ' ');
    }
    out[n] = '\0';
}

static int hosting(void)
{
    return CALL(MeleeNativeNetplayHosting);
}
static int joined(void)
{
    return CALL(MeleeNativeNetplayJoinedCount);
}
static int guest_waiting(void)
{
    return CALL(MeleeNativeNetplayGuestWaiting);
}

static void add_row(int* n, u8 kind, u8 arg, const char* text)
{
    if (*n >= MN_ONLINE_MAX_ROWS) {
        return;
    }
    rows[*n].kind = kind;
    rows[*n].arg = arg;
    clean_copy(rows[*n].text, sizeof(rows[*n].text), text, 22);
    (*n)++;
}

/// Rebuilds the row table from the lobby's state. Returns a signature of the
/// row kinds: when it changes, the page is rebuilt with the new bar count.
static u32 build_rows(void)
{
    char text[48];
    int n = 0, i;
    u32 sig = 0;
    if (page == 1) {
        add_row(&n, Row_Buttons, 0, "Buttons");
        add_row(&n, Row_TapJump, 0, "Tap jump");
        add_row(&n, Row_ABSmash, 0, "A and B smash");
        add_row(&n, Row_HopAerial, 0, "Hop aerial");
        /* The page holds 6 bars (MN_ONLINE_MAX_ROWS, Melee's menu art), so
         * "Tap short hop" has no row: it is the profile key taphop=on (off by
         * default). */
        add_row(&n, Row_Rumble, 0, "Rumble");
        add_row(&n, Row_Reset, 0, "Reset to default");
    } else if (guest_waiting()) {
        add_row(&n, Row_Leave, 0, "Leave lobby");
        add_row(&n, Row_Controls, 0, "Controls");
    } else if (hosting()) {
        int players = joined() + 1;
        if (players > 1) {
            snprintf(text, sizeof(text), "Start: %d players", players);
        } else {
            snprintf(text, sizeof(text), "Waiting for players");
        }
        add_row(&n, Row_Start, 0, text);
        add_row(&n, Row_Delay, 0, "Input delay");
        add_row(&n, Row_FrameRate, 0, "Frame rate");
        add_row(&n, Row_Controls, 0, "Controls");
        add_row(&n, Row_Stop, 0, "Close lobby");
    } else {
        int hosts = CALL(MeleeNativeNetplayHostCount);
        add_row(&n, Row_Host, 0, "Host a match");
        for (i = 0; i < hosts && i < 3; i++) {
            char name[24];
            clean_copy(name, sizeof(name),
                       MeleeNativeNetplayHostName
                           ? MeleeNativeNetplayHostName(i)
                           : "a player",
                       14);
            snprintf(text, sizeof(text), "Join %s", name);
            add_row(&n, Row_Join, (u8) i, text);
        }
        add_row(&n, Row_Delay, 0, "Input delay");
        add_row(&n, Row_Controls, 0, "Controls");
    }
    row_count = n;
    for (i = 0; i < n; i++) {
        sig = sig * 7 + rows[i].kind + 1;
    }
    return (sig * 8 + (u32) n) * 2 + page;
}

f32 mnOnline_LabelFrame(void)
{
    // MnMaAll's bar-label texture animation: frame 86 is the Options list's
    // hidden fourth slot, which has an empty label (image 22).
    return 86.0f;
}

// ---- text over the bars and the preview panel
// ------------------------------------------------
typedef struct PageText {
    HSD_GObj* owner;
    HSD_Text* labels[MN_ONLINE_MAX_ROWS];
    char label_text[MN_ONLINE_MAX_ROWS][48];
    u8 label_selected[MN_ONLINE_MAX_ROWS];
    HSD_Text* values[MN_ONLINE_MAX_ROWS];
    char value_text[MN_ONLINE_MAX_ROWS][12];
    HSD_Text* seats[4];
    char seat_text[4][32];
    HSD_Text* tags[4];        ///< small "P1".."P4" in front of each seat name
    HSD_Text* map_buttons[8]; ///< Controls: button names
    HSD_Text* map_actions[8]; ///< Controls: their actions
    char map_text[8][32];
    s8 map_hot[8];
} PageText;

/// Two pages can be alive at once (one sliding out, one in).
static PageText pages[2];

static void free_text(HSD_Text** t)
{
    if (*t != NULL) {
        HSD_SisLib_803A5CC4(*t);
        *t = NULL;
    }
}

static PageText* page_for(HSD_GObj* gobj, int create)
{
    int i;
    for (i = 0; i < 2; i++) {
        if (pages[i].owner == gobj) {
            return &pages[i];
        }
    }
    if (!create) {
        return NULL;
    }
    for (i = 0; i < 2; i++) {
        if (pages[i].owner == NULL) {
            memset(&pages[i], 0, sizeof(pages[i]));
            pages[i].owner = gobj;
            return &pages[i];
        }
    }
    return NULL;
}

void mnOnline_Release(HSD_GObj* gobj)
{
    PageText* p = page_for(gobj, 0);
    int i;
    if (p == NULL) {
        return;
    }
    for (i = 0; i < MN_ONLINE_MAX_ROWS; i++) {
        free_text(&p->labels[i]);
        free_text(&p->values[i]);
    }
    for (i = 0; i < 4; i++) {
        free_text(&p->seats[i]);
        free_text(&p->tags[i]);
    }
    for (i = 0; i < 8; i++) {
        free_text(&p->map_buttons[i]);
        free_text(&p->map_actions[i]);
    }
    p->owner = NULL;
    if (bars_gobj == gobj) {
        bars_gobj = NULL;
    }
}

/// About 360 * font px per kerned glyph, 20 px per menu world unit
/// (mnportsettings.c).
static f32 text_width(const char* s, f32 font)
{
    return (f32) strlen(s) * font * 360.0f / 20.0f;
}

static HSD_Text* make_text(f32 font, GXColor color, const char* s)
{
    HSD_Text* t = HSD_SisLib_803A6754(0, mn_804D6BB4);
    t->font_size.x = font;
    t->font_size.y = font;
    t->text_color = color;
    t->active_color = color;
    t->default_kerning = 1;
    t->kerning = 1;
    HSD_SisLib_803A6B98(t, 0.0f, 0.0f, "%s", s);
    return t;
}

static const GXColor kLabel = { 0xFF, 0xCC, 0x30, 0xFF };
static const GXColor kLabelSelected = { 0x28, 0x1C, 0x08, 0xFF };
static const GXColor kPortColor[4] = {
    { 0xFF, 0x50, 0x50, 0xFF }, ///< P1 red
    { 0x60, 0x90, 0xFF, 0xFF }, ///< P2 blue
    { 0xFF, 0xD8, 0x30, 0xFF }, ///< P3 yellow
    { 0x50, 0xE0, 0x70, 0xFF }, ///< P4 green
};
static const GXColor kOpenSeat = { 0x90, 0x98, 0xA8, 0xFF };
#define LABEL_FONT 0.046f
#define LABEL_MAX_WIDTH                                                       \
    10.8f /* "A and B smash  Off" touched the end cap at 11.5 */
/// Space between a bar label and its value ("Tap jumpOn" touched at 1.5).
#define VALUE_GAP 2.4f
#define SEAT_FONT 0.040f
/// Room for one seat line inside the NEXT SCREEN panel (7 units = ~165 px at
/// 720x480).
#define SEAT_MAX_WIDTH 5.9f
/// The port tag is drawn small and the name keeps most of its size
/// (shrinking "P1  name" as one string made long names hard to read).
#define SEAT_TAG_FONT 0.028f
#define SEAT_TAG_WIDTH 1.45f
#define SEAT_NAME_MAX_WIDTH 5.0f
#define SEAT_NAME_MIN_FONT 0.031f
/// Description: retail font and the box's inner width (box ~410 px at ~23.5 px
/// a unit).
#define DESC_FONT (0.0521f * 0.7f)
#define DESC_MAX_WIDTH 16.4f
#define DESC_BOX_WIDTH 17.4f

/// Bar i of a page: the option jobj (centre of the bar) and its label jobj
/// (the cursor model's texture quad, which pops out with the selection).
static HSD_JObj* bar_jobj(MainMenuData* data, int i)
{
    return data->tree[4 + i]; // mn_803EAE68: bars are tree 4..13
}

static void seat_name(int seat, char* out, size_t size)
{
    const char* name = NULL;
    if (MeleeNativeNetplaySeatName != NULL) {
        name = MeleeNativeNetplaySeatName(seat);
    }
    if (name == NULL || *name == '\0') {
        out[0] = '\0';
        return;
    }
    clean_copy(out, size, name, 14);
}

static const GXColor kMapButton = {
    0xEC, 0xEC, 0xF4, 0xFF
}; ///< key names (grey drew thin, R2 read as "R?")
static const GXColor kMapEdit = { 0xFF, 0xFF, 0xFF, 0xFF };
static const GXColor kMapEditKey = { 0xFF, 0xF0, 0x90, 0xFF };
#define MAP_FONT 0.030f
#define MAP_BUTTON_FONT 0.034f
#define MAP_ROW 1.04f
/// The action column starts clear of "R1"/"L2" and stays inside the panel.
#define MAP_ACTION_X 1.9f
#define MAP_ACTION_MAX_WIDTH 4.3f

/// Controls: "A  Attack" ... "R2  Shield" on the preview panel; the button
/// being edited is white with arrows round its action.
static void draw_map(PageText* p, const Vec3* list, int show)
{
    int i;
    for (i = 0; i < 8; i++) {
        char text[32];
        const int hot = page == 1 && edit_button == i;
        const char* action = MeleeNativeControlsActionName
                                 ? MeleeNativeControlsActionName(
                                       CALL(MeleeNativeControlsGet, i))
                                 : "";
        if (!show) {
            if (p->map_buttons[i] != NULL) {
                p->map_buttons[i]->hidden = 1;
            }
            if (p->map_actions[i] != NULL) {
                p->map_actions[i]->hidden = 1;
            }
            continue;
        }
        // The edited button is drawn white (the font has no arrows).
        snprintf(text, sizeof(text), "%s", action);
        if (strcmp(p->map_text[i], text) != 0 || p->map_hot[i] != hot ||
            p->map_actions[i] == NULL || p->map_buttons[i] == NULL)
        {
            f32 font = MAP_FONT;
            if (text_width(text, font) > MAP_ACTION_MAX_WIDTH) {
                font *= MAP_ACTION_MAX_WIDTH / text_width(text, font);
            }
            free_text(&p->map_actions[i]);
            free_text(&p->map_buttons[i]);
            strcpy(p->map_text[i], text);
            p->map_hot[i] = (s8) hot;
            p->map_buttons[i] =
                make_text(MAP_BUTTON_FONT, hot ? kMapEditKey : kMapButton,
                          MeleeNativeControlsButtonName
                              ? MeleeNativeControlsButtonName(i)
                              : "");
            p->map_actions[i] = make_text(font, hot ? kMapEdit : kLabel, text);
        }
        {
            const f32 y = -list->y - 3.7f + MAP_ROW * (f32) i;
            p->map_buttons[i]->pos_x = list->x - 3.0f;
            p->map_buttons[i]->pos_y = y;
            p->map_buttons[i]->pos_z = list->z;
            p->map_buttons[i]->hidden = 0;
            p->map_actions[i]->pos_x = list->x - 3.0f + MAP_ACTION_X;
            p->map_actions[i]->pos_y = y;
            p->map_actions[i]->pos_z = list->z;
            p->map_actions[i]->hidden = 0;
        }
    }
}

void mnOnline_Follow(HSD_GObj* gobj)
{
    static const Vec3 origin0 = { 0.0f, 0.0f, 0.0f };
    MainMenuData* data = gobj->user_data;
    PageText* p;
    int i, n, hovered;
    f32 rest_dx = 0.0f;
    int have_rest = 0;
    Vec3 bar_pos[MN_ONLINE_MAX_ROWS], label_pos[MN_ONLINE_MAX_ROWS];
    if (data == NULL || data->menu_kind != MENU_KIND_ONLINE) {
        return;
    }
    p = page_for(gobj, 1);
    if (p == NULL) {
        return;
    }
    // The preview panel's own picture (Options' screen-display shot at this
    // frame) makes room for the seats; its list text is already blank.
    if (data->tree[40] != NULL) {
        HSD_JObjSetFlagsAll(data->tree[40], JOBJ_HIDDEN);
    }
    n = mn_803EB6B0[MENU_KIND_ONLINE].selection_count;
    if (n > row_count) {
        n = row_count;
    }
    hovered = data->hovered_selection;
    for (i = 0; i < n; i++) {
        HSD_JObj* bar = bar_jobj(data, i);
        HSD_JObj* label = NULL;
        bar_pos[i] = origin0;
        label_pos[i] = origin0;
        if (bar == NULL) {
            continue;
        }
        lb_8000B1CC(bar, (Vec3*) &origin0, &bar_pos[i]);
        label_pos[i] = bar_pos[i];
        if (bar->child != NULL) {
            lb_80011E24(bar->child, &label, 3, -1);
            if (label != NULL) {
                lb_8000B1CC(label, (Vec3*) &origin0, &label_pos[i]);
            }
        }
        if (i != hovered && !have_rest) {
            rest_dx = label_pos[i].x - bar_pos[i].x;
            have_rest = 1;
        }
    }
    for (i = 0; i < MN_ONLINE_MAX_ROWS; i++) {
        const char* want = i < n ? rows[i].text : "";
        const int selected = i == hovered;
        char value[12] = "";
        f32 font, cx, width;
        if (i < n &&
            (rows[i].kind == Row_TapJump || rows[i].kind == Row_ABSmash ||
             rows[i].kind == Row_HopAerial || rows[i].kind == Row_TapHop ||
             rows[i].kind == Row_Rumble))
        {
            int item = rows[i].kind == Row_TapJump     ? Ctl_TapJump
                       : rows[i].kind == Row_ABSmash   ? Ctl_ABSmash
                       : rows[i].kind == Row_HopAerial ? Ctl_HopAerial
                       : rows[i].kind == Row_TapHop    ? Ctl_TapHop
                                                       : Ctl_Rumble;
            strcpy(value, CALL(MeleeNativeControlsGet, item) ? "On" : "Off");
        }
        if (i < n && rows[i].kind == Row_FrameRate) {
            snprintf(value, sizeof(value), "%d", lobby_frame_rate());
        }
        if (i < n && rows[i].kind == Row_Delay) {
            int d = MeleeNativeSettingsData.online_input_delay;
            if (d == 0) {
                strcpy(value, "Auto");
            } else {
                snprintf(value, sizeof(value), "%d", d);
            }
        }
        if (strcmp(p->label_text[i], want) != 0 ||
            p->label_selected[i] != selected ||
            (p->labels[i] == NULL && want[0]))
        {
            free_text(&p->labels[i]);
            strncpy(p->label_text[i], want, sizeof(p->label_text[i]) - 1);
            p->label_selected[i] = (u8) selected;
            if (want[0] != '\0') {
                font = LABEL_FONT;
                width =
                    text_width(want, font) +
                    (value[0] ? text_width(value, font) + VALUE_GAP : 0.0f);
                if (width > LABEL_MAX_WIDTH) {
                    font *= LABEL_MAX_WIDTH / width;
                }
                p->labels[i] =
                    make_text(font, selected ? kLabelSelected : kLabel, want);
            }
        }
        if (strcmp(p->value_text[i], value) != 0 ||
            (p->values[i] != NULL &&
             p->values[i]->text_color.r !=
                 (selected ? kLabelSelected : kLabel).r))
        {
            free_text(&p->values[i]);
            strcpy(p->value_text[i], value);
            if (value[0] != '\0') {
                p->values[i] = make_text(
                    p->labels[i] ? p->labels[i]->font_size.x : LABEL_FONT,
                    selected ? kLabelSelected : kLabel, value);
            }
        }
        if (p->labels[i] != NULL) {
            // Centred on the bar like the retail labels; the selected bar's
            // label moves with its pop-out.
            f32 shift = (label_pos[i].x - bar_pos[i].x) - rest_dx;
            f32 lw = text_width(p->label_text[i], p->labels[i]->font_size.x);
            f32 vw = p->values[i] ? text_width(p->value_text[i],
                                               p->values[i]->font_size.x) +
                                        VALUE_GAP
                                  : 0.0f;
            cx = bar_pos[i].x + (have_rest ? shift : 0.0f);
            p->labels[i]->pos_x = cx - (lw + vw) * 0.5f;
            p->labels[i]->pos_y = -bar_pos[i].y - 0.6f;
            p->labels[i]->pos_z = bar_pos[i].z + 0.5f;
            p->labels[i]->hidden = 0;
            if (p->values[i] != NULL) {
                p->values[i]->pos_x = p->labels[i]->pos_x + lw + VALUE_GAP;
                p->values[i]->pos_y = p->labels[i]->pos_y;
                p->values[i]->pos_z = p->labels[i]->pos_z;
                p->values[i]->hidden = 0;
            }
        }
    }
    // Seats, where the NEXT SCREEN panel lists a page's modes. The Controls
    // page (and the lobby's Controls row) shows this device's button list
    // there.
    {
        Vec3 list = { 10.0f, 0.3f, 19.5f };
        int seats_known = hosting() || guest_waiting();
        int show_map = page == 1 || (hovered >= 0 && hovered < n &&
                                     rows[hovered].kind == Row_Controls);
        if (data->tree[22] != NULL) {
            lb_8000B1CC(data->tree[22], (Vec3*) &origin0, &list);
        }
        draw_map(p, &list, show_map);
        for (i = 0; i < 4 && show_map; i++) {
            if (p->seats[i] != NULL) {
                p->seats[i]->hidden = 1;
            }
            if (p->tags[i] != NULL) {
                p->tags[i]->hidden = 1;
            }
        }
        for (i = 0; i < 4 && !show_map; i++) {
            char name[24], text[32];
            GXColor color = kPortColor[i];
            if (seats_known || i == 0) {
                seat_name(i, name, sizeof(name));
            } else {
                name[0] = '\0';
            }
            if (i == 0 && name[0] == '\0') {
                strcpy(name, "You");
            }
            if (name[0] == '\0') {
                snprintf(text, sizeof(text), "Open");
                color = kOpenSeat;
            } else {
                snprintf(text, sizeof(text), "%s", name);
            }
            if (p->tags[i] == NULL) {
                char tag[4];
                snprintf(tag, sizeof(tag), "P%d", i + 1);
                p->tags[i] = make_text(SEAT_TAG_FONT, kPortColor[i], tag);
            }
            if (strcmp(p->seat_text[i], text) != 0 || p->seats[i] == NULL) {
                f32 font = SEAT_FONT;
                f32 width = text_width(text, font);
                free_text(&p->seats[i]);
                strcpy(p->seat_text[i], text);
                if (width > SEAT_NAME_MAX_WIDTH) {
                    font *= SEAT_NAME_MAX_WIDTH / width;
                }
                if (font < SEAT_NAME_MIN_FONT) {
                    // Still too long at the smallest readable size: cut it.
                    size_t keep = (size_t) (SEAT_NAME_MAX_WIDTH /
                                            (SEAT_NAME_MIN_FONT * 18.0f));
                    font = SEAT_NAME_MIN_FONT;
                    if (keep < strlen(text)) {
                        text[keep] = '\0';
                    }
                }
                p->seats[i] = make_text(font, color, text);
            }
            {
                const f32 y = -list.y - 3.1f + 1.75f * (f32) i;
                const f32 name_font = p->seats[i]->font_size.y;
                p->tags[i]->pos_x = list.x - 3.0f;
                // Bottoms line up: the small tag sits lower by the size
                // difference.
                p->tags[i]->pos_y = y + (name_font - SEAT_TAG_FONT) * 20.0f;
                p->tags[i]->pos_z = list.z;
                p->tags[i]->hidden = 0;
                p->seats[i]->pos_x = list.x - 3.0f + SEAT_TAG_WIDTH;
                p->seats[i]->pos_y = y;
                p->seats[i]->pos_z = list.z;
                p->seats[i]->hidden = 0;
            }
        }
    }
}

// ---- description box
// -------------------------------------------------------------------------
static char description_text[64];

static void describe(char* out, size_t size)
{
    const char* status = CALL(MeleeNativeNetplayMenuStatus);
    char clean[64];
    if (page == 1) {
        const OnlineRow* r = &rows[mn_804A04F0.hovered_selection < row_count
                                       ? mn_804A04F0.hovered_selection
                                       : 0];
        if (edit_button >= 0) {
            snprintf(out, size, "Left or Right changes it. B: done.");
        } else if (r->kind == Row_Buttons) {
            snprintf(out, size, "A: pick what each button does in fights.");
        } else if (r->kind == Row_TapJump) {
            snprintf(out, size, "Off: up jumps only with a jump button.");
        } else if (r->kind == Row_ABSmash) {
            snprintf(out, size, "On: A and B together make a smash attack.");
        } else if (r->kind == Row_HopAerial) {
            snprintf(out, size,
                     "On: jump and A together do a short-hop aerial.");
        } else if (r->kind == Row_TapHop) {
            snprintf(out, size,
                     "On: tap for a short hop, hold for a full hop.");
        } else if (r->kind == Row_Rumble) {
            snprintf(out, size, "Vibration on this device only.");
        } else {
            snprintf(out, size, "A: put back the normal buttons.");
        }
        return;
    }
    if (mn_804A04F0.hovered_selection < row_count &&
        rows[mn_804A04F0.hovered_selection].kind == Row_Controls)
    {
        snprintf(out, size, "Change this device's buttons before the fight.");
        return;
    }
    if (mn_804A04F0.hovered_selection < row_count &&
        rows[mn_804A04F0.hovered_selection].kind == Row_FrameRate)
    {
        snprintf(out, size,
                 lobby_frame_rate() == 60
                     ? "Every player draws every frame."
                     : "Fewer frames drawn, cooler. Game speed stays full.");
        return;
    }
    if (status == NULL) {
        status = "";
    }
    // Problems come straight from the lobby; the usual states get short words.
    if (strncmp(status, "Cannot", 6) == 0 ||
        strstr(status, "failed") != NULL ||
        strstr(status, "different release") != NULL ||
        strstr(status, "closed the lobby") != NULL ||
        strstr(status, "Could not") != NULL ||
        strstr(status, "dropped") != NULL)
    {
        clean_copy(clean, sizeof(clean), status, 44);
        snprintf(out, size, "%s", clean);
    } else if (guest_waiting()) {
        char host[24];
        seat_name(0, host, sizeof(host));
        snprintf(out, size, "Waiting for %s to start.",
                 host[0] ? host : "the host");
    } else if (hosting()) {
        int players = joined() + 1;
        if (players > 1) {
            snprintf(out, size, "%d players in. A starts the match.", players);
        } else {
            clean_copy(clean, sizeof(clean),
                       CALL(MeleeNativeNetplayLocalAddress), 20);
            snprintf(out, size, "Waiting for players. %s", clean);
        }
    } else if (CALL(MeleeNativeNetplayHostCount) > 0) {
        snprintf(out, size, "Join a lobby, or host your own.");
    } else {
        snprintf(out, size, "Host a match, or wait for one here.");
    }
}

/// Like mnPort_StyleBarText, but the text shrinks to stay inside the box and
/// is centred with the measured width (it ran past the box's right edge).
static void style_description(HSD_Text* text, const char* string)
{
    f32 font = DESC_FONT;
    f32 width = text_width(string, font);
    mnPort_StyleBarText(text, string);
    if (width > DESC_MAX_WIDTH) {
        font *= DESC_MAX_WIDTH / width;
        width = DESC_MAX_WIDTH;
    }
    text->font_size.x = font;
    text->font_size.y = font;
    text->pos_x = -9.5f + (DESC_BOX_WIDTH - width) * 0.5f;
    text->pos_y =
        9.1f + (DESC_FONT - font) * 9.0f; // keep it vertically centred
}

HSD_Text* mnOnline_MakeDescription(u8 canvas)
{
    HSD_Text* text = HSD_SisLib_803A6754(0, canvas);
    describe(description_text, sizeof(description_text));
    text->pos_x = -9.5f;
    text->pos_y = 9.1f;
    text->pos_z = 17.0f;
    text->box_size_x = 364.68332f;
    text->box_size_y = 38.38772f;
    text->font_size.x = 0.0521f;
    text->font_size.y = 0.0521f;
    style_description(text, description_text);
    HSD_SisLib_803A6B98(text, 0.0f, 0.0f, "%s", description_text);
    return text;
}

static void refresh_description(void)
{
    MainMenuData* data;
    char now[64];
    if (bars_gobj == NULL) {
        return;
    }
    data = bars_gobj->user_data;
    describe(now, sizeof(now));
    if (data == NULL || data->state != MENU_STATE_IDLE ||
        strcmp(now, description_text) == 0)
    {
        return;
    }
    if (data->description != NULL) {
        HSD_SisLib_803A5CC4(data->description);
    }
    data->description = mnOnline_MakeDescription(mn_804D6BB4);
}

// ---- opening and leaving
// ---------------------------------------------------------------------
static void start_think(void)
{
    HSD_GObjProc* proc =
        HSD_GObj_SetupProc(GObj_Create(0, 1, 0x80), mnOnline_Think, 0);
    proc->flags_3 = HSD_GObj_804D783C;
}

static void prepare(void)
{
    page = 0;
    edit_button = -1;
    CALLV(MeleeNativeNetplayMenuEnter);
    row_signature = build_rows();
    mn_803EB6B0[MENU_KIND_ONLINE].selection_count = (u8) row_count;
}

void mnOnline_Open(int via_port_settings)
{
    origin = via_port_settings ? From_PortSettings : From_Menu;
    origin_kind = mn_804A04F0.cur_menu;
    origin_selection = mn_804A04F0.hovered_selection;
    prepare();
    sfxForward();
    mn_804A04F0.entering_menu = 1;
    mn_804D6BC8.cooldown = 5;
    mn_804A04F0.prev_menu = mn_804A04F0.cur_menu;
    mn_804A04F0.cur_menu = MENU_KIND_ONLINE;
    mn_804A04F0.hovered_selection = 0;
    bars_gobj = mn_8022B3A0(MENU_STATE_ENTER_TO);
    HSD_GObj_80390CD4(bars_gobj);
    HSD_GObjFree(HSD_GObj_CurrentInvokedProcGObj);
    start_think();
    OSReport("[lobby-ui] online page opened\n");
}

void mnOnline_EnterFromScene(void)
{
    origin = From_Css;
    origin_kind = MENU_KIND_VS;
    origin_selection = SEL_VS_MELEE;
    prepare();
    OSReport(
        "[lobby-ui] online page opened from the character select screen\n");
}

int mnOnline_TakeSceneRequest(void)
{
    int r = scene_request;
    scene_request = 0;
    return r && mnOnline_Enabled();
}

void mnOnline_SetSceneRequest(void)
{
    scene_request = 1;
}

int mnOnline_CssWantsLobby(void)
{
    return mnOnline_Enabled() && CALL(MeleeNativeNetplayCssLobbyRequest);
}

/// Select edge: released without Start in between (Select+Start quits).
static int select_released(void)
{
    static int was_held, start_seen;
    int state = CALL(MeleeNativeSelectState);
    if (state & 1) {
        if (state & 2) {
            start_seen = 1;
        }
        was_held = 1;
        return 0;
    }
    if (was_held) {
        int ok = !start_seen;
        was_held = 0;
        start_seen = 0;
        return ok;
    }
    return 0;
}

int mnOnline_CheckSelect(HSD_GObj* think_gobj)
{
    (void) think_gobj;
    if (!mnOnline_Enabled() || CALL(MeleeNativeNetplayActive)) {
        return 0;
    }
    if (!select_released()) {
        return 0;
    }
    if (mn_804A04F0.cur_menu == MENU_KIND_ONLINE) {
        return 0;
    }
    mnOnline_Open(0);
    return 1;
}

static void leave_lobby(void)
{
    if (guest_waiting()) {
        CALLV(MeleeNativeNetplayGuestLeave);
    }
    if (hosting()) {
        CALLV(MeleeNativeNetplayStopHosting);
    }
    CALLV(MeleeNativeNetplayMenuLeave);
    MeleeNativeSettingsSave();
}

static void go_back(HSD_GObj* think_gobj)
{
    HSD_GObjProc* proc;
    void (*think)(HSD_GObj*);
    sfxBack();
    leave_lobby();
    mn_804A04F0.entering_menu = 0;
    mn_804D6BC8.cooldown = 5;
    switch (origin) {
    case From_Css: {
        MenuExitData* exit = gm_GetCurrentSceneExitData();
        exit->pending_mode = GM_VS;
        gm_801A4B60();
        HSD_GObjFree(think_gobj);
        return;
    }
    case From_PortSettings:
        mnPort_Init();
        HSD_GObjFree(think_gobj);
        return;
    default:
        mn_804A04F0.prev_menu = mn_804A04F0.cur_menu;
        mn_804A04F0.cur_menu = origin_kind;
        mn_804A04F0.hovered_selection = origin_selection;
        HSD_GObj_80390CD4(mn_8022B3A0(MENU_STATE_EXIT_TO));
        HSD_GObjFree(HSD_GObj_CurrentInvokedProcGObj);
        think = mn_803EB6B0[origin_kind].think;
        if (think != NULL) {
            proc = HSD_GObj_SetupProc(GObj_Create(0, 1, 0x80), think, 0);
            proc->flags_3 = HSD_GObj_804D783C;
        }
        return;
    }
}

/// The bars of this page are rebuilt in place when the row count changes (a
/// host appears, the lobby fills up, the player starts hosting).
static void rebuild_bars(void)
{
    HSD_GObj* old = bars_gobj;
    if (old != NULL) {
        // Release clears bars_gobj, so free the saved pointer (once freed
        // NULL here and aborted the moment Host was pressed).
        MainMenuData* od = old->user_data;
        mnOnline_Release(old);
        // Freeing the GObj does not free its SIS texts: drop the old tip
        // (it left "Host a match, or wait..." on screen under VS. Mode).
        if (od != NULL && od->description != NULL) {
            HSD_SisLib_803A5CC4(od->description);
            od->description = NULL;
        }
        if (od != NULL && od->port_label != NULL) {
            HSD_SisLib_803A5CC4(od->port_label);
            od->port_label = NULL;
        }
        HSD_GObjFree(old);
        bars_gobj = NULL;
    }
    mn_803EB6B0[MENU_KIND_ONLINE].selection_count = (u8) row_count;
    if (mn_804A04F0.hovered_selection >= row_count) {
        mn_804A04F0.hovered_selection = (u16) (row_count - 1);
    }
    bars_gobj = mn_8022B3A0(MENU_STATE_IDLE);
    HSD_GObj_80390CD4(bars_gobj);
}

/// Controls page input. Returns 1 when it used the press.
static int controls_input(u32 buttons)
{
    const OnlineRow* row = &rows[mn_804A04F0.hovered_selection < row_count
                                     ? mn_804A04F0.hovered_selection
                                     : 0];
    int actions = CALL(MeleeNativeControlsActionCount);
    if (edit_button >= 0) {
        if (buttons & MenuInput_Confirm) {
            sfxForward();
            edit_button = -1;
        } else if ((buttons & (MenuInput_Left | MenuInput_Right)) &&
                   actions > 0)
        {
            int a = CALL(MeleeNativeControlsGet, edit_button) +
                    ((buttons & MenuInput_Left) ? -1 : 1);
            sfxMove();
            CALLV(MeleeNativeControlsSet, edit_button,
                  (a + actions) % actions);
        } else if (buttons & MenuInput_Up) {
            sfxMove();
            edit_button = (s8) (edit_button == 0 ? 7 : edit_button - 1);
        } else if (buttons & MenuInput_Down) {
            sfxMove();
            edit_button = (s8) (edit_button == 7 ? 0 : edit_button + 1);
        }
        return 1;
    }
    if (buttons & (MenuInput_Confirm | MenuInput_Left | MenuInput_Right)) {
        int item = -1;
        switch (row->kind) {
        case Row_Buttons:
            // Right opens the list too (testers found the toggles and Reset,
            // but never the list).
            if (buttons & (MenuInput_Confirm | MenuInput_Right)) {
                sfxForward();
                edit_button = 0;
            }
            return 1;
        case Row_TapJump:
            item = Ctl_TapJump;
            break;
        case Row_ABSmash:
            item = Ctl_ABSmash;
            break;
        case Row_HopAerial:
            item = Ctl_HopAerial;
            break;
        case Row_TapHop:
            item = Ctl_TapHop;
            break;
        case Row_Rumble:
            item = Ctl_Rumble;
            break;
        case Row_Reset:
            if (buttons & MenuInput_Confirm) {
                sfxForward();
                CALLV(MeleeNativeControlsReset);
            }
            return 1;
        default:
            return 0;
        }
        sfxMove();
        CALLV(MeleeNativeControlsSet, item,
              !CALL(MeleeNativeControlsGet, item));
        return 1;
    }
    return 0;
}

void mnOnline_Think(HSD_GObj* gobj)
{
    u32 buttons;
    u32 sig;
    const OnlineRow* row;
    if (bars_gobj == NULL) {
        // Opened by the scene (from the CSS): mnmain made the bars; find them
        // as the current page's MainMenuData on the next frames.
    }
    buttons = mn_80229624(4);
    mn_804A04F0.buttons = buttons;
    // A finished handshake (host started, or this guest was started)
    // relaunches the game into the session from inside this call.
    CALLV(MeleeNativeNetplayMenuTick);
    sig = build_rows();
    if (want_controls_row) {
        int i;
        want_controls_row = 0;
        for (i = 0; i < row_count; i++) {
            if (rows[i].kind == Row_Controls) {
                mn_804A04F0.hovered_selection = (u16) i;
            }
        }
    }
    if (sig != row_signature) {
        row_signature = sig;
        rebuild_bars();
        return;
    }
    refresh_description();
    if (select_released() || (buttons & MenuInput_Back)) {
        if (edit_button >= 0) {
            sfxBack();
            edit_button = -1;
        } else if (page == 1) {
            sfxBack();
            page = 0;
            want_controls_row = 1; // land back on the lobby's Controls row
        } else {
            go_back(gobj);
        }
        return;
    }
    if (row_count == 0) {
        return;
    }
    if (page == 1 && controls_input(buttons)) {
        return;
    }
    row = &rows[mn_804A04F0.hovered_selection < row_count
                    ? mn_804A04F0.hovered_selection
                    : 0];
    if (buttons & MenuInput_Confirm) {
        switch (row->kind) {
        case Row_Host:
            sfxForward();
            CALLV(MeleeNativeNetplayHost);
            break;
        case Row_Start:
            if (joined() > 0) {
                sfxForward();
                CALLV(MeleeNativeNetplayHost); // pressed again = start
            }
            break;
        case Row_Join:
            sfxForward();
            CALLV(MeleeNativeNetplayJoin, row->arg);
            break;
        case Row_Delay:
            sfxMove();
            if (MeleeNativeSettingsData.online_input_delay < 15) {
                MeleeNativeSettingsData.online_input_delay++;
            } else {
                MeleeNativeSettingsData.online_input_delay = 0;
            }
            MeleeNativeSettingsSave();
            break;
        case Row_FrameRate:
            sfxMove();
            set_lobby_frame_rate(lobby_frame_rate() == 30
                                     ? 60
                                     : lobby_frame_rate() -
                                           15); // A: 60 -> 45 -> 30 -> 60
            break;
        case Row_Controls:
            sfxForward();
            page = 1;
            edit_button = -1;
            mn_804A04F0.hovered_selection = 0;
            break;
        case Row_Stop:
        case Row_Leave:
            sfxBack();
            if (row->kind == Row_Stop) {
                CALLV(MeleeNativeNetplayStopHosting);
            } else {
                CALLV(MeleeNativeNetplayGuestLeave);
            }
            break;
        }
    } else if (buttons & (MenuInput_Left | MenuInput_Right)) {
        if (row->kind == Row_FrameRate) {
            int fr = lobby_frame_rate();
            if ((buttons & MenuInput_Left) && fr > 30) {
                set_lobby_frame_rate(fr - 15);
                sfxMove();
            } else if ((buttons & MenuInput_Right) && fr < 60) {
                set_lobby_frame_rate(fr + 15);
                sfxMove();
            }
        }
        if (row->kind == Row_Delay) {
            int* d = &MeleeNativeSettingsData.online_input_delay;
            if ((buttons & MenuInput_Left) && *d > 0) {
                (*d)--;
                sfxMove();
            } else if ((buttons & MenuInput_Right) && *d < 15) {
                (*d)++;
                sfxMove();
            }
            MeleeNativeSettingsSave();
        }
    } else if (buttons & MenuInput_Up) {
        sfxMove();
        mn_804A04F0.hovered_selection =
            mn_804A04F0.hovered_selection == 0
                ? (u16) (row_count - 1)
                : (u16) (mn_804A04F0.hovered_selection - 1);
    } else if (buttons & MenuInput_Down) {
        sfxMove();
        mn_804A04F0.hovered_selection =
            mn_804A04F0.hovered_selection + 1 >= row_count
                ? 0
                : (u16) (mn_804A04F0.hovered_selection + 1);
    }
}

/// mnmain.c: the bars GObj a page creation returned (for the CSS path, where
/// mnmain creates the first page itself).
void mnOnline_NoteBars(HSD_GObj* gobj)
{
    if (mn_804A04F0.cur_menu == MENU_KIND_ONLINE) {
        bars_gobj = gobj;
    }
}

#endif
