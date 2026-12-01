// PC Settings: the runtime's own settings menu, drawn over the game (Dear ImGui through the LAS renderer's overlay:
// device.c menu_render -> vk_overlay_begin / vk_overlay_end, imgui_glue.cpp), as other recompilations have theirs.
//
// Open / close: F1 on the keyboard (backend_win32.c), Plus + Minus together on a controller, or the title menu's
// PC SETTINGS item. While it is open the game gets no buttons and no sticks (video_poll), and the button that closes
// it is held back from the game until it is let go.
// Navigation: up / down (D-pad, left stick, arrow keys) picks a row; left / right or A changes it; B or Esc closes.
//
// Every row is a FUA3.ini key, set through ini_set_apply (main.c): the same code that applies a hand-edited ini
// applies it here, so the launcher, the ini and this menu always agree. Every graphics row applies live (V-Sync:
// the swapchain is made again; texture rows and shadows: a new sampler generation, LAS textures.c). The "restart"
// flag stays for rows that may need it later.
//
// Threads: input (pcmenu_input, pcmenu_toggle) runs on the game's input poll and the window thread; drawing
// (menu_render) on the present path. A mutex covers the menu state.
#include <stdint.h>
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <atomic>
#include <windows.h>
#include "imgui.h"
#include "imgui_impl_vulkan.h"

extern "C" {
const char *ini_value(const char *k, const char *def);          // main.c
void ini_set_apply(const char *k, const char *v);                // main.c: store, apply live, write FUA3.ini
void backend_apply_display(int mode, int w, int h);              // backend_win32.c (window thread)
void backend_window_size(int *w, int *h);
int vk_pc_hardware(char *name, size_t name_size, uint64_t *local_mb);
void *vk_overlay_begin(void *window_cmd);                        // LAS device.c
void vk_overlay_end(void *window_cmd, void *cmd);
bool vk_imgui_backend_init(void);                                // LAS imgui_glue.cpp
void logf_(int level, const char *fmt, ...);                     // runtime log (rt.h LOG)
}
#define LOG(...) logf_(1, __VA_ARGS__)

// ---------------------------------------------------------------- rows
struct Choice { const char *label; const char *value; };
struct Row {
    const char *section;     // non-NULL: a heading above this row
    const char *label;
    const char *key;         // FUA3.ini key (NULL: special row)
    const Choice *choices;
    int restart;             // 1: takes effect at the next start
    const char *help;
    int number_max;          // nonzero for percentage controls
    int number_default;
    int number_min;
    const char *def;         // default choice value (NULL: as load_values decides)
};
static const Choice DISPLAY[] = {{"Windowed", "windowed"}, {"Window Borderless", "borderless"}, {"Fullscreen", "fullscreen"}, {0, 0}};
// lowest to highest, then the screen's own size
static const Choice RESOLUTION[] = {{"1280 x 720 (fastest)", "720"}, {"1600 x 900 (faster)", "900"}, {"1920 x 1080", "1080"},
    {"2560 x 1440", "1440"}, {"3840 x 2160 (4K)", "2160"}, {"Match screen", "0"}, {0, 0}};
static const Choice RES_FLOOR[] = {{"Auto", "0"}, {"540p", "540"}, {"720p", "720"}, {"900p", "900"},
    {"1080p", "1080"}, {"1440p", "1440"}, {"2160p", "2160"}, {0, 0}};
static const Choice ONOFF[] = {{"On", "1"}, {"Off", "0"}, {0, 0}};
static const Choice OFFON[] = {{"Off", "0"}, {"On", "1"}, {0, 0}};
static const Choice VSYNC[] = {{"On", "on"}, {"Off (may tear)", "off"}, {0, 0}};
static const Choice SCALE[] = {{"100% (native)", "100"}, {"85%", "85"}, {"75%", "75"}, {"67%", "67"}, {"50%", "50"}, {0, 0}};
static const Choice PRESET[] = {{"Auto (for this PC)", "auto"}, {"High", "high"}, {"Medium", "medium"}, {"Low", "low"},
    {"Custom", "custom"}, {0, 0}};
