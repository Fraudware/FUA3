/* FUA3 (Fraudware's Ultimate Alliance 3) launcher: the PC settings the game's own menus don't have, and Play.
   Settings live in the game's own FUA3.ini, so the file stays the one source of truth. It sits next to
   the game's exe. Only settings checked against the current renderer are offered here. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The game finds its files by its own exe name: FUA3.exe -> FUA3.ini, FUA3_code.dll, FUA3_data (saves inside). */
#define GAME_NAME "FUA3"
#define INI_NAME GAME_NAME ".ini"
#define DATA_NAME GAME_NAME "_data"
#define CODE_NAME GAME_NAME "_code.dll"
#define GAME_CLASS "SwitchRecompWnd"
#define GAME_EXE GAME_NAME ".exe"
#define PRODUCT_NAME "Fraudware's Ultimate Alliance 3"
/* installs from before the rename (MUA3.exe, MUA3.ini, MUA3_code.dll, MUA3_data, Beta Support): renamed once at
   start, so settings, the built game code and saves carry over. Never overwrites a file that already has the new name. */
static void migrate_old_names(const char* dir) {
    static const char* const pairs[][2] = {{"MUA3.ini", INI_NAME}, {"MUA3_code.dll", CODE_NAME}, {"MUA3_data", DATA_NAME},
                                           {"MUA3.hints", GAME_NAME ".hints"}, {"Beta Support", "Support"},
                                           {"tools\\setup_beta.py", "tools\\setup_game.py"}, {NULL, NULL}};
    char from[MAX_PATH * 2], to[MAX_PATH * 2];
    for (int i = 0; pairs[i][0]; i++) {
        snprintf(from, sizeof from, "%s%s", dir, pairs[i][0]); snprintf(to, sizeof to, "%s%s", dir, pairs[i][1]);
        if (GetFileAttributesA(from) != INVALID_FILE_ATTRIBUTES && GetFileAttributesA(to) == INVALID_FILE_ATTRIBUTES) MoveFileA(from, to);
    }
    /* the old game exe, once the new one is there (MUA3.exe would look for the old file names) */
    snprintf(from, sizeof from, "%sMUA3.exe", dir); snprintf(to, sizeof to, "%s%s", dir, GAME_EXE);
    if (GetFileAttributesA(to) != INVALID_FILE_ATTRIBUTES && GetFileAttributesA(from) != INVALID_FILE_ATTRIBUTES) {
        snprintf(to, sizeof to, "%sMUA3.exe.old", dir); MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING); }
}
#define ID_PROFILE 310
#define ID_MODS 311
static HWND g_profile;
enum { ID_MODE = 100, ID_SIZE, ID_VSYNC, ID_MOVIE, ID_LANG, ID_GAMERES, ID_MODEL, ID_COLOUR, ID_PLAY, ID_SAVE, ID_CLOSE, ID_SUPPORT, ID_SETTINGS, ID_MAIN_IMPORT, ID_STONE_BASE=200, ID_STONE_UPDATE, ID_STONE_PASS, ID_STONE_KEYS };

typedef struct { const char* label; const char* value; } Choice;
static const Choice MODES[] = {{"Fullscreen", "1"}, {"Windowed", "0"}, {0, 0}};
static const char* ini_get(const char* k, const char* def);
static const Choice VSYNCS[] = {{"On", "on"}, {"Fast / low latency", "fast"}, {"Off (may tear)", "off"}, {0, 0}};
static const Choice MOVIES[] = {{"Smooth / 60 FPS", "1"}, {"Original / 30 FPS", "0"}, {0, 0}};
/* render_height: the size the game draws at (0 = match the screen, up to 4K); the game itself always runs in TV mode */
/* One RESOLUTION row: a size sets both the window size (windowed) and the size the game draws at (render_height);
   "auto" draws at the screen's size in fullscreen, or the window's, and leaves window_size as it is */
static const Choice GAMERES[] = {{"Match screen (up to 4K)", "auto"}, {"3840 x 2160 (4K)", "3840x2160"}, {"2560 x 1440", "2560x1440"},
                                 {"1920 x 1080", "1920x1080"}, {"1600 x 900 (faster)", "1600x900"}, {"1280 x 720 (fastest)", "1280x720"}, {0, 0}};
static const char* gameres_current(void) {   /* the row's value from render_height (0 = auto) */
    static char v[24]; int h = atoi(ini_get("render_height", "0"));
    if (h <= 0) return "auto";
    snprintf(v, sizeof v, "%dx%d", h * 16 / 9, h); return v;
}
static const Choice LANGS[] = {{"English", "1"}, {"French", "2"}, {"German", "3"}, {"Italian", "4"}, {"Spanish", "5"}, {"Japanese", "0"}, {"Korean", "7"}, {"Chinese (Traditional)", "11"}, {"Chinese (Simplified)", "6"}, {0, 0}};

static char g_dir[MAX_PATH], g_ini[MAX_PATH + 32];
static HWND g_wnd, g_status, g_play, g_save;
static HFONT g_font, g_head;
static HFONT g_title_font, g_play_font, g_small_font;
static HWND g_settings, g_choices[6];
static HWND g_main_window;
static int g_scale_milli=1000;
static HFONT g_main_font;
static int ui_px(int value) { return MulDiv(value,g_scale_milli,1000); }
static int g_detect[4];
static char g_detect_text[4][24];
static HBRUSH g_bg;
static HBITMAP g_art;
static int g_wait;
static HANDLE g_prep;            /* MUA3.exe --prepare-shaders, running before the game (launch) */
static int g_prepared, g_prep_ticks;  /* preparation finished for the current Play request; its timer ticks */
static HANDLE g_game;

/* ---------------------------------------------------------------- the settings file */
#define MAX_LINES 2000
static char* g_lines[MAX_LINES];
static int g_nlines;

