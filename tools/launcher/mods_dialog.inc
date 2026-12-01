/* Modal mod manager. Changes take effect together when Save succeeds. */
#include "../../runtime/mua3_mods.h"

enum { MOD_LIST = 1001, MOD_TOGGLE, MOD_UP, MOD_DOWN, MOD_OPEN };
static MuaMods g_mods;

static HWND mod_control(HWND dialog, const char *kind, const char *label,
                        DWORD style, int x, int y, int w, int h, int id) {
    HWND control = CreateWindowA(kind, label, WS_CHILD | WS_VISIBLE | style, ui_px(x), ui_px(y), ui_px(w), ui_px(h),
                                dialog, (HMENU)(INT_PTR)id, GetModuleHandle(NULL), NULL);
    SendMessageA(control, WM_SETFONT, (WPARAM)g_font, FALSE);
    return control;
}

static void mod_refresh(HWND dialog, int selected) {
    HWND list = GetDlgItem(dialog, MOD_LIST);
    SendMessageA(list, LB_RESETCONTENT, 0, 0);
    for (size_t i = 0; i < g_mods.count; i++) {
        const MuaMod *mod = &g_mods.items[i];
        const char *state = !mod->compatible ? "Unsupported manifest" : mod->enabled ? "On" : "Off";
        char row[2 * MAX_PATH + 48];
        if (strcmp(mod->name, mod->folder))
            snprintf(row, sizeof row, "%s  |  %s (%s)", state, mod->name, mod->folder);
        else
            snprintf(row, sizeof row, "%s  |  %s", state, mod->folder);
        SendMessageA(list, LB_ADDSTRING, 0, (LPARAM)row);
    }
    SendMessageA(list, LB_SETCURSEL, selected, 0);
}

static void mod_buttons(HWND dialog, int selected) {
    int has = selected >= 0 && (size_t)selected < g_mods.count;
    EnableWindow(GetDlgItem(dialog, MOD_TOGGLE), has && g_mods.items[selected].compatible);
    EnableWindow(GetDlgItem(dialog, MOD_UP), has && selected > 0);
    EnableWindow(GetDlgItem(dialog, MOD_DOWN), has && (size_t)selected + 1 < g_mods.count);
}

static INT_PTR CALLBACK mods_dialog(HWND dialog, UINT message, WPARAM w, LPARAM l) {
    (void)l;
    if (message == WM_INITDIALOG) {
        SetWindowTextA(dialog, "FUA3 Mods");
        mod_control(dialog, "STATIC", "The top enabled mod wins when mods replace the same file.", 0, 16, 14, 454, 20, 0);
        mod_control(dialog, "LISTBOX", "", LBS_NOTIFY | WS_TABSTOP | WS_BORDER | WS_VSCROLL,
                    16, 42, 454, 175, MOD_LIST);
        mod_control(dialog, "BUTTON", "Enable / Disable", WS_TABSTOP, 16, 224, 120, 27, MOD_TOGGLE);
        mod_control(dialog, "BUTTON", "Move up", WS_TABSTOP, 145, 224, 80, 27, MOD_UP);
        mod_control(dialog, "BUTTON", "Move down", WS_TABSTOP, 234, 224, 92, 27, MOD_DOWN);
        mod_control(dialog, "BUTTON", "Open Mods folder", WS_TABSTOP, 334, 224, 136, 27, MOD_OPEN);
        mod_control(dialog, "STATIC", "Copy unpacked mods into the Mods folder, then reopen this window.", 0, 16, 262, 454, 20, 0);
        mod_control(dialog, "BUTTON", "Save", WS_TABSTOP | BS_DEFPUSHBUTTON, 311, 290, 75, 27, IDOK);
        mod_control(dialog, "BUTTON", "Cancel", WS_TABSTOP, 395, 290, 75, 27, IDCANCEL);
        int selected = g_mods.count ? 0 : -1;
        mod_refresh(dialog, selected);
        mod_buttons(dialog, selected);
        popup_fit(dialog, 486, 330);   /* the controls are in pixels: size the window to them, not in dialog units */
        return TRUE;
    }
    if (popup_scroll(dialog, message, w)) return TRUE;
    if (message != WM_COMMAND) return FALSE;
    int id = LOWORD(w);
    int selected = (int)SendDlgItemMessageA(dialog, MOD_LIST, LB_GETCURSEL, 0, 0);
    if (id == IDCANCEL) { EndDialog(dialog, 0); return TRUE; }
    if (id == IDOK) {
        if (!g_mods.count || mods_save(&g_mods)) EndDialog(dialog, 1);
        else MessageBoxA(dialog, "Could not save the mod order.", "FUA3 Mods", MB_OK | MB_ICONERROR);
        return TRUE;
    }
    if (id == MOD_OPEN) {
        if ((INT_PTR)ShellExecuteA(dialog, "open", g_mods.root, NULL, NULL, SW_SHOWNORMAL) <= 32)
            MessageBoxA(dialog, "Could not open the Mods folder.", "FUA3 Mods", MB_OK | MB_ICONERROR);
        return TRUE;
    }
    if (selected < 0 || (size_t)selected >= g_mods.count) return FALSE;
    MuaMod *mod = &g_mods.items[selected];
    if (id == MOD_TOGGLE && mod->compatible) {
        mod->enabled = !mod->enabled;
        mod_refresh(dialog, selected);
    } else if (id == MOD_UP || id == MOD_DOWN) {
        int next = selected + (id == MOD_UP ? -1 : 1);
        if (next < 0 || (size_t)next >= g_mods.count) return TRUE;
        MuaMod previous = *mod;
        *mod = g_mods.items[next];
        g_mods.items[next] = previous;
        selected = next;
        mod_refresh(dialog, selected);
    }
    mod_buttons(dialog, selected);
    return TRUE;
}

static void open_mods(void) {
    if (g_installing || g_prep || g_game || game_running()) return;
    char root[MOD_PATH];
    if (!mod_join(root, g_dir, "mods") ||
        (!CreateDirectoryA(root, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) ||
        !mods_scan(&g_mods, g_dir)) {
        status("Could not read the Mods folder.");
    } else {
        struct {
            DLGTEMPLATE dialog;
            WORD menu, window_class, title;
        } layout = {0};
        layout.dialog.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
        DWORD base = GetDialogBaseUnits();
        layout.dialog.cx = (short)MulDiv(488, 4, LOWORD(base));
        layout.dialog.cy = (short)MulDiv(307, 8, HIWORD(base));
        INT_PTR result = DialogBoxIndirectParamA(GetModuleHandle(NULL), &layout.dialog, g_wnd, mods_dialog, 0);
        if (result == 1) status("Mod settings saved.");
        if (result == -1) status("Could not open the Mods window.");
    }
    free(g_mods.items);
    memset(&g_mods, 0, sizeof g_mods);
}