#define N_PRESETS 4   // (Custom, after them, is shown, never picked)
static const Choice TEXFILT[] = {{"Off (game default)", "0"}, {"2x", "2"}, {"4x", "4"}, {"8x", "8"}, {"16x (sharpest)", "16"}, {0, 0}};
static const Choice ANTIALIAS[] = {{"Off", "off"}, {"FXAA (fast)", "fxaa"}, {"SMAA (sharper)", "smaa"}, {0, 0}};
static const Choice UPSCALE[] = {{"Bilinear", "bilinear"}, {"AMD FSR 1", "fsr1"}, {0, 0}};
static const Choice SHADOWQ[] = {{"High", "high"}, {"Low (harder edges)", "low"}, {0, 0}};
static const Choice TEXQ[] = {{"High", "high"}, {"Medium", "medium"}, {"Low", "low"}, {0, 0}};
static const Choice ICONS[] = {{"Auto (follow controller)", "auto"}, {"Xbox", "xbox"}, {"PlayStation", "playstation"},
    {"Nintendo (original)", "nintendo"}, {0, 0}};
static const Choice LAYOUT[] = {{"Auto (follow labels)", "auto"}, {"Xbox (A at the bottom)", "xbox"},
    {"Nintendo (A on the right)", "nintendo"}, {0, 0}};
static const Choice CHARTEX[] = {{"Auto (above 1440p)", "auto"}, {"On", "on"}, {"Off", "off"}, {0, 0}};
// the text languages the game has (UI/string/*_eng, _jpn, _fra, _ger, _ita, _esp, _kor, _smp, _chn); the values are the
// Switch's language codes (main.c language)
static const Choice LANGS[] = {{"English", "1"}, {"Japanese", "0"}, {"French", "2"}, {"German", "3"}, {"Italian", "4"},
    {"Spanish", "5"}, {"Korean", "7"}, {"Chinese (Simplified)", "6"}, {"Chinese (Traditional)", "11"}, {0, 0}};

enum { R_DISPLAY, R_RES, R_SCALE, R_UPSCALE, R_SHARPEN, R_DYN, R_FLOOR, R_VSYNC, R_BRIGHT, R_GAMMA, R_PRESET, R_AA,
       R_TEXQ, R_TEX, R_SHADOWQ, R_CHARTEX, R_FPS, R_FRAME_TIME, R_VOLUME, R_ICONS, R_LAYOUT, R_DEADZONE,
       R_RUMBLE, R_LANG, R_DEFAULTS, R_CLOSE, R_N };