static void ini_read(void) {
    for (int i = 0; i < g_nlines; i++) free(g_lines[i]);
    g_nlines = 0;
    FILE* f = fopen(g_ini, "r");
    if (!f) return;
    char b[2048];
    while (fgets(b, sizeof b, f) && g_nlines < MAX_LINES) {
        b[strcspn(b, "\r\n")] = 0;
        g_lines[g_nlines++] = _strdup(b);
    }
    fclose(f);
}
static int ini_find(const char* k) {
    size_t n = strlen(k);
    for (int i = 0; i < g_nlines; i++)
        if (!strncmp(g_lines[i], k, n) && g_lines[i][n] == '=') return i;
    return -1;
}
static const char* ini_get(const char* k, const char* def) {
    int i = ini_find(k);
    return i < 0 ? def : g_lines[i] + strlen(k) + 1;
}
static void ini_set(const char* k, const char* v) {
    char b[2048];
    snprintf(b, sizeof b, "%s=%s", k, v);
    int i = ini_find(k);
    if (i >= 0) { free(g_lines[i]); g_lines[i] = _strdup(b); }
    else if (g_nlines < MAX_LINES) g_lines[g_nlines++] = _strdup(b);
}
static int ini_write(void) {
    char tmp[MAX_PATH + 40];
    snprintf(tmp, sizeof tmp, "%s.tmp", g_ini);
    FILE* f = fopen(tmp, "w");
    if (!f) return 0;
    for (int i = 0; i < g_nlines; i++) fprintf(f, "%s\n", g_lines[i]);
    if (fclose(f)) return 0;
    return MoveFileExA(tmp, g_ini, MOVEFILE_REPLACE_EXISTING) != 0;
}

/* ---------------------------------------------------------------- controls */
/* (unchanged text: no SetWindowText - each one erases and redraws the control, a visible flicker on the 3 s refresh) */
static void set_text(HWND h, const char* s) {
    char cur[1024]; if (!h) return;
    GetWindowTextA(h, cur, sizeof cur);
    if (strcmp(cur, s)) SetWindowTextA(h, s);
}
static void status(const char* s) { set_text(g_status, s); }
/* 1 under Wine / Proton (Steam Deck, Linux): ntdll has wine_get_version */
static int on_wine(void) {
    static int w = -1;
    if (w < 0) { HMODULE nt = GetModuleHandleA("ntdll.dll"); w = nt && GetProcAddress(nt, "wine_get_version") != NULL; }
    return w;
}
static HWND make(const char* cls, const char* text, DWORD style, int x, int y, int w, int h, int id) {
    int main=g_wnd==g_main_window;
    x=ui_px(x);y=ui_px(y);w=ui_px(w);h=ui_px(h);   /* pop-ups scale too (popup_fit scales their size) */
    HWND c = CreateWindowA(cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_wnd, (HMENU)(INT_PTR)id, GetModuleHandle(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)(main?g_main_font:g_font), TRUE);
    return c;
}
static void row(const char* label, int id, const Choice* ch, const char* cur, int y) {
    make("STATIC", label, SS_LEFT, 24, y+5, 142, 20, 0);
    HWND c = make("COMBOBOX", "", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 176, y, 260, 240, id);
    g_choices[id-ID_MODE]=c;
    int pick = 0;
    for (int i = 0; ch[i].label; i++) {
        SendMessageA(c, CB_ADDSTRING, 0, (LPARAM)ch[i].label);
        if (!strcmp(ch[i].value, cur)) pick = i;
    }
    SendMessageA(c, CB_SETCURSEL, pick, 0);
    SendMessageA(c, CB_SETDROPPEDWIDTH, ui_px(230), 0);
}
static const char* chosen(int id, const Choice* ch) {
    int i = (int)SendMessageA(g_choices[id-ID_MODE], CB_GETCURSEL, 0, 0);
    return ch[i < 0 ? 0 : i].value;
}
static int game_running(void) { return FindWindowA(GAME_CLASS, NULL) != NULL; }

/* ---------------------------------------------------------------- pop-up windows (settings, setup, progress)
   Sized from their content (cw x ch, client pixels), so a larger title bar on scaled displays never cuts the
   bottom rows off; centred on the launcher and kept inside the screen's work area. When the screen is still too
   short, the window gets a scroll bar and the mouse wheel scrolls it. */
