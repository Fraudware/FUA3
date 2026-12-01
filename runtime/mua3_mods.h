/* Shared Windows mod discovery and saved priority, used by the launcher and runtime. */
#ifndef SWR_MUA3_MODS_H
#define SWR_MUA3_MODS_H
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

enum { MOD_PATH = 2048, MUA_COSTUME_ID = 64 };
typedef struct {
    char folder[MAX_PATH];
    char name[MAX_PATH];
    int compatible, enabled, priority;
    char costume_id[MUA_COSTUME_ID];
    unsigned costume_character;
} MuaMod;

typedef struct {
    char root[MOD_PATH];
    MuaMod *items;
    size_t count;
} MuaMods;

static inline int mod_join(char out[MOD_PATH], const char *base, const char *name) {
    size_t length = strlen(base);
    const char *slash = length && base[length - 1] != '/' && base[length - 1] != '\\' ? "/" : "";
    int n = snprintf(out, MOD_PATH, "%s%s%s", base, slash, name);
    return n >= 0 && n < MOD_PATH;
}

static inline int mod_plain(DWORD attrs, int dir) {
    return attrs != INVALID_FILE_ATTRIBUTES &&
           !(attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) &&
           !!(attrs & FILE_ATTRIBUTE_DIRECTORY) == dir;
}

static inline int mod_order(const void *a, const void *b) {
    const MuaMod *x = a, *y = b;
    if (x->priority != y->priority) return x->priority < y->priority ? -1 : 1;
    return _stricmp(x->folder, y->folder);
}

/* A costume ID is independent of its display name and install folder. */
static inline int mod_costume(MuaMod *mod, const char *value) {
    if (mod->costume_id[0] || *value < '0' || *value > '9') return 0;
    char *end;
    unsigned long character = strtoul(value, &end, 10);
    if (character > 89 || *end != '/') return 0;
    const char *id = end + 1;
    size_t length = strlen(id);
    if (!length || length >= sizeof mod->costume_id) return 0;
    for (size_t i = 0; i < length; i++) {
        char ch = id[i];
        if (!(ch >= 'a' && ch <= 'z') && !(ch >= '0' && ch <= '9') && ch != '-') return 0;
    }
    mod->costume_character = (unsigned)character;
    memcpy(mod->costume_id, id, length + 1);
    return 1;
}

static inline int mod_costume_path(const MuaMod *mod, int texture, char out[MOD_PATH]) {
    if (!mod->costume_id[0]) return 0;
    int written = snprintf(out, MOD_PATH, "ACTION/MOD_COSTUME/%u/%s/%s",
                           mod->costume_character, mod->costume_id,
                           texture ? "texture.g1t.ZL_" : "model.bin.ZL_");
    return written >= 0 && written < MOD_PATH;
}

static inline int mod_costume_assets(const MuaMod *mod, const char *folder) {
    if (!mod->costume_id[0]) return 1;
    char romfs[MOD_PATH], relative[MOD_PATH], path[MOD_PATH];
    if (!mod_join(romfs, folder, "romfs")) return 0;
    if (!mod_costume_path(mod, 0, relative)) return 0;
    for (char *slash = strchr(relative, '/'); slash; slash = strchr(slash + 1, '/')) {
        *slash = 0;
        int exists = mod_join(path, romfs, relative) && mod_plain(GetFileAttributesA(path), 1);
        *slash = '/';
        if (!exists) return 0;
    }
    for (int texture = 0; texture < 2; texture++) {
        if (!mod_costume_path(mod, texture, relative) || !mod_join(path, romfs, relative) ||
            !mod_plain(GetFileAttributesA(path), 0)) return 0;
    }
    return 1;
}

