/* PC rooms for LOCAL mode. See net_room.h. Windows only for now. */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "net_room.h"
#include "net_secure.h"
#include "net_upnp.h"
#include "achievements.h"
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR,12)
#endif

extern void logf_(int lvl, const char* fmt, ...);
#define NLOG(...) logf_(1,__VA_ARGS__)   /* never logs addresses, names or passwords */

/* NetworkInfo offsets (libnx ldn.h) */
#define O_SESSION 0x10
#define O_BSSID 0x20
#define O_SSID_LEN 0x26
#define O_SSID 0x27
#define O_CHANNEL 0x48
#define O_LINK 0x4A
#define O_NETTYPE 0x4B
#define O_SECPARAM 0x50
#define O_SECMODE 0x60
#define O_ACCEPT 0x62
#define O_NODEMAX 0x66
#define O_NODECOUNT 0x67
#define O_NODES 0x68
#define O_ADVSIZE 0x26A
#define O_ADV 0x26C
#define ADV_MAX 0x180
#define NODE_SZ 0x40

/* 0x22/0x23: network rooms (step 3). The probe is padded to the answer's size, so a forged sender address can't
   make a host send more than it received (no reflection amplification). Older builds used 0x20/0x21 and ignore these. */
enum { T_PROBE = 0x22, T_ROOM = 0x23 };
enum { M_JOIN = 1, M_INFO = 2, M_LEAVE = 3, M_PING = 4, M_REJECT = 5, M_DATA = 6 };
/* M_DATA: type, src node, dst node (0xFF all), src port (2), dst port (2), payload */
static void (*g_data)(int, uint16_t, uint16_t, const uint8_t*, uint32_t);
void nr_set_data_handler(void (*fn)(int, uint16_t, uint16_t, const uint8_t*, uint32_t)){ g_data=fn; }
static uint64_t st_tx, st_rx, st_txb, st_rxb, st_fwd, st_last;
static void deliver(const uint8_t* m, int k){ st_rx++; st_rxb+=(uint64_t)k; uint16_t sp, dp; memcpy(&sp,m+3,2); memcpy(&dp,m+5,2); if(g_data) g_data(m[1],sp,dp,m+7,(uint32_t)(k-7)); }
#define ROOM_LEN (6 + 16 + NS_ROOM + NS_PUB + NR_INFO)
#define PROBE_LEN ROOM_LEN
#define PEER_TIMEOUT_MS 10000
#define HS_TIMEOUT_MS 5000
#define PING_MS 1000

typedef struct {
  int used, ready, node; struct sockaddr_in addr;
  NsHostHs hs; NsSession s; uint64_t last_ms, born_ms; NsBucket bucket;
  uint8_t hello[NS_HELLO_LEN], reply[NS_REPLY_LEN];   /* a resent hello (lost packet) gets the same reply again */
} Peer;
typedef struct { struct sockaddr_in addr; uint8_t room[NS_ROOM], pub[NS_PUB], info[NR_INFO]; } ScanHit;

static CRITICAL_SECTION g_lk; static int g_inited;
static SOCKET g_sock = INVALID_SOCKET, g_hsock = INVALID_SOCKET; static int g_hport;
static int g_port0 = NR_PORT0;   /* FUA3.ini online_port (SWR_ROOM_PORT): the host uses the first free of port0..+7 */
static enum { R_NONE, R_HOST, R_JOIN } g_role;
/* host */
static NsKeyPair g_key; static int g_have_key; static uint8_t g_room[NS_ROOM], g_pwkey[32];
static Peer g_peers[NR_MAX_NODES]; static int g_accept = 1; static NsBucket g_probe_bucket, g_hello_bucket;
/* both */
static uint8_t g_info[NR_INFO]; static int g_my_node = -1; static uint8_t g_updates[NR_MAX_NODES];
static void (*g_notify)(void*); static void* g_notify_arg;
/* joiner */
static ScanHit g_hits[NR_MAX_SCAN]; static int g_nhits; static uint8_t g_scan_nonce[16];
static struct sockaddr_in g_host_addr; static NsClientHs g_chs; static NsSession g_cs; static int g_c_ready, g_lost;
static uint64_t g_host_last_ms, g_ping_ms; static char g_nick[0x20]; static uint16_t g_version;
static uint8_t g_hello[NS_HELLO_LEN], g_fin[NS_FINISH_LEN];   /* kept for resending while joining */

/* FUA3.ini online_password: "dpapi:<hex>" (saved by the launcher, readable only by this Windows account) or plain */
#include <wincrypt.h>
int room_password_decode(const char* v, char* out, int cap){
  if(!v || cap<1) return -1;
  if(_strnicmp(v,"dpapi:",6)){ snprintf(out,(size_t)cap,"%s",v); return 0; }
  const char* h=v+6; size_t n=strlen(h)/2; if(!n || n>2048) return -1;
  BYTE* raw=malloc(n); if(!raw) return -1;
  for(size_t i=0;i<n;i++){ unsigned x; if(sscanf(h+2*i,"%2x",&x)!=1){ free(raw); return -1; } raw[i]=(BYTE)x; }
  DATA_BLOB in={(DWORD)n,raw}, outb={0,NULL}; int rc=-1;
  if(CryptUnprotectData(&in,NULL,NULL,NULL,NULL,CRYPTPROTECT_UI_FORBIDDEN,&outb)){
    if(outb.cbData<(DWORD)cap){ memcpy(out,outb.pbData,outb.cbData); out[outb.cbData]=0; rc=0; }
    SecureZeroMemory(outb.pbData,outb.cbData); LocalFree(outb.pbData); }
  free(raw); return rc;
}