static const Row ROWS[R_N] = {
    {"DISPLAY", "Display mode", NULL, DISPLAY, 0, "Windowed, borderless window, or fullscreen on the current monitor."},
    {NULL, "Resolution", "render_height", RESOLUTION, 0, "Sets render resolution and window size. Fullscreen fills the monitor."},
    {NULL, "Render scale", "render_scale", SCALE, 0, "Draws the game at a share of the resolution, then scales it up. Lower is faster."},
    {NULL, "Upscaling", "upscaling_filter", UPSCALE, 0, "How a smaller image is scaled up. FSR 1 keeps edges sharper than bilinear."},
    {NULL, "Sharpness", "fsr_sharpening", NULL, 0, "FSR 1 sharpening. Zero turns sharpening off.", 100, 80},
    {NULL, "Dynamic resolution", "render_dynamic", ONOFF, 0, "Draws a little smaller for a moment when the PC can't hold 60 FPS."},
    {NULL, "Minimum resolution", "render_min_height", RES_FLOOR, 0, "Sets the lowest resolution Dynamic Resolution can use, up to the selected Resolution."},
    {NULL, "V-Sync", "vsync", VSYNC, 0, "On: no tearing, low delay. Off: lowest delay, the picture can tear. The game always runs at 60 FPS."},
    {NULL, "Brightness", "brightness", NULL, 0, "Brightens or darkens the whole picture. 100% is how the game draws it.", 150, 100, 50},
    {NULL, "Gamma", "gamma", NULL, 0, "Above 100% brightens dark and middle tones; below darkens them. Black and white stay the same.", 150, 100, 50},
    {"GRAPHICS", "Graphics preset", NULL, PRESET, 0, "Sets resolution, textures, shadows and filtering together. Auto picks them "
     "for this PC's graphics card and processor."},
    {NULL, "Anti-aliasing", "antialiasing", ANTIALIAS, 0, "Smooths jagged edges. FXAA is cheapest; SMAA is sharper and costs a little more."},
    {NULL, "Texture quality", "texture_quality", TEXQ, 0, "Lower makes distant textures softer and saves a little GPU work."},
    {NULL, "Texture filtering", "texture_filtering", TEXFILT, 0, "Anisotropic filtering: sharper textures on surfaces seen at an angle. Almost free on modern GPUs."},
    {NULL, "Shadow quality", "shadow_quality", SHADOWQ, 0, "Low uses simpler shadow sampling: harder shadow edges, a little faster."},
    {NULL, "Character textures", "texture_upscale", CHARTEX, 1, "Makes character textures twice as detailed for high resolutions. Auto: only above 1440p.",
     0, 0, 0, "auto"},
    {"PERFORMANCE", "Show FPS", "show_fps", OFFON, 0, "A frame-rate counter in the top-left corner."},
    {NULL, "Show frame time", "show_frame_time", OFFON, 0, "Shows average and longest frame time over the last half-second."},
    {"AUDIO", "Master volume", "volume", NULL, 0, "Changes game volume immediately. Zero mutes the game.", 100, 100},
    {"CONTROLS", "Button pictures", "button_icons", ICONS, 0, "Which button pictures the game shows. Nintendo = the game's original icons."},
    {NULL, "Button layout", "pad_layout", LAYOUT, 0, "Which button confirms. Nintendo = the original Switch controls (A on the right)."},
    {NULL, "Stick deadzone", "stick_deadzone", NULL, 0, "Raise this if your character moves when you let go of the stick.", 50, 20},
    {NULL, "Vibration", "rumble_strength", NULL, 0, "Controller vibration strength. Zero turns vibration off.", 100, 100},
    {"SYSTEM", "Language", "language", LANGS, 1, "The game's text language. The game reads it when it starts.", 0, 0, 0, "1"},
    {NULL, "Restore defaults", NULL, NULL, 0, "Press A or Enter: graphics, performance, audio and controls go back to their defaults. "
     "Display mode, resolution, dynamic resolution and language stay as they are."},
    {NULL, "Close", NULL, NULL, 0, "Back to the game. Settings are saved as you change them."},
};
// presets: resolution, render scale, dynamic resolution, texture filtering, anti-aliasing, texture quality, shadows
struct Preset { const char *value, *res, *scale, *dyn, *tex, *aa, *texq, *shadow; };
static const Preset PRESETS[] = {{"high", "0", "100", "1", "16", "smaa", "high", "high"},
                                 {"medium", "1080", "100", "1", "8", "fxaa", "high", "high"},
                                 {"low", "720", "100", "1", "0", "off", "low", "low"}};  // (the lowest: the old Potato)
static const int PRESET_ROWS[] = {R_RES, R_SCALE, R_DYN, R_TEX, R_AA, R_TEXQ, R_SHADOWQ};
// Auto: from the graphics card (dedicated or not, its memory) and the processor's threads, once. Dynamic resolution
// and the menu's extra anti-aliasing stay off (the game has its own SMAA; a changing size softens the picture).
static Preset auto_preset(void) {
    static Preset p; static int done;
    if (done) return p;
    done = 1;
    char gpu[128] = "";
    uint64_t mb = 0;
    int type = vk_pc_hardware(gpu, sizeof gpu, &mb);
    SYSTEM_INFO si; GetSystemInfo(&si);
    int tier = type == 2 && mb >= 6144 && si.dwNumberOfProcessors > 4 ? 2 : type == 2 && mb >= 3072 ? 1 : 0;
    if (tier == 2) p = {"auto", "0", "100", "0", "16", "off", "high", "high"};          // the screen's own size
    else if (tier == 1) p = {"auto", "1080", "100", "0", "8", "off", "high", "low"};
    else p = {"auto", "720", "100", "0", "4", "off", "medium", "low"};
    LOG("pc settings: auto preset for %s (%llu MB, %lu threads): %s\n", gpu, (unsigned long long)mb,
        (unsigned long)si.dwNumberOfProcessors, tier == 2 ? "full resolution, high" : tier == 1 ? "1080p, high textures" : "720p, medium");
    return p;
}
static Preset preset_at(int i) { return i == 0 ? auto_preset() : PRESETS[i - 1]; }
static const char *preset_field(const Preset &p, int i) {
    const char *f[] = {p.res, p.scale, p.dyn, p.tex, p.aa, p.texq, p.shadow};
    return f[i];
}
#define N_PRESET_ROWS 7

static std::mutex g_lock;
static std::atomic<int> g_open{0};
static int g_sel;                    // selected row
static int g_cur[R_N];               // each row's current choice
static char g_start_val[R_N][24];    // restart rows: the value the game started with
static int g_loaded;

