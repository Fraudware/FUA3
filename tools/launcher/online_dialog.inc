/* ONLINE window: co-op between PCs (runtime/net_room.c). Saves FUA3.ini online_join / online_password /
   online_upnp. "Find my address" asks the home router (UPnP) for the address friends type; nothing else is contacted. */
#include <wincrypt.h>
#include "../../runtime/net_upnp.h"

enum { ON_JOIN = 1101, ON_PW, ON_UPNP, ON_FIND, ON_COPY, ON_FW, ON_ADDR };
static char g_on_addr[96];

static HWND on_control(HWND d, const char* kind, const char* label, DWORD style, int x, int y, int w, int h, int id) {
    HWND c = CreateWindowA(kind, label, WS_CHILD | WS_VISIBLE | style, ui_px(x), ui_px(y), ui_px(w), ui_px(h),
                           d, (HMENU)(INT_PTR)id, GetModuleHandle(NULL), NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)g_font, FALSE);
    return c;
}

/* the password is kept readable only by this Windows account (DPAPI); the game decodes it the same way */
static int pw_protect(const char* pw, char* out, size_t cap) {
    DATA_BLOB in = {(DWORD)strlen(pw), (BYTE*)pw}, o = {0, NULL};
    if (!CryptProtectData(&in, L"FUA3 room password", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &o)) return 0;
    int ok = 6 + (size_t)o.cbData * 2 < cap;
    if (ok) { strcpy(out, "dpapi:"); for (DWORD i = 0; i < o.cbData; i++) sprintf(out + 6 + i * 2, "%02x", o.pbData[i]); }
    LocalFree(o.pbData); return ok;
}
static void pw_reveal(const char* v, char* out, size_t cap) {
    out[0] = 0;
    if (_strnicmp(v, "dpapi:", 6)) { snprintf(out, cap, "%s", v); return; }
    size_t n = strlen(v + 6) / 2; if (!n || n > 2048) return;
    BYTE* raw = malloc(n); if (!raw) return;
    for (size_t i = 0; i < n; i++) { unsigned x = 0; sscanf(v + 6 + i * 2, "%2x", &x); raw[i] = (BYTE)x; }
    DATA_BLOB in = {(DWORD)n, raw}, o = {0, NULL};
    if (CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &o)) {
        if (o.cbData < cap) { memcpy(out, o.pbData, o.cbData); out[o.cbData] = 0; }
        SecureZeroMemory(o.pbData, o.cbData); LocalFree(o.pbData); }
    free(raw);
}

static void on_find(HWND d) {
    SetDlgItemTextA(d, ON_ADDR, "Asking your router...");
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    UpnpIgd igd; char ext[64] = ""; char msg[400]; g_on_addr[0] = 0;
    int port = atoi(ini_get("online_port", "39100")); if (port < 1024 || port > 65527) port = 39100;
    if (upnp_find(&igd, 2500))
        snprintf(msg, sizeof msg, "Your router did not answer (UPnP is off or not supported). To host for internet friends, "
                 "forward UDP port %d to this PC in your router's settings. Friends on your own network need nothing.", port);
    else if (upnp_external_ip(&igd, ext, sizeof ext))
        snprintf(msg, sizeof msg, "Your router answered but did not give its internet address. Hosting can still open the port.");
    else if (upnp_ip_is_private(ext))
        snprintf(msg, sizeof msg, "Your internet line is shared with other customers (carrier-grade NAT), so friends can't "
                 "reach a room hosted here. Let a friend host and type THEIR address instead.");
    else {
        snprintf(g_on_addr, sizeof g_on_addr, "%s", ext);
        snprintf(msg, sizeof msg, "Friends type this address to join you:  %s\r\nThe port opens by itself while you host (UPnP).", ext);
    }
    SetCursor(old);
    SetDlgItemTextA(d, ON_ADDR, msg);
    EnableWindow(GetDlgItem(d, ON_COPY), g_on_addr[0] != 0);
}

static void on_copy(HWND d) {
    if (!g_on_addr[0] || !OpenClipboard(d)) return;
    EmptyClipboard();
    size_t n = strlen(g_on_addr) + 1; HGLOBAL m = GlobalAlloc(GMEM_MOVEABLE, n);
    if (m) { memcpy(GlobalLock(m), g_on_addr, n); GlobalUnlock(m); if (!SetClipboardData(CF_TEXT, m)) GlobalFree(m); }
    CloseClipboard();
}

/* Windows asks once per program anyway; this adds the rule up front (Windows shows its admin prompt) so the
   question doesn't appear hidden behind the full-screen game the first time someone hosts */
static void on_firewall(HWND d) {
    char args[1400];
    snprintf(args, sizeof args, "advfirewall firewall add rule name=\"FUA3 co-op\" dir=in action=allow protocol=UDP "
             "localport=%d-%d program=\"%s%s\" profile=private,public", atoi(ini_get("online_port", "39100")),
             atoi(ini_get("online_port", "39100")) + 7, g_dir, GAME_EXE);
    INT_PTR r = (INT_PTR)ShellExecuteA(d, "runas", "netsh.exe", args, NULL, SW_HIDE);
    MessageBoxA(d, r > 32 ? "Windows Firewall now lets friends reach your co-op rooms (UDP only, this game only)."
                          : "The firewall rule was not added (cancelled or not allowed).", "FUA3 Online", MB_OK | (r > 32 ? MB_ICONINFORMATION : MB_ICONWARNING));
}