static void popup_fit(HWND h, int cw, int ch) {
    cw = ui_px(cw); ch = ui_px(ch);
    DWORD style = (DWORD)GetWindowLongA(h, GWL_STYLE), ex = (DWORD)GetWindowLongA(h, GWL_EXSTYLE);
    if (style & WS_VSCROLL) {   /* opened again: back to the top, then measure afresh */
        SCROLLINFO old; memset(&old, 0, sizeof old); old.cbSize = sizeof old; old.fMask = SIF_POS; GetScrollInfo(h, SB_VERT, &old);
        if (old.nPos) ScrollWindowEx(h, 0, old.nPos, NULL, NULL, NULL, NULL, SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
        style &= ~WS_VSCROLL; SetWindowLongA(h, GWL_STYLE, (LONG)style);
        ShowScrollBar(h, SB_VERT, FALSE);
    }
    MONITORINFO mi; memset(&mi, 0, sizeof mi); mi.cbSize = sizeof mi; GetMonitorInfoA(MonitorFromWindow(g_main_window ? g_main_window : h, MONITOR_DEFAULTTONEAREST), &mi);
    RECT wa = mi.rcWork, r = {0, 0, cw, ch};
    AdjustWindowRectEx(&r, style, FALSE, ex);
    int ww = r.right - r.left, wh = r.bottom - r.top, maxw = wa.right - wa.left, maxh = wa.bottom - wa.top;
    int scroll = wh > maxh;
    if (scroll) {
        style |= WS_VSCROLL; SetWindowLongA(h, GWL_STYLE, (LONG)style);
        ww += GetSystemMetrics(SM_CXVSCROLL); wh = maxh;
    }
    if (ww > maxw) ww = maxw;
    RECT o; GetWindowRect(g_main_window ? g_main_window : h, &o);
    int x = o.left + (o.right - o.left - ww) / 2, y = o.top + (o.bottom - o.top - wh) / 2;
    if (x + ww > wa.right) x = wa.right - ww;
    if (y + wh > wa.bottom) y = wa.bottom - wh;
    if (x < wa.left) x = wa.left;
    if (y < wa.top) y = wa.top;
    SetWindowPos(h, NULL, x, y, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (scroll) {
        RECT c; GetClientRect(h, &c);
        SCROLLINFO si = {sizeof si, SIF_RANGE | SIF_PAGE | SIF_POS, 0, ch - 1, (UINT)(c.bottom - c.top), 0, 0};
        SetScrollInfo(h, SB_VERT, &si, TRUE);
    }
}
/* scroll-bar and mouse-wheel handling for popup_fit windows; 1 = handled */
static int popup_scroll(HWND h, UINT m, WPARAM w) {
    if ((m != WM_VSCROLL && m != WM_MOUSEWHEEL) || !(GetWindowLongA(h, GWL_STYLE) & WS_VSCROLL)) return 0;
    SCROLLINFO si; memset(&si, 0, sizeof si); si.cbSize = sizeof si; si.fMask = SIF_ALL; GetScrollInfo(h, SB_VERT, &si);
    int pos = si.nPos, line = ui_px(40), maxpos = si.nMax - (int)si.nPage + 1;
    if (m == WM_MOUSEWHEEL) pos -= MulDiv(GET_WHEEL_DELTA_WPARAM(w), line, WHEEL_DELTA);
    else switch (LOWORD(w)) {
        case SB_LINEUP: pos -= line; break;           case SB_LINEDOWN: pos += line; break;
        case SB_PAGEUP: pos -= (int)si.nPage; break;  case SB_PAGEDOWN: pos += (int)si.nPage; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_TOP: pos = 0; break;                  case SB_BOTTOM: pos = maxpos; break;
    }
    if (pos > maxpos) pos = maxpos;
    if (pos < 0) pos = 0;
    if (pos != si.nPos) {
        ScrollWindowEx(h, 0, si.nPos - pos, NULL, NULL, NULL, NULL, SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
        si.fMask = SIF_POS; si.nPos = pos; SetScrollInfo(h, SB_VERT, &si, TRUE);
    }
    return 1;
}

static void busy(int on) { EnableWindow(g_play, !on); EnableWindow(GetDlgItem(g_wnd,ID_MODS),!on); EnableWindow(GetDlgItem(g_wnd,312 /* ID_ONLINE */),!on); EnableWindow(g_save, !on); EnableWindow(GetDlgItem(g_wnd,ID_SETTINGS),!on); EnableWindow(GetDlgItem(g_wnd,ID_MAIN_IMPORT),!on); }
#include "setup.inc"

static void launch(void) {
    if (g_game && WaitForSingleObject(g_game, 0) == WAIT_TIMEOUT) { status("The game is already starting. Please wait."); return; }
    if (g_game) { CloseHandle(g_game); g_game = NULL; }
    if (game_running()) { status("The game is already open."); busy(0); return; }
    /* The game directly, with what the Play scripts set. A hidden script gave no way to see why a start failed. */
    static const char* const needed[] = {GAME_EXE, CODE_NAME, INI_NAME, "xlate\\ac_xlate.dll", "libshaderc_shared.dll", "vulkan-1.dll", "SDL3.dll", DATA_NAME "\\romfs", "runtime\\dotnet\\dotnet.exe", NULL};
    char p[MAX_PATH * 2], msg[MAX_PATH * 2 + 64];
    for (int i = 0; needed[i]; i++) {
        snprintf(p, sizeof p, "%s%s", g_dir, needed[i]);
        if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) {
            /* a program or DLL that was in the ZIP: usually antivirus took it (a false positive), or only part of the ZIP was
               extracted. The game files and code module come from Game Setup instead. (The shader translator now runs
               through the Microsoft-signed runtime\dotnet\dotnet.exe; its unsigned ac_xlate.exe stub, which antivirus
               removed, is no longer needed.) */
            size_t nl = strlen(needed[i]);
            int shipped = i >= 3 && i != 7 && nl > 4 && (!_stricmp(needed[i] + nl - 4, ".exe") || !_stricmp(needed[i] + nl - 4, ".dll"));
            snprintf(msg, sizeof msg, "Missing: %s", needed[i]);
            status(msg); busy(0);
            if (shipped) {
                char box[MAX_PATH * 2 + 400];
                snprintf(box, sizeof box, "%s is missing from the FUA3 folder.\n\nIt came in the ZIP, so your antivirus most likely "
                         "removed it (a false positive). Restore it from the quarantine (Windows Security > Virus & threat "
                         "protection > Protection history), or allow the FUA3 folder and extract the whole ZIP again.", needed[i]);
                MessageBoxA(g_main_window, box, "FUA3 - a file is missing", MB_OK | MB_ICONWARNING);
            }
            return;
        }
    }
    snprintf(p, sizeof p, "%sruntime\\dotnet", g_dir);
    SetEnvironmentVariableA("DOTNET_ROOT", p);
    SetEnvironmentVariableA("DOTNET_ROOT_X64", p);
    { char* path = malloc(32768 + MAX_PATH); char old[32768] = "";
      GetEnvironmentVariableA("PATH", old, sizeof old);
      snprintf(path, 32768 + MAX_PATH, "%s;%s", g_dir, old);
      SetEnvironmentVariableA("PATH", path); free(path); }
    if (!on_wine()) SetEnvironmentVariableA("VK_LOADER_LAYERS_DISABLE", "~implicit~");   /* (Proton: Steam's own layers stay) */
    SetEnvironmentVariableA("FUA3_LAUNCHER", "1");   /* (the game: shaders were just prepared here, no second check) */
    /* New shaders build in parallel on worker threads; a draw waits for its own
       shader (the waiting thread builds it at once if it is still queued), so
       one-shot effects such as the pause backdrop keep their first draw without
       the old one-at-a-time stalls of LARECOMP_SYNC_SHADERS. */
    SetEnvironmentVariableA("LARECOMP_SYNC_SHADERS", NULL);
    SetEnvironmentVariableA("LARECOMP_VK_RECORDER_WAIT_PIPES", "1");
    /* A shader still building may hold a draw up to 4 ms per frame; past that the draw is left out
       for a frame or two while it finishes, instead of the game stopping dead (up to 1.5 s seen). */
    SetEnvironmentVariableA("LARECOMP_BUILD_WAIT_MS", "4");
    /* The game's frame fence waited two frames late: the CPU keeps going through a slow GPU frame in big fights. */
    SetEnvironmentVariableA("LARECOMP_GPU_OVERLAP_DEPTH", "2");
    SetEnvironmentVariableA("SWR_MUA3_FPS60", "1");
    SetEnvironmentVariableA("SWR_MUA3_LOCAL_EVENTS", "1");
    SetEnvironmentVariableA("SWR_WW", "1");
    SetEnvironmentVariableA("SWR_VIDEO_RELEASE_CORE", "1");
    SetEnvironmentVariableA("SWR_VIDEO_FIFO", "1");
    SetEnvironmentVariableA("SWR_MOVIE_FLOW", strcmp(ini_get("launcher_movie_smoothing", "1"), "0") ? "1" : "0");
    static const char* const cleared[] = {"SWR_MOVIE_FLOW_SHOT", "SWR_MOVIE_TIMING", "LARECOMP_VK_PROF", "SWR_VIDEO_TRACE", "SWR_TEST_AOC_ID", "SWR_TEST_VPADS", "SWR_TEST_VPAD_SCRIPT", "SWR_PAD_TRACE", "SWR_TEST_NODEC", "SWR_TEST_NOVIC", "SWR_TEST_SKIP_MUA3_INTRO", "SWR_LAS_NO_RYU", "SWR_LAS_BIG_CS", "SWR_LAS_CPU_GS", "LARECOMP_EXIT_AFTER_SHOT", "LARECOMP_RQ_STALL_AT", "LARECOMP_SHOT_AT", "LARECOMP_SCREENSHOT_EVERY", "LARECOMP_VK_PRESENT", NULL};
    for (int i = 0; cleared[i]; i++) SetEnvironmentVariableA(cleared[i], NULL);
    /* launcher_profile=1 in the game's ini: full performance logging in las.log for every session (the renderer's
       per-stage times, a breakdown of every freeze over 100 ms, and GPU pass timings when play stays slow). */
    if (!strcmp(ini_get("launcher_profile", "0"), "1")) {
        SetEnvironmentVariableA("LARECOMP_VK_PROF", "1");
        SetEnvironmentVariableA("LARECOMP_LOG_HITCH_MS", "100");
        SetEnvironmentVariableA("SWR_LAS_GPUPROF_HITCH", "18.2");
        SetEnvironmentVariableA("SWR_LAS_GPUPROF_SLOW", "30");
        SetEnvironmentVariableA("SWR_LAS_GPUPROF_MAX", "20");
        SetEnvironmentVariableA("SWR_LAS_GPUPROF_EVERY", "600");   /* and an ordinary frame every 10 s: where normal play goes */
        SetEnvironmentVariableA("SWR_LAS_SAMPLE", "19");        /* CPU samples of slow frames: las_samples.txt */
        SetEnvironmentVariableA("SWR_LAS_SAMPLE_DUMPS", "200");
    }
    char cmd[MAX_PATH * 2];
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    /* "Preparing shaders" (as Astral Chain's installer step): before the game starts, the game exe builds every
       recorded shader and pipeline into its caches on every core, and again after an update or a GPU driver change
       (--if-needed: about a second when nothing changed). Progress: cache\prepare.progress; log: prepare.log. */
    if (!g_prepared) {
        snprintf(cmd, sizeof cmd, "\"%s%s\" --prepare-shaders --if-needed", g_dir, GAME_EXE);
        snprintf(p, sizeof p, "%scache\\prepare.progress", g_dir);
        DeleteFileA(p);
        if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi)) {
            CloseHandle(pi.hThread);
            g_prep = pi.hProcess;
            g_prep_ticks = 0;
            status("Checking shaders...");
            busy(1);
            SetTimer(g_wnd, 4, 250, NULL);
            return;
        }
        g_prepared = 1;  /* (could not start it: the game prepares in the background as before) */
    }
    snprintf(cmd, sizeof cmd, "\"%s%s\"", g_dir, GAME_EXE);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, g_dir, &si, &pi)) {
        snprintf(msg, sizeof msg, "Could not start the game (Windows error %lu).", GetLastError());
        status(msg); busy(0); return;
    }
    CloseHandle(pi.hThread);
    g_game = pi.hProcess;
    /* stay until the game's window exists, so a start that fails can say so */
    status("Starting the game...");
    busy(1);
    g_wait = 0;
    SetTimer(g_wnd, 1, 500, NULL);
}

