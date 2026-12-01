/* Offline RomFS probe, for synthetic fixtures only. */
#include "../runtime/rt.h"
#include "../runtime/mua3_mods.h"
#include <assert.h>

char g_datadir[1024], g_exedir[1024], g_exename[256];
u8 *g_mem;
const SwrModule *g_mod;

/* The fixture uses RomFS directly. Entering the IPC or crash handlers is a test failure. */
SvcObj *svcobj_new(const char *name, int (*dispatch)(SvcObj *, IpcCtx *), size_t size) { abort(); }
SvcObj *svc_generic(const char *name) { abort(); }
void out_obj(IpcCtx *c, SvcObj *o) { abort(); }
int buf_in(IpcCtx *c, int idx, u64 *addr, u64 *size) { abort(); }
int buf_out(IpcCtx *c, int idx, u64 *addr, u64 *size) { abort(); }
int buf_xs(IpcCtx *c, int idx, u64 *addr, u64 *size) { abort(); }
int stub_ok(SvcObj *o, IpcCtx *c) { abort(); }
void svc_register(const char *name, SvcCtor ctor) { abort(); }
void crash_report(void *pc, void *addr, int sig) { abort(); }
volatile int g_icon_override, g_active_pad_kind;

void win_fatal_box(const char *message) {
    fprintf(stderr, "%s\n", message);
    exit(1);
}

extern int mua3_mod_fingerprint(u64*);

int main(int argc, char **argv) {
    assert(argc == 3);
    assert(strlen(argv[1]) < sizeof g_datadir - 1);
    strcpy(g_datadir, argv[1]);
    strcat(g_datadir, "/");
    strcpy(g_exedir, g_datadir);
    if (!strcmp(argv[2], "fingerprint")) {
        u64 hash;
        assert(mua3_mod_fingerprint(&hash));
        printf("%016llx\n", (unsigned long long)hash);
        return 0;
    }
    if (!strcmp(argv[2], "flip")) {
        MuaMods mods = {0};
        assert(mods_scan(&mods, g_exedir) && mods.count >= 2);
        MuaMod first = mods.items[0];
        mods.items[0] = mods.items[1];
        mods.items[1] = first;
        mods.items[1].enabled = 0;
        assert(mods_save(&mods));
        free(mods.items);
        return 0;
    }
    assert(!strcmp(argv[2], "image"));
    romfs_init();
    assert(romfs_size() && romfs_size() < 65536);
    FILE *image = fopen("fixture.romfs", "wb");
    assert(image);
    unsigned char bytes[65536];
    assert(!romfs_read(0, bytes, romfs_size()));
    assert(fwrite(bytes, 1, romfs_size(), image) == romfs_size());
    assert(!fclose(image));
    return 0;
}