static uint64_t now_ms(void){ return GetTickCount64(); }
static void notify(void){ if(g_notify) g_notify(g_notify_arg); }
static void send_to(SOCKET s, const struct sockaddr_in* a, const void* p, int n){ sendto(s,(const char*)p,n,0,(const struct sockaddr*)a,sizeof *a); }
static int same_addr(const struct sockaddr_in* a, const struct sockaddr_in* b){ return a->sin_addr.s_addr==b->sin_addr.s_addr && a->sin_port==b->sin_port; }

static void password_key(const uint8_t room[NS_ROOM], uint8_t out[32]){
  const char* pw=getenv("SWR_ROOM_PASSWORD");    /* optional; empty = public room, joiner pins the host key */
  ns_password_key(pw? pw : "",room,out);
}
static void seal_send(SOCKET s, NsSession* ss, const struct sockaddr_in* a, const uint8_t* m, size_t n){
  uint8_t pkt[NS_MAX_PACKET]; int k=ns_seal(ss,m,n,pkt,sizeof pkt); if(k>0) send_to(s,a,pkt,k);
}

/* ---- host ---- */
static int node_count(void){ int n=1; for(int i=0;i<NR_MAX_NODES;i++) if(g_peers[i].used && g_peers[i].ready) n++; return n; }
static void set_node(int node, int on, const char* nick, uint16_t ver){
  uint8_t* d=g_info+O_NODES+node*NODE_SZ; memset(d,0,NODE_SZ);
  if(!on) return;
  uint32_t ip=0xA9FE0100u|(uint32_t)(node+1); memcpy(d,&ip,4);           /* 169.254.1.(node+1) */
  d[4]=0x02; d[5]=0; memcpy(d+6,g_info+O_BSSID+2,3); d[9]=(uint8_t)node;    /* local MAC, unique per room */
  d[0xA]=(uint8_t)node; d[0xB]=1; memcpy(d+0xC,nick,0x20); d[0xC+0x1F]=0; memcpy(d+0x2E,&ver,2);
}
static void broadcast_info(void){
  g_info[O_NODECOUNT]=(uint8_t)node_count();
  for(int i=0;i<NR_MAX_NODES;i++){ Peer* p=&g_peers[i]; if(!p->used || !p->ready) continue;
    uint8_t m[2+NR_INFO]; m[0]=M_INFO; m[1]=(uint8_t)p->node; memcpy(m+2,g_info,NR_INFO); seal_send(g_hsock,&p->s,&p->addr,m,sizeof m); }
}
static void drop_peer(Peer* p, int tell){
  if(tell && p->ready){ uint8_t m=M_LEAVE; seal_send(g_hsock,&p->s,&p->addr,&m,1); }
  int was=p->ready, node=p->node; ns_session_free(&p->s); memset(p,0,sizeof *p);
  if(was){ set_node(node,0,NULL,0); if(node<NR_MAX_NODES) g_updates[node]=2; broadcast_info(); notify(); NLOG("net: player %d left\n",node); }
}
static void host_packet(const struct sockaddr_in* from, const uint8_t* b, int n){
  uint64_t t=now_ms();
  if(n==PROBE_LEN && b[2]==T_PROBE){
    if(!ns_bucket_take(&g_probe_bucket,1,t)) return;
    uint8_t r[ROOM_LEN]; r[0]='M'; r[1]=1; r[2]=T_ROOM; r[3]=r[4]=r[5]=0;
    memcpy(r+6,b+6,16); memcpy(r+22,g_room,NS_ROOM); memcpy(r+22+NS_ROOM,g_key.pub,NS_PUB);
    g_info[O_NODECOUNT]=(uint8_t)node_count(); memcpy(r+22+NS_ROOM+NS_PUB,g_info,NR_INFO);
    send_to(g_hsock,from,r,sizeof r); return; }
  Peer* p=NULL; for(int i=0;i<NR_MAX_NODES;i++) if(g_peers[i].used && same_addr(&g_peers[i].addr,from)) p=&g_peers[i];
  if(n==NS_HELLO_LEN && b[2]==1){
    if(p && p->s.ready) return;                                 /* connected players can't be reset this way */
    if(p && !memcmp(p->hello,b,NS_HELLO_LEN)){                  /* the same hello again: our reply was lost */
      if(ns_bucket_take(&g_hello_bucket,1,t)){ send_to(g_hsock,from,p->reply,NS_REPLY_LEN); }
      return; }
    if(!ns_bucket_take(&g_hello_bucket,1,t)) return;
    if(p) memset(p,0,sizeof *p);                               /* a retry replaces this address's unfinished handshake */
    p=NULL;
    int slots=0; for(int i=0;i<NR_MAX_NODES;i++) slots+=g_peers[i].used;
    if(slots>=g_info[O_NODEMAX]-1) return;
    for(int i=0;i<NR_MAX_NODES;i++) if(!g_peers[i].used){ p=&g_peers[i]; break; }
    if(!p) return;
    uint8_t reply[NS_REPLY_LEN];
    if(ns_host_reply(&g_key,g_room,g_pwkey,b,(size_t)n,&p->hs,reply)) return;
    p->used=1; p->addr=*from; p->born_ms=p->last_ms=t; ns_bucket_init(&p->bucket,1500,600,t);
    memcpy(p->hello,b,NS_HELLO_LEN); memcpy(p->reply,reply,NS_REPLY_LEN);
    send_to(g_hsock,from,reply,sizeof reply); return; }
  if(!p) return;
  if(n==NS_FINISH_LEN && b[2]==3 && !p->s.ready){
    if(ns_host_accept(&p->hs,b,(size_t)n,&p->s)){ NLOG("net: a join attempt failed the handshake (wrong password?)\n"); memset(p,0,sizeof *p); }
    else p->last_ms=t;
    return; }
  if(!p->s.ready || !ns_bucket_take(&p->bucket,1,t)) return;
  uint8_t m[NS_MAX_PAYLOAD]; int k=ns_open(&p->s,b,(size_t)n,m,sizeof m); if(k<1) return;
  p->last_ms=t;
  if(m[0]==M_JOIN && k==1+0x20+2 && p->ready){                /* a resent join: the room info we sent was lost */
    uint8_t r[2+NR_INFO]; r[0]=M_INFO; r[1]=(uint8_t)p->node; g_info[O_NODECOUNT]=(uint8_t)node_count(); memcpy(r+2,g_info,NR_INFO);
    seal_send(g_hsock,&p->s,&p->addr,r,sizeof r); return; }
  if(m[0]==M_JOIN && k==1+0x20+2 && !p->ready){
    int node=-1; for(int i=1;i<g_info[O_NODEMAX] && i<NR_MAX_NODES;i++){ int taken=0; for(int j=0;j<NR_MAX_NODES;j++) if(g_peers[j].used && g_peers[j].ready && g_peers[j].node==i) taken=1; if(!taken){ node=i; break; } }
    if(!g_accept || node<0){ uint8_t r=M_REJECT; seal_send(g_hsock,&p->s,from,&r,1); ns_session_free(&p->s); memset(p,0,sizeof *p); return; }
    char nick[0x20]; memcpy(nick,m+1,0x20); nick[0x1F]=0;
    for(int i=0;i<0x20 && nick[i];i++) if((unsigned char)nick[i]<0x20) nick[i]='?';   /* no control characters */
    uint16_t ver; memcpy(&ver,m+1+0x20,2);
    p->ready=1; p->node=node; set_node(node,1,nick,ver); g_updates[node]=1;
    broadcast_info(); notify(); NLOG("net: player %d joined\n",node); ach_event("coop_pc_host"); return; }
  if(m[0]==M_LEAVE && k==1){ drop_peer(p,0); return; }
  if(m[0]==M_DATA && k>=7 && p->ready){
    m[1]=(uint8_t)p->node;                                   /* a player can't pretend to be another */
    if(m[2]==0 || m[2]==0xFF) deliver(m,k);
    for(int i=0;i<NR_MAX_NODES;i++){ Peer* q=&g_peers[i];   /* star layout: the host forwards */
      if(q==p || !q->used || !q->ready || (m[2]!=0xFF && m[2]!=q->node)) continue;
      seal_send(g_hsock,&q->s,&q->addr,m,(size_t)k); st_fwd++; }
    return; }
}