/* returns 1 if everything is saved and nothing is still being generated */
static int save_all(void) {
    if (game_running()) { status("Close the game first: it would overwrite these settings."); return 0; }
    if (GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES) { status("Game settings are missing. Complete game setup before saving or playing."); return 0; }
    ini_read();
    ini_set("fullscreen", chosen(ID_MODE, MODES));
    ini_set("vsync", chosen(ID_VSYNC, VSYNCS));
    ini_set("language", chosen(ID_LANG, LANGS));
    ini_set("launcher_movie_smoothing", chosen(ID_MOVIE, MOVIES));
    {   const char* r = chosen(ID_GAMERES, GAMERES);
        if (!strcmp(r, "auto")) ini_set("render_height", "0");
        else { const char* x = strchr(r, 'x'); ini_set("window_size", r); ini_set("render_height", x ? x + 1 : "0"); } }
    if (g_profile) {   /* the co-op name: UTF-8, line breaks and '=' can't break the ini line; empty = Player */
        wchar_t w[64] = L""; char u[128] = ""; GetWindowTextW(g_profile, w, 64);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, NULL, NULL);
        for (char* p = u; *p; p++) if ((unsigned char)*p < 0x20) *p = ' ';
        char* s = u; while (*s == ' ') s++; size_t n = strlen(s); while (n && s[n-1] == ' ') s[--n] = 0;
        ini_set("profile_name", *s ? s : "Player");
    }
    ini_set("docked", "1");
    if (!ini_write()) { status("Could not save settings. Check that this folder is writable."); return 0; }
    status("Settings saved.");
    return 1;
}

/* ---- Add to Steam: a non-Steam game shortcut to FUA3.exe in every Steam account on this PC
   (userdata\<account>\config\shortcuts.vdf, Steam's binary key/value format). FUA3.exe applies the launcher's
   settings itself, so Steam can start it directly. Steam rewrites the file when it exits, so it must be closed. */
