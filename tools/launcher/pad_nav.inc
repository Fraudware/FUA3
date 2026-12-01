/* ---- controller navigation for every launcher window (pop-ups and message boxes included)
   Read through SDL3.dll (shipped next to the launcher, as the game uses it: Xbox, PlayStation, Switch Pro and others),
   else XInput (Xbox pads). Polled on timer 7 while one of the launcher's own windows is in front:
     D-pad / left stick: moves to the nearest control in that direction (held: repeats)
     Left / Right on a drop-down list: the previous / next choice
     A (bottom button): presses the selected button, ticks a box, or steps a drop-down list on
     B (right button): closes the window in front (never the main window)
     Start: PLAY GAME on the main window
   Positional: A is the bottom face button and B the right one on every pad, as the launcher's prompts say.
   The selected control gets the focus, and Windows' focus marks are switched on for the window (pad_show_focus). */
#include <math.h>
#include <stdarg.h>
static void pad_log(const char* fmt, ...);
typedef struct SDLPadL SDLPadL;
static struct {
    int (*Init)(unsigned); int (*SetHint)(const char*, const char*); void (*Update)(void); unsigned* (*List)(int*);
    SDLPadL* (*Open)(unsigned); int (*Connected)(SDLPadL*); void (*Close)(SDLPadL*); int (*Button)(SDLPadL*, int);
    short (*Axis)(SDLPadL*, int); void (*Free)(void*); unsigned (*ID)(SDLPadL*);
} lsdl;
static SDLPadL* g_lpads[8];
static unsigned g_lpad_scan;
typedef struct { WORD b; BYTE lt, rt; SHORT lx, ly, rx, ry; } LXGP;
typedef struct { DWORD packet; LXGP pad; } LXST;
static DWORD (WINAPI* lxget)(DWORD, LXST*);
static int g_pad_ready;

static void pad_init(void) {
    char p[MAX_PATH * 2]; snprintf(p, sizeof p, "%sSDL3.dll", g_dir);
    HMODULE h = LoadLibraryA(p);
    if (h) {
        void** f[] = {(void**)&lsdl.Init, (void**)&lsdl.SetHint, (void**)&lsdl.Update, (void**)&lsdl.List, (void**)&lsdl.Open,
                      (void**)&lsdl.Connected, (void**)&lsdl.Close, (void**)&lsdl.Button, (void**)&lsdl.Axis, (void**)&lsdl.Free,
                      (void**)&lsdl.ID};
        const char* n[] = {"SDL_Init", "SDL_SetHint", "SDL_UpdateGamepads", "SDL_GetGamepads", "SDL_OpenGamepad", "SDL_GamepadConnected",
                           "SDL_CloseGamepad", "SDL_GetGamepadButton", "SDL_GetGamepadAxis", "SDL_free", "SDL_GetGamepadID"};
        int ok = 1;
        for (int i = 0; i < 11 && ok; i++) if (!(*f[i] = (void*)GetProcAddress(h, n[i]))) ok = 0;
        if (ok) {
            lsdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
            if (!(lsdl.Init(0x2000 /* SDL_INIT_GAMEPAD */) & 0xFF)) ok = 0;   /* (SDL3's bool: the low byte) */
        }
        if (!ok) memset(&lsdl, 0, sizeof lsdl);
    }
    if (!lsdl.Init) {
        HMODULE x = LoadLibraryA("xinput1_4.dll"); if (!x) x = LoadLibraryA("xinput9_1_0.dll");
        if (x) lxget = (DWORD (WINAPI*)(DWORD, LXST*))(void*)GetProcAddress(x, "XInputGetState");
    }
    g_pad_ready = lsdl.Init || lxget;
    pad_log("controllers through %s", lsdl.Init ? "SDL3" : lxget ? "XInput" : "nothing (no SDL3.dll, no XInput)");
}