/* ---- joiner ---- */
static void join_packet(const struct sockaddr_in* from, const uint8_t* b, int n){
  if(n==ROOM_LEN && b[2]==T_ROOM && !memcmp(b+6,g_scan_nonce,16)){
    if(g_nhits>=NR_MAX_SCAN) return;
    /* the same room can answer on several paths (this PC, the home network, the internet address): list it once,
       keeping the first path that answered (the nearest) */
    for(int i=0;i<g_nhits;i++) if(same_addr(&g_hits[i].addr,from) || !memcmp(g_hits[i].info+O_SESSION,b+22+NS_ROOM+NS_PUB+O_SESSION,16)) return;
    ScanHit* h=&g_hits[g_nhits++]; h->addr=*from; memcpy(h->room,b+22,NS_ROOM); memcpy(h->pub,b+22+NS_ROOM,NS_PUB);
    memcpy(h->info,b+22+NS_ROOM+NS_PUB,NR_INFO); return; }
  if(g_role!=R_JOIN || !same_addr(from,&g_host_addr)) return;
  if(n==NS_REPLY_LEN && b[2]==2 && !g_cs.ready){              /* (a repeated reply after finishing is ignored) */
    uint8_t fin[NS_FINISH_LEN];
    if(ns_client_finish(&g_chs,b,(size_t)n,fin,&g_cs)){ NLOG("net: the room refused the handshake (wrong password or not the listed host)\n"); g_lost=1; notify(); return; }
    send_to(g_sock,&g_host_addr,fin,sizeof fin); memcpy(g_fin,fin,sizeof fin);
    uint8_t m[1+0x20+2]; m[0]=M_JOIN; memcpy(m+1,g_nick,0x20); memcpy(m+1+0x20,&g_version,2); seal_send(g_sock,&g_cs,&g_host_addr,m,sizeof m);
    g_host_last_ms=now_ms(); return; }
  if(!g_cs.ready) return;
  uint8_t m[NS_MAX_PAYLOAD]; int k=ns_open(&g_cs,b,(size_t)n,m,sizeof m); if(k<1) return;
  g_host_last_ms=now_ms();
  if(m[0]==M_INFO && k==2+NR_INFO){
    uint8_t old[NR_INFO]; memcpy(old,g_info,NR_INFO); memcpy(g_info,m+2,NR_INFO);
    for(int i=0;i<NR_MAX_NODES;i++){ int a=old[O_NODES+i*NODE_SZ+0xB], c=g_info[O_NODES+i*NODE_SZ+0xB]; if(a!=c) g_updates[i]=c? 1 : 2; }
    if(!g_c_ready){ g_c_ready=1; g_my_node=m[1]; NLOG("net: joined the room as player %d\n",g_my_node); ach_event("coop_pc_join"); }
    notify(); return; }
  if(m[0]==M_DATA && k>=7 && g_c_ready){ deliver(m,k); return; }
  if((m[0]==M_LEAVE || m[0]==M_REJECT) && k==1){ NLOG("net: %s\n",m[0]==M_REJECT? "the room is full or not accepting players" : "the host closed the room"); g_lost=1; notify(); }
}