#define ID_STEAM 300
/* the name in the player's Steam library: the game's own title (an existing FUA3 entry is renamed in place) */
#define STEAM_NAME "Marvel Ultimate Alliance 3: The Black Order"
#include <tlhelp32.h>
static int steam_running(void) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); PROCESSENTRY32 e; int found = 0;
    if (s == INVALID_HANDLE_VALUE) return 0;
    e.dwSize = sizeof e;
    for (BOOL ok = Process32First(s, &e); ok; ok = Process32Next(s, &e)) if (!_stricmp(e.szExeFile, "steam.exe")) { found = 1; break; }
    CloseHandle(s); return found;
}
static unsigned crc32_of(const char* s) {
    unsigned c = 0xFFFFFFFFu;
    for (; *s; s++) { c ^= (unsigned char)*s; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1))); }
    return ~c;
}
typedef struct { char* p; size_t n, cap; } Buf;
static void put(Buf* b, const void* d, size_t n) {
    if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 256; b->p = realloc(b->p, b->cap); }
    memcpy(b->p + b->n, d, n); b->n += n;
}
static void put_str(Buf* b, const char* k, const char* v) { put(b, "\x01", 1); put(b, k, strlen(k) + 1); put(b, v, strlen(v) + 1); }
static void put_int(Buf* b, const char* k, unsigned v) { put(b, "\x02", 1); put(b, k, strlen(k) + 1); put(b, &v, 4); }
/* the file replaced (a backup first, then a temporary file moved over it): 1 written */
static int vdf_write(const char* vdf, const Buf* out) {
    char bak[MAX_PATH * 5]; snprintf(bak, sizeof bak, "%s.bak", vdf);
    if (GetFileAttributesA(vdf) != INVALID_FILE_ATTRIBUTES) CopyFileA(vdf, bak, FALSE);
    char tmp[MAX_PATH * 5]; snprintf(tmp, sizeof tmp, "%s.tmp", vdf);
    int ok = 0; FILE* f = fopen(tmp, "wb");
    if (f) { ok = fwrite(out->p, 1, out->n, f) == out->n; ok = (fclose(f) == 0) && ok; }
    if (ok) ok = MoveFileExA(tmp, vdf, MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileA(tmp);
    return ok;
}
/* 1 added, 2 renamed (an existing entry for this exe now carries STEAM_NAME), 0 already there, -1 failed.
   *used: the entry's app id (the one Steam names its artwork by) */
static int steam_add_to(const char* vdf, const char* exe_q, const char* dir_q, const char* icon, unsigned appid, unsigned* used) {
    *used = appid;
    Buf b = {0}; FILE* f = fopen(vdf, "rb");
    if (f) { fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        if (n > 0) { b.p = malloc(n); b.cap = n; b.n = fread(b.p, 1, n, f); } fclose(f); }
    static const char head[] = "\0shortcuts\0";
    if (b.n < sizeof head + 1 || memcmp(b.p, head, sizeof head - 1) || b.p[b.n - 1] != 8 || b.p[b.n - 2] != 8) {
        if (b.n) { free(b.p); return -1; }  /* a file we don't understand: left alone */
        put(&b, head, sizeof head - 1); put(&b, "\x08\x08", 2);
    }
    for (size_t i = 0; i + strlen(exe_q) <= b.n; i++) if (!memcmp(b.p + i, exe_q, strlen(exe_q))) {
        /* already there: its app id, and its name brought to STEAM_NAME (an older launcher named it after FUA3) */
        size_t ap = 0, nm = 0;
        for (size_t k = i; k-- > 0;) if (k + 7 <= b.n && b.p[k] == 2 && !_strnicmp(b.p + k + 1, "appid", 5) && b.p[k + 6] == 0) { ap = k; break; }
        if (ap && ap + 11 <= b.n) memcpy(used, b.p + ap + 7, 4);
        for (size_t k = ap; ap && k + 9 < i; k++) if (b.p[k] == 1 && !_strnicmp(b.p + k + 1, "appname", 7) && b.p[k + 8] == 0) { nm = k + 9; break; }
        if (!nm || !strcmp(b.p + nm, STEAM_NAME)) { free(b.p); return 0; }
        size_t ve = nm + strlen(b.p + nm);
        Buf out = {0};
        put(&out, b.p, nm); put(&out, STEAM_NAME, strlen(STEAM_NAME)); put(&out, b.p + ve, b.n - ve);
        int ok = vdf_write(vdf, &out);
        free(b.p); free(out.p);
        return ok ? 2 : -1;
    }
    int count = 0;  /* entries are keyed "0", "1", ...: the next free number */
    for (size_t i = 0; i + 7 <= b.n; i++) if (!_strnicmp(b.p + i, "\x02" "appid", 6) && b.p[i + 6] == 0) count++;
    char key[16]; snprintf(key, sizeof key, "%d", count);
    Buf e = {0};
    put(&e, "\x00", 1); put(&e, key, strlen(key) + 1);
    put_int(&e, "appid", appid);
    put_str(&e, "AppName", STEAM_NAME);
    put_str(&e, "Exe", exe_q); put_str(&e, "StartDir", dir_q); put_str(&e, "icon", icon);
    put_str(&e, "ShortcutPath", ""); put_str(&e, "LaunchOptions", "");
    put_int(&e, "IsHidden", 0); put_int(&e, "AllowDesktopConfig", 1); put_int(&e, "AllowOverlay", 1);
    put_int(&e, "OpenVR", 0); put_int(&e, "Devkit", 0); put_str(&e, "DevkitGameID", ""); put_int(&e, "DevkitOverrideAppID", 0);
    put_int(&e, "LastPlayTime", 0); put_str(&e, "FlatpakAppID", "");
    put(&e, "\x00tags\x00\x08", 7); put(&e, "\x08", 1);
    Buf out = {0};
    put(&out, b.p, b.n - 2); put(&out, e.p, e.n); put(&out, "\x08\x08", 2);
    int ok = vdf_write(vdf, &out);
    free(b.p); free(e.p); free(out.p);
    return ok ? 1 : -1;
}

/* ---- the Steam library artwork, made from the player's own game data (tools\make_steam_art.py: the game's key art and
   title logo) once into cache\steam_art, then copied into each account's grid folder under the shortcut's app id.
   A picture the player already set for a slot (png or jpg) is never replaced. 1: the four pictures are ready. */
static int steam_art_ready(void) {
    static const char* const parts[4] = {"cover.png", "hero.png", "logo.png", "wide.png"};
    char p[MAX_PATH * 2]; int have = 1;
    for (int i = 0; i < 4 && have; i++) { snprintf(p, sizeof p, "%scache\\steam_art\\%s", g_dir, parts[i]); have = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES; }
    if (have) return 1;
    status("Making the Steam artwork from your game files...");
    RedrawWindow(g_wnd, NULL, NULL, RDW_UPDATENOW | RDW_ALLCHILDREN);
    char cmd[MAX_PATH * 6];
    snprintf(cmd, sizeof cmd, "\"%stools\\python\\python.exe\" -I \"%stools\\make_steam_art.py\" \"%s" DATA_NAME "\\romfs\" \"%scache\\steam_art\"",
             g_dir, g_dir, g_dir, g_dir);
    STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hProcess);
    return code == 0;
}
/* ---- the window and taskbar icon. No artwork ships with FUA3, so the icon is made on the player's PC from their own
   game data (tools\make_steam_art.py --icon: Spider-Man from the game's key art) into cache\fua3.ico, in the background
   once the game is installed, and loaded from there. A local build with its own icon resource (SWR_APP_ICON) keeps that.
   FUA3.exe loads the same file for its window. */