static INT_PTR CALLBACK online_dialog(HWND d, UINT m, WPARAM w, LPARAM l) {
    (void)l;
    if (m == WM_INITDIALOG) {
        SetWindowTextA(d, "FUA3 Online co-op");
        on_control(d, "STATIC", "HOST: in game choose CO-OP > LOCAL > CREATE. Share your address and password.\r\n"
                   "JOIN: type the host's address and password here, then CO-OP > LOCAL > SEARCH.\r\n"
                   "Same home network: leave the address empty, rooms are found by themselves.", 0, 16, 12, 520, 54, 0);
        on_control(d, "STATIC", "Host's address (to join a friend on the internet):", 0, 16, 76, 520, 20, 0);
        HWND j = on_control(d, "EDIT", ini_get("online_join", ""), WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 16, 98, 520, 26, ON_JOIN);
        SendMessageA(j, EM_LIMITTEXT, 250, 0);
        on_control(d, "STATIC", "Room password (host and friends type the same one; strongly recommended):", 0, 16, 134, 520, 20, 0);
        char pw[256]; pw_reveal(ini_get("online_password", ""), pw, sizeof pw);
        HWND p = on_control(d, "EDIT", pw, WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, 16, 156, 520, 26, ON_PW);
        SecureZeroMemory(pw, sizeof pw); SendMessageA(p, EM_LIMITTEXT, 120, 0);
        HWND u = on_control(d, "BUTTON", "Open my router's port automatically while I host (UPnP)", BS_AUTOCHECKBOX | WS_TABSTOP, 16, 192, 520, 24, ON_UPNP);
        SendMessageA(u, BM_SETCHECK, strcmp(ini_get("online_upnp", "1"), "0") ? BST_CHECKED : BST_UNCHECKED, 0);
        on_control(d, "BUTTON", "Find my address", WS_TABSTOP, 16, 226, 150, 28, ON_FIND);
        on_control(d, "BUTTON", "Copy address", WS_TABSTOP | WS_DISABLED, 176, 226, 120, 28, ON_COPY);
        on_control(d, "BUTTON", "Allow in Windows Firewall", WS_TABSTOP, 306, 226, 230, 28, ON_FW);
        on_control(d, "STATIC", "Hosts: press Find my address to see what friends should type.", 0, 16, 262, 520, 58, ON_ADDR);
        on_control(d, "BUTTON", "Save", WS_TABSTOP | BS_DEFPUSHBUTTON, 376, 330, 75, 28, IDOK);
        on_control(d, "BUTTON", "Cancel", WS_TABSTOP, 461, 330, 75, 28, IDCANCEL);
        popup_fit(d, 552, 372);
        return TRUE;
    }
    if (popup_scroll(d, m, w)) return TRUE;
    if (m != WM_COMMAND) return FALSE;
    switch (LOWORD(w)) {
    case IDCANCEL: EndDialog(d, 0); return TRUE;
    case ON_FIND: on_find(d); return TRUE;
    case ON_COPY: on_copy(d); return TRUE;
    case ON_FW: on_firewall(d); return TRUE;
    case IDOK: {
        char j[256] = "", pw[128] = "", enc[2048] = "";
        GetDlgItemTextA(d, ON_JOIN, j, sizeof j); GetDlgItemTextA(d, ON_PW, pw, sizeof pw);
        for (char* q = j; *q; q++) if ((unsigned char)*q < 0x20 || *q == '=') *q = ' ';   /* one ini line */
        for (char* q = pw; *q; q++) if ((unsigned char)*q < 0x20) *q = ' ';
        ini_read();
        ini_set("online_join", j);
        if (!pw[0]) ini_set("online_password", "");
        else if (pw_protect(pw, enc, sizeof enc)) ini_set("online_password", enc);
        else { SecureZeroMemory(pw, sizeof pw); MessageBoxA(d, "Could not save the password.", "FUA3 Online", MB_OK | MB_ICONERROR); return TRUE; }
        SecureZeroMemory(pw, sizeof pw);
        ini_set("online_upnp", IsDlgButtonChecked(d, ON_UPNP) == BST_CHECKED ? "1" : "0");
        if (!ini_write()) { MessageBoxA(d, "Could not save the settings.", "FUA3 Online", MB_OK | MB_ICONERROR); return TRUE; }
        EndDialog(d, 1); return TRUE; }
    }
    return FALSE;
}

static void open_online(void) {
    if (g_installing || g_prep || g_game || game_running()) { status("Close the game first to change online settings."); return; }
    if (GetFileAttributesA(g_ini) == INVALID_FILE_ATTRIBUTES) { status("Complete game setup first."); return; }
    ini_read();
    struct { DLGTEMPLATE dialog; WORD menu, window_class, title; } layout = {0};
    layout.dialog.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
    DWORD base = GetDialogBaseUnits();
    layout.dialog.cx = (short)MulDiv(554, 4, LOWORD(base));
    layout.dialog.cy = (short)MulDiv(372, 8, HIWORD(base));
    INT_PTR r = DialogBoxIndirectParamA(GetModuleHandle(NULL), &layout.dialog, g_wnd, online_dialog, 0);
    if (r == 1) status("Online settings saved.");
    if (r == -1) status("Could not open the Online window.");
}