static int nchoices(const Choice *c) { int n = 0; while (c && c[n].label) n++; return n; }
static int find_choice(const Choice *c, const char *v) {
    for (int i = 0; c[i].label; i++) if (!strcmp(c[i].value, v)) return i;
    return -1;
}
static int preset_now(void) {   // which preset the current rows match, else Custom
    for (int p = 0; p < N_PRESETS; p++) {
        Preset pr = preset_at(p);
        int i = 0;
        for (; i < N_PRESET_ROWS; i++)
            if (strcmp(ROWS[PRESET_ROWS[i]].choices[g_cur[PRESET_ROWS[i]]].value, preset_field(pr, i))) break;
        if (i == N_PRESET_ROWS) return p;
    }
    return N_PRESETS;
}
static const char *default_value(int r) {   // a choice row's default value
    if (ROWS[r].def) return ROWS[r].def;
    return r == R_DYN ? "1" : r == R_VSYNC ? "on" : r == R_AA ? "off" : r == R_SCALE ? "100" :
           r == R_UPSCALE ? "bilinear" : r == R_SHADOWQ || r == R_TEXQ ? "high" :
           r == R_ICONS || r == R_LAYOUT ? "auto" : "0";
}
static void load_values(void) {  // from FUA3.ini (lock held)
    const char *legacy = !strcmp(ini_value("fullscreen", "1"), "0") ? "windowed" : "fullscreen";
    int display = find_choice(DISPLAY, ini_value("display_mode", legacy));
    g_cur[R_DISPLAY] = display < 0 ? find_choice(DISPLAY, legacy) : display;
    for (int r = 0; r < R_N; r++) {
        if (!ROWS[r].key) continue;
        if (ROWS[r].number_max) {
            const char *value = ini_value(ROWS[r].key, NULL);
            int v = value ? atoi(value) : ROWS[r].number_default;
            g_cur[r] = v < ROWS[r].number_min ? ROWS[r].number_min : v > ROWS[r].number_max ? ROWS[r].number_max : v;
            continue;
        }
        int i = find_choice(ROWS[r].choices, ini_value(ROWS[r].key, default_value(r)));
        if (i < 0) i = find_choice(ROWS[r].choices, default_value(r));
        g_cur[r] = i < 0 ? 0 : i;
        if (!g_loaded) snprintf(g_start_val[r], sizeof g_start_val[r], "%s", ROWS[r].choices[g_cur[r]].value);
    }
    g_cur[R_PRESET] = preset_now();
    g_loaded = 1;
}
static void apply_display_choice(void) {
    int h = atoi(RESOLUTION[g_cur[R_RES]].value), w = h * 16 / 9;
    if (h) {
        char size[24];
        snprintf(size, sizeof size, "%dx%d", w, h);
        ini_set_apply("window_size", size);
    }
    backend_apply_display(g_cur[R_DISPLAY], w, h);
}

static void apply_row(int r) {   // the row's current choice into FUA3.ini and the running game (lock held)
    if (r == R_DISPLAY) {
        ini_set_apply("display_mode", DISPLAY[g_cur[r]].value);
        ini_set_apply("fullscreen", g_cur[r] == 2 ? "1" : "0");
        apply_display_choice();
        return;
    }
    if (r == R_PRESET) {
        if (g_cur[r] >= N_PRESETS) return;
        const Preset p = preset_at(g_cur[r]);
        for (int i = 0; i < N_PRESET_ROWS; i++) {
            int row = PRESET_ROWS[i], c = find_choice(ROWS[row].choices, preset_field(p, i));
            g_cur[row] = c < 0 ? 0 : c;
            apply_row(row);
        }
        g_cur[R_PRESET] = preset_now();
        return;
    }
    if (!ROWS[r].key) return;
    ini_set_apply(ROWS[r].key, ROWS[r].choices[g_cur[r]].value);
    if (r == R_RES) apply_display_choice();
    if (r == R_ICONS && !strcmp(ICONS[g_cur[r]].value, "nintendo")) {   // the original icons go with the original controls
        g_cur[R_LAYOUT] = find_choice(LAYOUT, "nintendo"); apply_row(R_LAYOUT);
    }
    for (int i = 0; i < N_PRESET_ROWS; i++) if (r == PRESET_ROWS[i]) g_cur[R_PRESET] = preset_now();
}

