/* RecompLauncher achievements: the game side (see achievements.h). Windows builds only.

   MUA3 has no achievements of its own, so FUA3 reports "events" and the list RecompLauncher hosts maps them to
   achievements (that list can change without a FUA3 update):
   - every story cutscene that actually plays, by its file name: "EV_0101_05" (MOVIE/EV_<chapter><stage>_<part>.mp4).
     A movie counts once its pictures are being decoded, not when the game only reads the file, and it counts
     when skipped too. The Expansion Pass story is EV_11xx.
   - co-op between PCs: "coop_pc_host" (a player from another PC joined your room) and "coop_pc_join" (you joined one).
   Started outside RecompLauncher (no RL_SESSION), nothing is connected and every call returns at once. */
#include <windows.h>
#include "rt.h"
#include "achievements.h"
#include "rl_achievements.h"
#include <string.h>

#define FUA3_ACH_GAME "fua3"
#define FUA3_ACH_VERSION "1.1.0"

static volatile int g_on;
static PMutex g_lock;
static char g_movie[24];               /* the story movie read most recently, "EV_0101_05" */
static u64 g_movie_ns;                 /* when */
static char g_sent[256][16]; static int g_nsent;   /* movies reported this run */

static DWORD WINAPI pump(LPVOID unused){ (void)unused;
  while(rl_ach_connected()){ rl_ach_frame(); Sleep(16); }
  LOG("achievements: RecompLauncher connection closed\n"); g_on=0; return 0; }

void ach_init(void){
  pm_init(&g_lock);
  rl_ach_set_info(FUA3_ACH_GAME, FUA3_ACH_VERSION);
  if(!rl_ach_init("", NULL, NULL)) return;   /* not started by RecompLauncher */
  g_on=1; LOG("achievements: connected to RecompLauncher\n");
  HANDLE t=CreateThread(NULL,0,pump,NULL,0,NULL); if(t) CloseHandle(t); }

void ach_event(const char* name){
  if(!g_on || !name) return;
  rl_ach_event(name); LOG("achievements: event %s\n",name); }

void ach_romfs_read(const char* rel){
  if(!g_on) return;
  while(*rel=='/' || *rel=='\\') rel++;
  if(strncmp(rel,"MOVIE/EV_",9)) return;
  rel+=6; size_t n=strcspn(rel,"."); if(n>=sizeof g_movie) return;
  pm_lock(&g_lock); memcpy(g_movie,rel,n); g_movie[n]=0; g_movie_ns=plat_ns(); pm_unlock(&g_lock); }

void ach_movie_frame(void){
  if(!g_on) return;
  char name[sizeof g_movie]; name[0]=0;
  pm_lock(&g_lock);
  /* the movie being streamed: its file was read in the last 3 seconds */
  if(g_movie[0] && plat_ns()-g_movie_ns<3000000000ull){
    int seen=0; for(int i=0;i<g_nsent;i++) if(!strcmp(g_sent[i],g_movie)){ seen=1; break; }
    if(!seen && g_nsent<256){ strcpy(g_sent[g_nsent++],g_movie); strcpy(name,g_movie); } }
  pm_unlock(&g_lock);
  if(name[0]) ach_event(name); }