static int g_pad_lx, g_pad_ly;   /* (the last pad's left stick, for the log) */
enum { PB_A = 1, PB_B = 2, PB_START = 4, PB_UP = 8, PB_DOWN = 16, PB_LEFT = 32, PB_RIGHT = 64 };
/* every connected pad's buttons together (any pad can drive the launcher) */
static unsigned pad_read(void) {
    unsigned b = 0;
    if (lsdl.Init) {
        lsdl.Update();
        for (int i = 0; i < 8; i++) if (g_lpads[i] && !(lsdl.Connected(g_lpads[i]) & 0xFF)) { lsdl.Close(g_lpads[i]); g_lpads[i] = NULL; }
        if (GetTickCount() - g_lpad_scan > 1000) {
            g_lpad_scan = GetTickCount();
            int cnt = 0; unsigned* ids = lsdl.List(&cnt);
            for (int i = 0; ids && i < cnt; i++) {
                int known = 0, slot = -1;
                for (int s = 0; s < 8; s++) { if (g_lpads[s] && lsdl.ID(g_lpads[s]) == ids[i]) known = 1; if (!g_lpads[s] && slot < 0) slot = s; }
                if (!known && slot >= 0) g_lpads[slot] = lsdl.Open(ids[i]);
            }
            if (ids) lsdl.Free(ids);
        }
        for (int i = 0; i < 8; i++) {
            SDLPadL* g = g_lpads[i]; if (!g) continue;
            g_pad_lx = lsdl.Axis(g, 0); g_pad_ly = lsdl.Axis(g, 1);
            /* SDL3 buttons: 0 south, 1 east, 6 start, 11-14 d-pad up / down / left / right; axes 0, 1: left stick */
            if (lsdl.Button(g, 0) & 0xFF) b |= PB_A;
            if (lsdl.Button(g, 1) & 0xFF) b |= PB_B;
            if (lsdl.Button(g, 6) & 0xFF) b |= PB_START;
            if ((lsdl.Button(g, 11) & 0xFF) || lsdl.Axis(g, 1) < -20000) b |= PB_UP;
            if ((lsdl.Button(g, 12) & 0xFF) || lsdl.Axis(g, 1) > 20000) b |= PB_DOWN;
            if ((lsdl.Button(g, 13) & 0xFF) || lsdl.Axis(g, 0) < -20000) b |= PB_LEFT;
            if ((lsdl.Button(g, 14) & 0xFF) || lsdl.Axis(g, 0) > 20000) b |= PB_RIGHT;
        }
    } else if (lxget) {
        for (DWORD i = 0; i < 4; i++) {
            LXST s; if (lxget(i, &s)) continue;
            WORD w = s.pad.b;
            if (w & 0x1000) b |= PB_A;
            if (w & 0x2000) b |= PB_B;
            if (w & 0x0010) b |= PB_START;
            if ((w & 0x0001) || s.pad.ly > 20000) b |= PB_UP;
            if ((w & 0x0002) || s.pad.ly < -20000) b |= PB_DOWN;
            if ((w & 0x0004) || s.pad.lx < -20000) b |= PB_LEFT;
            if ((w & 0x0008) || s.pad.lx > 20000) b |= PB_RIGHT;
        }
    }
    return b;
}

static int pad_class_is(HWND h, const char* cls) { char c[32] = ""; GetClassNameA(h, c, sizeof c); return !_stricmp(c, cls); }
/* launcher_pad.log (this folder, new each start, at most 3000 lines): every controller event and where the selection
   went - for "the input feels off" reports */
