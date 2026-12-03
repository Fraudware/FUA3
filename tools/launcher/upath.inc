/* Game file paths can hold characters the ANSI code page doesn't have: dump tools write the ":" of
   "Alliance 3: The Black Order" as a look-alike Unicode character, since Windows file names can't hold ":".
   Such paths are kept as UTF-8 in the char buffers below and opened through the wide Windows calls;
   launcher-setup.ini is kept as UTF-16, which the wide profile calls (and setup_game.py) read and write losslessly.
   A string that isn't valid UTF-8 is an ANSI path (the launcher's own folder): it is read as ANSI. */
static int to_wide(const char* s, wchar_t* out, int n) {
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, out, n)) return 1;
    return MultiByteToWideChar(CP_ACP, 0, s, -1, out, n) != 0;
}
static void to_utf8(const wchar_t* s, char* out, int n) { if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL)) *out = 0; }
static DWORD path_attr(const char* p) { wchar_t w[MAX_PATH * 2]; return to_wide(p, w, MAX_PATH * 2) ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES; }
static FILE* path_open(const char* p) { wchar_t w[MAX_PATH * 2]; return to_wide(p, w, MAX_PATH * 2) ? _wfopen(w, L"rb") : NULL; }
static void setup_ini_unicode(void) {   /* once at start: an ANSI launcher-setup.ini becomes UTF-16 (same keys and values) */
    wchar_t ini[MAX_PATH + 40]; if (!to_wide(g_setup_ini, ini, MAX_PATH + 40)) return;
    FILE* f = _wfopen(ini, L"rb"); unsigned char head[2] = {0};
    if (!f) { f = _wfopen(ini, L"wb"); if (f) { fwrite("\xff\xfe", 1, 2, f); fclose(f); } return; }
    char* text = NULL; long n = 0;
    if (fread(head, 1, 2, f) == 2 && head[0] == 0xff && head[1] == 0xfe) { fclose(f); return; }
    fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
    if (n < 0 || n > 1 << 20 || !(text = malloc((size_t)n + 1)) || fread(text, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(text); return; }
    fclose(f); text[n] = 0;
    int wn = MultiByteToWideChar(CP_ACP, 0, text, (int)n, NULL, 0); wchar_t* w = malloc(((size_t)wn + 1) * sizeof(wchar_t));
    if (w) { MultiByteToWideChar(CP_ACP, 0, text, (int)n, w, wn);
        wchar_t tmp[MAX_PATH + 48]; _snwprintf(tmp, MAX_PATH + 48, L"%ls.tmp", ini); tmp[MAX_PATH + 47] = 0;
        FILE* o = _wfopen(tmp, L"wb");
        if (o) { int ok = fwrite("\xff\xfe", 1, 2, o) == 2 && fwrite(w, sizeof(wchar_t), (size_t)wn, o) == (size_t)wn; ok = !fclose(o) && ok;
            if (ok) MoveFileExW(tmp, ini, MOVEFILE_REPLACE_EXISTING); else DeleteFileW(tmp); }
        free(w); }
    free(text);
}
static void setup_ini_get(const char* key, char* out, int n) {
    wchar_t k[64], ini[MAX_PATH + 40], v[MAX_PATH * 2]; *out = 0;
    if (!to_wide(key, k, 64) || !to_wide(g_setup_ini, ini, MAX_PATH + 40)) return;
    GetPrivateProfileStringW(L"Files", k, L"", v, MAX_PATH * 2, ini); to_utf8(v, out, n);
}
static void setup_ini_set(const char* key, const char* value) {
    wchar_t k[64], ini[MAX_PATH + 40], v[MAX_PATH * 2];
    if (to_wide(key, k, 64) && to_wide(g_setup_ini, ini, MAX_PATH + 40) && to_wide(value, v, MAX_PATH * 2)) WritePrivateProfileStringW(L"Files", k, v, ini);
}
static int exists(const char* p) { return path_attr(p) != INVALID_FILE_ATTRIBUTES; }
static int local_file(const char* p) { DWORD a = path_attr(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