static void tick(void){
  uint64_t t=now_ms(); uint8_t ping=M_PING;
  if(g_role==R_HOST){
    for(int i=0;i<NR_MAX_NODES;i++){ Peer* p=&g_peers[i]; if(!p->used) continue;
      if(!p->s.ready && t-p->born_ms>HS_TIMEOUT_MS){ memset(p,0,sizeof *p); continue; }
      if(t-p->last_ms>PEER_TIMEOUT_MS){ drop_peer(p,1); continue; }
      if(p->ready && t-g_ping_ms>=PING_MS) seal_send(g_hsock,&p->s,&p->addr,&ping,1); }
  } else if(g_role==R_JOIN && g_cs.ready && !g_lost){
    if(t-g_host_last_ms>PEER_TIMEOUT_MS){ NLOG("net: lost the host\n"); g_lost=1; notify(); }
    else if(t-g_ping_ms>=PING_MS) seal_send(g_sock,&g_cs,&g_host_addr,&ping,1);
  }
  if(t-g_ping_ms>=PING_MS) g_ping_ms=t;
  if(g_role!=R_NONE && t-st_last>=5000){ if(st_tx||st_rx) NLOG("net: last 5 s: sent %llu (%llu bytes), received %llu (%llu bytes), forwarded %llu\n",
      (unsigned long long)st_tx,(unsigned long long)st_txb,(unsigned long long)st_rx,(unsigned long long)st_rxb,(unsigned long long)st_fwd);
    st_tx=st_rx=st_txb=st_rxb=st_fwd=0; st_last=t; }
}

static DWORD WINAPI net_thread(LPVOID unused){ (void)unused;
  static uint8_t buf[2048];
  for(;;){
    fd_set rs; FD_ZERO(&rs); FD_SET(g_sock,&rs);
    EnterCriticalSection(&g_lk); SOCKET hs=g_hsock; LeaveCriticalSection(&g_lk);
    if(hs!=INVALID_SOCKET) FD_SET(hs,&rs);
    struct timeval tv={0,100000};
    int r=select(0,&rs,NULL,NULL,&tv);
    EnterCriticalSection(&g_lk);
    if(r>0){
      SOCKET ss[2]={g_sock,hs};
      for(int k=0;k<2;k++){ if(ss[k]==INVALID_SOCKET || !FD_ISSET(ss[k],&rs)) continue;
        struct sockaddr_in from; int fl=sizeof from;
        int n=recvfrom(ss[k],(char*)buf,sizeof buf,0,(struct sockaddr*)&from,&fl);
        if(n<6 || n>(int)sizeof buf || fl!=(int)sizeof from || buf[0]!='M' || buf[1]!=1) continue;   /* junk: dropped before any parsing */
        if(!from.sin_port || from.sin_addr.s_addr==INADDR_ANY || from.sin_addr.s_addr==INADDR_BROADCAST) continue;   /* no reply can go there */
        if(ss[k]==g_hsock && g_role==R_HOST) host_packet(&from,buf,n);
        else if(ss[k]==g_sock) join_packet(&from,buf,n);
      }
    }
    tick();
    LeaveCriticalSection(&g_lk);
  }
  return 0;
}