static void pad_log(const char* fmt, ...) {
    static FILE* f; static int lines, opened;
    if (!opened) { opened = 1; char p[MAX_PATH * 2]; snprintf(p, sizeof p, "%slauncher_pad.log", g_dir); f = fopen(p, "w"); }
    if (!f || lines >= 3000) return;
    lines++;
    fprintf(f, "%8lu ", (unsigned long)GetTickCount());
    va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
    fputc('\n', f); fflush(f);
}
static const char* pad_name(HWND h, char* buf, size_t n) {
    if (!h) { snprintf(buf, n, "(none)"); return buf; }
    char cls[32] = "", txt[48] = ""; GetClassNameA(h, cls, sizeof cls); GetWindowTextA(h, txt, sizeof txt);
    RECT r; GetWindowRect(h, &r);
    snprintf(buf, n, "%s '%s' id %d at %ld,%ld %ldx%ld", cls, txt, GetDlgCtrlID(h), r.left, r.top, r.right - r.left, r.bottom - r.top);
    return buf;
}
/* a control the pad can select: a visible, enabled button (not a group box), drop-down list, edit box or list */
static int pad_navigable(HWND c) {
    if (!IsWindowVisible(c) || !IsWindowEnabled(c)) return 0;
    if (pad_class_is(c, "Button")) return (GetWindowLongA(c, GWL_STYLE) & 0xF) != BS_GROUPBOX;
    return pad_class_is(c, "ComboBox") || pad_class_is(c, "Edit") || pad_class_is(c, "ListBox") || pad_class_is(c, "SysListView32");
}
/* The next control in a direction: first among those in line with the selected one (left / right: overlapping it
   vertically - the same row; up / down: overlapping it horizontally), the nearest; left / right stop at the end of
   the row (the owner's report: they jumped to the row below); up / down, with nothing in line, take the nearest one
   diagonally. */
typedef struct { HWND from, best, first, best_line; int dx, dy; long cx, cy; RECT fr; double score, score_line; } PadPick;
static BOOL CALLBACK pad_pick_cb(HWND c, LPARAM lp) {
    PadPick* p = (PadPick*)lp;
    if (c == p->from || !pad_navigable(c)) return TRUE;
    HWND par = GetParent(c);
    if (par && pad_class_is(par, "ComboBox")) return TRUE;   /* (a drop-down list's own edit part) */
    if (!p->first) p->first = c;
    if (!p->dx && !p->dy) return TRUE;
    RECT r; GetWindowRect(c, &r);
    long x = (r.left + r.right) / 2 - p->cx, y = (r.top + r.bottom) / 2 - p->cy;
    double along = (double)x * p->dx + (double)y * p->dy, across = fabs((double)x * p->dy - (double)y * p->dx);
    if (along <= 4) return TRUE;   /* (not in that direction) */
    long ov = p->dx ? (r.bottom < p->fr.bottom ? r.bottom : p->fr.bottom) - (r.top > p->fr.top ? r.top : p->fr.top)
                    : (r.right < p->fr.right ? r.right : p->fr.right) - (r.left > p->fr.left ? r.left : p->fr.left);
    if (ov > 0) {   /* in line: the nearest, then the most centred */
        double s = along + 0.25 * across;
        if (!p->best_line || s < p->score_line) { p->best_line = c; p->score_line = s; }
    }
    double score = along + 2.5 * across;
    if (!p->best || score < p->score) { p->best = c; p->score = score; }
    return TRUE;
}
static void pad_show_focus(HWND top) { SendMessageA(top, WM_CHANGEUISTATE, MAKEWPARAM(UIS_CLEAR, UISF_HIDEFOCUS | UISF_HIDEACCEL), 0); }
static void pad_select(HWND top, HWND c) {
    pad_show_focus(top);
    SetFocus(c);
    InvalidateRect(c, NULL, FALSE);
}
static void pad_move(HWND top, int dx, int dy) {
    HWND f = GetFocus();
    if (f && !IsChild(top, f)) f = NULL;
    if (f && GetParent(f) && pad_class_is(GetParent(f), "ComboBox")) f = GetParent(f);
    if (f && pad_class_is(f, "ComboBox") && dx && !dy) {   /* left / right on a drop-down list: its previous / next choice */
        int n = (int)SendMessageA(f, CB_GETCOUNT, 0, 0), i = (int)SendMessageA(f, CB_GETCURSEL, 0, 0) + dx;
        if (n > 0 && i >= 0 && i < n) {
            SendMessageA(f, CB_SETCURSEL, i, 0);
            SendMessageA(GetParent(f), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(f), CBN_SELCHANGE), (LPARAM)f);
        }
        pad_log("list %+d: id %d now choice %d of %d", dx, GetDlgCtrlID(f), (int)SendMessageA(f, CB_GETCURSEL, 0, 0), n);
        return;
    }
    PadPick p; memset(&p, 0, sizeof p);
    p.from = f; p.dx = dx; p.dy = dy;
    if (f) { GetWindowRect(f, &p.fr); p.cx = (p.fr.left + p.fr.right) / 2; p.cy = (p.fr.top + p.fr.bottom) / 2; }
    else p.dx = p.dy = 0;   /* nothing selected yet: the first control */
    EnumChildWindows(top, pad_pick_cb, (LPARAM)&p);
    HWND to = !f ? p.first : p.best_line ? p.best_line : (dy ? p.best : NULL);
    { char a[160], b2[160]; pad_log("move %+d,%+d: %s -> %s", dx, dy, pad_name(f, a, sizeof a), to ? pad_name(to, b2, sizeof b2) : "(stays: nothing that way)"); }
    if (to) pad_select(top, to);
}
static void pad_press(HWND top) {
    HWND f = GetFocus();
    if (f && !IsChild(top, f)) f = NULL;
    if (f && GetParent(f) && pad_class_is(GetParent(f), "ComboBox")) f = GetParent(f);
    if (!f) { pad_move(top, 0, 0); return; }   /* (first press: select something first) */
    { char a[160]; pad_log("A on %s", pad_name(f, a, sizeof a)); }
    if (pad_class_is(f, "Button")) { SendMessageA(f, BM_CLICK, 0, 0); return; }
    if (pad_class_is(f, "ComboBox")) {   /* A on a drop-down list: the next choice, round to the first */
        int n = (int)SendMessageA(f, CB_GETCOUNT, 0, 0), i = (int)SendMessageA(f, CB_GETCURSEL, 0, 0) + 1;
        if (n > 0) {
            SendMessageA(f, CB_SETCURSEL, i >= n ? 0 : i, 0);
            SendMessageA(GetParent(f), WM_COMMAND, MAKEWPARAM(GetDlgCtrlID(f), CBN_SELCHANGE), (LPARAM)f);
        }
    }
}
static void pad_back(HWND top) {
    { char a[160]; pad_log("B in %s", pad_name(top, a, sizeof a)); }
    if (top == g_wnd) return;   /* (never closes the launcher itself) */
    if (pad_class_is(top, "#32770")) SendMessageA(top, WM_COMMAND, IDCANCEL, 0);   /* message boxes and dialogs: Cancel / Esc */
    else SendMessageA(top, WM_CLOSE, 0, 0);
}

