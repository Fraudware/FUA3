/* Virtual UDP sockets for co-op rooms (security plan: the game can only reach room members; net_room.c carries them between PCs).
   No real OS socket is ever opened for the game. Addresses 169.254.1.(node+1) map to room players;
   169.254.x.255 / 255.255.255.255 = everyone in the room. Anything else is unreachable.
   bsd:u command layout follows switchbrew libnx bsd.c; errno values are Linux numbering (as Ryujinx's bsd service); O_NONBLOCK 0x800. Only active with SWR_LDN_PROBE=1. */
#ifdef _WIN32
enum { E_BADF=9, E_INVAL=22, E_AGAIN=11, E_MSGSIZE=90, E_PROTONOSUPPORT=93, E_OPNOTSUPP=95, E_AFNOSUPPORT=97, E_ADDRINUSE=98,
       E_NETUNREACH=101, E_NOTCONN=107, E_MFILE=24, E_NOBUFS=105 };
#define VS_MAX 32
#define VS_FD0 3
#define VS_Q 64
#define VIP(n) (0xA9FE0100u|(u32)((n)+1))
typedef struct { u32 src_ip; u16 src_port; u16 len; u8 data[NR_DATA_MAX]; } VDgram;
typedef struct { int used, nonblock, bound, connected; u16 port, peer_port; u32 peer_ip; u32 rcvtimeo_ms; int head, count; VDgram* q; } VSock;
static VSock g_vs[VS_MAX]; static SRWLOCK g_vlk=SRWLOCK_INIT; static CONDITION_VARIABLE g_vcv=CONDITION_VARIABLE_INIT;
static u16 g_vport=49152; static int g_vinit; static u32 vst_drop, vst_maxq, vst_rcalls, vst_rdata; static ULONGLONG vst_last;