// Restore defaults: every row with a setting except the display rows and the language (lock held)
static void restore_defaults(void) {
    for (int r = 0; r < R_N; r++) {
        if (!ROWS[r].key || r == R_RES || r == R_SCALE || r == R_DYN || r == R_FLOOR || r == R_LANG) continue;
        if (ROWS[r].number_max) {
            g_cur[r] = ROWS[r].number_default;
            char value[12];
            snprintf(value, sizeof value, "%d", g_cur[r]);
            ini_set_apply(ROWS[r].key, value);
            continue;
        }
        int c = find_choice(ROWS[r].choices, default_value(r));
        g_cur[r] = c < 0 ? 0 : c;
        apply_row(r);
    }
    g_cur[R_PRESET] = preset_now();
    LOG("pc settings: defaults restored\n");
}
static void change(int r, int dir) {   // lock held
    if (ROWS[r].number_max) {
        int next = g_cur[r] + dir * 5;
        g_cur[r] = next < ROWS[r].number_min ? ROWS[r].number_min : next > ROWS[r].number_max ? ROWS[r].number_max : next;
        char value[12];
        snprintf(value, sizeof value, "%d", g_cur[r]);
        ini_set_apply(ROWS[r].key, value);
        return;
    }
    const Choice *c = ROWS[r].choices;
    if (!c) return;
    int n = nchoices(c);
    if (r == R_PRESET) n = N_PRESETS;   // (Custom is shown, never picked)
    int i = g_cur[r] >= n ? (dir > 0 ? 0 : n - 1) : (g_cur[r] + dir + n) % n;
    g_cur[r] = i;
    apply_row(r);
}

// ---------------------------------------------------------------- open / close, input
static uint64_t g_mask;        // buttons held back from the game after the menu closed, until they are let go
static uint64_t g_prev;
static uint64_t g_rep_at;      // when the held direction repeats next (ms)

static void set_open(int on) {   // lock held
    if (on == g_open.load()) return;
    if (on) { load_values(); if (g_sel >= R_N) g_sel = 0; LOG("pc settings: opened\n"); }
    else LOG("pc settings: closed\n");
    g_open.store(on);
}
extern "C" int pcmenu_is_open(void) { return g_open.load(); }
extern "C" void pcmenu_open(void) {   // the title menu's PC SETTINGS item (svc_core.c, the shop applet request)
    std::lock_guard<std::mutex> l(g_lock);
    set_open(1);
    g_mask = g_prev;   // (the A that chose the item isn't taken as a change in the menu)
}
extern "C" void pcmenu_toggle(void) {
    std::lock_guard<std::mutex> l(g_lock);
    set_open(!g_open.load());
    if (!g_open.load()) g_mask = g_prev;   // whatever is held now stays away from the game until let go
}

// Switch button bits (backend_win32.c video_poll, after the keyboard and pads are merged): A 0, B 1, Plus 10, Minus 11,
// D-pad 12-15 (left up right down), left stick as buttons 16-19 (left up right down). Returns what the game gets.
extern "C" uint64_t pcmenu_input(uint64_t b) {
    std::lock_guard<std::mutex> l(g_lock);
    uint64_t pressed = b & ~g_prev;
    uint64_t now = GetTickCount64();
    const uint64_t PLUS = 1ull << 10, MINUS = 1ull << 11;
    if ((b & PLUS) && (b & MINUS) && (pressed & (PLUS | MINUS))) {   // Plus + Minus: open / close
        set_open(!g_open.load());
        g_mask = b; g_prev = b;
        return 0;
    }
    if (!g_open.load()) {
        g_mask &= b;   // a held-back button counts again once it was let go
        g_prev = b;
        return b & ~g_mask;
    }
    int up = (int)(((b >> 13) | (b >> 17)) & 1), down = (int)(((b >> 15) | (b >> 19)) & 1);
    int left = (int)(((b >> 12) | (b >> 16)) & 1), right = (int)(((b >> 14) | (b >> 18)) & 1);
    uint64_t dirs = b & (0xFull << 12 | 0xFull << 16), dpress = pressed & dirs;
    int rep = 0;
    if (dpress) g_rep_at = now + 380;
    else if (dirs && now >= g_rep_at) { rep = 1; g_rep_at = now + 110; }
    if (dpress || rep) {
        if (up) g_sel = (g_sel + R_N - 1) % R_N;
        else if (down) g_sel = (g_sel + 1) % R_N;
        else if (left) change(g_sel, -1);
        else if (right) change(g_sel, +1);
    }
    if (pressed & (1ull << 0 | PLUS)) {        // A / Enter: change the row, or close on Close
        if (g_sel == R_CLOSE) { set_open(0); g_mask = b; }
        else if (g_sel == R_DEFAULTS) restore_defaults();
        else change(g_sel, +1);
    } else if (pressed & (1ull << 1)) {        // B: close
        set_open(0); g_mask = b;
    }
    g_prev = b;
    return 0;
}

