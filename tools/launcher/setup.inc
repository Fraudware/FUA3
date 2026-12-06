/* Local setup remembers paths only. No key contents enter the launcher. */
#define WM_SETUP_DONE (WM_APP + 3)
enum { ID_SETUP = 120, ID_SOURCE, ID_KEYS, ID_INSTALL, ID_IMPORT_SAVE, ID_RECHECK, ID_BASE, ID_UPDATE, ID_DLC, ID_DLC_INSTALL, ID_REPAIR_CONTROLS };
static HWND g_setup, g_source_text, g_keys_text, g_base_text, g_update_text, g_dlc_text;
static char g_setup_ini[MAX_PATH + 40];
static int g_installing;
/* ---- install progress window: bar, overall percent, stage, time elapsed / left (from setup.log's stage lines) */
static HWND g_prog, g_prog_bar, g_prog_stage, g_prog_time;
static DWORD g_prog_t0; static int g_prog_pct;
static double g_pf_imp, g_pf_gen, g_pf_comp; static int g_pf_imp_n[2], g_pf_comp_n[2];
static LRESULT CALLBACK prog_wnd(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CTLCOLORSTATIC) { SetBkColor((HDC)w, RGB(2,20,12)); SetTextColor((HDC)w, RGB(209,229,216)); return (LRESULT)g_bg; }
    if (m == WM_CLOSE) return 0;  /* stays while installing */
    if (m == WM_DESTROY) { g_prog = NULL; return 0; }
    return DefWindowProcA(h, m, w, l);
}
static void progress_open(void) {
    if (g_prog) return;
    INITCOMMONCONTROLSEX icc = {sizeof icc, ICC_PROGRESS_CLASS}; InitCommonControlsEx(&icc);
    WNDCLASSA wc = {0}; wc.lpfnWndProc = prog_wnd; wc.hInstance = GetModuleHandle(NULL); wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = g_bg; wc.lpszClassName = "FUA3InstallProgress"; RegisterClassA(&wc);
    RECT owner; GetWindowRect(g_wnd, &owner);
    g_prog = CreateWindowA(wc.lpszClassName, "Installing " PRODUCT_NAME, WS_CAPTION | WS_VISIBLE,
                           owner.left + (owner.right - owner.left - 560) / 2, owner.top + (owner.bottom - owner.top - 210) / 2, 560, 210, g_wnd, NULL, wc.hInstance, NULL);
    HFONT f = g_font;
    g_prog_stage = CreateWindowA("STATIC", "Starting...", WS_CHILD | WS_VISIBLE | SS_LEFT, ui_px(20), ui_px(18), ui_px(510), ui_px(40), g_prog, NULL, wc.hInstance, NULL);
    g_prog_bar = CreateWindowA(PROGRESS_CLASSA, "", WS_CHILD | WS_VISIBLE | PBS_SMOOTH, ui_px(20), ui_px(66), ui_px(510), ui_px(26), g_prog, NULL, wc.hInstance, NULL);
    SendMessageA(g_prog_bar, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
    g_prog_time = CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE | SS_LEFT, ui_px(20), ui_px(104), ui_px(510), ui_px(48), g_prog, NULL, wc.hInstance, NULL);
    if (f) { SendMessageA(g_prog_stage, WM_SETFONT, (WPARAM)f, TRUE); SendMessageA(g_prog_time, WM_SETFONT, (WPARAM)f, TRUE); }
    popup_fit(g_prog, 550, 172);
    g_prog_t0 = GetTickCount(); g_prog_pct = 0;
    g_pf_imp = g_pf_gen = g_pf_comp = 0; g_pf_imp_n[0] = g_pf_imp_n[1] = g_pf_comp_n[0] = g_pf_comp_n[1] = 0;
}
static void progress_close(void) { if (g_prog) DestroyWindow(g_prog); g_prog = NULL; }
static void progress_show(int pct, const char* stage) {
    if (!g_prog) return;
    if (pct > g_prog_pct) g_prog_pct = pct;   /* never goes backwards */
    SendMessageA(g_prog_bar, PBM_SETPOS, g_prog_pct, 0);
    char text[300]; snprintf(text, sizeof text, "%d%%  -  %s", g_prog_pct, stage); SetWindowTextA(g_prog_stage, text);
    DWORD el = (GetTickCount() - g_prog_t0) / 1000; char left[80] = "Estimating time left...";
    if (g_prog_pct >= 5 && g_prog_pct < 100) {
        DWORD rem = (DWORD)((double)el * (100 - g_prog_pct) / g_prog_pct);
        if (rem < 60) snprintf(left, sizeof left, "Less than a minute left");
        else snprintf(left, sizeof left, "About %lu min left", (unsigned long)((rem + 30) / 60));
    } else if (g_prog_pct >= 100) snprintf(left, sizeof left, "Finishing...");
    snprintf(text, sizeof text, "Time so far: %lu:%02lu\r\n%s", (unsigned long)(el / 60), (unsigned long)(el % 60), left);
    SetWindowTextA(g_prog_time, text);
}
/* overall percent from a setup.log line (stage weights: typical time on a 6-core PC with an SSD) */
static int stage_percent(const char* line, char* stage, size_t n) {
    int done, total;
    if (sscanf(line, "Joined part %d/%d", &done, &total) == 2 && total) { snprintf(stage, n, "Joining your split game dump (part %d of %d)", done, total); return 8 * done / total; }
    if (strstr(line, "Joining your split dump")) { snprintf(stage, n, "Joining your split game dump"); return 1; }
    if (strstr(line, "Reading the update executable")) { snprintf(stage, n, "Reading your 4.0.1 update"); return 9; }
    if (strstr(line, "Game import: copy")) { snprintf(stage, n, "Reading your base game and update"); return 12; }
    if (strstr(line, "Game import: merge")) { snprintf(stage, n, "Applying and verifying your 4.0.1 update"); return 18; }
    if (strstr(line, "Game import: index")) { snprintf(stage, n, "Checking the updated game files"); return 28; }
    if (strstr(line, "Game import: one pass")) { snprintf(stage, n, "Applying your update and unpacking your game files"); return 10; }
    if (strstr(line, "Checking the update against its hash tree")) { snprintf(stage, n, "Checking your update"); return 11; }
    if (sscanf(line, "Unpacked game files: %d/%d", &done, &total) == 2 && total) { snprintf(stage, n, "Applying your update and unpacking your game files (%d of %d)", done, total); return 12 + 33 * done / total; }
    if (sscanf(line, "Extracted game files: %d/%d", &done, &total) == 2 && total) { snprintf(stage, n, "Unpacking your game files (%d of %d)", done, total); return 30 + 15 * done / total; }
    if (strstr(line, "Reusing your previously verified game import")) { snprintf(stage, n, "Using your already unpacked game files"); return 45; }
    if (strstr(line, "Analyzing your game code")) { snprintf(stage, n, "Analysing the game's code"); return 46; }
    if (sscanf(line, "  C generated: %d/%d", &done, &total) == 2 && total) { snprintf(stage, n, "Translating the game's code (%d of %d)", done, total); return 50 + 8 * done / total; }
    if (sscanf(line, "  compiled %d/%d", &done, &total) == 2 && total) { snprintf(stage, n, "Building the game for this PC (%d of %d)", done, total); return 58 + 37 * done / total; }
    if (strstr(line, "Linking FUA3_code") || strstr(line, "Linking MUA3_code")) { snprintf(stage, n, "Linking the game"); return 95; }
    if (strstr(line, "Linking your own game data") || strstr(line, "Copying your own game data")) { snprintf(stage, n, "Putting your game data in place"); return 97; }
    if (strstr(line, "controller icons")) { snprintf(stage, n, "Making the PC controller icons"); return 98; }
    if (strstr(line, "Installation finished")) { snprintf(stage, n, "Done"); return 100; }
    return -1;
}
/* the reason a setup stopped: the text of setup.log's last "Setup stopped: " line (setup_game.py writes it in plain
   words, with what to do); "" if there is none */
