#include <SDL3/SDL.h>
#include <dolphin/pad.h>
#include <cstdint>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <string>
extern "C" void MeleeNativeSetKeyboard(u16, s8, s8, s8, s8);
static std::array<bool, SDL_SCANCODE_COUNT> pressed;
static int ready_scene=-1;
extern "C" void MeleeNativeRenderCheckScene(int);
extern "C" void MeleeNativeMatrixScene(int);
extern "C" void MeleeNativeNetplayScene(int) __attribute__((weak));
extern "C" void MeleeNativeStageSceneChange(int scene); // stage_prewarm.cpp
extern "C" int Player_GetPlayerState(int slot);
extern "C" int Player_GetPlayerCharacter(int slot);
// Aurora's page-cache warmer (zalo/aurora-arm dvd.cpp); weak so an older Aurora pin still links.
extern "C" void aurora_dvd_warm_prefixes(const char* const* prefixes, int count) __attribute__((weak));
// At match start, warm the page cache for files a fighter loads from disc mid-match: Zelda's and Sheik's
// (the transform loads the partner on demand; a cold SD card froze a handheld ~0.5 s, on every device of an
// online session) and Kirby's copy abilities (PlKbCp*, loaded on the first inhale of each fighter kind).
// Timing only; AURORA_DVD_WARM=0 turns it off.
static void warm_match_files() {
    if(!aurora_dvd_warm_prefixes) return;
    constexpr int kKirby=0x04, kZelda=0x12, kSheik=0x13; // CKind_Kirby, CKind_Zelda, CKind_Seak
    const char* prefixes[3];
    int n=0;
    bool zelda=false, kirby=false;
    for(int slot=0;slot<6;++slot) {
        if(!Player_GetPlayerState(slot)) continue;
        const int kind=Player_GetPlayerCharacter(slot);
        if(kind==kZelda||kind==kSheik) zelda=true;
        if(kind==kKirby) kirby=true;
    }
    if(zelda) { prefixes[n++]="PlZd"; prefixes[n++]="PlSk"; }
    if(kirby) prefixes[n++]="PlKbCp";
    if(n) aurora_dvd_warm_prefixes(prefixes,n);
}
extern "C" void MeleeNativeInputScene(int scene) {
    ready_scene=scene;
    if(scene==2) warm_match_files();
    MeleeNativeStageSceneChange(scene);
    if(MeleeNativeNetplayScene) MeleeNativeNetplayScene(scene);
    if(std::getenv("MELEE_TRACE_INPUT")) std::fprintf(stderr,"[input] ready scene %d\n",scene);
    MeleeNativeRenderCheckScene(scene);
    MeleeNativeMatrixScene(scene);
    if(std::getenv("MELEE_INPUT_SCRIPT")) std::fprintf(stderr,"[input-test] ready scene %d\n",scene);
}
extern "C" int MeleeNativePuppetLevel(int slot);
extern "C" int MeleeNativePuppetDirects(void);
extern "C" void MeleeNativePuppetPad(int scene, u16* buttons, s8* x, s8* y);
// With MELEE_TEST_P1_CPU the fighter plays itself (matrix_runtime.c), so once the script is done the
// pad belongs to the puppet (puppet_runtime.c): it clears every screen that is not a match, walks the
// stages the CPU AI cannot play and, with MELEE_TEST_MODES, enters one game mode after another.
static void puppetAutopilot() {
    u16 buttons=0;
    s8 x=0,y=0;
    MeleeNativePuppetPad(ready_scene,&buttons,&x,&y);
    MeleeNativeSetKeyboard(buttons,x,y,0,0);
}
// Opt-in integration-test input, sampled at the same VI boundary as real keys.
// Each line is "frame_count keys" (e.g. "2 X", "20 W", "60 NONE").
// Timing is in game retraces, independent of CUA/OS key injection latency.
static bool replayInput() {
    static const char* path=std::getenv("MELEE_INPUT_SCRIPT");
    if(!path) return false;
    static std::ifstream script(path);
    static bool initialized=false, finished=false;
    static unsigned remaining=0, line_number=0;
    static std::streampos resume=0;
    static u16 buttons=0;
    static s8 x=0,y=0,cx=0,cy=0;
    static int wait_scene=-1;
    if(!initialized) {
        initialized=true;
        if(!script) {std::fprintf(stderr,"Cannot open input script: %s\n",path);std::abort();}
    }
    // With a mode playlist the script only has the opening movie and the title screen to get past: the
    // puppet enters the modes from the main menu and clears every other screen by itself. So a script
    // that lost its place hands over instead of failing. (Testers' soak tests died here: the notice of
    // something earned in an earlier run comes up between the title screen and the menu, and a tester
    // pressing buttons skips screens the script is still waiting for.)
    static const bool directed=MeleeNativePuppetDirects();
    const bool opening=ready_scene<0||ready_scene==0||ready_scene==28||ready_scene==40||ready_scene==42;
    static bool handed_over=false;
    if(directed&&!handed_over&&!opening) {
        std::fprintf(stderr,"[input-test] scene %d; puppet autopilot\n",ready_scene);
        handed_over=true;
    }
    if(handed_over) {puppetAutopilot();return true;}
    if(!remaining) {
        if(finished) {
            // Editors may replace the file atomically when appending a segment.
            script.close();script.open(path);script.seekg(resume);
        }
        std::string line;
        bool found=false;
        while(std::getline(script,line)) {
            resume=script.tellg();
            if(resume==std::streampos(-1)) {
                script.clear();script.seekg(0,std::ios::end);resume=script.tellg();
            }
            ++line_number;
            if(line.empty()||line[0]=='#') continue;
            char token[64],extra;
            if(std::sscanf(line.c_str(),"%u %63s %c",&remaining,token,&extra)!=2||remaining==0||remaining>36000) {
                std::fprintf(stderr,"Invalid input script line %u\n",line_number);std::abort();
            }
            const std::string key=token;
            buttons=0;x=0;y=0;cx=0;cy=0;wait_scene=-1;
            if(key=="SCENE_TITLE") wait_scene=0;
            else if(key=="SCENE_MENU") wait_scene=1;
            else if(key=="SCENE_MATCH") wait_scene=2;
            else if(key=="SCENE_RESULTS") wait_scene=5;
            else if(key=="SCENE_CSS") wait_scene=8;
            else if(key=="SCENE_SSS") wait_scene=9;
            else if(key=="SCENE_MOVIE") wait_scene=28;
            else if(key=="SCENE_DEBUG_MENU") wait_scene=7;
            // Leaves the way Start+Select does, so a test can cover the exit.
            else if(key=="QUIT") {SDL_Event quit{};quit.type=SDL_EVENT_QUIT;SDL_PushEvent(&quit);}
            else {
                size_t start=0;
                do {
                    const auto end=key.find('+',start);
                    const auto part=key.substr(start,end-start);
                    if(part=="X") buttons|=PAD_BUTTON_A;
                    else if(part=="Z") buttons|=PAD_BUTTON_B;
                    else if(part=="C") buttons|=PAD_BUTTON_X;
                    else if(part=="V") buttons|=PAD_BUTTON_Y;
                    else if(part=="Q") buttons|=PAD_TRIGGER_L;
                    else if(part=="E") buttons|=PAD_TRIGGER_R;
                    else if(part=="R") buttons|=PAD_TRIGGER_Z;
                    else if(part=="START") buttons|=PAD_BUTTON_START;
                    // GameCube D-pad (the debug overlay chords use it with R, X and Y).
                    else if(part=="DU") buttons|=PAD_BUTTON_UP;
                    else if(part=="DD") buttons|=PAD_BUTTON_DOWN;
                    else if(part=="DL") buttons|=PAD_BUTTON_LEFT;
                    else if(part=="DR") buttons|=PAD_BUTTON_RIGHT;
                    else if(part=="W") y=80;
                    else if(part=="S") y=-80;
                    else if(part=="A") x=-80;
                    else if(part=="D") x=80;
                    else if(part=="I") cy=80;
                    else if(part=="K") cy=-80;
                    else if(part=="J") cx=-80;
                    else if(part=="L") cx=80;
                    else if(part!="NONE") {std::fprintf(stderr,"Unknown test key: %s\n",part.c_str());std::abort();}
                    if(end==std::string::npos) break;
                    start=end+1;
                } while(true);
            }
            std::fprintf(stderr,"[input-test] line %u: %u frames %s\n",line_number,remaining,key.c_str());
            finished=false;found=true;break;
        }
        if(!found) {
            if(!finished) std::fprintf(stderr,MeleeNativePuppetLevel(0)?"[input-test] script finished; puppet autopilot\n":"[input-test] script finished; manual control restored\n");
            finished=true;buttons=0;x=0;y=0;
        }
    }
    if(finished) {
        if(!MeleeNativePuppetLevel(0)) return false;
        puppetAutopilot();return true;
    }
    if(wait_scene>=0) {
        MeleeNativeSetKeyboard(0,0,0,0,0);
        if(ready_scene==wait_scene) {remaining=0;wait_scene=-1;}
        else if(--remaining==0) {
            std::fprintf(stderr,"[input-test] timed out waiting for scene %d, current %d\n",wait_scene,ready_scene);
            if(!directed) std::abort();
            handed_over=true;
        }
        return true;
    }
    MeleeNativeSetKeyboard(buttons,x,y,cx,cy);--remaining;return true;
}
// Aurora reads each GameCube port from the pad holding that SDL player index, and SDL hands an index
// out only to a joystick it already knows as a gamepad when the joystick is announced. The SDL2 shim
// learns a pad's mapping from the CFW's SDL2 after announcing it, so a pad missing from
// SDL_GAMECONTROLLERCONFIG opened as a gamepad but drove no port (the Flip's built-in pad on ROCKNIX,
// where PortMaster's mapper stops before reaching it). Seat such a pad on the first free port.
static void seatGamepad(SDL_JoystickID which) {
    SDL_Gamepad* pad = SDL_GetGamepadFromID(which);
    if (!pad || SDL_GetGamepadPlayerIndex(pad) >= 0) return;
    for (int port = 0; port < 4; ++port) {
        if (SDL_GetGamepadFromPlayerIndex(port)) continue;
        SDL_SetGamepadPlayerIndex(pad, port);
        const char* name = SDL_GetGamepadName(pad);
        std::fprintf(stderr, "[input] '%s' had no SDL player index; seated on port %d\n", name ? name : "unknown", port + 1);
        return;
    }
}
extern "C" void MeleeNativeKeyboardEvent(const SDL_Event* event) {
    if (event->type == SDL_EVENT_GAMEPAD_ADDED) seatGamepad(event->gdevice.which);
#ifdef MELEE_MIYOO_FLIP
    if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        auto* pad = SDL_GetGamepadFromID(event->gbutton.which);
        if (pad && SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_BACK) &&
            SDL_GetGamepadButton(pad, SDL_GAMEPAD_BUTTON_START)) {
            SDL_Event quit{};
            quit.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit);
        }
    }