// ---------------------------------------------------------------- drawing
static ImGuiContext *g_ctx;
static bool g_backend;
static ImFont *g_font_big, *g_font;
static uint64_t g_last_ns, g_fps_t0;
static int g_fps_frames;
static float g_fps, g_worst_ms, g_window_worst_ms;
extern "C" volatile int g_opt_show_fps, g_opt_show_frame_time;

static uint64_t now_ns(void) { LARGE_INTEGER c, f; QueryPerformanceCounter(&c); QueryPerformanceFrequency(&f); return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart); }

static bool ensure_context(void) {
    if (g_ctx) return g_backend;
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = NULL; io.LogFilename = NULL;
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    // the game's look: bold sans, sized for 1080p and scaled per frame
    const char *bold[] = {"C:\\Windows\\Fonts\\segoeuib.ttf", "C:\\Windows\\Fonts\\arialbd.ttf", NULL};
    const char *reg[] = {"C:\\Windows\\Fonts\\segoeui.ttf", "C:\\Windows\\Fonts\\arial.ttf", NULL};
    for (int i = 0; bold[i] && !g_font_big; i++) if (GetFileAttributesA(bold[i]) != INVALID_FILE_ATTRIBUTES) g_font_big = io.Fonts->AddFontFromFileTTF(bold[i], 52.0f);
    for (int i = 0; reg[i] && !g_font; i++) if (GetFileAttributesA(reg[i]) != INVALID_FILE_ATTRIBUTES) g_font = io.Fonts->AddFontFromFileTTF(reg[i], 34.0f);
    if (!g_font) { ImFontConfig fc; fc.SizePixels = 26; g_font = io.Fonts->AddFontDefault(&fc); }
    if (!g_font_big) g_font_big = g_font;
    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowRounding = 0; s.WindowBorderSize = 0; s.WindowPadding = ImVec2(0, 0);
    g_backend = vk_imgui_backend_init();
    LOG("pc settings: overlay %s\n", g_backend ? "ready" : "failed to start");
    return g_backend;
}

static const ImU32 YELLOW = IM_COL32(255, 205, 0, 255), WHITE = IM_COL32(236, 238, 236, 255), GREY = IM_COL32(150, 152, 150, 255),
                   PANEL = IM_COL32(18, 20, 24, 236), BAR = IM_COL32(255, 205, 0, 40);

static void text_at(ImDrawList *dl, ImFont *f, float size, ImVec2 p, ImU32 c, const char *t) { dl->AddText(f, size, p, c, t); }
static float text_w(ImFont *f, float size, const char *t) { return f->CalcTextSizeA(size, FLT_MAX, 0, t).x; }