/* step 3: every network (this PC, the home network, the internet through the router). Each packet still has to pass
   the size checks, rate limits and the encrypted handshake before the game sees anything. */
static SOCKET udp_bind(int port){
  SOCKET s=socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP); if(s==INVALID_SOCKET) return s;
  struct sockaddr_in a; memset(&a,0,sizeof a); a.sin_family=AF_INET; a.sin_addr.s_addr=htonl(INADDR_ANY); a.sin_port=htons((u_short)port);
  BOOL excl=TRUE; setsockopt(s,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,(const char*)&excl,sizeof excl);
  BOOL bc=TRUE; setsockopt(s,SOL_SOCKET,SO_BROADCAST,(const char*)&bc,sizeof bc);   /* room search on the home network */
  /* a "port unreachable" answer from a PC that left would otherwise make Windows fail the next receive (WSAECONNRESET) */
  BOOL no=FALSE; DWORD got=0; WSAIoctl(s,SIO_UDP_CONNRESET,&no,sizeof no,NULL,0,&got,NULL,NULL);
  if(bind(s,(struct sockaddr*)&a,sizeof a)){ closesocket(s); return INVALID_SOCKET; }
  return s;
}

/* ---- the router port while hosting (UPnP, FUA3.ini online_upnp) ---- */
static HANDLE g_upnp_thread, g_upnp_stop; static volatile LONG g_upnp_port;
static DWORD WINAPI upnp_worker(LPVOID arg){
  int port=(int)(INT_PTR)arg; UpnpIgd igd; int mapped=0;
  if(upnp_find(&igd,2500)){ NLOG("net: no UPnP router answered: friends on the internet need UDP port %d forwarded to this PC\n",port); return 0; }
  char ext[64]="";
  int have_ext=!upnp_external_ip(&igd,ext,sizeof ext);
  for(;;){
    if(!upnp_add_udp(&igd,port,"FUA3 co-op")){ if(!mapped) NLOG("net: router port %d opened for this room (UPnP)%s\n",port,
                                                              have_ext && upnp_ip_is_private(ext)? "; but the router is itself behind another network (carrier-grade NAT): internet friends can't reach it, let them host" : ""); mapped=1; }
    else if(!mapped){ NLOG("net: the router refused to open port %d (UPnP): forward UDP port %d to this PC by hand for internet friends\n",port,port); }
    if(WaitForSingleObject(g_upnp_stop,20*60*1000)==WAIT_OBJECT_0) break;    /* renew well inside a 2 h lease */
  }
  if(mapped){ upnp_delete_udp(&igd,port); NLOG("net: router port %d closed\n",port); }
  return 0;
}
/* stop = ask the worker to close the port and end (it does so on its own; the game isn't held up) */
static void upnp_stop(void){ if(g_upnp_thread) SetEvent(g_upnp_stop); }
static void upnp_start(int port){
  const char* e=getenv("SWR_ROOM_UPNP"); if(e && !strcmp(e,"0")) return;
  if(!g_upnp_stop) g_upnp_stop=CreateEventA(NULL,TRUE,FALSE,NULL);
  if(!g_upnp_stop) return;
  if(g_upnp_thread){   /* a previous room's worker: let it finish closing its port first, so it can't close the new one */
    SetEvent(g_upnp_stop); WaitForSingleObject(g_upnp_thread,6000); CloseHandle(g_upnp_thread); g_upnp_thread=NULL; }
  ResetEvent(g_upnp_stop); g_upnp_port=port;
  g_upnp_thread=CreateThread(NULL,0,upnp_worker,(LPVOID)(INT_PTR)port,0,NULL);
}
static void upnp_atexit(void){ if(g_upnp_thread){ SetEvent(g_upnp_stop); WaitForSingleObject(g_upnp_thread,4000); } }

int nr_init(void){
  if(g_inited) return 0;
  WSADATA w; if(WSAStartup(MAKEWORD(2,2),&w)) return -1;
  if(ns_init()) return -1;
  { const char* e=getenv("SWR_ROOM_PORT"); int p= e? atoi(e) : 0; if(p>=1024 && p<=65535-8) g_port0=p; }
  InitializeCriticalSection(&g_lk);
  atexit(upnp_atexit);
  g_sock=udp_bind(0); if(g_sock==INVALID_SOCKET) return -1;
  uint64_t t=now_ms(); ns_bucket_init(&g_probe_bucket,20,20,t); ns_bucket_init(&g_hello_bucket,5,5,t);
  HANDLE h=CreateThread(NULL,0,net_thread,NULL,0,NULL); if(!h) return -1; CloseHandle(h);
  g_inited=1; return 0;
}
void nr_set_notify(void (*fn)(void*), void* arg){ if(g_inited) EnterCriticalSection(&g_lk); g_notify=fn; g_notify_arg=arg; if(g_inited) LeaveCriticalSection(&g_lk); }

