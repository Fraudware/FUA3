/* Two-process test of runtime/net_room.c without the game.
   test_net_room host            : open a room, echo every game packet back, run 20 s
   test_net_room join            : search (this PC + home network + SWR_ROOM_JOIN), join, send 50 packets, expect 50 echoes
   Env as the game: SWR_ROOM_JOIN, SWR_ROOM_PASSWORD, SWR_ROOM_PORT, SWR_ROOM_UPNP (set 0 to leave the router alone). */
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include "net_room.h"

void logf_(int lvl, const char* fmt, ...){ (void)lvl; va_list a; va_start(a,fmt); vprintf(fmt,a); va_end(a); fflush(stdout); }
void ach_event(const char* name){ printf("achievement event: %s\n",name); }   /* runtime/achievements.c in the game */

static volatile LONG g_got;
static void on_host_data(int src, uint16_t sp, uint16_t dp, const uint8_t* d, uint32_t n){ (void)dp; nr_send(src,dp,sp,d,n); InterlockedIncrement(&g_got); }
static void on_join_data(int src, uint16_t sp, uint16_t dp, const uint8_t* d, uint32_t n){ (void)src;(void)sp;(void)dp; if(n==4 && !memcmp(d,"ECHO",4)) InterlockedIncrement(&g_got); }

int main(int argc, char** argv){
  if(argc<2) return 2;
  uint8_t intent[0x10]={0x01,0x00,0x6B,0x0A,0x00,0x00,0x01,0x00, 1,2,0,0,0,0,0,0};
  if(!strcmp(argv[1],"host")){
    NrHostConfig c; memset(&c,0,sizeof c); memcpy(c.intent,intent,16); c.channel=1; c.node_max=4; c.version=1; strcpy(c.nick,"HostTest");
    nr_set_data_handler(on_host_data);
    if(nr_host_start(&c,(const uint8_t*)"adv",3)){ printf("FAIL host start\n"); return 1; }
    for(int i=0;i<200;i++){ Sleep(100); }
    printf("host echoed %ld packets\n",g_got); nr_stop(); Sleep(300); return g_got>=50? 0 : 1;
  }
  nr_set_data_handler(on_join_data);
  static uint8_t rooms[NR_MAX_SCAN][NR_INFO];
  int n=0; for(int t=0;t<5 && !n;t++) n=nr_scan(NULL,rooms,NR_MAX_SCAN);
  printf("join: %d room(s)\n",n); if(!n) return 1;
  char nick[0x20]={0}; strcpy(nick,"JoinTest");
  if(nr_connect(rooms[0],nick,1)){ printf("FAIL connect\n"); return 1; }
  printf("join: connected as player %d\n",nr_my_node());
  for(int i=0;i<50;i++){ nr_send(0,50000,50001,(const uint8_t*)"ECHO",4); Sleep(20); }
  Sleep(1000); printf("join: %ld/50 echoes\n",g_got); nr_stop(); Sleep(200);
  return g_got==50? 0 : 1;
}