#define WM_APP_ICON (WM_APP + 9)
static int g_own_icon;
static void app_icon_apply(void) {
    char p[MAX_PATH * 2]; snprintf(p, sizeof p, "%scache\\fua3.ico", g_dir);
    HICON big = (HICON)LoadImageA(NULL, p, IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_LOADFROMFILE);
    HICON small = (HICON)LoadImageA(NULL, p, IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_LOADFROMFILE);
    if (big) SendMessageA(g_main_window, WM_SETICON, ICON_BIG, (LPARAM)big);
    if (small) SendMessageA(g_main_window, WM_SETICON, ICON_SMALL, (LPARAM)small);
}
static DWORD WINAPI app_icon_make(void* unused) {
    (void)unused; char cmd[MAX_PATH * 6];
    snprintf(cmd, sizeof cmd, "\"%stools\\python\\python.exe\" -I \"%stools\\make_steam_art.py\" --icon \"%s" DATA_NAME "\\romfs\" \"%scache\\fua3.ico\"",
             g_dir, g_dir, g_dir, g_dir);
    STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si, 0, sizeof si); si.cb = sizeof si; DWORD code = 1;
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, g_dir, &si, &pi)) return 0;
    CloseHandle(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code); else TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hProcess);
    if (code == 0) PostMessageA(g_main_window, WM_APP_ICON, 0, 0);
    return 0;
}
static void app_icon_start(void) {   /* at start and after setup: use the icon, or make it once the game data is there */
    static int making;
    if (g_own_icon) return;
    char p[MAX_PATH * 2]; snprintf(p, sizeof p, "%scache\\fua3.ico", g_dir);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) { app_icon_apply(); return; }
    snprintf(p, sizeof p, "%s" DATA_NAME "\\romfs\\UI\\screenlayout\\81_gallery_art_fullscreen_img\\img_keyart_L.kslt", g_dir);
    if (making || GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) return;
    making = 1; HANDLE t = CreateThread(NULL, 0, app_icon_make, NULL, 0, NULL); if (t) CloseHandle(t); else making = 0;
}
static void steam_art_install(const char* cfg, unsigned appid) {
    static const char* const parts[4] = {"cover.png", "hero.png", "logo.png", "wide.png"};
    static const char* const slots[4] = {"%up", "%u_hero", "%u_logo", "%u"};   /* Steam's names: cover, banner, logo, wide */
    char grid[MAX_PATH * 4]; snprintf(grid, sizeof grid, "%s\\grid", cfg);
    CreateDirectoryA(grid, NULL);
    for (int i = 0; i < 4; i++) {
        char base[64], dst[MAX_PATH * 5], jpg[MAX_PATH * 5], src[MAX_PATH * 2];
        snprintf(base, sizeof base, slots[i], appid);
        snprintf(dst, sizeof dst, "%s\\%s.png", grid, base);
        snprintf(jpg, sizeof jpg, "%s\\%s.jpg", grid, base);
        if (GetFileAttributesA(dst) != INVALID_FILE_ATTRIBUTES || GetFileAttributesA(jpg) != INVALID_FILE_ATTRIBUTES) continue;
        snprintf(src, sizeof src, "%scache\\steam_art\\%s", g_dir, parts[i]);
        CopyFileA(src, dst, TRUE);
    }
}
static void add_to_steam(void) {
    if (on_wine()) {   /* Proton / Linux: this runs inside Steam's Windows copy and can't reach the real Steam library */
        MessageBoxA(g_main_window,
            "On Steam Deck or Linux, FUA3 already runs through Steam (Proton), so this button can't add it from here.\n\n"
            "To add it: in Desktop Mode open Steam > Games > Add a Non-Steam Game to My Library, choose FUA3 Launcher.exe, "
            "then in its Properties > Compatibility tick \"Force the use of a specific Steam Play compatibility tool\" "
            "and pick Proton (Experimental or the newest).",
            "Add to Steam on Steam Deck / Linux", MB_OK | MB_ICONINFORMATION);
        return;
    }
    char steam[MAX_PATH] = ""; DWORD sz = sizeof steam;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, NULL, steam, &sz) != ERROR_SUCCESS || !steam[0]) {
        status("Steam isn't installed for this Windows user."); return; }
    for (char* q = steam; *q; q++) if (*q == '/') *q = '\\';
    if (steam_running()) { status("Close Steam first (Steam > Exit), then press Add to Steam again."); return; }
    char exe_q[MAX_PATH * 2], dir_q[MAX_PATH * 2], icon[MAX_PATH * 2];
    snprintf(exe_q, sizeof exe_q, "\"%s%s\"", g_dir, GAME_EXE);
    snprintf(dir_q, sizeof dir_q, "\"%s\"", g_dir);
    snprintf(icon, sizeof icon, "%s%s", g_dir, GAME_EXE);
    char id_src[MAX_PATH * 3]; snprintf(id_src, sizeof id_src, "%s%s", exe_q, STEAM_NAME);
    unsigned appid = crc32_of(id_src) | 0x80000000u;
    int art = steam_art_ready();   /* (before the accounts: a few seconds the first time) */
    char pat[MAX_PATH + 16]; snprintf(pat, sizeof pat, "%s\\userdata\\*", steam);
    WIN32_FIND_DATAA fd; HANDLE fh = FindFirstFileA(pat, &fd);
    int added = 0, renamed = 0, there = 0, failed = 0;
    if (fh != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] < '1' || fd.cFileName[0] > '9') continue;
            char cfg[MAX_PATH * 3], vdf[MAX_PATH * 4];
            snprintf(cfg, sizeof cfg, "%s\\userdata\\%s\\config", steam, fd.cFileName);
            CreateDirectoryA(cfg, NULL);
            snprintf(vdf, sizeof vdf, "%s\\shortcuts.vdf", cfg);
            unsigned used = appid;
            int r = steam_add_to(vdf, exe_q, dir_q, icon, appid, &used);
            if (r == 1) added++; else if (r == 2) renamed++; else if (r == 0) there++; else failed++;
            if (r >= 0 && art) steam_art_install(cfg, used);
        } while (FindNextFileA(fh, &fd));
        FindClose(fh);
    }
    char msg[260];
    const char* pics = art ? " with artwork from your game" : "";
    if (!added && !renamed && !there && !failed) snprintf(msg, sizeof msg, "No Steam account found on this PC. Sign in to Steam once, close it, then try again.");
    else if (failed && !added && !renamed) snprintf(msg, sizeof msg, "Could not update Steam's shortcut list (%d account%s). Nothing was changed.", failed, failed == 1 ? "" : "s");
    else if (added) snprintf(msg, sizeof msg, "Added to Steam%s. Start Steam: it's in your Library as " STEAM_NAME ".", pics);
    else if (renamed) snprintf(msg, sizeof msg, "Steam entry updated: now " STEAM_NAME "%s. Start Steam to see it.", pics);
    else snprintf(msg, sizeof msg, "Already in your Steam library%s.", art ? " (artwork checked)" : "");
    status(msg);
}