static void vs_enqueue_locked(u32 src_ip, u16 src_port, u16 dst_port, const u8* d, u32 n){
  for(int i=0;i<VS_MAX;i++){ VSock* s=&g_vs[i];
    if(!s->used || !s->bound || s->port!=dst_port || !s->q) continue;
    if(s->count>=VS_Q){ vst_drop++; continue; }                                      /* full queue: dropped, like UDP */
    VDgram* g=&s->q[(s->head+s->count)%VS_Q]; g->src_ip=src_ip; g->src_port=src_port; g->len=(u16)n; memcpy(g->data,d,n); s->count++; if((u32)s->count>vst_maxq) vst_maxq=(u32)s->count; }
}
static void vs_on_data(int src_node, uint16_t src_port, uint16_t dst_port, const uint8_t* d, uint32_t n){
  if(src_node<0 || src_node>=NR_MAX_NODES || n>NR_DATA_MAX) return;
  AcquireSRWLockExclusive(&g_vlk); vs_enqueue_locked(VIP(src_node),src_port,dst_port,d,n); ReleaseSRWLockExclusive(&g_vlk);
  WakeAllConditionVariable(&g_vcv);
}
static VSock* vs_get(u32 fd){ return fd>=VS_FD0 && fd<VS_FD0+VS_MAX && g_vs[fd-VS_FD0].used? &g_vs[fd-VS_FD0] : NULL; }
static void vs_reply(IpcCtx* c, int ret, int err){ out32(c,(u32)ret); out32(c,(u32)(ret<0? err : 0)); }
static int vs_read_addr(IpcCtx* c, int idx, u32* ip, u16* port){
  u64 a=0,s=0; buf_in(c,idx,&a,&s); if(s<8 || !ldn_guest_ok(a,8,PERM_R)) return -1;
  const u8* p=GP(a); if(p[1]!=2) return -2;                        /* AF_INET only */
  *port=(u16)(p[2]<<8|p[3]); *ip=(u32)p[4]<<24|(u32)p[5]<<16|(u32)p[6]<<8|p[7]; return 0;
}
static void vs_write_addr(IpcCtx* c, int idx, u32 ip, u16 port, u32* len_out){
  u64 a=0,s=0; buf_out(c,idx,&a,&s); *len_out=0;
  if(s<16 || !ldn_guest_ok(a,16,PERM_W)) return;
  u8* p=GP(a); memset(p,0,16); p[0]=16; p[1]=2; p[2]=(u8)(port>>8); p[3]=(u8)port; p[4]=(u8)(ip>>24); p[5]=(u8)(ip>>16); p[6]=(u8)(ip>>8); p[7]=(u8)ip; *len_out=16;
}
/* where does ip go? node, 0xFF = all, -1 = outside the room */
static int vs_route(u32 ip){
  if(ip==0xFFFFFFFFu || ((ip>>16)==0xA9FE && (ip&0xFF)==0xFF)) return 0xFF;
  if((ip&0xFFFFFF00u)==0xA9FE0100u && (ip&0xFF)>=1 && (ip&0xFF)<=NR_MAX_NODES) return (int)(ip&0xFF)-1;
  return -1;
}
static int vs_send(VSock* s, u32 ip, u16 port, const u8* d, u32 n, int* err){
  int me=nr_my_node(); int dst=vs_route(ip);
  if(n>NR_DATA_MAX){ *err=E_MSGSIZE; return -1; }
  if(me<0 || dst<0){ static int warned; if(!warned++) LOG("net: game tried to send outside the room; blocked\n"); *err=E_NETUNREACH; return -1; }
  if(!s->bound){ s->port=g_vport++; if(g_vport<49152) g_vport=49152; s->bound=1; }
  u16 sp=s->port;
  if(dst==me || dst==0xFF){ vs_enqueue_locked(VIP(me),sp,port,d,n); WakeAllConditionVariable(&g_vcv); }   /* BSD loops broadcasts back */
  if(dst!=me){ ReleaseSRWLockExclusive(&g_vlk); int r=nr_send(dst,sp,port,d,n); AcquireSRWLockExclusive(&g_vlk); if(r){ *err=E_NETUNREACH; return -1; } }
  return (int)n;
}
/* wait for data; timeout_ms <0 = until data (checked every 100 ms so a closed socket ends the wait) */
static int vs_wait_locked(u32 fd, int timeout_ms){
  ULONGLONG end=GetTickCount64()+(ULONGLONG)(timeout_ms<0? 0 : timeout_ms);
  for(;;){ VSock* s=vs_get(fd); if(!s) return -1; if(s->count) return 1;
    if(timeout_ms>=0 && GetTickCount64()>=end) return 0;
    SleepConditionVariableSRW(&g_vcv,&g_vlk,100,0); }
}
static int bsd_room(SvcObj* o, IpcCtx* c){ (void)o;
  if(!g_vinit){ g_vinit=1; nr_set_data_handler(vs_on_data); }
  u32 fd=in32(c,0); int ret=-1, err=E_BADF;
  AcquireSRWLockExclusive(&g_vlk);
  VSock* s=vs_get(fd);
  switch(c->cmd){
    case 0: case 1: ReleaseSRWLockExclusive(&g_vlk); out32(c,0); return 0;    /* RegisterClient, StartMonitoring */
    case 2: { /* Socket(domain, type, protocol) */
      u32 dom=in32(c,0), type=in32(c,4)&0xFF;
      if(dom!=2){ err=E_AFNOSUPPORT; break; }
      if(type!=2){ LOG("net: game asked for socket type %u (only UDP is supported)\n",type); err=E_PROTONOSUPPORT; break; }
      err=E_MFILE; for(int i=0;i<VS_MAX;i++) if(!g_vs[i].used){
        VDgram* q=calloc(VS_Q,sizeof *q); if(!q){ err=E_NOBUFS; break; }
        memset(&g_vs[i],0,sizeof g_vs[i]); g_vs[i].used=1; g_vs[i].q=q; ret=VS_FD0+i; break; }
      break; }
    case 13: { /* Bind(fd; addr) */
      u32 ip; u16 port; if(!s) break;
      if(vs_read_addr(c,0,&ip,&port)){ err=E_INVAL; break; }
      if(!port){ port=g_vport++; if(g_vport<49152) g_vport=49152; }
      int taken=0; for(int i=0;i<VS_MAX;i++) if(&g_vs[i]!=s && g_vs[i].used && g_vs[i].bound && g_vs[i].port==port) taken=1;
      if(taken){ err=E_ADDRINUSE; break; }
      s->port=port; s->bound=1; ret=0; break; }
    case 14: { /* Connect(fd; addr): remember the default destination */
      u32 ip; u16 port; if(!s) break;
      if(vs_read_addr(c,0,&ip,&port)){ err=E_INVAL; break; }
      if(vs_route(ip)<0){ err=E_NETUNREACH; break; }
      s->peer_ip=ip; s->peer_port=port; s->connected=1; ret=0; break; }
    case 11: case 10: case 24: { /* SendTo(fd, flags; data, addr), Send, Write */
      if(!s) break;
      u32 ip=s->peer_ip; u16 port=s->peer_port;
      if(c->cmd==11){ if(vs_read_addr(c,1,&ip,&port)){ err=E_INVAL; break; } }
      else if(!s->connected){ err=E_NOTCONN; break; }
      u64 a=0,n=0; buf_in(c,0,&a,&n);
      if(n>NR_DATA_MAX){ err=E_MSGSIZE; break; }
      if(n && !ldn_guest_ok(a,n,PERM_R)){ err=E_INVAL; break; }
      u8 tmp[NR_DATA_MAX]; if(n) memcpy(tmp,GP(a),(size_t)n);
      ret=vs_send(s,ip,port,tmp,(u32)n,&err); break; }
    case 9: case 8: case 25: { /* RecvFrom(fd, flags; data, addr), Recv, Read */
      if(!s) break;
      u32 flags= c->cmd==25? 0 : in32(c,4);
      if(!s->count){
        int nb=s->nonblock || (flags&0x80);
        int w=vs_wait_locked(fd, nb? 0 : (s->rcvtimeo_ms? (int)s->rcvtimeo_ms : -1));
        s=vs_get(fd); if(w<0 || !s){ err=E_BADF; break; }
        if(!w){ err=E_AGAIN; break; } }
      vst_rdata++;
      VDgram* g=&s->q[s->head];
      u64 a=0,cap=0; buf_out(c,0,&a,&cap);
      u32 n= g->len<cap? g->len : (u32)cap;
      if(n && !ldn_guest_ok(a,n,PERM_W)){ err=E_INVAL; break; }
      if(n) memcpy(GP(a),g->data,n);
      u32 ip=g->src_ip; u16 port=g->src_port;
      if(!(flags&2)){ s->head=(s->head+1)%VS_Q; s->count--; }       /* MSG_PEEK keeps it */
      ret=(int)n;
      if(c->cmd==9){ u32 al; vs_write_addr(c,1,ip,port,&al); ReleaseSRWLockExclusive(&g_vlk); vs_reply(c,ret,0); out32(c,al); return 0; }
      break; }
    case 6: { /* Poll(nfds, timeout; in pollfd[], out pollfd[]) */
      u32 nfds=in32(c,0); int timeout=(int)in32(c,4);
      u64 ia=0,is=0,oa=0,os=0; buf_in(c,0,&ia,&is); buf_out(c,0,&oa,&os);
      if(nfds>64 || (u64)nfds*8>is || (u64)nfds*8>os || (nfds && (!ldn_guest_ok(ia,nfds*8,PERM_R) || !ldn_guest_ok(oa,nfds*8,PERM_W)))){ err=E_INVAL; break; }
      u8 pf[64*8]; if(nfds) memcpy(pf,GP(ia),nfds*8);
      ULONGLONG end=GetTickCount64()+(ULONGLONG)(timeout<0? 0 : timeout);
      for(;;){
        int ready=0;
        for(u32 i=0;i<nfds;i++){ int32_t f; int16_t ev, rev=0; memcpy(&f,pf+i*8,4); memcpy(&ev,pf+i*8+4,2);
          VSock* v= f>=0? vs_get((u32)f) : NULL;
          if(f>=0 && !v) rev=0x20;                                  /* POLLNVAL */
          else if(v){ if((ev&0x41) && v->count) rev|=ev&0x41; if(ev&0x104) rev|=ev&0x104; }
          memcpy(pf+i*8+6,&rev,2); if(rev) ready++; }
        if(ready || (timeout>=0 && GetTickCount64()>=end)){ ret=ready; break; }
        SleepConditionVariableSRW(&g_vcv,&g_vlk,timeout<0? 100 : 20,0);
      }
      if(nfds) memcpy(GP(oa),pf,nfds*8);
      break; }
    case 20: { /* Fcntl(fd, cmd, flags): F_GETFL 3, F_SETFL 4, O_NONBLOCK 0x800 */
      if(!s) break; u32 cmd=in32(c,4), fl=in32(c,8);
      if(cmd==3) ret=s->nonblock? 0x800 : 0; else if(cmd==4){ s->nonblock=(fl&0x800)!=0; ret=0; } else ret=0;
      break; }
    case 21: { /* SetSockOpt(fd, level, name; value) */
      if(!s) break; u32 level=in32(c,4), name=in32(c,8);
      if(level==0xFFFF && name==0x1006){ u64 a=0,n=0; buf_in(c,0,&a,&n);   /* SO_RCVTIMEO: timeval s64 sec, s64 usec */
        if(n>=16 && ldn_guest_ok(a,16,PERM_R)){ int64_t sec, usec; memcpy(&sec,GP(a),8); memcpy(&usec,GP(a)+8,8);
          s->rcvtimeo_ms= sec<0? 0 : (u32)(sec>100000? 100000000 : sec*1000+usec/1000); } }
      ret=0; break; }
    case 17: { /* GetSockOpt(fd, level, name; out value) */
      if(!s) break; u64 a=0,n=0; buf_out(c,0,&a,&n); u32 len=0;
      if(n>=4 && ldn_guest_ok(a,4,PERM_W)){ memset(GP(a),0,4); len=4; }
      ReleaseSRWLockExclusive(&g_vlk); vs_reply(c,0,0); out32(c,len); return 0; }
    case 16: { /* GetSockName(fd; out addr) */
      if(!s) break; int me=nr_my_node(); u32 al;
      vs_write_addr(c,0,me<0? 0 : VIP(me),s->bound? s->port : 0,&al);
      ReleaseSRWLockExclusive(&g_vlk); vs_reply(c,0,0); out32(c,al); return 0; }
    case 22: if(s) ret=0; break;                                   /* Shutdown */
    case 26: if(s){ free(s->q); memset(s,0,sizeof *s); ret=0; WakeAllConditionVariable(&g_vcv); } break;   /* Close */
    default: { static u32 seen[16]; int k=0; while(k<16 && seen[k] && seen[k]!=c->cmd) k++;
      if(k<16 && !seen[k]){ seen[k]=c->cmd; LOG("net: game socket call %u not supported yet\n",c->cmd); }
      err=E_OPNOTSUPP; break; }
  }
  ReleaseSRWLockExclusive(&g_vlk);
  vs_reply(c,ret,err);
  if(c->cmd==9 || c->cmd==16 || c->cmd==17) out32(c,0);   /* these replies always carry a length */
  return 0;
}
#endif
