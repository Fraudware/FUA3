/* Experimental MUA3 4.0.1 Thor costume picker integration. */
#ifdef _WIN32
#include "mua3_mods.h"

enum { THOR_CHARACTER = 11, FIRST_MOD_COSTUME = 6, COSTUME_ROWS = 12 };
typedef struct {
  char id[MUA_COSTUME_ID];
  u64 model, texture, title;
} ThorCostume;

static ThorCostume thor_costumes[COSTUME_ROWS];
static unsigned thor_costume_count;
static u64 thor_costume_base;
static volatile LONG thor_costume_active;
static GuestFn thor_open_original;
static char thor_selection_path[MOD_PATH];

static int thor_stock_resource(u32 key){
  return key==0xda295 || key==0xd25d8;
}

static void thor_open_costume(CPU* c, u64 e){
  u64 caller=c->x[30]-thor_costume_base;
  LONG active=InterlockedCompareExchange(&thor_costume_active,0,0);
  if(caller==0x173ccc){
    c->user[1]=0;
    if(active>0){
      const ThorCostume* costume=&thor_costumes[active-1];
      u64 path=c->x[0]-thor_costume_base;
      if(path==0x1875795 || path==0x192f386){
        unsigned texture=path==0x192f386;
        c->x[0]=texture?costume->texture:costume->model;
        c->user[1]=0x100000+(u32)active*2+texture;
      }
    }
  }
  thor_open_original(c,e);
}

static void thor_select_costume(unsigned selected){
  char temp[MOD_PATH];
  int length=snprintf(temp,sizeof temp,"%s.tmp",thor_selection_path);
  if(length<0 || (size_t)length>=sizeof temp) return;
  FILE* file=fopen(temp,"wb");
  if(!file) return;
  const char* id=selected?thor_costumes[selected-1].id:"";
  int ok=fprintf(file,"%s\n",id)>0;
  if(fclose(file)) ok=0;
  if(ok && MoveFileExA(temp,thor_selection_path,MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH))
    InterlockedExchange(&thor_costume_active,(LONG)selected);
  else
    WARN("costumes: could not save Thor costume selection\n");
}

static int mua3_costume_step(CPU* c, u64 pc){
  if(!thor_costume_count || !thor_costume_base) return 0;
  u64 picker=c->x[19];
  switch(pc-thor_costume_base){
  case 0x173be8:
    return thor_stock_resource((u32)c->x[20]) &&
           InterlockedCompareExchange(&thor_costume_active,0,0)>0;
  case 0x173ccc:
    if(c->user[1]) c->x[20]=c->user[1];
    c->user[1]=0;
    return 0;
  case 0x63a2a8: {
    if((u32)c->x[26]!=THOR_CHARACTER) return 0;
    unsigned count=(u32)c->x[20];
    if(count>FIRST_MOD_COSTUME) return 0;
    LONG active=InterlockedCompareExchange(&thor_costume_active,0,0);
    for(unsigned i=0;i<thor_costume_count && count<COSTUME_ROWS;i++,count++){
      u64 row=picker+0x2a8+8*count;
      gw32(row,FIRST_MOD_COSTUME+i);
      gw32(row+4,1);
      /* Use the stock Thor tile art. The selected title has its own text. */
      gw32(picker+0xd0+0x28*count,gr32(picker+0xd0));
      if((LONG)(i+1)==active) gw32(picker+0xc0,count);
    }
    c->x[20]=count;
    return 0;
  }
  case 0x63ac00: {
    unsigned slot=(u32)c->x[22];
    if((u32)c->x[20]==THOR_CHARACTER && slot-FIRST_MOD_COSTUME<thor_costume_count){
      c->x[0]=thor_costumes[slot-FIRST_MOD_COSTUME].title;
      c->x[26]=0;
    }
    return 0;
  }
  case 0x63b210: {
    unsigned hero=(u32)c->x[0], slot=(u32)c->x[23];
    c->user[0]=hero==THOR_CHARACTER?picker:0;
    if(!c->user[0]) return 0;
    if(slot-FIRST_MOD_COSTUME<thor_costume_count) return 1;
    return slot==0 && InterlockedCompareExchange(&thor_costume_active,0,0)>0;
  }
  case 0x63b3b0:
  case 0x63af68: {
    if(c->user[0]!=picker) return 0;
    c->user[0]=0;
    unsigned slot=(u32)c->x[pc-thor_costume_base==0x63b3b0?23:22];
    if(slot-FIRST_MOD_COSTUME<thor_costume_count){
      thor_select_costume(slot-FIRST_MOD_COSTUME+1);
      c->x[8]=0;
    } else if(slot<FIRST_MOD_COSTUME &&
              InterlockedCompareExchange(&thor_costume_active,0,0)>0){
      thor_select_costume(0);
    }
    return 0;
  }
  }
  return 0;
}

