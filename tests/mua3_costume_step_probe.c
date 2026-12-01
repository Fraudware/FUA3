#include "rt.h"
#include <assert.h>
#include <stdarg.h>

const SwrModule* g_mod;
char g_exedir[1024], g_datadir[1024];
static u8 memory[4096];
u8* g_mem=memory;
void logf_(int level,const char* format,...){ (void)level; (void)format; }
static void hook_fn(u64 address,GuestFn new_function,GuestFn* previous,const char* name){
  (void)address; (void)new_function; (void)previous; (void)name;
}
int mua3_romfs_overridden(const char* path){ (void)path; return 0; }
u64 kmem_alloc(u64 size,u32 state,u32 perm){ (void)size; (void)state; (void)perm; return 0; }
#include "mua3_costume_slots.inc"

static void open_probe(CPU* cpu,u64 entry){ (void)cpu; (void)entry; }

int main(int argc,char** argv){
  assert(argc==2);
  assert(strlen(argv[1])<sizeof thor_selection_path);
  strcpy(thor_selection_path,argv[1]);
  const u64 picker=0x100;
  thor_costume_base=0x8005000;
  thor_costume_count=2;
  strcpy(thor_costumes[0].id,"infinity-war");
  strcpy(thor_costumes[1].id,"another-thor");
  thor_costumes[0].model=0x800;
  thor_costumes[0].texture=0x900;
  thor_costumes[0].title=0xa00;
  thor_costumes[1].model=0xb00;
  thor_costumes[1].texture=0xc00;
  thor_costumes[1].title=0xd00;
  thor_open_original=open_probe;

  CPU cpu={0};
  cpu.x[19]=picker;
  cpu.x[20]=6;
  cpu.x[26]=THOR_CHARACTER;
  for(unsigned n=0;n<6;n++){
    gw32(picker+0x2a8+8*n,n);
    gw32(picker+0x2ac+8*n,1);
  }
  mua3_costume_step(&cpu,thor_costume_base+0x63a2a8);
  assert(cpu.x[20]==8);
  for(unsigned n=0;n<8;n++){
    assert(gr32(picker+0x2a8+8*n)==n);
    assert(gr32(picker+0x2ac+8*n)==1);
  }

  cpu.x[20]=THOR_CHARACTER;
  cpu.x[22]=6;
  mua3_costume_step(&cpu,thor_costume_base+0x63ac00);
  assert(cpu.x[0]==0xa00);

  cpu.x[0]=THOR_CHARACTER;
  cpu.x[23]=6;
  assert(mua3_costume_step(&cpu,thor_costume_base+0x63b210));
  cpu.x[8]=6;
  mua3_costume_step(&cpu,thor_costume_base+0x63b3b0);
  assert(cpu.x[8]==0 && thor_costume_active==1);
  FILE* save=fopen(thor_selection_path,"rb");
  char id[64];
  assert(save && fgets(id,sizeof id,save) && !strcmp(id,"infinity-war\n"));
  fclose(save);

  cpu.x[20]=0xda295;
  assert(mua3_costume_step(&cpu,thor_costume_base+0x173be8));
  cpu.x[0]=thor_costume_base+0x1875795;
  cpu.x[30]=thor_costume_base+0x173ccc;
  thor_open_costume(&cpu,0);
  assert(cpu.x[0]==0x800);
  mua3_costume_step(&cpu,thor_costume_base+0x173ccc);
  assert(cpu.x[20]==0x100002 && cpu.user[1]==0);

  /* A different row survives delayed confirmation and opens its own texture. */
  cpu.x[0]=THOR_CHARACTER;
  cpu.x[23]=7;
  assert(mua3_costume_step(&cpu,thor_costume_base+0x63b210));
  cpu.x[22]=7;
  cpu.x[8]=7;
  mua3_costume_step(&cpu,thor_costume_base+0x63af68);
  assert(cpu.x[8]==0 && thor_costume_active==2);
  cpu.x[0]=thor_costume_base+0x192f386;
  thor_open_costume(&cpu,0);
  assert(cpu.x[0]==0xc00);
  mua3_costume_step(&cpu,thor_costume_base+0x173ccc);
  assert(cpu.x[20]==0x100005 && cpu.user[1]==0);

  cpu.x[0]=THOR_CHARACTER;
  cpu.x[23]=0;
  assert(mua3_costume_step(&cpu,thor_costume_base+0x63b210));
  mua3_costume_step(&cpu,thor_costume_base+0x63b3b0);
  assert(thor_costume_active==0);
  cpu.x[0]=thor_costume_base+0x1875795;
  thor_open_costume(&cpu,0);
  assert(cpu.x[0]==thor_costume_base+0x1875795);
  puts("Thor slot probe passed");
  return 0;
}