#endif
    if (std::getenv("MELEE_TRACE_INPUT") && (event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP))
        std::fprintf(stderr, "[keyboard] %s scancode=%d\n", event->type == SDL_EVENT_KEY_DOWN ? "down" : "up", int(event->key.scancode));
    if(event->type==SDL_EVENT_KEY_DOWN && event->key.scancode>SDL_SCANCODE_UNKNOWN && event->key.scancode<SDL_SCANCODE_COUNT)
        pressed[event->key.scancode]=true;
    if(event->type==SDL_EVENT_WINDOW_FOCUS_LOST) pressed.fill(false);
}
// The input script advances once per pad poll (MeleeNativePADRead), i.e. once per logic frame, not
// once per retrace: a slow device runs several polls per presented frame, and a retrace-timed script
// would press its buttons on different logic frames on different devices. Online play applies inputs
// per poll as well, so scripted runs on two devices exercise the same path.
extern "C" int MeleeNativeScriptActive(void) { return std::getenv("MELEE_INPUT_SCRIPT") != nullptr; }
extern "C" void MeleeNativeScriptPoll(void) { replayInput(); }
extern "C" void MeleeNativeSampleKeyboard(void) {
    if(MeleeNativeScriptActive()) {pressed.fill(false);return;}
    const bool* keys=SDL_GetKeyboardState(nullptr);
    const bool focused=SDL_GetKeyboardFocus()!=nullptr;
    const auto down=[&](SDL_Scancode code) {return focused&&(keys[code]||pressed[code]);};
    u16 buttons=0;
    if(down(SDL_SCANCODE_X)) buttons|=PAD_BUTTON_A;
    if(down(SDL_SCANCODE_Z)) buttons|=PAD_BUTTON_B;
    if(down(SDL_SCANCODE_C)) buttons|=PAD_BUTTON_X;
    if(down(SDL_SCANCODE_V)) buttons|=PAD_BUTTON_Y;
    if(down(SDL_SCANCODE_RETURN)) buttons|=PAD_BUTTON_START;
    if(down(SDL_SCANCODE_Q)) buttons|=PAD_TRIGGER_L;
    if(down(SDL_SCANCODE_E)) buttons|=PAD_TRIGGER_R;
    if(down(SDL_SCANCODE_R)) buttons|=PAD_TRIGGER_Z;
    if(down(SDL_SCANCODE_LEFT)) buttons|=PAD_BUTTON_LEFT;
    if(down(SDL_SCANCODE_RIGHT)) buttons|=PAD_BUTTON_RIGHT;
    if(down(SDL_SCANCODE_UP)) buttons|=PAD_BUTTON_UP;
    if(down(SDL_SCANCODE_DOWN)) buttons|=PAD_BUTTON_DOWN;
    MeleeNativeSetKeyboard(buttons,80*(down(SDL_SCANCODE_D)-down(SDL_SCANCODE_A)),
        80*(down(SDL_SCANCODE_W)-down(SDL_SCANCODE_S)),
        80*(down(SDL_SCANCODE_L)-down(SDL_SCANCODE_J)),
        80*(down(SDL_SCANCODE_I)-down(SDL_SCANCODE_K)));
    pressed.fill(false);
}