int nr_host_start(const NrHostConfig* cfg, const uint8_t* adv, uint32_t adv_size){
  if(nr_init() || adv_size>ADV_MAX) return -1;
  EnterCriticalSection(&g_lk);
  int rc=-1;
  if(g_hsock==INVALID_SOCKET){ for(int i=0;i<8 && g_hsock==INVALID_SOCKET;i++){ g_hsock=udp_bind(g_port0+i); if(g_hsock!=INVALID_SOCKET) g_hport=g_port0+i; } }
  if(g_hsock==INVALID_SOCKET){ NLOG("net: no free room port %d-%d\n",g_port0,g_port0+7); goto out; }
  if(g_have_key) ns_keypair_free(&g_key);
  if(ns_keypair_new(&g_key)) goto out;                     /* fresh key and room ID every session */
  g_have_key=1; ns_random(g_room,sizeof g_room); password_key(g_room,g_pwkey);
  for(int i=0;i<NR_MAX_NODES;i++) if(g_peers[i].used){ ns_session_free(&g_peers[i].s); memset(&g_peers[i],0,sizeof g_peers[i]); }
  memset(g_info,0,sizeof g_info); memset(g_updates,0,sizeof g_updates);
  memcpy(g_info,cfg->intent,0x10); ns_random(g_info+O_SESSION,0x10);
  ns_random(g_info+O_BSSID,6); g_info[O_BSSID]=0x02;      /* locally administered */
  static const char hexd[]="0123456789abcdef"; uint8_t r[16]; ns_random(r,16);
  g_info[O_SSID_LEN]=0x20; for(int i=0;i<0x20;i++) g_info[O_SSID+i]=(uint8_t)hexd[(r[i/2]>>((i&1)*4))&15];
  int16_t ch=cfg->channel? (int16_t)cfg->channel : 1; memcpy(g_info+O_CHANNEL,&ch,2);
  g_info[O_LINK]=3; g_info[O_NETTYPE]=2;
  ns_random(g_info+O_SECPARAM,0x10); memcpy(g_info+O_SECMODE,&cfg->security_mode,2);
  g_info[O_NODEMAX]=(uint8_t)(cfg->node_max && cfg->node_max<=NR_MAX_NODES? cfg->node_max : 4);
  uint16_t as=(uint16_t)adv_size; memcpy(g_info+O_ADVSIZE,&as,2); if(adv_size) memcpy(g_info+O_ADV,adv,adv_size);
  set_node(0,1,cfg->nick,cfg->version); g_info[O_NODECOUNT]=1;
  g_role=R_HOST; g_my_node=0; g_accept=1; rc=0;
  { const char* pw=getenv("SWR_ROOM_PASSWORD");
    NLOG("net: room open (UDP port %d: this PC, the home network and, with the port open, the internet), up to %d players, %s\n",
         g_hport,g_info[O_NODEMAX],pw && *pw? "password set" : "no password"); }
  upnp_start(g_hport);
out:
  LeaveCriticalSection(&g_lk); return rc;
}
void nr_host_set_adv(const uint8_t* adv, uint32_t adv_size){
  if(!g_inited || adv_size>ADV_MAX) return;
  EnterCriticalSection(&g_lk);
  if(g_role==R_HOST){ uint16_t as=(uint16_t)adv_size; memcpy(g_info+O_ADVSIZE,&as,2); memset(g_info+O_ADV,0,ADV_MAX); if(adv_size) memcpy(g_info+O_ADV,adv,adv_size); broadcast_info(); }
  LeaveCriticalSection(&g_lk);
}
void nr_host_set_accept(int accept){ if(!g_inited) return; EnterCriticalSection(&g_lk); g_accept=accept; g_info[O_ACCEPT]=(uint8_t)!accept; LeaveCriticalSection(&g_lk); }

/* FUA3.ini online_join (SWR_ROOM_JOIN): friends' addresses, "1.2.3.4", "1.2.3.4:39100" or a name, separated by
   commas or spaces. Resolved at each search (a friend's address can change); names only through Windows' own DNS. */
#define JOIN_MAX 4
static int join_targets(struct sockaddr_in* out, int* has_port){
  const char* e=getenv("SWR_ROOM_JOIN"); if(!e || !*e) return 0;
  char list[512]; snprintf(list,sizeof list,"%s",e); int n=0;
  for(char* tok=strtok(list,", ;\t"); tok && n<JOIN_MAX; tok=strtok(NULL,", ;\t")){
    char host[256]; snprintf(host,sizeof host,"%s",tok); int port=0;
    char* c=strrchr(host,':'); if(c && strchr(host,':')==c){ port=atoi(c+1); *c=0; if(port<1 || port>65535) port=0; }
    if(!host[0]) continue;
    struct addrinfo hint, *res=NULL; memset(&hint,0,sizeof hint); hint.ai_family=AF_INET; hint.ai_socktype=SOCK_DGRAM;
    if(getaddrinfo(host,NULL,&hint,&res) || !res){ NLOG("net: a friend's address in online_join could not be found (typo, or no internet?)\n"); continue; }
    memcpy(&out[n],res->ai_addr,sizeof out[n]); freeaddrinfo(res);
    out[n].sin_port=htons((u_short)port); has_port[n]=port!=0; n++; }
  return n;
}
/* directed broadcast address of each network this PC is on (192.168.1.255 ...), so search reaches the home
   network even when the PC also has virtual adapters (VPN, VMware, Hyper-V) */
