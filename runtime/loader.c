/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the Apache License 2.0. See LICENSE.txt and NOTICE.txt;
   any copy or derived work must keep the credit to SwitchRecomp by MZ Labs. */
/* NSO/NRO loading. The code segment has to match what we recompiled byte for byte. */
#include "rt.h"

u64 g_code_lo, g_code_hi;

static int lz4_dec(const u8* src, u32 slen, u8* dst, u32 dlen){
  u32 i=0, o=0;
  while(i<slen){
    u8 tok=src[i++]; u32 l=tok>>4;
    if(l==15){ u8 b; do{ b=src[i++]; l+=b; }while(b==255); }
    if(o+l>dlen || i+l>slen) return -1; memcpy(dst+o,src+i,l); i+=l; o+=l;
    if(i>=slen) break;
    u32 off=src[i]|(src[i+1]<<8); i+=2; u32 m=tok&15;
    if(m==15){ u8 b; do{ b=src[i++]; m+=b; }while(b==255); }
    m+=4; if(off>o || o+m>dlen) return -1;
    for(u32 k=0;k<m;k++){ dst[o]=dst[o-off]; o++; }
  }
  return (int)o; }

static u8* read_all(const char* path, u64* size){
  FILE* f=fopen(path,"rb"); if(!f) return NULL; fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  u8* b=malloc(n>0?n:1); if(fread(b,1,n,f)!=(size_t)n){ fclose(f); free(b); return NULL; } fclose(f); *size=(u64)n; return b; }

static int load_one(const SwrModInfo* mi){
  char p[1200]; u64 fsz=0; u8* f=NULL;
  const char* dirs[]={"exefs/",""};
  for(int k=0;k<2 && !f;k++){ snprintf(p,sizeof p,"%s%s%s",g_datadir,dirs[k],mi->name); f=read_all(p,&fsz);
    if(!f && mi->is_nro){ snprintf(p,sizeof p,"%s%s%s.nro",g_datadir,dirs[k],mi->name); f=read_all(p,&fsz); } }
  if(!f){ WARN("Cannot find module %s in %sexefs/\n",mi->name,g_datadir); return -1; }
  u64 size=mi->size;
  if(mem_map(mi->base,size,MS_CODE,PERM_RW)) { WARN("could not map %s at %llx\n",mi->name,(unsigned long long)mi->base); return -1; }
  u8* dst=GP(mi->base);
  if(!memcmp(f,"NSO0",4)){
    u32 flags; memcpy(&flags,f+0xC,4); u32 seg[3][3]; for(int i=0;i<3;i++) memcpy(seg[i],f+0x10+i*0x10,12); u32 fs[3]; memcpy(fs,f+0x60,12);
    if(memcmp(f+0x40,mi->build_id,32)){ WARN("WARNING: module %s is not the one that was recompiled (different build id).\n",mi->name); free(f); return -2; }
    for(int i=0;i<3;i++){
      if(flags&(1u<<i)){ if(lz4_dec(f+seg[i][0],fs[i],dst+seg[i][1],seg[i][2])!=(int)seg[i][2]){ WARN("LZ4 failed in %s\n",mi->name); free(f); return -1; } }
      else memcpy(dst+seg[i][1],f+seg[i][0],seg[i][2]); }
  } else if(fsz>0x60 && !memcmp(f+0x10,"NRO0",4)){
    if(memcmp(f+0x40,mi->build_id,32)){ WARN("WARNING: module %s is not the one that was recompiled (different build id).\n",mi->name); free(f); return -2; }
    u32 isz; memcpy(&isz,f+0x18,4); u64 n= isz<fsz? isz : fsz; if(n>size) n=size;   /* never past the mapping */
    memcpy(dst,f,n);
  } else { WARN("%s: unknown format\n",p); free(f); return -1; }
  free(f);
  /* .text RX, .rodata R, .data/.bss RW */
  u64 t0=mi->base+mi->text_off, r0=mi->base+mi->ro_off, d0=mi->base+mi->data_off;
  mem_set_state(t0,((mi->text_size+0xFFF)&~0xFFFu),MS_CODE,PERM_RX);
  mem_set_state(r0,((mi->ro_size+0xFFF)&~0xFFFu),MS_CODE,PERM_R);
  mem_set_state(d0,size-(d0-mi->base),MS_CODEDATA,PERM_RW);
  LOG("module %-8s at %010llx (%.1f MB)\n",mi->name,(unsigned long long)mi->base,(double)size/1048576.0);
  return 0; }

/* Experiment: make the Nintendo account checks say "signed in", so the online
   menu can be looked at. Opt-in with SWR_ACCT=1. Sends nothing anywhere. */
static void acct_patch(void){
  if(!getenv("SWR_ACCT")) return;
  for(u32 i=0;i<g_mod->nmods;i++){
    if(strcmp(g_mod->mods[i].name,"sdk")) continue;
    u32* b=(u32*)GP(g_mod->mods[i].base);
    /* nn::account::EnsureNetworkServiceAccountAvailable(UserHandle const&) */
    b[0x4ad90/4]=0x52800000; b[0x4ad90/4+1]=0xD65F03C0;          /* mov w0,#0 ; ret */
    /* nn::account::IsNetworkServiceAccountAvailable(bool*, UserHandle const&) */
    b[0x4ae40/4]=0x52800029; b[0x4ae40/4+1]=0x39000009;          /* mov w9,#1 ; strb w9,[x0] */
    b[0x4ae40/4+2]=0x52800000; b[0x4ae40/4+3]=0xD65F03C0;        /* mov w0,#0 ; ret */
    /* NetworkServiceAccountAdministrator::IsLinkedWithNintendoAccount(bool*) */
    b[0x4c1b0/4]=0x52800029; b[0x4c1b0/4+1]=0x39000029;
    b[0x4c1b0/4+2]=0x52800000; b[0x4c1b0/4+3]=0xD65F03C0;
    /* NetworkServiceAccountAdministrator::IsNetworkServiceAccountRegistered(bool*) */
    b[0x4be30/4]=0x52800029; b[0x4be30/4+1]=0x39000029;
    b[0x4be30/4+2]=0x52800000; b[0x4be30/4+3]=0xD65F03C0;
    LOG("acct: forced 'signed in' answers for the experiment (sdk at %010llx)\n",(unsigned long long)g_mod->mods[i].base);
  }
}

int loader_load(void){
  for(u32 i=0;i<g_mod->nmods;i++) if(load_one(&g_mod->mods[i])) return -1;
  acct_patch();
  return 0; }