/* timer 7, every 16 ms */
static void pad_tick(void) {
    static unsigned prev; static DWORD rep_at;
    if (!g_pad_ready) return;
    unsigned b = pad_read();
    HWND top = GetForegroundWindow();
    DWORD pid = 0;
    if (top) GetWindowThreadProcessId(top, &pid);
    if (!top || pid != GetCurrentProcessId()) { prev = b; return; }   /* (another program is in front) */
    unsigned pressed = b & ~prev, dirs = b & (PB_UP | PB_DOWN | PB_LEFT | PB_RIGHT);
    if (b != prev) pad_log("buttons %02x (was %02x) stick %d,%d", b, prev, g_pad_lx, g_pad_ly);
    DWORD now = GetTickCount();
    int step = 0;
    if (pressed & dirs) { step = 1; rep_at = now + 380; }
    else if (dirs && (int)(now - rep_at) >= 0) { step = 1; rep_at = now + 120; }
    if (step) {
        unsigned d = (pressed & dirs) ? (pressed & dirs) : dirs;
        int dx = (d & PB_RIGHT) ? 1 : (d & PB_LEFT) ? -1 : 0, dy = (d & PB_DOWN) ? 1 : (d & PB_UP) ? -1 : 0;
        if (dy) dx = 0;   /* (one axis at a time) */
        pad_move(top, dx, dy);
    }
    if (pressed & PB_A) pad_press(top);
    else if (pressed & PB_B) pad_back(top);
    else if ((pressed & PB_START) && top == g_wnd && g_play && IsWindowEnabled(g_play)) { pad_select(top, g_play); SendMessageA(g_play, BM_CLICK, 0, 0); }
    prev = b;
}