static int lan_broadcasts(SOCKET s, uint32_t* out, int max){
  INTERFACE_INFO ifs[16]; DWORD got=0; int n=0;
  if(WSAIoctl(s,SIO_GET_INTERFACE_LIST,NULL,0,ifs,sizeof ifs,&got,NULL,NULL)) return 0;
  for(DWORD i=0;i<got/sizeof ifs[0] && n<max;i++){
    if(!(ifs[i].iiFlags&IFF_UP) || !(ifs[i].iiFlags&IFF_BROADCAST) || (ifs[i].iiFlags&IFF_LOOPBACK)) continue;
    uint32_t ip=ifs[i].iiAddress.AddressIn.sin_addr.s_addr, mask=ifs[i].iiNetmask.AddressIn.sin_addr.s_addr;
    if(!ip || !mask) continue;
    out[n++]=ip|~mask; }
  return n;
}

int nr_scan(const uint8_t* filter, uint8_t (*out)[NR_INFO], int max){
  if(nr_init()) return 0;
  struct sockaddr_in joins[JOIN_MAX]; int join_port[JOIN_MAX]; int nj=join_targets(joins,join_port);   /* (DNS outside the lock) */
  EnterCriticalSection(&g_lk);
  g_nhits=0; ns_random(g_scan_nonce,16);
  static uint8_t pr[PROBE_LEN]; memset(pr,0,sizeof pr); pr[0]='M'; pr[1]=1; pr[2]=T_PROBE; memcpy(pr+6,g_scan_nonce,16);
  struct sockaddr_in a; memset(&a,0,sizeof a); a.sin_family=AF_INET;
  for(int i=0;i<8;i++){ if(g_hsock!=INVALID_SOCKET && g_port0+i==g_hport) continue;   /* this PC; not our own room */
    a.sin_addr.s_addr=htonl(INADDR_LOOPBACK); a.sin_port=htons((u_short)(g_port0+i)); send_to(g_sock,&a,pr,sizeof pr); }
  uint32_t bc[9]; int nb=lan_broadcasts(g_sock,bc,8); bc[nb++]=INADDR_BROADCAST;
  for(int k=0;k<nb;k++) for(int i=0;i<4;i++){                                    /* the home network */
    a.sin_addr.s_addr=bc[k]; a.sin_port=htons((u_short)(g_port0+i)); send_to(g_sock,&a,pr,sizeof pr); }
  for(int k=0;k<nj;k++){                                                         /* friends on the internet */
    if(join_port[k]) send_to(g_sock,&joins[k],pr,sizeof pr);
    else for(int i=0;i<4;i++){ joins[k].sin_port=htons((u_short)(g_port0+i)); send_to(g_sock,&joins[k],pr,sizeof pr); } }
  LeaveCriticalSection(&g_lk);
  Sleep(nj? 900 : 400);                                                          /* internet answers take longer */
  EnterCriticalSection(&g_lk);
  uint32_t flags=0; if(filter) memcpy(&flags,filter+0x5C,4);
  int n=0;
  for(int i=0;i<g_nhits && n<max;i++){
    const uint8_t* inf=g_hits[i].info;
    if((flags&1) && memcmp(inf,filter,8)) continue;                  /* local communication ID */
    if((flags&2) && memcmp(inf+O_SESSION,filter+O_SESSION,16)) continue;
    if((flags&0x20) && memcmp(inf+0xA,filter+0xA,2)) continue;       /* scene ID */
    memcpy(out[n++],inf,NR_INFO); }
  LeaveCriticalSection(&g_lk);
  NLOG("net: scan found %d room(s)\n",n);
  return n;
}