static void draw_menu(float W, float H) {
    float k = H / 1080.0f;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 120));
    float pw = fminf(1180 * k, W * 0.94f), row_h = 60 * k, head_h = 50 * k;
    float content_h = 0, selected_y = 0;
    for (int r = 0; r < R_N; r++) {
        if (ROWS[r].section) content_h += head_h;
        if (r == g_sel) selected_y = content_h;
        content_h += row_h;
    }
    float list_h = fminf(content_h, 750 * k);
    float ph = 120 * k + list_h + 146 * k;
    float x0 = (W - pw) / 2, y0 = fmaxf((H - ph) / 2, 10 * k);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), PANEL);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + 8 * k), YELLOW);
    dl->AddRectFilled(ImVec2(x0, y0 + ph - 8 * k), ImVec2(x0 + pw, y0 + ph), YELLOW);
    float big = 52 * k, fs = 34 * k, small = 27 * k;
    text_at(dl, g_font_big, big, ImVec2(x0 + 48 * k, y0 + 34 * k), YELLOW, "PC SETTINGS");
    float top = y0 + 120 * k;
    float scroll = fminf(content_h - list_h, fmaxf(0, selected_y - (list_h - row_h) * 0.5f));
    float y = top - scroll;
    dl->PushClipRect(ImVec2(x0, top), ImVec2(x0 + pw, top + list_h), true);
    for (int r = 0; r < R_N; r++) {
        if (ROWS[r].section) { text_at(dl, g_font_big, small, ImVec2(x0 + 48 * k, y + 14 * k), GREY, ROWS[r].section); y += head_h; }
        bool sel = r == g_sel;
        if (sel) {
            dl->AddRectFilled(ImVec2(x0 + 24 * k, y), ImVec2(x0 + pw - 24 * k, y + row_h - 6 * k), BAR);
            dl->AddTriangleFilled(ImVec2(x0 + 30 * k, y + 14 * k), ImVec2(x0 + 30 * k, y + row_h - 20 * k), ImVec2(x0 + 46 * k, y + (row_h - 6 * k) / 2), YELLOW);
        }
        ImU32 c = sel ? YELLOW : WHITE;
        text_at(dl, g_font, fs, ImVec2(x0 + 64 * k, y + 8 * k), c, ROWS[r].label);
        if (ROWS[r].choices || ROWS[r].number_max) {
            char v[96];
            if (ROWS[r].number_max) snprintf(v, sizeof v, sel ? "<  %d%%  >" : "%d%%", g_cur[r]);
            else snprintf(v, sizeof v, sel ? "<  %s  >" : "%s", ROWS[r].choices[g_cur[r]].label);
            bool pending = ROWS[r].restart && strcmp(ROWS[r].choices[g_cur[r]].value, g_start_val[r]);
            float vw = text_w(g_font, fs, v), vx = x0 + pw - 64 * k - vw;
            text_at(dl, g_font, fs, ImVec2(vx, y + 8 * k), c, v);
            if (pending) { const char *t = "restart to apply"; text_at(dl, g_font, small, ImVec2(vx - text_w(g_font, small, t) - 24 * k, y + 13 * k), GREY, t); }
        }
        y += row_h;
    }
    dl->PopClipRect();
    // help for the selected row, then the controls
    dl->AddText(g_font, small, ImVec2(x0 + 48 * k, top + list_h + 12 * k), GREY,
                ROWS[g_sel].help, NULL, pw - 96 * k);
    const char *keys = "Up / Down: choose     Left / Right or A: change     B / Esc / F1: close";
    text_at(dl, g_font, small, ImVec2(x0 + pw - 48 * k - text_w(g_font, small, keys), y0 + ph - 54 * k), GREY, keys);
}

static void draw_fps(float H, bool fps, bool frame_time) {
    float k = H / 1080.0f, fs = 30 * k;
    char t[96];
    float avg_ms = g_fps > 0 ? 1000.0f / g_fps : 0;
    if (fps && frame_time) snprintf(t, sizeof t, "%.0f FPS  |  %.1f ms avg  /  %.1f ms max", g_fps, avg_ms, g_worst_ms);
    else if (frame_time) snprintf(t, sizeof t, "%.1f ms avg  /  %.1f ms max", avg_ms, g_worst_ms);
    else snprintf(t, sizeof t, "%.0f FPS", g_fps);
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    float w = text_w(g_font_big, fs, t);
    dl->AddRectFilled(ImVec2(12 * k, 12 * k), ImVec2(28 * k + w, 20 * k + fs), IM_COL32(0, 0, 0, 150));
    text_at(dl, g_font_big, fs, ImVec2(20 * k, 15 * k), g_fps >= 57.5f ? IM_COL32(120, 230, 120, 255) : g_fps >= 45 ? YELLOW : IM_COL32(255, 110, 90, 255), t);
}