static inline int mod_manifest(MuaMod *mod, const char *folder) {
    char path[MOD_PATH], line[512];
    if (!mod_join(path, folder, "mod.ini")) return 0;
    DWORD attrs = GetFileAttributesA(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND;
    if (!mod_plain(attrs, 0)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int version = 0, valid = 1;
    while (fgets(line, sizeof line, f)) {
        size_t end = strcspn(line, "\r\n");
        if (end == sizeof line - 1) { valid = 0; break; }
        line[end] = 0;
        if (!strncmp(line, "version=", 8)) {
            if (version || strcmp(line + 8, "1")) { valid = 0; break; }
            version = 1;
        } else if (!strncmp(line, "costume=", 8)) {
            if (!mod_costume(mod, line + 8)) { valid = 0; break; }
        } else if (!strncmp(line, "name=", 5) && line[5] && strlen(line + 5) < sizeof mod->name) {
            strcpy(mod->name, line + 5);
        }
    }
    valid = valid && version && !ferror(f);
    fclose(f);
    return valid && mod_costume_assets(mod, folder);
}

static inline int mods_read_order(MuaMods *mods) {
    char path[MOD_PATH];
    if (!mod_join(path, mods->root, "order.txt")) return 0;
    DWORD attrs = GetFileAttributesA(path);
    if (attrs == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND;
    if (!mod_plain(attrs, 0)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[MAX_PATH + 8];
    int rank = 0;
    while (fgets(line, sizeof line, f) && rank < INT_MAX) {
        size_t end = strcspn(line, "\r\n");
        if (end == sizeof line - 1) {
            int c;
            while ((c = fgetc(f)) != '\n' && c != EOF) {}
            continue;
        }
        line[end] = 0;
        if ((line[0] != '+' && line[0] != '-') || line[1] != '\t') continue;
        for (size_t i = 0; i < mods->count; i++) {
            MuaMod *mod = &mods->items[i];
            if (mod->priority != INT_MAX || _stricmp(mod->folder, line + 2)) continue;
            mod->priority = rank++;
            mod->enabled = mod->compatible && line[0] == '+';
            break;
        }
    }
    int ok = !ferror(f);
    fclose(f);
    return ok;
}

static inline int mods_scan(MuaMods *mods, const char *install) {
    char pattern[MOD_PATH];
    if (!mod_join(mods->root, install, "mods") || !mod_join(pattern, mods->root, "*")) return 0;
    DWORD attrs = GetFileAttributesA(mods->root);
    if (attrs == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND;
    if (!mod_plain(attrs, 1)) return 0;
    WIN32_FIND_DATAA entry;
    HANDLE find = FindFirstFileA(pattern, &entry);
    if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
    size_t capacity = 0;
    do {
        if (!mod_plain(entry.dwFileAttributes, 1) || !strcmp(entry.cFileName, ".") || !strcmp(entry.cFileName, "..")) continue;
        char folder[MOD_PATH], romfs[MOD_PATH];
        if (!mod_join(folder, mods->root, entry.cFileName) || !mod_join(romfs, folder, "romfs") ||
            !mod_plain(GetFileAttributesA(romfs), 1)) continue;
        if (mods->count == capacity) {
            capacity = capacity ? capacity * 2 : 16;
            MuaMod *items = realloc(mods->items, capacity * sizeof *items);
            if (!items) { FindClose(find); return 0; }
            mods->items = items;
        }
        MuaMod *mod = &mods->items[mods->count++];
        memset(mod, 0, sizeof *mod);
        strcpy(mod->folder, entry.cFileName);
        strcpy(mod->name, entry.cFileName);
        mod->enabled = mod->compatible = mod_manifest(mod, folder);
        mod->priority = INT_MAX;
    } while (FindNextFileA(find, &entry));
    DWORD error = GetLastError();
    FindClose(find);
    if (error != ERROR_NO_MORE_FILES) return 0;
    if (!mods_read_order(mods)) return 0;
    if (mods->count) qsort(mods->items, mods->count, sizeof *mods->items, mod_order);
    return 1;
}

static inline int mods_save(const MuaMods *mods) {
    char path[MOD_PATH], temp[MAX_PATH];
    if (!mod_join(path, mods->root, "order.txt") ||
        !GetTempFileNameA(mods->root, "mua", 0, temp)) return 0;
    FILE *f = fopen(temp, "w");
    int ok = f != NULL;
    if (f) {
        for (size_t i = 0; i < mods->count; i++)
            if (fprintf(f, "%c\t%s\n", mods->items[i].enabled ? '+' : '-', mods->items[i].folder) < 0) ok = 0;
        if (fclose(f)) ok = 0;
    }
    if (ok) ok = MoveFileExA(temp, path, MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileA(temp);
    return ok;
}
#endif