int nr_connect(const uint8_t info[NR_INFO], const char nick[0x20], uint16_t version){
  if(nr_init()) return -1;
  EnterCriticalSection(&g_lk);
  ScanHit* h=NULL; for(int i=0;i<g_nhits;i++) if(!memcmp(g_hits[i].info+O_SESSION,info+O_SESSION,16)) h=&g_hits[i];
  if(!h){ LeaveCriticalSection(&g_lk); NLOG("net: that room is no longer listed\n"); return -1; }
  ns_session_free(&g_cs); memset(&g_cs,0,sizeof g_cs); memset(g_info,0,sizeof g_info); memset(g_updates,0,sizeof g_updates);
  g_host_addr=h->addr; g_c_ready=0; g_lost=0; g_my_node=-1; memcpy(g_nick,nick,0x20); g_nick[0x1F]=0; g_version=version;
  uint8_t pw[32]; password_key(h->room,pw);
  const char* p=getenv("SWR_ROOM_PASSWORD"); int pin=!(p && *p);  /* public room: must be the host the scan saw */
  uint8_t hello[NS_HELLO_LEN];
  if(ns_client_hello(&g_chs,h->room,pw,pin? h->pub : NULL,hello)){ LeaveCriticalSection(&g_lk); return -1; }
  g_role=R_JOIN; g_host_last_ms=now_ms();
  send_to(g_sock,&g_host_addr,hello,sizeof hello); memcpy(g_hello,hello,sizeof hello);
  LeaveCriticalSection(&g_lk);
  /* up to 5 s; a lost packet on the way is sent again every half second (the host answers repeats the same way) */
  for(int i=1;i<=500;i++){ Sleep(10); EnterCriticalSection(&g_lk); int ok=g_c_ready, bad=g_lost;
    if(!ok && !bad && i%50==0){
      if(!g_cs.ready) send_to(g_sock,&g_host_addr,g_hello,sizeof g_hello);
      else { send_to(g_sock,&g_host_addr,g_fin,sizeof g_fin);
        uint8_t m[1+0x20+2]; m[0]=M_JOIN; memcpy(m+1,g_nick,0x20); memcpy(m+1+0x20,&g_version,2); seal_send(g_sock,&g_cs,&g_host_addr,m,sizeof m); } }
    LeaveCriticalSection(&g_lk); if(ok) return 0; if(bad) break; }
  EnterCriticalSection(&g_lk); g_role=R_NONE; ns_session_free(&g_cs); LeaveCriticalSection(&g_lk);
  NLOG("net: could not join the room\n"); return -1;
}

void nr_stop(void){
  if(!g_inited) return;
  EnterCriticalSection(&g_lk);
  if(g_role==R_HOST){ for(int i=0;i<NR_MAX_NODES;i++) if(g_peers[i].used){ Peer* p=&g_peers[i]; if(p->ready){ uint8_t m=M_LEAVE; seal_send(g_hsock,&p->s,&p->addr,&m,1); } ns_session_free(&p->s); memset(p,0,sizeof *p); } upnp_stop(); NLOG("net: room closed\n"); }
  if(g_role==R_JOIN && g_cs.ready){ uint8_t m=M_LEAVE; seal_send(g_sock,&g_cs,&g_host_addr,&m,1); ns_session_free(&g_cs); NLOG("net: left the room\n"); }
  g_role=R_NONE; g_my_node=-1; g_c_ready=0; memset(g_info,0,sizeof g_info);
  LeaveCriticalSection(&g_lk);
}
int nr_get_info(uint8_t out[NR_INFO]){
  if(!g_inited) return -1;
  EnterCriticalSection(&g_lk);
  int ok=(g_role==R_HOST) || (g_role==R_JOIN && g_c_ready && !g_lost);
  if(ok){ if(g_role==R_HOST) g_info[O_NODECOUNT]=(uint8_t)node_count(); memcpy(out,g_info,NR_INFO); }
  LeaveCriticalSection(&g_lk); return ok? 0 : -1;
}
int nr_take_updates(uint8_t out[NR_MAX_NODES]){
  if(!g_inited){ memset(out,0,NR_MAX_NODES); return 0; }
  EnterCriticalSection(&g_lk); memcpy(out,g_updates,NR_MAX_NODES); memset(g_updates,0,sizeof g_updates); LeaveCriticalSection(&g_lk); return 0;
}
int nr_send(int dst_node, uint16_t src_port, uint16_t dst_port, const uint8_t* data, uint32_t len){
  if(!g_inited || len>NR_DATA_MAX || dst_node<0 || (dst_node>=NR_MAX_NODES && dst_node!=0xFF)) return -1;
  uint8_t m[NS_MAX_PAYLOAD]; int rc=-1;
  EnterCriticalSection(&g_lk);
  st_tx++; st_txb+=7+len;
  m[0]=M_DATA; m[1]=(uint8_t)g_my_node; m[2]=(uint8_t)dst_node; memcpy(m+3,&src_port,2); memcpy(m+5,&dst_port,2); if(len) memcpy(m+7,data,len);
  if(g_role==R_HOST){
    for(int i=0;i<NR_MAX_NODES;i++){ Peer* q=&g_peers[i]; if(!q->used || !q->ready || (dst_node!=0xFF && dst_node!=q->node)) continue;
      seal_send(g_hsock,&q->s,&q->addr,m,7+len); }
    rc=0;
  } else if(g_role==R_JOIN && g_c_ready && !g_lost){ seal_send(g_sock,&g_cs,&g_host_addr,m,7+len); rc=0; }
  LeaveCriticalSection(&g_lk); return rc;
}
/* lock-free on purpose: the socket layer calls this while holding its own lock, and the network thread holds g_lk while
   delivering into that layer; taking g_lk here would deadlock (seen in a two-copy mission test). */
int nr_my_node(void){ if(!g_inited) return -1; return __atomic_load_n(&g_my_node,__ATOMIC_ACQUIRE); }
int nr_lost(void){ if(!g_inited) return 0; EnterCriticalSection(&g_lk); int l=g_role==R_JOIN && g_lost; LeaveCriticalSection(&g_lk); return l; }
#endif
