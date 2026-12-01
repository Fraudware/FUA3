/* LDN (the game's LOCAL wireless mode) on PC: lifecycle and states here, rooms and transport in net_room.c
   (this PC, the home network, the internet). Command/state contract: switchbrew/libnx nx/source/services/ldn.c.
   On with SWR_LDN_PROBE=1 (the default in main.c). */
typedef struct { PMutex lock; u32 state; KEvent* changed; u32 advertise_size; u8 advertise[0x180]; } LdnProbe;

/* Security plan: back up the whole save folder before any online session (once per run), keep the newest 5. */
#ifdef _WIN32
static int ldn_copy_tree(const wchar_t* src, const wchar_t* dst){
  if(!CreateDirectoryW(dst,NULL) && GetLastError()!=ERROR_ALREADY_EXISTS) return -1;
  wchar_t pat[1100]; WIN32_FIND_DATAW f; int bad=0;
  _snwprintf(pat,1100,L"%ls\\*",src); pat[1099]=0;
  HANDLE h=FindFirstFileW(pat,&f); if(h==INVALID_HANDLE_VALUE) return 0;
  do{
    if(!wcscmp(f.cFileName,L".") || !wcscmp(f.cFileName,L"..")) continue;
    if(f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;   /* never follow links out of the save folder */
    wchar_t s[1100], d[1100];
    _snwprintf(s,1100,L"%ls\\%ls",src,f.cFileName); s[1099]=0;
    _snwprintf(d,1100,L"%ls\\%ls",dst,f.cFileName); d[1099]=0;
    if(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) bad|=ldn_copy_tree(s,d);
    else if(!CopyFileW(s,d,FALSE)) bad=-1;
  }while(FindNextFileW(h,&f));
  FindClose(h); return bad;
}
static int ldn_wcmp(const void* a, const void* b){ return wcscmp((const wchar_t*)a,(const wchar_t*)b); }
static void ldn_delete_tree(const wchar_t* dir){
  wchar_t pat[1100]; WIN32_FIND_DATAW f; _snwprintf(pat,1100,L"%ls\\*",dir); pat[1099]=0;
  HANDLE h=FindFirstFileW(pat,&f);
  if(h!=INVALID_HANDLE_VALUE){ do{
    if(!wcscmp(f.cFileName,L".") || !wcscmp(f.cFileName,L"..")) continue;
    wchar_t s[1100]; _snwprintf(s,1100,L"%ls\\%ls",dir,f.cFileName); s[1099]=0;
    if((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(f.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) ldn_delete_tree(s);
    else if(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(s);
    else DeleteFileW(s);
  }while(FindNextFileW(h,&f)); FindClose(h); }
  RemoveDirectoryW(dir);
}
static void ldn_backup_saves(void){
  static int done; if(done) return; done=1;
  wchar_t base[1100], src[1100], root[1100], dst[1100];
  extern const char* save_root(void);
  if(!MultiByteToWideChar(CP_UTF8,0,save_root(),-1,base,1100)) return;
  size_t bl=wcslen(base); while(bl && (base[bl-1]==L'/' || base[bl-1]==L'\\')) base[--bl]=0;   /* ".../save" */
  _snwprintf(src,1100,L"%ls",base); src[1099]=0;
  _snwprintf(root,1100,L"%ls-backups",base); root[1099]=0;              /* ".../save-backups" next to it */
  if(GetFileAttributesW(src)==INVALID_FILE_ATTRIBUTES){ LOG("net: no save folder yet, nothing to back up\n"); return; }
  SYSTEMTIME t; GetLocalTime(&t);
  _snwprintf(dst,1100,L"%ls\\online-%04u%02u%02u-%02u%02u%02u",root,t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond); dst[1099]=0;
  CreateDirectoryW(root,NULL);
  int r=ldn_copy_tree(src,dst);
  LOG("net: save backup before online session %s\n", r? "INCOMPLETE" : "done");
  /* keep the newest 5 (names sort by time) */
  static wchar_t names[64][64]; int n=0; wchar_t pat[1100]; WIN32_FIND_DATAW f;
  _snwprintf(pat,1100,L"%ls\\online-*",root); pat[1099]=0;
  HANDLE h=FindFirstFileW(pat,&f);
  if(h!=INVALID_HANDLE_VALUE){ do{ if((f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcslen(f.cFileName)<64 && n<64) wcscpy(names[n++],f.cFileName); }while(FindNextFileW(h,&f)); FindClose(h); }
  qsort(names,(size_t)n,sizeof names[0],ldn_wcmp);
  for(int i=0;i+5<n;i++){ wchar_t old[1100]; _snwprintf(old,1100,L"%ls\\%ls",root,names[i]); old[1099]=0; ldn_delete_tree(old); }
}
#else
static void ldn_backup_saves(void){ LOG("net: save backup not implemented on this platform\n"); }
#endif

/* guest range check: whole range inside one mapped block with the needed permission */
static int ldn_guest_ok(u64 address, u64 size, u32 perm){
  if(!size || address>=AS_SIZE || size>AS_SIZE-address) return 0;
  MemBlock b; mem_query(address,&b);
  return (b.perm&perm)==perm && address>=b.addr && address-b.addr<=b.size && size<=b.size-(address-b.addr);
}
#ifdef _WIN32
#include "net_room.h"
static void ldn_notify(void* ev){ kevent_signal((KEvent*)ev); }
#endif

static void ldn_probe_destroy(SvcObj* o){
  LdnProbe* p=o->data;
  kobj_unref(&p->changed->o);
}
static int ldn_probe_user(SvcObj* o, IpcCtx* c){
  LdnProbe* p=o->data;
  int rc=0;
  pm_lock(&p->lock);
  LOG("ldn.probe: cmd=%u state=%u\n",c->cmd,p->state);
  switch(c->cmd){
    case 0: out32(c,p->state); break; /* GetState must contain a u32. */
    case 3: out8(c,0); out8(c,0); break; /* s16: no remote connection has existed. */
    case 100: out_copy_h(c,ev_handle(p->changed)); break;
    case 400: case 402:
      if(!p->state){ p->state=1; kevent_signal(p->changed); }
      break;
    case 401:
#ifdef _WIN32
      if(p->state==3 || p->state==5) nr_stop();
#endif
      if(p->state){ p->state=0; kevent_signal(p->changed); }
      p->advertise_size=0; memset(p->advertise,0,sizeof p->advertise);
      break;
    case 200: case 300: /* Open the virtual host/client interface, not a room. */
      if(p->state!=1){ rc=RC(203,1); break; }
      ldn_backup_saves();
      p->state=c->cmd==200 ? 2 : 4;
      kevent_signal(p->changed);
      break;
    case 201: case 301:
      if(c->cmd==201 ? (p->state!=2 && p->state!=3) : (p->state!=4 && p->state!=5)){ rc=RC(203,1); break; }
#ifdef _WIN32
      if(p->state==3 || p->state==5) nr_stop();
#endif
      p->state=1;
      p->advertise_size=0; memset(p->advertise,0,sizeof p->advertise);
      kevent_signal(p->changed);
      break;
    case 206: { /* Room metadata (advertisement): kept here and sent to the room once it is open */
      u64 address=0,size=0;
      if((p->state!=2 && p->state!=3) || !buf_in(c,0,&address,&size) || size>sizeof p->advertise){ rc=RC(203,1); break; }
      if(size){
        MemBlock block;
        if(address>=AS_SIZE || size>AS_SIZE-address){ rc=RC(203,1); break; }
        mem_query(address,&block);
        if(!(block.perm&PERM_R) || address<block.addr || address-block.addr>block.size || size>block.size-(address-block.addr)){
          rc=RC(203,1); break;
        }
        memcpy(p->advertise,GP(address),(size_t)size);
      }
      memset(p->advertise+size,0,sizeof p->advertise-(size_t)size);
      p->advertise_size=(u32)size;
      LOG("ldn.probe: retained %u advertisement bytes locally\n",p->advertise_size);
#ifdef _WIN32
      if(p->state==3) nr_host_set_adv(p->advertise,p->advertise_size);
#endif
      break;
    }
#ifdef _WIN32
    case 202: { /* CreateNetwork: SecurityConfig 0x44, UserConfig 0x30, pad 4, NetworkConfig 0x20 */
      if(p->state!=2 || c->raw_size<0x98){ rc=RC(203,1); break; }
      NrHostConfig cfg; memset(&cfg,0,sizeof cfg);
      memcpy(&cfg.security_mode,c->raw,2); memcpy(cfg.nick,c->raw+0x44,0x20); cfg.nick[0x1F]=0;
      const u8* nc=c->raw+0x78; memcpy(cfg.intent,nc,0x10); memcpy(&cfg.channel,nc+0x10,2); cfg.node_max=nc[0x12]; memcpy(&cfg.version,nc+0x14,2);
      nr_set_notify(ldn_notify,p->changed);
      if(nr_host_start(&cfg,p->advertise,p->advertise_size)){ rc=RC(203,1); break; }
      p->state=3; kevent_signal(p->changed); break; }
    case 204: /* DestroyNetwork */
      if(p->state!=3){ rc=RC(203,1); break; }
      nr_stop(); p->state=2; kevent_signal(p->changed); break;
    case 207: /* SetStationAcceptPolicy: 0 accept all */
      if(p->state==3) nr_host_set_accept(in8(c,0)==0);
      break;
    case 205: case 208: case 209: case 104: break;   /* Reject, accept filter entries, controller restriction: accepted, no effect yet */
    case 102: case 103: { /* Scan: s16 channel, pad 6, ScanFilter 0x60; out NetworkInfo[], s16 count */
      if(p->state!=4 && p->state!=5){ rc=RC(203,1); break; }
      u64 a=0,s=0; buf_out(c,0,&a,&s);
      int max=(int)(s/NR_INFO); if(max>NR_MAX_SCAN) max=NR_MAX_SCAN;
      static u8 found[NR_MAX_SCAN][NR_INFO];
      int n= max>0 && ldn_guest_ok(a,(u64)max*NR_INFO,PERM_W)? nr_scan(c->raw_size>=0x68? c->raw+8 : NULL,found,max) : 0;
      if(n) memcpy(GP(a),found,(size_t)n*NR_INFO);
      out32(c,(u32)n); break; }
    case 302: case 303: { /* Connect: SecurityConfig 0x44, UserConfig 0x30, u32 version, u32 option; in NetworkInfo */
      if(p->state!=4 || c->raw_size<0x7C){ rc=RC(203,1); break; }
      u64 a=0,s=0; buf_in(c,0,&a,&s);
      if(s<NR_INFO || !ldn_guest_ok(a,NR_INFO,PERM_R)){ rc=RC(203,1); break; }
      u8 info[NR_INFO]; memcpy(info,GP(a),NR_INFO);
      char nick[0x20]; memcpy(nick,c->raw+0x44,0x20); nick[0x1F]=0; u16 ver; memcpy(&ver,c->raw+0x74,2);
      nr_set_notify(ldn_notify,p->changed);
      pm_unlock(&p->lock);                 /* the handshake waits up to 3 s; don't block other LDN calls */
      int r=nr_connect(info,nick,ver);
      pm_lock(&p->lock);
      if(r || p->state!=4){ if(!r) nr_stop(); rc=RC(203,64); break; }
      p->state=5; kevent_signal(p->changed); break; }
    case 304: /* Disconnect */
      if(p->state!=5){ rc=RC(203,1); break; }
      nr_stop(); p->state=4; kevent_signal(p->changed); break;
    case 1: case 101: { /* GetNetworkInfo / GetNetworkInfoLatestUpdate */
      if(p->state==5 && nr_lost()){ nr_stop(); p->state=4; kevent_signal(p->changed); }
      u8 info[NR_INFO];
      if((p->state!=3 && p->state!=5) || nr_get_info(info)){ rc=RC(203,32); break; }
      u64 a=0,s=0; buf_out(c,0,&a,&s);
      if(s<NR_INFO || !ldn_guest_ok(a,NR_INFO,PERM_W)){ rc=RC(203,1); break; }
      memcpy(GP(a),info,NR_INFO);
      if(c->cmd==101){ u8 up[NR_MAX_NODES]; nr_take_updates(up); u64 b=0,bs=0; buf_out(c,1,&b,&bs);
        u64 n=bs/8; if(n>NR_MAX_NODES) n=NR_MAX_NODES;
        if(n && ldn_guest_ok(b,n*8,PERM_W)){ memset(GP(b),0,(size_t)n*8); for(u64 i=0;i<n;i++) GP(b)[i*8]=up[i]; } }
      break; }
    case 2: { /* GetIpv4Address: address, netmask */
      int node=nr_my_node();
      if(node<0){ rc=RC(203,32); break; }
      out32(c,0xA9FE0100u|(u32)(node+1)); out32(c,0xFFFF0000u); break; }
    case 4: { /* GetSecurityParameter: 0x10 security parameter + session ID */
      u8 info[NR_INFO]; if(nr_get_info(info)){ rc=RC(203,32); break; }
      outbytes(c,info+0x50,0x10); outbytes(c,info+0x10,0x10); break; }
    case 5: { /* GetNetworkConfig: intent 0x10, channel, node max, version */
      u8 info[NR_INFO]; if(nr_get_info(info)){ rc=RC(203,32); break; }
      u8 cfgout[0x20]; memset(cfgout,0,sizeof cfgout); memcpy(cfgout,info,0x10); memcpy(cfgout+0x10,info+0x48,2); cfgout[0x12]=info[0x66]; memcpy(cfgout+0x14,info+0x68+0x2E,2);
      outbytes(c,cfgout,sizeof cfgout); break; }
#endif
    default:
      /* Explicit diagnostic error, not an asserted Nintendo result mapping.
         In particular CreateNetwork/Connect cannot succeed without transport. */
      LOG("ldn.probe: unsupported cmd=%u state=%u raw_size=%u\n",c->cmd,p->state,c->raw_size);
      rc=RC(203,1); break;
  }
  pm_unlock(&p->lock);
  return rc;
}
static SvcObj* new_ldn_probe_user(void){
  SvcObj* o=svcobj_new("IUserLocalCommunicationService",ldn_probe_user,sizeof(LdnProbe));
  LdnProbe* p=o->data;
  pm_init(&p->lock);
  p->changed=kevent_new("ldn probe state",0);
  kobj_ref(&p->changed->o); /* Keep alive independently of copied guest handles. */
  o->destroy=ldn_probe_destroy;
  LOG("ldn.probe: co-op rooms enabled (this PC, home network, internet)\n");
  return o;
}
