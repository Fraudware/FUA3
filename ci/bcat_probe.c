/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt and NOTICE.txt.
   Headless IPC probe: synthetic fixtures only, no game, no saves or network. */
#include "../runtime/rt.h"
#include <assert.h>
u8* g_mem;
u64 g_title_id=0x010060700ac50000ull;
char g_datadir[1024],g_exedir[1024],g_exename[256]="bcat_probe";
const SwrModule* g_mod;
u32 h_new(KObj* o){ (void)o; assert(!"unexpected kernel handle allocation"); return 0; }
KObj* h_get_type(u32 h,int type){ (void)h; (void)type; assert(!"unexpected kernel handle lookup"); return NULL; }
void crash_report(void* pc,void* addr,int sig){ (void)pc; (void)addr; (void)sig; abort(); }
void win_fatal_box(const char* text){ fputs(text,stderr); abort(); }
static KEvent event;
KEvent* kevent_new(const char* name,int autoclear){ (void)name; memset(&event,0,sizeof event); event.autoclear=autoclear; return &event; }
static u32 ev_handle(KEvent* e){ assert(e==&event); return 123; }
#include "../runtime/svc_bcat.inc"
static u8 raw[64];
static IpcCtx ctx(u32 cmd){ IpcCtx c; memset(&c,0,sizeof c); c.cmd=cmd; c.raw=raw; c.raw_size=sizeof raw; c.nb=1; c.b[0].addr=0x100; c.b[0].size=1024; memset(raw,0,sizeof raw); return c; }
static u64 reply(IpcCtx* c){ u64 v=0; memcpy(&v,c->out,c->out_size<8?c->out_size:8); return v; }
static void fixture(const char* name,const void* data,size_t n){ char path[1400]; snprintf(path,sizeof path,"%sbcat/directories/DeliveryEvent/%s",g_datadir,name); FILE* f=fopen(path,"wb"); assert(f); assert(fwrite(data,1,n,f)==n); fclose(f); }
static void md5_test(const char* input,const char* expected){ BcatMd5 m; u8 hash[16]; char hex[33]; bcat_md5_init(&m); bcat_md5_update(&m,(const u8*)input,strlen(input)); bcat_md5_final(&m,hash); for(int i=0;i<16;i++) sprintf(hex+2*i,"%02x",hash[i]); assert(!strcmp(hex,expected)); }
int main(int argc,char** argv){
  assert(argc==2); snprintf(g_datadir,sizeof g_datadir,"%s/",argv[1]); g_mem=calloc(1,4096); assert(g_mem);
  md5_test("","d41d8cd98f00b204e9800998ecf8427e"); md5_test("abc","900150983cd24fb0d6963f7d28e17f72");
  md5_test("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789","d174ab98d277d9f5a5611c2c9f419d9f");
  BcatMd5 m; u8 hash[16]; char hex[33]; bcat_md5_init(&m); u8 a='a'; for(int i=0;i<1000000;i++) bcat_md5_update(&m,&a,1); bcat_md5_final(&m,hash);
  for(int i=0;i<16;i++) sprintf(hex+2*i,"%02x",hash[i]); assert(!strcmp(hex,"7707d6ae4e027c70eea2a935c2296f21"));
  SvcObj* root=new_bcat(); IpcCtx c=ctx(1); assert(root->dispatch(root,&c)==0); SvcObj* storage=c.out_objs[0];
  c=ctx(10); assert(storage->dispatch(storage,&c)==0 && reply(&c)==0); /* missing cache */
  char p[1400]; snprintf(p,sizeof p,"%sbcat",g_datadir); plat_mkdir(p); snprintf(p,sizeof p,"%sbcat/directories",g_datadir); plat_mkdir(p);
  snprintf(p,sizeof p,"%sbcat/directories/DeliveryEvent",g_datadir); plat_mkdir(p); snprintf(p,sizeof p,"%sbcat/directories/Empty",g_datadir); plat_mkdir(p);
  fixture("DataDeliveryBattlePass_ver4.bin","abc",3); fixture("zero.bin","",0);
  c=ctx(10); c.b[0].size=31; assert(storage->dispatch(storage,&c)==0 && reply(&c)==0);
  c=ctx(10); assert(storage->dispatch(storage,&c)==0 && reply(&c)==2); assert(!strcmp((char*)GP(0x100),"DeliveryEvent"));
  c=ctx(1); assert(storage->dispatch(storage,&c)==0); SvcObj* dir=c.out_objs[0];
  c=ctx(2); assert(dir->dispatch(dir,&c)==BCAT_NOTOPEN);
  c=ctx(0); strcpy((char*)raw,"DeliveryEvent"); assert(dir->dispatch(dir,&c)==0);
  c=ctx(0); strcpy((char*)raw,"DeliveryEvent"); assert(dir->dispatch(dir,&c)==BCAT_ALREADYOPEN);
  c=ctx(2); assert(dir->dispatch(dir,&c)==0 && reply(&c)==2);
  c=ctx(1); c.b[0].size=sizeof(BcatEntry)-1; assert(dir->dispatch(dir,&c)==0 && reply(&c)==0);
  c=ctx(1); c.b[0].size=sizeof(BcatEntry); assert(dir->dispatch(dir,&c)==0 && reply(&c)==1);
  BcatEntry e; memcpy(&e,GP(0x100),sizeof e); assert(!strcmp(e.name,"DataDeliveryBattlePass_ver4.bin") && e.size==3);
  const u8 abc_md5[16]={0x90,0x01,0x50,0x98,0x3c,0xd2,0x4f,0xb0,0xd6,0x96,0x3f,0x7d,0x28,0xe1,0x7f,0x72}; assert(!memcmp(e.digest,abc_md5,16));
  c=ctx(1); assert(dir->dispatch(dir,&c)==0 && reply(&c)==1); c=ctx(1); assert(dir->dispatch(dir,&c)==0 && reply(&c)==0);
  c=ctx(0); assert(storage->dispatch(storage,&c)==0); SvcObj* file=c.out_objs[0];
  c=ctx(2); assert(file->dispatch(file,&c)==BCAT_NOTOPEN);
  c=ctx(0); memset(raw,'a',32); assert(file->dispatch(file,&c)==BCAT_INVALID);
  c=ctx(0); strcpy((char*)raw,"../save"); strcpy((char*)raw+32,"x"); assert(file->dispatch(file,&c)==BCAT_INVALID);
  c=ctx(0); strcpy((char*)raw,"DeliveryEvent"); strcpy((char*)raw+32,"missing.bin"); assert(file->dispatch(file,&c)==BCAT_NOTFOUND);
  c=ctx(0); strcpy((char*)raw,"DeliveryEvent"); strcpy((char*)raw+32,"DataDeliveryBattlePass_ver4.bin"); assert(file->dispatch(file,&c)==0);
  c=ctx(0); strcpy((char*)raw,"DeliveryEvent"); strcpy((char*)raw+32,"DataDeliveryBattlePass_ver4.bin"); assert(file->dispatch(file,&c)==BCAT_ALREADYOPEN);
  c=ctx(2); assert(file->dispatch(file,&c)==0 && reply(&c)==3);
  c=ctx(3); assert(file->dispatch(file,&c)==0 && c.out_size==16 && !memcmp(c.out,abc_md5,16));
  c=ctx(1); memset(GP(0x100),0xcc,16); raw[0]=1; assert(file->dispatch(file,&c)==0 && reply(&c)==2 && !memcmp(GP(0x100),"bc",2) && GP(0x102)[0]==0xcc);
  c=ctx(1); raw[0]=3; assert(file->dispatch(file,&c)==0 && reply(&c)==0);
  c=ctx(1); memset(raw,0xff,8); assert(file->dispatch(file,&c)==BCAT_INVALID);
  c=ctx(1); raw[0]=4; assert(file->dispatch(file,&c)==BCAT_INVALID);
  svcobj_unref(file); svcobj_unref(dir);
  c=ctx(0); assert(storage->dispatch(storage,&c)==0); file=c.out_objs[0];
  c=ctx(0); strcpy((char*)raw,"DeliveryEvent"); strcpy((char*)raw+32,"zero.bin"); assert(file->dispatch(file,&c)==0);
  c=ctx(1); assert(file->dispatch(file,&c)==0 && reply(&c)==0); svcobj_unref(file);
  c=ctx(1); assert(storage->dispatch(storage,&c)==0); dir=c.out_objs[0]; c=ctx(0); strcpy((char*)raw,"Empty"); assert(dir->dispatch(dir,&c)==0); c=ctx(2); assert(dir->dispatch(dir,&c)==0 && reply(&c)==0); svcobj_unref(dir);
  c=ctx(2); memset(raw,0xff,8); assert(root->dispatch(root,&c)==BCAT_NOTFOUND);
  c=ctx(0); assert(root->dispatch(root,&c)==0); SvcObj* service=c.out_objs[0]; c=ctx(10100); assert(service->dispatch(service,&c)==0); SvcObj* progress=c.out_objs[0];
  c=ctx(0); assert(progress->dispatch(progress,&c)==0 && c.nout_copy==1 && event.signaled);
  c=ctx(1); memset(GP(0x100),0xcc,1024); assert(progress->dispatch(progress,&c)==0); assert(GP(0x100)[0]==9 && GP(0x104)[0]==0 && GP(0x300)[0]==0xcc);
  c=ctx(20300); assert(service->dispatch(service,&c)==0); SvcObj* notifier=c.out_objs[0]; c=ctx(0); assert(notifier->dispatch(notifier,&c)==0 && !event.signaled);
  svcobj_unref(notifier); svcobj_unref(progress); svcobj_unref(service); svcobj_unref(storage); svcobj_unref(root); free(g_mem);
  puts("BCAT probe passed: MD5, empty cache, enumeration, directory cursor, wire sizes, file reads, digests, invalid paths, EOF, title isolation, progress and notifier."); return 0;
}