// The co-op screen (backend_win32.c coop_screen_*): CO-OP > LOCAL's player slots, as the Switch's controller screen
extern "C" int coop_screen_view(char names[4][64], int *n, int *slots);
static void coop_draw(float W, float H, char names[4][64], int n, int slots) {
    float k = H / 1080.0f;
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 150));
    float pw = fminf(1500 * k, W * 0.96f), ph = 640 * k;
    float x0 = (W - pw) / 2, y0 = (H - ph) / 2;
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + ph), PANEL);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x0 + pw, y0 + 8 * k), YELLOW);
    dl->AddRectFilled(ImVec2(x0, y0 + ph - 8 * k), ImVec2(x0 + pw, y0 + ph), YELLOW);
    float big = 52 * k, fs = 34 * k, small = 27 * k;
    text_at(dl, g_font_big, big, ImVec2(x0 + 48 * k, y0 + 34 * k), YELLOW, "CO-OP: CONTROLLERS");
    const char *sub = "Each player presses A on their controller to join.";
    text_at(dl, g_font, small, ImVec2(x0 + 48 * k, y0 + 104 * k), GREY, sub);
    // the slots: player number, then the controller (or how to join)
    float gap = 24 * k, cw = (pw - 96 * k - 3 * gap) / 4, ch = 250 * k, cy = y0 + 170 * k;
    for (int s = 0; s < 4; s++) {
        float cx = x0 + 48 * k + s * (cw + gap);
        bool usable = s < slots, joined = s < n, next = s == n && usable;
        ImU32 frame = joined ? YELLOW : next ? IM_COL32(255, 205, 0, 120) : IM_COL32(80, 82, 86, 255);
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), joined ? BAR : IM_COL32(30, 32, 38, 255));
        dl->AddRect(ImVec2(cx, cy), ImVec2(cx + cw, cy + ch), frame, 0, 0, joined ? 4 * k : 2 * k);
        char head[16];
        snprintf(head, sizeof head, "PLAYER %d", s + 1);
        float hw = text_w(g_font_big, fs, head);
        text_at(dl, g_font_big, fs, ImVec2(cx + (cw - hw) / 2, cy + 24 * k), usable ? (joined ? YELLOW : WHITE) : GREY, head);
        const char *line = joined ? names[s] : !usable ? "-" : next ? "Press A to join" : "Waiting";
        ImU32 lc = joined ? WHITE : GREY;
        // wrap long controller names inside the card
        ImVec2 sz = g_font->CalcTextSizeA(small, FLT_MAX, cw - 32 * k, line);
        dl->AddText(g_font, small, ImVec2(cx + (cw - fminf(sz.x, cw - 32 * k)) / 2, cy + 120 * k), lc, line, NULL, cw - 32 * k);
        if (joined && s == 0) {
            const char *t = "starts the game";
            text_at(dl, g_font, small * 0.85f, ImVec2(cx + (cw - text_w(g_font, small * 0.85f, t)) / 2, cy + ch - 46 * k), GREY, t);
        }
    }
    const char *l1 = n ? "Player 1: A or + to start     B to go back     Other players: B to leave"
                       : "A to join     B to go back";
    const char *l2 = "Keyboard: X / Space to join, Enter to start, Z or Esc to go back or leave";
    text_at(dl, g_font, small, ImVec2(x0 + 48 * k, y0 + ph - 118 * k), WHITE, l1);
    text_at(dl, g_font, small, ImVec2(x0 + 48 * k, y0 + ph - 72 * k), GREY, l2);
}

// LAS device.c, after the game image is drawn into the window image (inside its dynamic rendering)
extern "C" void menu_render(void *cb, uint32_t w, uint32_t h) {
    uint64_t t = now_ns();
    if (g_last_ns && t > g_last_ns) g_window_worst_ms = fmaxf(g_window_worst_ms, (float)((t - g_last_ns) / 1e6));
    if (!g_fps_t0) g_fps_t0 = t;
    g_fps_frames++;
    if (t - g_fps_t0 >= 500000000ull) {
        g_fps = (float)(g_fps_frames * 1e9 / (double)(t - g_fps_t0));
        g_fps_frames = 0; g_fps_t0 = t;
        g_worst_ms = g_window_worst_ms; g_window_worst_ms = 0;
    }
    bool open = g_open.load(), fps = g_opt_show_fps != 0, frame_time = g_opt_show_frame_time != 0;
    char coop_names[4][64];
    int coop_n = 0, coop_slots = 0;
    bool coop = coop_screen_view(coop_names, &coop_n, &coop_slots) != 0;
    if (!open && !fps && !frame_time && !coop) { g_last_ns = t; return; }
    if (!w || !h || !ensure_context()) return;
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DeltaTime = g_last_ns && t > g_last_ns ? (float)((t - g_last_ns) / 1e9) : 1.0f / 60;
    if (io.DeltaTime <= 0) io.DeltaTime = 1.0f / 60;
    g_last_ns = t;
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (coop) coop_draw((float)w, (float)h, coop_names, coop_n, coop_slots);
    {
        std::lock_guard<std::mutex> l(g_lock);
        if (g_open.load()) draw_menu((float)w, (float)h);
    }
    if (fps || frame_time) draw_fps((float)h, fps, frame_time);
    ImGui::Render();
    ImDrawData *dd = ImGui::GetDrawData();
    if (!dd || !dd->TotalVtxCount) return;
    void *cmd = vk_overlay_begin(cb);
    ImGui_ImplVulkan_RenderDrawData(dd, (VkCommandBuffer)cmd);
    vk_overlay_end(cb, cmd);
}