#include "comic_ui.inc"
#include "mods_dialog.inc"
#define ID_ONLINE 312
#include "online_dialog.inc"
#include "report.inc"
#include "pad_nav.inc"
static LRESULT CALLBACK wnd(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w;
        SetBkColor(dc, RGB(6, 21, 14));
        SetTextColor(dc, GetDlgCtrlID((HWND)l) == 1 ? RGB(108, 255, 99) : RGB(209, 229, 216));
        return (LRESULT)g_bg; }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC screen = BeginPaint(h, &ps);
        RECT r; GetClientRect(h, &r);
        /* (off screen, then one copy: the background fill under the art no longer flashes) */
        HDC dc = CreateCompatibleDC(screen); HBITMAP back = CreateCompatibleBitmap(screen, r.right, r.bottom);
        HGDIOBJ oldback = back ? SelectObject(dc, back) : NULL;
        if (!back) { DeleteDC(dc); dc = screen; }
        FillRect(dc, &r, g_bg);
        int saved = SaveDC(dc);
        SetMapMode(dc,MM_ANISOTROPIC);SetWindowExtEx(dc,1120,752,NULL);SetViewportExtEx(dc,r.right,r.bottom,NULL);
        if (g_art) {
            HDC mem = CreateCompatibleDC(dc); HGDIOBJ old = SelectObject(mem, g_art);
            SetStretchBltMode(dc, HALFTONE);
            StretchBlt(dc, 0, 0, 1120, 630, mem, 0, 0, 1600, 900, SRCCOPY);
            SelectObject(mem, old); DeleteDC(mem);
        }
        comic_paint(dc);
        RestoreDC(dc, saved);
        if (back) {
            BitBlt(screen, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top,
                   dc, ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
            SelectObject(dc, oldback); DeleteObject(back); DeleteDC(dc);
        }
        EndPaint(h, &ps); return 0;
    }
    case WM_DRAWITEM: {
        comic_draw_item((DRAWITEMSTRUCT*)l);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(w) == ID_MODS) { open_mods(); return 0; }
    if (LOWORD(w) == ID_ONLINE) { open_online(); return 0; }
        if (LOWORD(w) == ID_REPORT) { report_problem(); return 0; }
        if (LOWORD(w) == ID_SETTINGS) { open_settings(1); return 0; }
        if (LOWORD(w) == ID_MAIN_IMPORT) { setup_wnd(h,WM_COMMAND,ID_IMPORT_SAVE,0); return 0; }
        if (LOWORD(w) >= ID_STONE_BASE && LOWORD(w) <= ID_STONE_KEYS) { if (!g_installing) open_setup(); return 0; }
        if (LOWORD(w) == ID_SETUP) { open_setup(); return 0; }
        if (LOWORD(w) == ID_SAVE) { save_all(); return 0; }
        if (LOWORD(w) == ID_STEAM) { add_to_steam(); return 0; }
        if (LOWORD(w) == ID_PLAY) { if (!g_prep && save_all()) { g_prepared = 0; launch(); } return 0; }
        if (LOWORD(w) == ID_CLOSE || LOWORD(w) == IDCANCEL) { SendMessageA(h, WM_CLOSE, 0, 0); return 0; }
        break;
    case WM_APP_ICON: app_icon_apply(); return 0;
    case WM_SETUP_DONE:
        KillTimer(h, 2); setup_progress(); if (!w) app_icon_start();
        {
            char reason[700] = "";
            if (w) setup_reason(reason, sizeof reason);   /* the plain-words reason and what to do (setup_game.py) */
            if (g_prog) {
                DWORD el = (GetTickCount() - g_prog_t0) / 1000; char msg[1000];
                if (w && reason[0])
                    snprintf(msg, sizeof msg, "Setup stopped after %lu:%02lu.\r\n\r\n%s\r\n\r\nThe full log is setup.log in this folder.",
                             (unsigned long)(el / 60), (unsigned long)(el % 60), reason);
                else
                    snprintf(msg, sizeof msg, w ? "Setup stopped after %lu:%02lu. Check setup.log in this folder for the reason."
                                                : "Installed in %lu min %02lu s. You can play now.", (unsigned long)(el / 60), (unsigned long)(el % 60));
                progress_close(); MessageBoxA(h, msg, "FUA3 Setup", w ? MB_ICONWARNING : MB_ICONINFORMATION);
            }
            g_installing = 0; busy(0); EnableWindow(GetDlgItem(h, ID_SETUP), TRUE); refresh_setup();
            if (w && reason[0]) { char line[760]; snprintf(line, sizeof line, "Setup did not finish: %s", reason); status(line); }
            else status(w ? "Setup did not finish. Check setup.log in this folder for the reason." : "Setup complete. Files rechecked. Your original source files are unchanged.");
        }
        return 0;
    case WM_CLOSE:
        if (g_installing) { MessageBoxA(h, "Wait for setup to finish before closing the launcher.", "Setup in progress", MB_OK); return 0; }
        break;
    case WM_TIMER:
        if (w == 7) { pad_tick(); return 0; }  /* controller navigation (pad_nav.inc) */
        if (w == 4) {  /* the shader preparation before the game (launch) */
            DWORD code = STILL_ACTIVE;
            if (g_prep && GetExitCodeProcess(g_prep, &code) && code == STILL_ACTIVE) {
                char pp[MAX_PATH * 2], msg[96]; int pct = -1;
                snprintf(pp, sizeof pp, "%scache\\prepare.progress", g_dir);
                FILE* f = fopen(pp, "r"); if (f) { if (fscanf(f, "%d", &pct) != 1) pct = -1; fclose(f); }
                if (++g_prep_ticks > 6 && pct >= 0 && pct < 100) {
                    snprintf(msg, sizeof msg, "Preparing shaders for this PC: %d%%. This runs after updates or mod changes.", pct);
                    status(msg);
                }
                return 0;
            }
            KillTimer(h, 4);
            if (g_prep) CloseHandle(g_prep);
            g_prep = NULL;
            g_prepared = 1;
            if (code != 0) { status("Shader preparation did not finish (see prepare.log). Starting the game anyway..."); launch(); return 0; }
            /* done: 100% is shown when it is true, for a moment before the game starts (only if the percent was shown) */
            if (g_prep_ticks > 6) {
                status("Preparing shaders for this PC: 100%. Starting the game...");
                RedrawWindow(h, NULL, NULL, RDW_UPDATENOW | RDW_ALLCHILDREN);
                Sleep(600);
            }
            launch();
            if (g_prep_ticks > 6 && g_game) status("Shaders ready (100%). Starting the game...");
            return 0;
        }
        if (w == 3) { if(!g_installing && (!g_game || WaitForSingleObject(g_game,0)!=WAIT_TIMEOUT)) refresh_setup(); return 0; }
        if (w == 2) { setup_progress(); return 0; }
        if (game_running()) { KillTimer(h, 1); DestroyWindow(h); return 0; }
        { DWORD code = STILL_ACTIVE;
          if (g_game && GetExitCodeProcess(g_game, &code) && code != STILL_ACTIVE) {
              char msg[96];
              KillTimer(h, 1); busy(0);
              snprintf(msg, sizeof msg, "The game closed while starting (exit code 0x%lX).", code);
              status(msg);
              return 0;
          } }
        if (++g_wait >= 240) {
            KillTimer(h, 1);
            busy(0);
            status("The game is still starting. Check its log in the game folder.");
        }
        return 0;
    case WM_DESTROY: if (g_game) CloseHandle(g_game); if (g_art) DeleteObject(g_art); destroy_stone_art(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(h, m, w, l);
}

