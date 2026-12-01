/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt and NOTICE.txt.
   Offline BCAT delivery cache. Read-only, player-supplied decoded files:
   <data>/bcat/directories/<DirectoryName>/<FileName>. No Nintendo network access.
   IPC layout: https://reswitched.github.io/SwIPC/ifaces.html (BCAT).
   Included by svc_core.c so existing build lists need no new translation unit. */
#include "bcat_md5.h"
#define BCAT_NOTFOUND RC(122,2)
#define BCAT_INVALID RC(122,1)
#define BCAT_ALREADYOPEN RC(122,6)
#define BCAT_NOTOPEN RC(122,7)
#define BCAT_NOMEM RC(122,91)
#define BCAT_IO RC(122,204)
typedef struct { char name[0x20]; u64 size; u8 digest[16]; } BcatEntry;
_Static_assert(sizeof(BcatEntry)==0x38,"BCAT directory entry ABI");
typedef struct { FILE* f; u64 size; u8 digest[16]; } BcatFile;
typedef struct { BcatEntry* entries; u32 count, pos; int open; } BcatDir;

/* Wire names are NUL-terminated fixed 32-byte arrays, never host paths. */
static int bcat_name(char dst[32],const u8* src,size_t n){
  if(n<32) return 0;
  const u8* end=memchr(src,0,32); if(!end || end==src) return 0;
  size_t len=(size_t)(end-src); if(src[0]=='.') return 0;
  for(size_t i=0;i<len;i++){ u8 c=src[i]; if(!((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.')) return 0; }
  memset(dst,0,32); memcpy(dst,src,len); return 1;
}
static int bcat_host_name(const char* src){ char tmp[32]; u8 raw[32]={0}; size_t n=strlen(src); if(n>=32) return 0; memcpy(raw,src,n); return bcat_name(tmp,raw,32); }
static int bcat_path(char* dst,size_t cap,const char* dir,const char* file){
  int n=snprintf(dst,cap,"%sbcat/directories%s%s%s%s",g_datadir,dir?"/":"",dir?dir:"",file?"/":"",file?file:"");
  return n>=0 && (size_t)n<cap;
}
static int bcat_digest(FILE* f,u64 size,u8 out[16]){
  BcatMd5 m; bcat_md5_init(&m); u8 block[16384];
  for(u64 off=0;off<size;){ u64 n=size-off; if(n>sizeof block) n=sizeof block;
    int got=plat_pread(f,block,n,off); if(got!=(int)n) return BCAT_IO; bcat_md5_update(&m,block,(size_t)n); off+=n; }
  bcat_md5_final(&m,out); return 0;
}
static void bcat_file_destroy(SvcObj* o){ BcatFile* f=o->data; if(f->f) fclose(f->f); }
static int bcat_file(SvcObj* o,IpcCtx* c){
  BcatFile* f=o->data;
  if(c->cmd==0){
    char dir[32],name[32],path[1200];
    if(c->raw_size<64 || !bcat_name(dir,c->raw,32) || !bcat_name(name,c->raw+32,32) || !bcat_path(path,sizeof path,dir,name)) return BCAT_INVALID;
    if(f->f) return BCAT_ALREADYOPEN;
    if(plat_is_dir(path)) return BCAT_NOTFOUND;
    FILE* fp=fopen(path,"rb"); if(!fp){ LOG("bcat: missing %s/%s\n",dir,name); return BCAT_NOTFOUND; }
    u64 size=plat_file_size(path); u8 digest[16]; int rc=bcat_digest(fp,size,digest);
    if(rc){ fclose(fp); return rc; } f->f=fp; f->size=size; memcpy(f->digest,digest,16);
    LOG("bcat: opened %s/%s (%llu bytes)\n",dir,name,(unsigned long long)size); return 0;
  }
  if(!f->f) return BCAT_NOTOPEN;
  switch(c->cmd){
    case 1: { if(c->raw_size<8) return BCAT_INVALID; u64 off=in64(c,0),a,n; buf_out(c,0,&a,&n);
      if(off>f->size || (i64)off<0 || (n && !a)) return BCAT_INVALID;
      if(n>f->size-off) n=f->size-off;
      if(n>0x7fffffff) return BCAT_INVALID;
      int got=n?plat_pread(f->f,GP(a),n,off):0; if(got<0 || (u64)got!=n) return BCAT_IO;
      out64(c,(u64)got); return 0; }
    case 2: out64(c,f->size); return 0;
    case 3: outbytes(c,f->digest,16); return 0;
  }
  return stub_ok(o,c);
}
static void bcat_dir_destroy(SvcObj* o){ BcatDir* d=o->data; free(d->entries); }
static int bcat_entry_cmp(const void* a,const void* b){ return strcmp(((const BcatEntry*)a)->name,((const BcatEntry*)b)->name); }
static int bcat_dir(SvcObj* o,IpcCtx* c){
  BcatDir* d=o->data;
  if(c->cmd==0){
    char name[32],path[1200]; if(!bcat_name(name,c->raw,c->raw_size) || !bcat_path(path,sizeof path,name,NULL)) return BCAT_INVALID;
    if(d->open) return BCAT_ALREADYOPEN;
    if(!plat_is_dir(path)) return BCAT_NOTFOUND;
    PDir scan; if(plat_dir_open(&scan,path)){ /* Windows FindFirstFile reports no entries for an empty directory. */
      d->open=1; return 0; }
    int rc=0;
    while(plat_dir_next(&scan)){
      if(scan.is_dir || !bcat_host_name(scan.name)) continue;
      BcatEntry e; memset(&e,0,sizeof e); strcpy(e.name,scan.name); e.size=scan.size;
      char file[1200]; if(!bcat_path(file,sizeof file,name,scan.name)){ rc=BCAT_INVALID; break; }
      FILE* fp=fopen(file,"rb"); if(!fp){ rc=BCAT_IO; break; } rc=bcat_digest(fp,e.size,e.digest); fclose(fp); if(rc) break;
      BcatEntry* entries=realloc(d->entries,(d->count+1ull)*sizeof e); if(!entries){ rc=BCAT_NOMEM; break; }
      d->entries=entries; d->entries[d->count++]=e;
    }
    plat_dir_close(&scan);
    if(rc){ free(d->entries); memset(d,0,sizeof *d); return rc; }
    if(d->count>1) qsort(d->entries,d->count,sizeof *d->entries,bcat_entry_cmp);
    d->open=1;
    LOG("bcat: directory %s: %u files\n",name,d->count); return 0;
  }
  if(!d->open) return BCAT_NOTOPEN;
  switch(c->cmd){
    case 1: { u64 a,n; buf_out(c,0,&a,&n); if(n && !a) return BCAT_INVALID;
      u64 count=n/sizeof(BcatEntry); if(count>d->count-d->pos) count=d->count-d->pos;
      if(count) memcpy(GP(a),d->entries+d->pos,(size_t)count*sizeof(BcatEntry));
      d->pos+=(u32)count; out32(c,(u32)count); return 0; }
    case 2: out32(c,d->count); return 0;
  }
  return stub_ok(o,c);
}
static int bcat_name_cmp(const void* a,const void* b){ return strcmp(a,b); }
static int bcat_storage(SvcObj* o,IpcCtx* c){
  switch(c->cmd){
    case 0: { SvcObj* f=svcobj_new("IDeliveryCacheFileService",bcat_file,sizeof(BcatFile)); f->destroy=bcat_file_destroy; out_obj(c,f); return 0; }
    case 1: { SvcObj* d=svcobj_new("IDeliveryCacheDirectoryService",bcat_dir,sizeof(BcatDir)); d->destroy=bcat_dir_destroy; out_obj(c,d); return 0; }
    case 10: {
      u64 a,n; buf_out(c,0,&a,&n); if(n && !a) return BCAT_INVALID;
      char path[1200]; if(!bcat_path(path,sizeof path,NULL,NULL)) return BCAT_INVALID;
      PDir scan; u32 count=0; char (*names)[32]=NULL; int rc=0;
      if(!plat_dir_open(&scan,path)){
        while(plat_dir_next(&scan)) if(scan.is_dir && bcat_host_name(scan.name)){
          void* p=realloc(names,(count+1ull)*32); if(!p){ rc=BCAT_NOMEM; break; } names=p;
          memset(names[count],0,32); strcpy(names[count++],scan.name);
        }
        plat_dir_close(&scan);
      }
      if(rc){ free(names); return rc; }
      if(count>1) qsort(names,count,32,bcat_name_cmp);
      if(count>n/32) count=(u32)(n/32);
      if(count) memcpy(GP(a),names,(size_t)count*32);
      free(names); out32(c,count);
      LOG("bcat: enumerated %u local delivery directories\n",count); return 0;
    }
  }
  return stub_ok(o,c);
}
static int bcat_progress(SvcObj* o,IpcCtx* c){
  switch(c->cmd){
    case 0: { KEvent* e=kevent_new("bcat progress",0); e->signaled=1; out_copy_h(c,ev_handle(e)); return 0; }
    case 1: { u64 a,n; buf_out(c,0,&a,&n); if(n && !a) return BCAT_INVALID;
      /* DeliveryCacheProgressImpl is 0x200 bytes. Never clear beyond that wire struct. */
      if(n>0x200) n=0x200;
      if(n){ memset(GP(a),0,(size_t)n); if(n>=4){ u32 done=9; memcpy(GP(a),&done,4); } } return 0; }
  }
  return stub_ok(o,c);
}
static int bcat_notifier(SvcObj* o,IpcCtx* c){
  if(c->cmd==0){ out_copy_h(c,ev_handle(kevent_new("bcat offline notifier",0))); return 0; }
  return stub_ok(o,c);
}
static int bcat_service(SvcObj* o,IpcCtx* c){
  switch(c->cmd){
    case 10100: case 10101: case 20100: case 20101: {
      char path[1200]; bcat_path(path,sizeof path,NULL,NULL);
      LOG("bcat: offline sync, local cache %s\n",plat_is_dir(path)?"present":"absent (no downloaded events)");
      out_obj(c,svcobj_new("IDeliveryCacheProgressService",bcat_progress,0)); return 0; }
    case 20300: out_obj(c,svcobj_new("INotifierService",bcat_notifier,0)); return 0;
    case 20301: out_obj(c,svcobj_new("IDeliveryTaskSuspensionService",bcat_notifier,0)); return 0;
    case 10200: case 30100: case 30200: case 30201: case 30202: case 30203: return 0; /* no network tasks */
  }
  return stub_ok(o,c);
}
static int bcat_disp(SvcObj* o,IpcCtx* c){
  switch(c->cmd){
    case 0: out_obj(c,svcobj_new("IBcatService",bcat_service,0)); return 0;
    case 2: if(in64(c,0)!=g_title_id) return BCAT_NOTFOUND; /* isolate other titles */
      /* fall through */
    case 1: out_obj(c,svcobj_new("IDeliveryCacheStorageService",bcat_storage,0)); return 0;
  }
  return stub_ok(o,c);
}
static SvcObj* new_bcat(void){ return svcobj_new("bcat",bcat_disp,0); }
