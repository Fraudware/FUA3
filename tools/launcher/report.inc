/* REPORT A PROBLEM: tools/make_report.py (bundled Python) packs the logs and settings into one zip in the install's logs folder,
   with the player's user name, PC name and online details removed, then shows it in Explorer and opens a new
   GitHub issue with their PC filled in. Nothing is sent: the player attaches the zip themselves. */
#define ID_REPORT 313
static void report_problem(void) {
    char py[MAX_PATH * 2], script[MAX_PATH * 2], cmd[MAX_PATH * 5];
    snprintf(py, sizeof py, "%stools\\python\\python.exe", g_dir);
    snprintf(script, sizeof script, "%stools\\make_report.py", g_dir);
    if (GetFileAttributesA(py) == INVALID_FILE_ATTRIBUTES || GetFileAttributesA(script) == INVALID_FILE_ATTRIBUTES) {
        status("The report tool is missing from this install (tools\\make_report.py). Reinstall FUA3 to get it back.");
        return;
    }
    snprintf(cmd, sizeof cmd, "\"%s\" -I -B \"%s\"", py, script);
    STARTUPINFOA si; PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof si); si.cb = sizeof si;
    status("Making a problem report...");
    RedrawWindow(g_wnd, NULL, NULL, RDW_UPDATENOW | RDW_ALLCHILDREN);
    HCURSOR old = SetCursor(LoadCursor(NULL, IDC_WAIT));
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, g_dir, &si, &pi)) {
        SetCursor(old); status("Could not start the report tool."); return;
    }
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    SetCursor(old);
    status(code == 0 ? "Report saved in the folder that opened. Describe the problem on the GitHub page and drag the zip into it."
                     : "The report could not be made. You can attach FUA3.log and las.log from this folder instead.");
}