static void mua3_costume_slots_init(void){
  const char* enabled=getenv("SWR_MUA3_EXPERIMENTAL_COSTUMES");
  if(!enabled || strcmp(enabled,"1") || !mod_join(thor_selection_path,g_datadir,"thor-costume.txt")) return;
  const u8 build_id[32]={0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15};
  for(u32 i=0;i<g_mod->nmods;i++){
    const SwrModInfo* mod=&g_mod->mods[i];
    if(!strcmp(mod->name,"main") && !memcmp(mod->build_id,build_id,sizeof build_id))
      thor_costume_base=mod->base;
  }
  if(!thor_costume_base) return;

  MuaMods mods={0};
  if(!mods_scan(&mods,g_exedir)){ free(mods.items); return; }
  extern int mua3_romfs_overridden(const char*);
  char model[MOD_PATH], texture[MOD_PATH];
  for(size_t i=0;i<mods.count;i++){
    const MuaMod* mod=&mods.items[i];
    if(!mod->enabled || mod->costume_character!=THOR_CHARACTER ||
       !mod_costume_path(mod,0,model) || !mod_costume_path(mod,1,texture) ||
       !mua3_romfs_overridden(model) || !mua3_romfs_overridden(texture)) continue;
    unsigned candidate=0;
    while(candidate<thor_costume_count && strcmp(mod->costume_id,thor_costumes[candidate].id)) candidate++;
    if(candidate<thor_costume_count) continue;
    if(thor_costume_count==COSTUME_ROWS-FIRST_MOD_COSTUME){
      WARN("costumes: Thor picker has no room for %s\n",mod->costume_id);
      continue;
    }
    WCHAR title[MAX_PATH];
    int title_chars=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,mod->name,-1,title,MAX_PATH);
    if(!title_chars) title_chars=MultiByteToWideChar(CP_ACP,0,mod->name,-1,title,MAX_PATH);
    if(!title_chars) continue;
    u64 storage=kmem_alloc(4096,MS_NORMAL,PERM_RW);
    ThorCostume* costume=&thor_costumes[thor_costume_count++];
    strcpy(costume->id,mod->costume_id);
    costume->model=storage;
    costume->texture=storage+512;
    costume->title=storage+1024;
    memcpy(GP(costume->model),model,strlen(model)+1);
    memcpy(GP(costume->texture),texture,strlen(texture)+1);
    memcpy(GP(costume->title),title,(size_t)title_chars*sizeof *title);
  }
  free(mods.items);
  if(!thor_costume_count) return;
  hook_fn(thor_costume_base+0x173da0,thor_open_costume,&thor_open_original,"costume asset open");
  if(!thor_open_original){ thor_costume_count=0; return; }
  FILE* file=fopen(thor_selection_path,"rb");
  if(file){
    char id[MUA_COSTUME_ID+2];
    if(fgets(id,sizeof id,file)){
      id[strcspn(id,"\r\n")]=0;
      for(unsigned i=0;i<thor_costume_count;i++)
        if(!strcmp(id,thor_costumes[i].id)) InterlockedExchange(&thor_costume_active,(LONG)(i+1));
    }
    fclose(file);
  }
  LOG("costumes: prepared %u experimental Thor costume entries\n",thor_costume_count);
}
#else
static int mua3_costume_step(CPU* c, u64 pc){ (void)c; (void)pc; return 0; }
static void mua3_costume_slots_init(void){}
#endif

