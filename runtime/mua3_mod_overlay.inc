/* Enumerate overlays before RomFS layout. Windows junctions and symlinks are skipped. */
#include "mua3_mods.h"

typedef struct {
  char *rel, *path;
  u64 size;
  size_t rank;
} ModFile;

static ModFile *mod_files;
static size_t mod_count, mod_capacity;

static int mod_collect(const char *root, const char *relative, size_t rank) {
  char dir[MOD_PATH], pattern[MOD_PATH];
  if (!mod_join(dir, root, relative) || !mod_join(pattern, dir, "*")) return 0;
  WIN32_FIND_DATAA entry;
  HANDLE find = FindFirstFileA(pattern, &entry);
  if (find == INVALID_HANDLE_VALUE) return GetLastError() == ERROR_FILE_NOT_FOUND;
  int ok = 1;
  do {
    if (!strcmp(entry.cFileName, ".") || !strcmp(entry.cFileName, "..")) continue;
    char rel[MOD_PATH], path[MOD_PATH];
    if (!mod_join(rel, relative, entry.cFileName) || !mod_join(path, root, rel)) { ok = 0; break; }
    if (mod_plain(entry.dwFileAttributes, 1)) {
      if (!mod_collect(root, rel, rank)) { ok = 0; break; }
    } else if (mod_plain(entry.dwFileAttributes, 0)) {
      if (mod_count == mod_capacity) {
        size_t capacity = mod_capacity ? mod_capacity * 2 : 128;
        ModFile *files = realloc(mod_files, capacity * sizeof *files);
        if (!files) { ok = 0; break; }
        mod_files = files;
        mod_capacity = capacity;
      }
      char *name = strdup(rel), *host = strdup(path);
      if (!name || !host) { free(name); free(host); ok = 0; break; }
      mod_files[mod_count++] = (ModFile){name, host, ((u64)entry.nFileSizeHigh << 32) | entry.nFileSizeLow, rank};
    }
  } while (FindNextFileA(find, &entry));
  ok = ok && GetLastError() == ERROR_NO_MORE_FILES;
  FindClose(find);
  return ok;
}

static int mod_file_order(const void *a, const void *b) {
  const ModFile *x = a, *y = b;
  int path = _stricmp(x->rel, y->rel);
  if (path) return path;
  if (x->rank != y->rank) return x->rank < y->rank ? -1 : 1;
  return strcmp(x->rel, y->rel);
}

static void mod_clear(void) {
  for (size_t i = 0; i < mod_count; i++) {
    free(mod_files[i].rel);
    free(mod_files[i].path);
  }
  free(mod_files);
  mod_files = NULL;
  mod_count = mod_capacity = 0;
}

static int mod_index(const MuaMods *mods) {
  size_t rank = 0;
  for (size_t i = 0; i < mods->count; i++) {
    const MuaMod *mod = &mods->items[i];
    if (!mod->enabled) continue;
    char folder[MOD_PATH], root[MOD_PATH];
    if (!mod_join(folder, mods->root, mod->folder) || !mod_join(root, folder, "romfs") ||
        !mod_collect(root, "", rank++)) return 0;
  }
  if (mod_count) qsort(mod_files, mod_count, sizeof *mod_files, mod_file_order);
  return 1;
}

static const ModFile *mod_lookup(const char *relative) {
  size_t lo = 0, hi = mod_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    if (_stricmp(mod_files[mid].rel, relative) < 0) lo = mid + 1;
    else hi = mid;
  }
  return lo < mod_count && !_stricmp(mod_files[lo].rel, relative) ? &mod_files[lo] : NULL;
}

static void mod_mix(u64 *hash, const void *data, size_t size) {
  const unsigned char *p = data;
  for (size_t i = 0; i < size; i++) *hash = (*hash ^ p[i]) * 1099511628211ull;
}

int mua3_mod_fingerprint(u64 *hash) {
  MuaMods mods = {0};
  *hash = 14695981039346656037ull;
  int ok = mods_scan(&mods, g_exedir) && mod_index(&mods);
  for (size_t i = 0; ok && i < mods.count; i++) {
    const MuaMod *mod = &mods.items[i];
    if (mod->enabled) mod_mix(hash, mod->folder, strlen(mod->folder) + 1);
  }
  for (size_t i = 0; ok && i < mod_count; i++) {
    const ModFile *file = &mod_files[i];
    mod_mix(hash, file->rel, strlen(file->rel) + 1);
    mod_mix(hash, &file->rank, sizeof file->rank);
    mod_mix(hash, &file->size, sizeof file->size);
    FILE *f = fopen(file->path, "rb");
    if (!f) { ok = 0; break; }
    unsigned char buffer[65536];
    size_t n;
    u64 total = 0;
    while ((n = fread(buffer, 1, sizeof buffer, f))) {
      mod_mix(hash, buffer, n);
      total += n;
    }
    ok = !ferror(f) && total == file->size;
    fclose(f);
  }
  mod_clear();
  free(mods.items);
  return ok;
}

static void mod_init(void) {
  MuaMods mods = {0};
  if (!mods_scan(&mods, g_exedir) || !mod_index(&mods)) {
    WARN("mods: could not scan overlays; using original RomFS\n");
    mod_clear();
  }
  for (size_t i = 0; i < mods.count; i++)
    if (!mods.items[i].compatible) WARN("mods: %s has an invalid or unsupported mod.ini\n", mods.items[i].folder);
  free(mods.items);
}

int mua3_romfs_overridden(const char *relative) {
  return mod_lookup(relative) != NULL;
}