int WINAPI WinMain(HINSTANCE hi, HINSTANCE prev, LPSTR cmd, int show) {
    (void)prev; (void)cmd;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    GetModuleFileNameA(NULL, g_dir, sizeof g_dir);
    char* slash = strrchr(g_dir, '\\');
    if (slash) slash[1] = 0;
    migrate_old_names(g_dir);
    snprintf(g_ini, sizeof g_ini, "%s%s", g_dir, INI_NAME);
    {   /* releases ship FUA3.default.ini, never FUA3.ini (an update unpacked over the folder would reset the player's
           settings): the first start makes FUA3.ini from it. The game also reads the defaults under FUA3.ini. */
        char def[MAX_PATH + 40];
        snprintf(def, sizeof def, "%s%s.default.ini", g_dir, GAME_NAME);
        if (GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES) CopyFileA(def, g_ini, TRUE);
    }
    snprintf(g_setup_ini, sizeof g_setup_ini, "%slauncher-setup.ini", g_dir);
    setup_ini_unicode();   /* game file paths with Unicode characters (setup.inc) */
    INITCOMMONCONTROLSEX ic = {sizeof ic, ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&ic);
    RECT work;SystemParametersInfoA(SPI_GETWORKAREA,0,&work,0);
    /* follow Windows display scaling (the launcher is DPI aware, so nothing else enlarges it), but never
       larger than the screen's work area allows */
    { HDC sdc=GetDC(NULL); int dpi=GetDeviceCaps(sdc,LOGPIXELSY); ReleaseDC(NULL,sdc); if(dpi>96) g_scale_milli=MulDiv(dpi,1000,96); }
    int chrome=GetSystemMetrics(SM_CYCAPTION)+2*GetSystemMetrics(SM_CYFRAME)+2*GetSystemMetrics(SM_CXPADDEDBORDER);
    int scale_x=MulDiv(work.right-work.left-24,1000,1122),scale_y=MulDiv(work.bottom-work.top-24-chrome,1000,752);
    if(scale_x<g_scale_milli)g_scale_milli=scale_x;
    if(scale_y<g_scale_milli)g_scale_milli=scale_y;
    if(g_scale_milli<400)g_scale_milli=400;
    g_bg = CreateSolidBrush(RGB(6, 21, 14));
    g_art = LoadBitmapA(hi, MAKEINTRESOURCE(101));
    g_font = CreateFontA(-ui_px(14), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
    g_main_font = CreateFontA(-ui_px(14),0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Segoe UI");
    g_head = CreateFontA(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, "Segoe UI");
    g_title_font = CreateFontA(-36,0,0,0,FW_BOLD,TRUE,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Impact");
    g_play_font = CreateFontA(-27,0,0,0,FW_BOLD,TRUE,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Impact");
    g_small_font = CreateFontA(-12,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Segoe UI");
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = wnd; wc.hInstance = hi; wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.lpszClassName = "FUA3Launcher"; wc.hbrBackground = g_bg;
    wc.hIcon = LoadIcon(hi, MAKEINTRESOURCE(1)); g_own_icon = wc.hIcon != NULL;
    RegisterClassA(&wc);
    RECT r = {0, 0, ui_px(1120), ui_px(752)};
    DWORD style = WS_CLIPCHILDREN | WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN), ww = r.right - r.left, wh = r.bottom - r.top;
    g_wnd = CreateWindowA("FUA3Launcher", GAME_NAME, style, (sw - ww) / 2, (sh - wh) / 2, ww, wh, NULL, NULL, hi, NULL);
    g_main_window=g_wnd;
    app_icon_start();
    ini_read();
    g_play = make("BUTTON", "PLAY GAME", BS_OWNERDRAW | WS_TABSTOP, 868, 514, 222, 58, ID_PLAY);
    static const char* stone_names[4]={"Base Game","Update","Expansion Pass","Keys"};
    for(int i=0;i<4;i++) make("BUTTON",stone_names[i],BS_OWNERDRAW|WS_TABSTOP,30+i*268,584,256,62,ID_STONE_BASE+i);
    make("BUTTON","SETTINGS",BS_OWNERDRAW|WS_TABSTOP,30,665,116,34,ID_SETTINGS);
    /* game files: the four stones above open Game Setup */
    make("BUTTON","IMPORT SAVE",BS_OWNERDRAW|WS_TABSTOP,156,665,148,34,ID_MAIN_IMPORT);
    make("BUTTON","ADD TO STEAM",BS_OWNERDRAW|WS_TABSTOP,314,665,160,34,ID_STEAM);
    make("BUTTON","MODS",BS_OWNERDRAW|WS_TABSTOP,484,665,105,34,ID_MODS);
    make("BUTTON","ONLINE",BS_OWNERDRAW|WS_TABSTOP,599,665,120,34,ID_ONLINE);
    make("BUTTON","REPORT A PROBLEM",BS_OWNERDRAW|WS_TABSTOP,729,665,190,34,ID_REPORT);
    g_status=make("STATIC","",SS_LEFT,30,714,1060,28,0);
    open_settings(0);
    refresh_setup();
    SetTimer(g_wnd,3,3000,NULL);
    pad_init();                      /* controllers drive every launcher window (pad_nav.inc) */
    if (g_pad_ready) SetTimer(g_wnd, 7, 16, NULL);
    ShowWindow(g_wnd, show);
    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        if (g_setup && IsDialogMessageA(g_setup, &msg)) continue;
        if (g_settings && IsWindowVisible(g_settings) && IsDialogMessageA(g_settings,&msg)) continue;
        if (!IsDialogMessageA(g_wnd, &msg)) { TranslateMessage(&msg); DispatchMessageA(&msg); }
    }
    return 0;
}