static void setup_reason(char* out, size_t n) {
    char path[MAX_PATH * 2], buffer[8193];
    out[0] = 0;
    snprintf(path, sizeof path, "%ssetup.log", g_dir);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size, start; DWORD read = 0;
    if (GetFileSizeEx(file, &size)) {
        start.QuadPart = size.QuadPart > 8192 ? size.QuadPart - 8192 : 0;
        SetFilePointerEx(file, start, NULL, FILE_BEGIN);
        if (ReadFile(file, buffer, 8192, &read, NULL)) {
            buffer[read] = 0;
            for (char* line = strtok(buffer, "\r\n"); line; line = strtok(NULL, "\r\n"))
                if (!strncmp(line, "Setup stopped: ", 15)) snprintf(out, n, "%s", line + 15);
        }
    }
    CloseHandle(file);
}
static void setup_progress(void) {
    char path[MAX_PATH * 2], buffer[4097], message[240] = "";
    snprintf(path, sizeof path, "%ssetup.log", g_dir);
    HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size, start; DWORD read = 0;
    if (!GetFileSizeEx(file, &size)) { CloseHandle(file); return; }
    start.QuadPart = size.QuadPart > 4096 ? size.QuadPart - 4096 : 0;
    SetFilePointerEx(file, start, NULL, FILE_BEGIN);
    if (ReadFile(file, buffer, 4096, &read, NULL)) {
        buffer[read] = 0;
        int best = -1; char best_stage[240] = "";
        for (char* line = strtok(buffer, "\r\n"); line; line = strtok(NULL, "\r\n")) {
            int done, total;
            { char st[240]; int p = stage_percent(line, st, sizeof st); if (p >= 0 && p >= best) { best = p; memcpy(best_stage, st, sizeof st); } }
            /* unpacking and building run at the same time: track each one's own progress */
            if ((sscanf(line, "Unpacked game files: %d/%d", &done, &total) == 2 || sscanf(line, "Extracted game files: %d/%d", &done, &total) == 2) && total) {
                double f = (double)done / total; if (f > g_pf_imp) g_pf_imp = f; g_pf_imp_n[0] = done; g_pf_imp_n[1] = total; }
            if (strstr(line, "Reusing your previously verified game import")) g_pf_imp = 1.0;
            if (sscanf(line, "  C generated: %d/%d", &done, &total) == 2 && total) { double f = (double)done / total; if (f > g_pf_gen) g_pf_gen = f; }
            if (sscanf(line, "  compiled %d/%d", &done, &total) == 2 && total) {
                double f = (double)done / total; if (f > g_pf_comp) g_pf_comp = f; g_pf_comp_n[0] = done; g_pf_comp_n[1] = total; }
            if (sscanf(line, "  compiled %d/%d", &done, &total) == 2)
                snprintf(message, sizeof message, "Preparing game: %d of %d parts built. First-time setup can take a while.", done, total);
            else if (sscanf(line, "Extracted game files: %d/%d", &done, &total) == 2)
                snprintf(message, sizeof message, "Installing your game files: %d of %d.", done, total);
            else if (strstr(line, "Game import: merge")) snprintf(message, sizeof message, "Applying and verifying your 4.0.1 update...");
            else if (strstr(line, "Game import: copy")) snprintf(message, sizeof message, "Reading your base game and update...");
            else if (strstr(line, "Game import: index")) snprintf(message, sizeof message, "Checking the updated game files...");
            else if (strstr(line, "Analyzing your game code")) snprintf(message, sizeof message, "Preparing your game for this PC...");
            else if (strstr(line, "Copying your own game data")) snprintf(message, sizeof message, "Copying your installed game data...");
        }
        if (best < 95 && (g_pf_imp > 0 || g_pf_gen > 0 || g_pf_comp > 0)) {
            /* the slower of the two decides when setup is done */
            double build = 0.1 * g_pf_gen + 0.9 * g_pf_comp, f = g_pf_imp < build ? g_pf_imp : build;
            char both[240], a[100], b[100];
            if (g_pf_imp >= 1.0) snprintf(a, sizeof a, "Game files unpacked");
            else if (g_pf_imp_n[1]) snprintf(a, sizeof a, "Unpacking game files: %d of %d", g_pf_imp_n[0], g_pf_imp_n[1]);
            else snprintf(a, sizeof a, "Applying your update");
            if (g_pf_comp_n[1]) snprintf(b, sizeof b, "Building the game: %d of %d", g_pf_comp_n[0], g_pf_comp_n[1]);
            else if (g_pf_gen > 0) snprintf(b, sizeof b, "Translating the game's code");
            else snprintf(b, sizeof b, "Analysing the game's code");
            snprintf(both, sizeof both, "%s\r\n%s", a, b);
            progress_show(10 + (int)(85 * f), both);
        }
        else if (best >= 0) progress_show(best, best_stage);
        else progress_show(g_prog_pct, "Working...");
    }
    CloseHandle(file); if (*message) status(message);
}
#include "upath.inc"   /* Unicode-safe paths and launcher-setup.ini */
static void set_path_text(HWND h, const char* s) {   /* a path label: shown with its Unicode characters */
    wchar_t w[MAX_PATH * 2], cur[MAX_PATH * 2]; if (!h || !to_wide(s, w, MAX_PATH * 2)) return;
    GetWindowTextW(h, cur, MAX_PATH * 2); if (wcscmp(cur, w)) SetWindowTextW(h, w);
}
#include "detect_files.inc"
static void setup_path(const char* key, const char* relative, char* out) {
    setup_ini_get(key,out,MAX_PATH*2);
    int kind=!strcmp(key,"keys")?DETECT_KEYS:DETECT_FOLDER;
    if(*out && (kind==DETECT_KEYS?local_file(out):extracted_folder(out)))return;
    if(discover_local(kind,out)==1) {
        setup_ini_set(key,out);
        if(kind==DETECT_FOLDER)setup_ini_set("use_folder","1");
    } else if(kind==DETECT_FOLDER) {
        snprintf(out,MAX_PATH*2,"%s%s",g_dir,relative);
    }
}
static void package_path(const char* key, char* out) {
    setup_ini_get(key, out, MAX_PATH * 2);
    if (*out && local_file(out)) return;
    int kind=!strcmp(key,"base")?DETECT_BASE:!strcmp(key,"update")?DETECT_UPDATE:DETECT_PASS;
    if(discover_local(kind,out)==1)setup_ini_set(key,out);
}
static int update_401_file(const char* path) {
    static const unsigned char build[16]={0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15};
    unsigned char header[0x50];FILE* f=path_open(path);if(!f)return 0;
    size_t n=fread(header,1,sizeof header,f);fclose(f);
    return n==sizeof header && !memcmp(header,"NSO0",4) && !memcmp(header+0x40,build,sizeof build);
}
static void refresh_setup(void) {
    char source[MAX_PATH * 2], keys[MAX_PATH * 2], base[MAX_PATH * 2], update[MAX_PATH * 2], dlc[MAX_PATH * 2], p[MAX_PATH * 3];
    setup_path("game", "gamefiles", source); setup_path("keys", "keys\\prod.keys", keys);
    package_path("base", base); package_path("update", update); package_path("dlc", dlc);
    int key_present = local_file(keys), ready = 1;
    static const char* required[] = {CODE_NAME, DATA_NAME "\\exefs\\main", DATA_NAME "\\romfs", NULL};
    for (int i = 0; required[i]; i++) { snprintf(p, sizeof p, "%s%s", g_dir, required[i]); if (!(i < 2 ? local_file(p) : exists(p) && (GetFileAttributesA(p) & FILE_ATTRIBUTE_DIRECTORY))) ready = 0; }
    snprintf(p, sizeof p, "%s%s\\aoc\\010060700ac51001\\romfs.bin", g_dir, DATA_NAME);
    int pass_installed=local_file(p);
    snprintf(p,sizeof p,"%s%s\\exefs\\main",g_dir,DATA_NAME);int update_installed=ready && update_401_file(p);
    snprintf(p,sizeof p,"%s\\exefs\\main",source);int source_present=local_file(p),source_updated=update_401_file(p);
    g_detect[0]=ready || (*base && local_file(base)) || source_present;
    g_detect[1]=update_installed || source_updated || (*update && local_file(update));
    g_detect[2]=pass_installed || (*dlc && local_file(dlc));g_detect[3]=key_present;
    const char* states[4]={ready?"Installed":g_detect[0]?"Detected":"Missing",update_installed?"4.0.1 installed":g_detect[1]?"Detected":"Missing",pass_installed?"Installed":g_detect[2]?"Detected":"Not added (optional)",key_present?"Detected":"Not added"};
    static const char* names[4]={"Base Game","Update","Expansion Pass","Keys"};
    static int last_detect[4]={-1,-1,-1,-1};
    for(int i=0;i<4;i++) {   /* a stone is redrawn only when its state changed (every 3 s it flickered) */
        if(last_detect[i]==g_detect[i] && !strcmp(g_detect_text[i],states[i])) continue;
        last_detect[i]=g_detect[i];
        snprintf(g_detect_text[i],sizeof g_detect_text[i],"%s",states[i]);
        char label[80];snprintf(label,sizeof label,"%s: %s",names[i],states[i]);
        HWND button=GetDlgItem(g_main_window,ID_STONE_BASE+i);set_text(button,label);InvalidateRect(button,NULL,FALSE);
    }
    static int last_ready=-1;
    if(last_ready!=ready){status(ready?"":"Add your game files to get started.");last_ready=ready;}
    EnableWindow(g_play, ready && !g_installing); EnableWindow(g_save, !g_installing);
    if (g_setup) {
        set_path_text(g_source_text, extracted_folder(source) ? source : ready?"Game files already installed on this PC.":"Optional: an already-decrypted 4.0.1 folder.");
        set_path_text(g_keys_text, key_present ? keys : "Select your own prod.keys (required for encrypted packages).");
        set_path_text(g_base_text, *base && local_file(base) ? base : ready?"Already installed on this PC.":source_present?"Detected in the extracted game folder.":"Not detected. Add your own base XCI or NSP to gamefiles.");
        set_path_text(g_update_text, *update && local_file(update) ? update : update_installed?"4.0.1 already installed on this PC.":source_updated?"4.0.1 detected in the extracted game folder.":"Not detected. Add your own 4.0.1 update NSP to gamefiles.");
        set_path_text(g_dlc_text, *dlc && local_file(dlc) ? dlc : pass_installed?"Expansion Pass already installed on this PC.":"Optional: add your own Expansion Pass NSP to gamefiles.");
    }
}
static int choose_folder(HWND owner, char* out) {   /* out: UTF-8 */
    BROWSEINFOW bi = {0}; bi.hwndOwner = owner; bi.lpszTitle = L"Select the folder containing exefs and romfs (or your exported save files)";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_USENEWUI;
    LPITEMIDLIST item = SHBrowseForFolderW(&bi); if (!item) return 0;
    wchar_t w[MAX_PATH] = L""; int ok = SHGetPathFromIDListW(item, w); CoTaskMemFree(item);
    if (ok) to_utf8(w, out, MAX_PATH * 2);
    return ok && *out;
}
static DWORD WINAPI setup_thread(void* arg) {
    char cmd[MAX_PATH * 5];
    snprintf(cmd, sizeof cmd, "\"%stools\\python\\python.exe\" -I -B \"%stools\\setup_game.py\" %s", g_dir, g_dir, (const char*)arg);
    STARTUPINFOA si = {0}; PROCESS_INFORMATION pi; si.cb = sizeof si; DWORD code = 1;
    if (CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi)) {
        WaitForSingleObject(pi.hProcess, INFINITE); GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    PostMessageA(g_wnd, WM_SETUP_DONE, code, 0); return 0;
}
static void start_setup(const char* mode) {
    char p[MAX_PATH * 2];
    if (g_installing) return;
    if (game_running() || (g_game && WaitForSingleObject(g_game, 0) == WAIT_TIMEOUT)) { status("Close the game before installing files or importing a save."); return; }
    snprintf(p, sizeof p, "%stools\\setup_game.py", g_dir);
    if (!exists(p)) { status("Setup tools are missing. Extract the complete release ZIP again."); return; }
    g_installing = 1; busy(1); EnableWindow(GetDlgItem(g_wnd, ID_SETUP), FALSE);
    SetTimer(g_wnd, 2, 1000, NULL);
    status(!strcmp(mode, "--install") ? "Importing your game/update and building locally. See setup.log for progress." : !strcmp(mode,"--install-dlc") ? "Installing your Expansion Pass file locally..." : !strcmp(mode,"--repair-controls") ? "Restoring controller icons, artwork and menu text..." : "Importing Switch save and backing up any existing PC save...");
    if (!strcmp(mode, "--install")) {   /* a fresh setup.log, so old lines don't show as progress */
        snprintf(p, sizeof p, "%ssetup.log", g_dir); DeleteFileA(p);
        progress_open();
    }
    HANDLE t = CreateThread(NULL, 0, setup_thread, (void*)mode, 0, NULL);
    if (t) CloseHandle(t); else { KillTimer(g_wnd, 2); g_installing = 0; busy(0); EnableWindow(GetDlgItem(g_wnd, ID_SETUP), TRUE); status("Could not start setup."); }
    if (g_setup) DestroyWindow(g_setup);
}
static LRESULT CALLBACK setup_wnd(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CTLCOLORSTATIC) { SetBkColor((HDC)w, RGB(2,20,12)); SetTextColor((HDC)w, RGB(209,229,216)); return (LRESULT)g_bg; }
    if (popup_scroll(h, m, w)) return 0;
    if (m == WM_COMMAND) {
        char path[MAX_PATH * 2] = "";
        switch (LOWORD(w)) {
        case IDCANCEL: DestroyWindow(h); return 0;
        case ID_SOURCE:
            if (choose_folder(h, path)) { setup_ini_set("game", path); setup_ini_set("use_folder", "1"); }
            refresh_setup(); return 0;
        case ID_KEYS: case ID_BASE: case ID_UPDATE: case ID_DLC: {
            int id = LOWORD(w);
            wchar_t wpath[MAX_PATH * 2] = L"";
            OPENFILENAMEW of = {0}; of.lStructSize = sizeof of; of.hwndOwner = h;
            of.lpstrFilter = id == ID_KEYS ? L"Switch product keys\0prod.keys;*.keys\0All files\0*.*\0" : id == ID_BASE ? L"Base game dump\0*.xci;*.nsp;*.xc0;*.ns0\0" : L"Switch package\0*.nsp\0";
            of.lpstrFile = wpath; of.nMaxFile = MAX_PATH * 2; of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
            if (GetOpenFileNameW(&of)) {
                to_utf8(wpath, path, sizeof path);
                setup_ini_set(id == ID_KEYS ? "keys" : id == ID_BASE ? "base" : id == ID_UPDATE ? "update" : "dlc", path);
                if (id == ID_BASE || id == ID_UPDATE) setup_ini_set("use_folder", "0");
            }
            refresh_setup(); return 0;
        }
        case ID_INSTALL: start_setup("--install"); return 0;
        case ID_DLC_INSTALL: start_setup("--install-dlc"); return 0;
        case ID_REPAIR_CONTROLS: start_setup("--repair-controls"); return 0;
        case ID_IMPORT_SAVE:
            if (choose_folder(h, path)) {
                if (MessageBoxA(h, "Import the selected Switch save? Your current PC save will be backed up first. The selected export stays unchanged.", "Import Switch save", MB_OKCANCEL | MB_ICONQUESTION) == IDOK) {
                    setup_ini_set("save_source", path); start_setup("--import-save");
                }
            }
            return 0;
        case ID_RECHECK: refresh_setup(); return 0;
        }
    }
    if (m == WM_DESTROY) { g_setup = NULL; return 0; }
    return DefWindowProcA(h, m, w, l);
}
static void open_setup(void) {
    if (g_setup) { SetForegroundWindow(g_setup); return; }
    WNDCLASSA wc = {0}; wc.lpfnWndProc = setup_wnd; wc.hInstance = GetModuleHandle(NULL); wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = g_bg; wc.lpszClassName = "FUA3Setup"; RegisterClassA(&wc);
    RECT owner; GetWindowRect(g_wnd, &owner);
    g_setup = CreateWindowA(wc.lpszClassName, "Game Setup / Import Switch Save", WS_CAPTION | WS_SYSMENU | WS_VISIBLE, owner.left + (owner.right - owner.left - 710) / 2, owner.top + (owner.bottom - owner.top - 492) / 2, 710, 492, g_wnd, NULL, wc.hInstance, NULL);
    HWND old = g_wnd; g_wnd = g_setup;
    make("STATIC", "Choose your own base game + 4.0.1 update. The Expansion Pass is optional.", 0, 20, 18, 660, 24, 0);
    make("BUTTON", "Base game...", WS_TABSTOP, 20, 54, 160, 30, ID_BASE);
    g_base_text = make("STATIC", "", SS_PATHELLIPSIS, 195, 60, 480, 24, 0);
    make("BUTTON", "4.0.1 update...", WS_TABSTOP, 20, 104, 160, 30, ID_UPDATE);
    g_update_text = make("STATIC", "", SS_PATHELLIPSIS, 195, 110, 480, 24, 0);
    make("BUTTON", "Expansion Pass...", WS_TABSTOP, 20, 154, 160, 30, ID_DLC);
    g_dlc_text = make("STATIC", "", SS_PATHELLIPSIS, 195, 160, 480, 24, 0);
    make("BUTTON", "prod.keys...", WS_TABSTOP, 20, 204, 160, 30, ID_KEYS);
    g_keys_text = make("STATIC", "", SS_PATHELLIPSIS, 195, 210, 480, 24, 0);
    make("BUTTON", "Extracted folder...", WS_TABSTOP, 20, 264, 160, 30, ID_SOURCE);
    g_source_text = make("STATIC", "", SS_PATHELLIPSIS, 195, 270, 480, 24, 0);
    make("BUTTON", "Install / Rebuild", WS_TABSTOP, 20, 322, 200, 32, ID_INSTALL);
    make("BUTTON", "Install Expansion Pass", WS_TABSTOP, 236, 322, 200, 32, ID_DLC_INSTALL);
    make("BUTTON", "Recheck files", WS_TABSTOP, 452, 322, 200, 32, ID_RECHECK);
    make("STATIC", "Switch save: select a JKSV / Checkpoint backup folder. The PC save is backed up first.", 0, 20, 380, 660, 24, 0);
    make("BUTTON", "Import Switch save...", WS_TABSTOP, 20, 414, 200, 32, ID_IMPORT_SAVE);
    make("BUTTON", "Restore controller fixes", WS_TABSTOP, 236, 414, 200, 32, ID_REPAIR_CONTROLS);
    g_wnd = old; popup_fit(g_setup, 700, 466); refresh_setup();
}
