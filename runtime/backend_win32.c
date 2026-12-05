/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the Apache License 2.0. See LICENSE.txt and NOTICE.txt;
   any copy or derived work must keep the credit to SwitchRecomp by MZ Labs. */
/* win32 backend: window, WGL, keyboard, XInput.
   F1 help  F3 screenshot  F4 fps limit  F11 fullscreen  Esc quit */
#include "rt.h"
#include "angle_win32.h"
static char g_renderer[32]="opengl";
static int angle_requested(void){ return strcmp(g_renderer,"opengl")!=0; }
const char* backend_renderer_name(void){ return g_renderer; }
#include <math.h>
#include <windows.h>
#include <mmsystem.h>  /* timeBeginPeriod (windows.h leaves it out with WIN32_LEAN_AND_MEAN) */

static HWND g_hwnd; static HDC g_hdc; static HGLRC g_ctx, g_wctx;
static volatile int g_ww=1280, g_wh=720; static u64 keys_held; static int g_fullscreen=0, g_want_fs=1;
static int g_borderless, g_want_display=-1;
static WINDOWPLACEMENT g_wp={sizeof(WINDOWPLACEMENT)};
static int g_seconds=0; static char g_shot[1024]; static u64 g_start; static volatile int g_shot_req;
static char g_script[1024]; static int g_shot_every;
static HANDLE g_ready;
extern int g_opt_fps;

static int g_ls_mode=0; static char g_ls_path[1024];
/* [Controller] settings: stored here, turned into the button tables by pad_rebuild on the input thread */
static const char* const PAD_ACTIONS[16]={"a","b","x","y","lstick","rstick","l","r","zl","zr","plus","minus","left","up","right","down"};
static char g_pad_layout_set[16]="auto", g_pad_bind[16][128]; static int g_pad_dead_pct=20; static volatile int g_pad_cfg_dirty=1;
static int g_pad_rumble_pct=100;
static int pad_ini(const char* k, const char* v){
  if(!strcmp(k,"pad_layout")){ snprintf(g_pad_layout_set,sizeof g_pad_layout_set,"%s",v); g_pad_cfg_dirty=1; return 1; }
  if(!strcmp(k,"stick_deadzone")){ int d=atoi(v); g_pad_dead_pct= d<0? 0 : d>50? 50 : d; return 1; }
  if(!strcmp(k,"rumble_strength")){ int pct=atoi(v); __atomic_store_n(&g_pad_rumble_pct,pct<0?0:pct>100?100:pct,__ATOMIC_RELAXED); return 1; }
  if(!strncmp(k,"bind_",5)) for(int i=0;i<16;i++) if(!strcmp(k+5,PAD_ACTIONS[i])){ snprintf(g_pad_bind[i],sizeof g_pad_bind[i],"%s",v); g_pad_cfg_dirty=1; return 1; }
  return 0; }
void backend_ini(const char* k, const char* v){
  if(pad_ini(k,v)) return;
  if(!strcmp(k,"fullscreen")) g_want_fs=atoi(v);
  else if(!strcmp(k,"display_mode")) g_want_display=!strcmp(v,"windowed")?0:!strcmp(v,"borderless")?1:!strcmp(v,"fullscreen")?2:-1;
  else if(!strcmp(k,"window_size")){ int w=0, h=0; if(sscanf(v,"%dx%d",&w,&h)==2 && w>=640 && h>=360 && w<=7680 && h<=4320){ g_ww=w; g_wh=h; } }
  else if(!strcmp(k,"renderer")){
    if(!strcmp(v,"opengl") || !strcmp(v,"vulkan") || !strcmp(v,"d3d11") || !strcmp(v,"d3d11-warp"))
      snprintf(g_renderer,sizeof g_renderer,"%s",v);
  }
  else if(!strcmp(k,"lossless_scaling")) g_ls_mode=atoi(v);
  else if(!strcmp(k,"lossless_path")) strncpy(g_ls_path,v,1023);
  else if(!strcmp(k,"seconds")) g_seconds=atoi(v);
  else if(!strcmp(k,"shot")) strncpy(g_shot,v,1023);
  else if(!strcmp(k,"script")) strncpy(g_script,v,1023);
  else if(!strcmp(k,"shot_every")) g_shot_every=atoi(v);
}
int video_has_gl(void){ return 1; }
void win_fatal_box(const char* msg){ MessageBoxA(g_hwnd,msg,"FUA3",MB_OK|MB_ICONERROR); }
/* The crash window (fatal): offers REPORT A PROBLEM. tools/make_report.py (bundled Python) packs the logs into one
   zip in the install's logs folder with personal details removed and opens a GitHub issue; nothing is sent by itself. */
void win_crash_box(const char* msg){
  char dir[MAX_PATH], py[MAX_PATH+40], script[MAX_PATH+40], text[4600];
  DWORD n=GetModuleFileNameA(NULL,dir,MAX_PATH); char* s=n&&n<MAX_PATH?strrchr(dir,'\\'):NULL;
  if(s) s[1]=0;
  snprintf(py,sizeof py,"%stools\\python\\python.exe",dir); snprintf(script,sizeof script,"%stools\\make_report.py",dir);
  int can=s && GetFileAttributesA(py)!=INVALID_FILE_ATTRIBUTES && GetFileAttributesA(script)!=INVALID_FILE_ATTRIBUTES;
  if(!can){ win_fatal_box(msg); return; }
  if(g_hwnd) ShowWindow(g_hwnd,SW_MINIMIZE);   /* (a fullscreen game window would hide the question) */
  snprintf(text,sizeof text,"%s\n\nMake a problem report? It saves the game's logs to one file in the logs folder of your FUA3 folder "
           "(your user name and PC name removed) and opens the page to send it to the developer.",msg);
  if(MessageBoxA(NULL,text,"FUA3 crashed",MB_YESNO|MB_ICONERROR|MB_TOPMOST|MB_SETFOREGROUND)!=IDYES) return;
  fflush(NULL);  /* (the logs on disk must have the crash in them) */
  char cmd[3*MAX_PATH+200]; snprintf(cmd,sizeof cmd,"\"%s\" -I -B \"%s\" --crash",py,script);
  STARTUPINFOA si={sizeof si}; PROCESS_INFORMATION pi;
  if(CreateProcessA(NULL,cmd,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,dir,&si,&pi)){
    WaitForSingleObject(pi.hProcess,60000); CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
}

/* ---------------------------------------------------------------- XInput, loaded dynamically */
typedef struct { WORD wButtons; BYTE bLeftTrigger, bRightTrigger; SHORT sThumbLX, sThumbLY, sThumbRX, sThumbRY; } XGP;
typedef struct { DWORD dwPacketNumber; XGP Gamepad; } XST;
typedef DWORD (WINAPI *XGetState)(DWORD, XST*);
static XGetState xget;
static void xinput_load(void){
  const char* dl[]={"xinput1_4.dll","xinput1_3.dll","xinput9_1_0.dll"};
  for(int i=0;i<3 && !xget;i++){ HMODULE h=LoadLibraryA(dl[i]); if(h) xget=(XGetState)GetProcAddress(h,"XInputGetState"); }
}

/* ---------------------------------------------------------------- controller button tables.
   The game only reads Switch buttons, so each controller is translated here, from its own layout.
   Physical inputs: 0..19 are SDL3's button numbers, then the two triggers. */
enum { PH_SOUTH, PH_EAST, PH_WEST, PH_NORTH, PH_BACK, PH_GUIDE, PH_START, PH_LSTICK, PH_RSTICK, PH_LB, PH_RB, PH_UP, PH_DOWN, PH_LEFT, PH_RIGHT, PH_MISC,
       PH_PADDLE1, PH_PADDLE2, PH_PADDLE3, PH_PADDLE4, PH_LT, PH_RT, PH_COUNT };
static const char* const PH_NAMES[PH_COUNT]={"south","east","west","north","back","guide","start","lstick","rstick","lb","rb","up","down","left","right","misc",
       "paddle1","paddle2","paddle3","paddle4","lt","rt"};
enum { LAYOUT_NINTENDO, LAYOUT_XBOX, LAYOUT_COUNT };
static signed char g_pad_map[LAYOUT_COUNT][PH_COUNT];   /* physical input -> Switch button bit, -1 = nothing */
static void pad_rebuild(void){
  g_pad_cfg_dirty=0;
  for(int l=0;l<LAYOUT_COUNT;l++){ signed char* m=g_pad_map[l]; memset(m,-1,PH_COUNT);
    /* Nintendo: by position. Xbox and PlayStation: bottom confirms (Switch A), right goes back (Switch B), as those pads
       do everywhere. Left and top stay in the game's positions: light attack (Switch Y) and heavy attack (Switch X). */
    m[PH_EAST]= l==LAYOUT_NINTENDO? 0 : 1; m[PH_SOUTH]= l==LAYOUT_NINTENDO? 1 : 0;
    m[PH_NORTH]=2; m[PH_WEST]=3;
    m[PH_LSTICK]=4; m[PH_RSTICK]=5; m[PH_LB]=6; m[PH_RB]=7; m[PH_LT]=8; m[PH_RT]=9; m[PH_START]=10; m[PH_BACK]=11;
    m[PH_LEFT]=12; m[PH_UP]=13; m[PH_RIGHT]=14; m[PH_DOWN]=15; }
  /* a bind line names physical buttons, so it means the same in every layout */
  for(int a=0;a<16;a++){ if(!g_pad_bind[a][0]) continue; char list[128]; snprintf(list,sizeof list,"%s",g_pad_bind[a]);
    int valid=!strcmp(list,"none"); int phys[PH_COUNT], np=0;
    for(char* t=strtok(list,", "); t && !valid; t=strtok(NULL,", ")){ int f=-1; for(int p=0;p<PH_COUNT;p++) if(!strcmp(t,PH_NAMES[p])) f=p;
      if(f<0) LOG("controllers: bind_%s: there is no button called '%s'\n",PAD_ACTIONS[a],t); else if(np<PH_COUNT) phys[np++]=f; }
    if(!valid && !np) continue;   /* nothing usable: the action keeps its buttons */
    for(int l=0;l<LAYOUT_COUNT;l++){ for(int p=0;p<PH_COUNT;p++) if(g_pad_map[l][p]==a) g_pad_map[l][p]=-1; for(int i=0;i<np;i++) g_pad_map[l][phys[i]]=(signed char)a; } }
}
static u64 pad_bits(const u8* down, int layout){ u64 b=0; for(int p=0;p<PH_COUNT;p++) if(down[p] && g_pad_map[layout][p]>=0) b|=1ull<<g_pad_map[layout][p]; return b; }
/* round dead zone: a drifting stick rests at 0 and the rest of the travel still reaches full, with no jump at the edge */
static void pad_stick(i32 x, i32 y, i32* ox, i32* oy){
  double m=sqrt((double)x*x+(double)y*y), d=g_pad_dead_pct*327.67;
  if(m<=d || m<1){ *ox=0; *oy=0; return; }
  double s=(m-d)/(32767.0-d)*32767.0/m; if(s*m>32767.0) s=32767.0/m;
  *ox=(i32)(x*s); *oy=(i32)(y*s);
}
static const char* pad_kind_name(int k){ static const char* const n[]={"nothing","keyboard","Nintendo controller","Xbox controller","PlayStation controller","other controller"}; return n[k]; }
/* the controller in use right now: player 1's (or the keyboard), the last one whose button was pressed. Menus and shared
   button icons follow this. It changes at most once a second (each change re-sends the icon textures); the first
   controller seen counts at once */
static void pad_set_active(int kind){
  static u64 last;
  if(g_active_pad_kind==kind) return;
  u64 now=plat_ns();
  if(g_active_pad_kind!=PAD_KIND_NONE && now-last<1000000000ull) return;
  last=now; g_active_pad_kind=kind; LOG("controllers: now using a %s\n",pad_kind_name(kind)); }

/* ---------------------------------------------------------------- SDL3 gamepads, loaded dynamically.
   Xbox, PlayStation, Switch Pro, 8BitDo and other controllers work directly, with hotplug and rumble, one per player.
   Without SDL3.dll next to the exe the game falls back to XInput above. */
typedef struct SDLPad SDLPad;
static struct {
  int (*Init)(u32); int (*SetHint)(const char*, const char*); void (*Update)(void); void (*Flush)(u32, u32); void (*Free)(void*);
  u32* (*List)(int*); SDLPad* (*Open)(u32); int (*Connected)(SDLPad*); void (*Close)(SDLPad*);
  int (*Button)(SDLPad*, int); i16 (*Axis)(SDLPad*, int); const char* (*Name)(SDLPad*); int (*Rumble)(SDLPad*, u16, u16, u32);
  u32 (*ID)(SDLPad*); int (*Type)(SDLPad*); int (*Label)(SDLPad*, int); int (*SetPlayer)(SDLPad*, int);
} sdl;
/* parked: connected, but not in the players the co-op screen picked (it plays nobody until the screen is shown again) */
typedef struct { SDLPad* g; u32 id; int kind, layout, parked; u16 last_l, last_r; u64 last_ns, prev_b; } HostPad;
static HostPad g_host[HID_MAX_PLAYERS]; static u64 g_sdl_scan;
static HMODULE g_sdl_dll;
static int pad_pick_layout(SDLPad* g){
  if(!strcmp(g_pad_layout_set,"nintendo")) return LAYOUT_NINTENDO;
  if(!strcmp(g_pad_layout_set,"xbox")) return LAYOUT_XBOX;
  return sdl.Label(g,PH_EAST)==1 /* SDL_GAMEPAD_BUTTON_LABEL_A */? LAYOUT_NINTENDO : LAYOUT_XBOX; }
static int pad_pick_kind(SDLPad* g){
  switch(sdl.Type(g)){ case 2: case 3: return PAD_KIND_XBOX; case 4: case 5: case 6: return PAD_KIND_PLAYSTATION; case 7: case 8: case 9: case 10: case 11: return PAD_KIND_NINTENDO; }
  /* no known type (many third-party pads): go by what is printed on the buttons */
  int south=sdl.Label(g,PH_SOUTH), east=sdl.Label(g,PH_EAST);
  if(east==1) return PAD_KIND_NINTENDO; if(south==1) return PAD_KIND_XBOX; if(south==5) return PAD_KIND_PLAYSTATION; return PAD_KIND_GENERIC; }
static void sdl_load(void){
  HMODULE h=LoadLibraryA("SDL3.dll");
  if(!h){ LOG("controllers: SDL3.dll not found, Xbox controllers only\n"); return; }
  void** f[]={(void**)&sdl.Init,(void**)&sdl.SetHint,(void**)&sdl.Update,(void**)&sdl.Flush,(void**)&sdl.Free,(void**)&sdl.List,(void**)&sdl.Open,
              (void**)&sdl.Connected,(void**)&sdl.Close,(void**)&sdl.Button,(void**)&sdl.Axis,(void**)&sdl.Name,(void**)&sdl.Rumble,
              (void**)&sdl.ID,(void**)&sdl.Type,(void**)&sdl.Label,(void**)&sdl.SetPlayer};
  const char* n[]={"SDL_Init","SDL_SetHint","SDL_UpdateGamepads","SDL_FlushEvents","SDL_free","SDL_GetGamepads","SDL_OpenGamepad",
                   "SDL_GamepadConnected","SDL_CloseGamepad","SDL_GetGamepadButton","SDL_GetGamepadAxis","SDL_GetGamepadName","SDL_RumbleGamepad",
                   "SDL_GetGamepadID","SDL_GetGamepadType","SDL_GetGamepadButtonLabel","SDL_SetGamepadPlayerIndex"};
  g_sdl_dll=h;
  for(int i=0;i<17;i++){ *f[i]=(void*)GetProcAddress(h,n[i]); if(!*f[i]){ LOG("controllers: SDL3.dll lacks %s, Xbox controllers only\n",n[i]); memset(&sdl,0,sizeof sdl); return; } }
  sdl.SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS","1");
  /* SDL3's SDL_bool is C bool: only the low byte of the return is defined */
  if(!(sdl.Init(0x2000 /* SDL_INIT_GAMEPAD */)&0xFF)){ LOG("controllers: SDL3 failed to start, Xbox controllers only\n"); memset(&sdl,0,sizeof sdl); return; }
  LOG("controllers: SDL3 ready\n");
}
/* the game's vibration, set from svc_hid.c: per player, 0 = left motor, 1 = right motor, amplitude 0..1 */
extern volatile float g_hid_rumble[HID_MAX_PLAYERS][2];
static void sdl_rumble(HostPad* p, int player){
  float a=g_hid_rumble[player][0], c=g_hid_rumble[player][1];
  float scale=65535.f*__atomic_load_n(&g_pad_rumble_pct,__ATOMIC_RELAXED)/100.f;
  u16 l=(u16)((a<0?0:a>1?1:a)*scale), r=(u16)((c<0?0:c>1?1:c)*scale);
  u64 now=plat_ns();
  /* SDL needs a time limit, so a game that stops talking can't leave the motors running: renew it while they run */
  if(l==p->last_l && r==p->last_r && (!(l|r) || now-p->last_ns<1000000000ull)) return;
  sdl.Rumble(p->g,l,r,(l|r)? 1500 : 0); p->last_l=l; p->last_r=r; p->last_ns=now;
}
static void pad_stick_bits(u64* b, i32 lx, i32 ly, i32 rx, i32 ry){
  if(lx<-16000) *b|=1ull<<16; if(ly>16000) *b|=1ull<<17; if(lx>16000) *b|=1ull<<18; if(ly<-16000) *b|=1ull<<19;
  if(rx<-16000) *b|=1ull<<20; if(ry>16000) *b|=1ull<<21; if(rx>16000) *b|=1ull<<22; if(ry<-16000) *b|=1ull<<23; }
static void sdl_read(HostPad* p, int player, u64* b, i32* lx, i32* ly, i32* rx, i32* ry){
  SDLPad* g=p->g; u8 down[PH_COUNT];
  for(int i=0;i<PH_LT;i++) down[i]=(u8)(sdl.Button(g,i)&0xFF);
  down[PH_LT]=sdl.Axis(g,4)>7700; down[PH_RT]=sdl.Axis(g,5)>7700;
  u64 bits=pad_bits(down,p->layout);
  /* SDL's Y axes point down, the Switch's up */
  i32 x=sdl.Axis(g,0), y=-(i32)sdl.Axis(g,1), x2=sdl.Axis(g,2), y2=-(i32)sdl.Axis(g,3);
  if(y>32767) y=32767; if(y2>32767) y2=32767;
  pad_stick(x,y,lx,ly); pad_stick(x2,y2,rx,ry);
  /* a new button press on player 1's controller makes it the controller in use (sticks don't). Menus and the prompts
     shared by everyone follow it: only player 1 drives menus, and two players pressing flipped the menu's icons.
     The other players' own HUD icons follow their own controllers (third_party/lasrecomp nvn/cmdbuf.c icons_bind) */
  if(player==0 && !p->parked && (bits&~p->prev_b)) pad_set_active(p->kind);
  p->prev_b=bits; *b=bits;
  if(!p->parked) sdl_rumble(p,player);   /* (a parked controller's slot may be another player's: no shaking for it) */
}
/* ---------------------------------------------------------------- the co-op controller screen
   CO-OP > LOCAL asks the Switch's controller applet who plays (svc_core.c, applet 0x0C). As on the Switch, a screen
   with the player slots comes up (drawn by runtime/las/pc_menu.cpp coop_draw): each controller presses A to take the
   next free slot, B gives it up again, and player 1 presses A or + when everybody is in (B there goes back). The
   keyboard is one more device there, in press order like the controllers (X / Space joins, Enter starts, Z or Esc
   goes back or leaves), and afterwards plays the slot it took (g_kb_slot). Before the screen was ever used it plays
   player 1, alongside player 1's controller. Devices that didn't join are parked: they play nobody until the screen
   is shown again.
   Threads: opened from the game's thread (svc_core.c), input on the frontend loop (video_poll), drawn on the present
   path; g_coop_lock covers it. */
#define COOP_KEYBOARD 0xFFFFFFFFu
static SRWLOCK g_coop_lock=SRWLOCK_INIT;
static struct { volatile int open; int hi, n, result; u32 who[HID_MAX_PLAYERS]; KEvent* done; } g_coop;
static int g_p1_claimed;   /* player 1 was picked (first press, or the co-op screen) */
static volatile int g_kb_slot=-1;   /* the keyboard's player: -1 player 1 (no co-op screen yet), 0-3 the slot it took, -2 parked */
static HostPad* coop_pad(u32 id){ for(int i=0;i<HID_MAX_PLAYERS;i++) if(g_host[i].g && g_host[i].id==id) return &g_host[i]; return NULL; }
/* the joined controllers into slots 0.., the others parked in the slots left (frontend thread, lock held) */
static void coop_assign(void){
  HostPad old[HID_MAX_PLAYERS]; memcpy(old,g_host,sizeof old); memset(g_host,0,sizeof g_host);
  int used[HID_MAX_PLAYERS]={0};
  for(int s=0;s<g_coop.n;s++){ if(g_coop.who[s]==COOP_KEYBOARD) continue;
    for(int i=0;i<HID_MAX_PLAYERS;i++) if(!used[i] && old[i].g && old[i].id==g_coop.who[s]){ used[i]=1; g_host[s]=old[i]; g_host[s].parked=0; break; } }
  int kb=-1; for(int s=0;s<g_coop.n;s++) if(g_coop.who[s]==COOP_KEYBOARD) kb=s;
  for(int i=0;i<HID_MAX_PLAYERS;i++){ if(used[i] || !old[i].g) continue;
    int at=-1;   /* a free slot, the keyboard's last */
    for(int s=HID_MAX_PLAYERS-1;s>=0 && at<0;s--) if(!g_host[s].g && s!=kb) at=s;
    if(at<0 && kb>=0 && !g_host[kb].g) at=kb;
    if(at>=0){ g_host[at]=old[i]; g_host[at].parked=1; } }
  for(int s=0;s<HID_MAX_PLAYERS;s++){ g_hid_rumble[s][0]=g_hid_rumble[s][1]=0.f;
    if(!g_host[s].g) continue; sdl.SetPlayer(g_host[s].g,g_host[s].parked? -1 : s); sdl.Rumble(g_host[s].g,0,0,0); g_host[s].last_l=g_host[s].last_r=0;
    const char* nm=sdl.Name(g_host[s].g);
    LOG("controllers: co-op screen: %s %s\n",nm? nm : "a controller",g_host[s].parked? "sits out" : s==0? "is player 1" : s==1? "is player 2" : s==2? "is player 3" : "is player 4"); }
  g_p1_claimed=1;
  g_kb_slot=-2; for(int s=0;s<g_coop.n;s++) if(g_coop.who[s]==COOP_KEYBOARD) g_kb_slot=s;
  if(g_kb_slot>=0) LOG("controllers: co-op screen: the keyboard is player %d\n",g_kb_slot+1); else LOG("controllers: co-op screen: the keyboard sits out\n");
  if(g_host[0].g && !g_host[0].parked) pad_set_active(g_host[0].kind); else if(g_kb_slot==0) pad_set_active(PAD_KIND_KEYBOARD);
}
static void coop_finish(int result){   /* lock held */
  g_coop.result=result; g_coop.open=0;
  if(!result) coop_assign();
  LOG("controllers: co-op screen %s (%d player(s))\n",result? "cancelled" : "confirmed",g_coop.n);
  if(g_coop.done){ kevent_signal(g_coop.done); kobj_unref(&g_coop.done->o); g_coop.done=NULL; } }
/* svc_core.c: the game started the controller applet. done is signalled when the screen closes */
void coop_screen_open(int lo, int hi, KEvent* done){
  AcquireSRWLockExclusive(&g_coop_lock);
  if(g_coop.done){ kevent_signal(g_coop.done); kobj_unref(&g_coop.done->o); }
  if(hi<1 || hi>HID_MAX_PLAYERS) hi=HID_MAX_PLAYERS;
  g_coop.hi=hi; g_coop.n=0; g_coop.result=-1; g_coop.done=done; if(done) kobj_ref(&done->o);
  g_coop.open=1;
  LOG("controllers: co-op screen open (game asks %d-%d players)\n",lo,hi);
  ReleaseSRWLockExclusive(&g_coop_lock); }
int coop_screen_is_open(void){ return g_coop.open; }
/* -1 while open, 0 confirmed, 1 cancelled; *players: how many joined */
int coop_screen_result(int* players){ AcquireSRWLockShared(&g_coop_lock); int r=g_coop.result; if(players) *players=g_coop.n; ReleaseSRWLockShared(&g_coop_lock); return r; }
/* for drawing: each slot's name ("" when free), the slot count; returns 0 when the screen is closed */
int coop_screen_view(char names[4][64], int* n, int* slots){
  AcquireSRWLockShared(&g_coop_lock);
  int open=g_coop.open; *n=g_coop.n; *slots=g_coop.hi;
  for(int s=0;s<4;s++){ names[s][0]=0; if(s>=g_coop.n) continue;
    if(g_coop.who[s]==COOP_KEYBOARD){ snprintf(names[s],64,"Keyboard"); continue; }
    HostPad* p=coop_pad(g_coop.who[s]); const char* nm= p? sdl.Name(p->g) : NULL;
    snprintf(names[s],64,"%s",nm && *nm? nm : p? pad_kind_name(p->kind) : "Controller"); }
  ReleaseSRWLockShared(&g_coop_lock); return open; }
/* one device's new presses (Switch bits: A 0, B 1, + 10). dev: a controller's id or COOP_KEYBOARD (frontend thread) */
static void coop_press(u32 dev, u64 pressed){
  const u64 A=1, B=2, PLUS=1ull<<10;
  if(!(pressed&(A|B|PLUS))) return;
  AcquireSRWLockExclusive(&g_coop_lock);
  if(g_coop.open){
    int j=-1; for(int s=0;s<g_coop.n;s++) if(g_coop.who[s]==dev) j=s;
    if(j==0){ if(pressed&(A|PLUS)) coop_finish(0); else if(pressed&B) coop_finish(1); }
    else if(j>0){ if(pressed&B){ for(int s=j;s+1<g_coop.n;s++) g_coop.who[s]=g_coop.who[s+1]; g_coop.n--; } }
    else if(pressed&A){ if(g_coop.n<g_coop.hi) g_coop.who[g_coop.n++]=dev; }
    else if((pressed&B) && !g_coop.n) coop_finish(1);
  }
  ReleaseSRWLockExclusive(&g_coop_lock); }
void coop_screen_cancel(void){ AcquireSRWLockExclusive(&g_coop_lock); if(g_coop.open) coop_finish(1); ReleaseSRWLockExclusive(&g_coop_lock); }

/* 1 if player 1's controller was read. Players 2 to 4 go straight to g_players */
static int sdl_poll(u64* b, i32* lx, i32* ly, i32* rx, i32* ry){
  if(!sdl.Init) return 0;
  sdl.Update(); sdl.Flush(0,0xFFFFFFFFu); /* (nothing reads SDL's event queue) */
  /* (under the co-op lock: the co-op screen's drawing reads the controllers' names) */
  AcquireSRWLockExclusive(&g_coop_lock);
  for(int i=0;i<HID_MAX_PLAYERS;i++) if(g_host[i].g && !(sdl.Connected(g_host[i].g)&0xFF)){ sdl.Close(g_host[i].g); memset(&g_host[i],0,sizeof g_host[i]);
    g_hid_rumble[i][0]=g_hid_rumble[i][1]=0.f; LOG("controllers: player %d disconnected\n",i+1); }
  ReleaseSRWLockExclusive(&g_coop_lock);
  u64 now=plat_ns();
  if(now-g_sdl_scan>=1000000000ull){ g_sdl_scan=now;
    int cnt=0; u32* ids=sdl.List(&cnt);
    for(int i=0;ids && i<cnt;i++){ int known=0, slot=-1;
      for(int s=HID_MAX_PLAYERS-1;s>=0;s--){ if(g_host[s].g && g_host[s].id==ids[i]) known=1; if(!g_host[s].g && (s==0 || s!=g_kb_slot)) slot=s; }   /* (not the keyboard's slot) */
      if(known || slot<0) continue;
      SDLPad* g=sdl.Open(ids[i]); if(!g) continue;
      HostPad* p=&g_host[slot]; memset(p,0,sizeof *p); p->g=g; p->id=sdl.ID(g); p->kind=pad_pick_kind(g); p->layout=pad_pick_layout(g);
      sdl.SetPlayer(g,slot);
      { const char* nm=sdl.Name(g); LOG("controllers: player %d is %s (%s, type %d, %s button layout)\n",slot+1,nm? nm : "a controller",pad_kind_name(p->kind),sdl.Type(g),p->layout==LAYOUT_NINTENDO? "Nintendo" : "Xbox"); }
      if(g_active_pad_kind==PAD_KIND_NONE || slot==0) pad_set_active(p->kind); }
    if(ids) sdl.Free(ids); }
  /* Player 1 is whichever controller presses a button first, like a PC game's "press any button": the game's menus
     follow player 1 only, and otherwise the controller found first at launch (often not the one in hand) took it.
     Its slot is swapped with player 1's; it happens once per run. */
  /* the co-op screen: every controller's presses go to it, the game gets none (a controller unplugged there leaves its slot) */
  if(g_coop.open){
    AcquireSRWLockExclusive(&g_coop_lock);
    for(int s=0;s<g_coop.n;) if(g_coop.who[s]!=COOP_KEYBOARD && !coop_pad(g_coop.who[s])){ for(int t=s;t+1<g_coop.n;t++) g_coop.who[t]=g_coop.who[t+1]; g_coop.n--; } else s++;
    ReleaseSRWLockExclusive(&g_coop_lock);
    int n=0;
    for(int i=0;i<HID_MAX_PLAYERS;i++){ HostPad* p=&g_host[i]; if(i) { g_players[i].buttons=0; g_players[i].lx=g_players[i].ly=g_players[i].rx=g_players[i].ry=0; }
      if(!p->g) continue;
      if(!p->parked) n++;
      u64 before=p->prev_b, bits=0; i32 a,c,d,e; sdl_read(p,i,&bits,&a,&c,&d,&e);
      coop_press(p->id,bits&~before); }
    g_players_connected=n;
    return 0; }
  { int claimed=g_p1_claimed;
    if(!claimed) for(int i=0;i<HID_MAX_PLAYERS && !claimed;i++){ SDLPad* g=g_host[i].g; if(!g) continue;
      int down=0; for(int k=0;k<PH_LT && !down;k++) if(sdl.Button(g,k)&0xFF) down=1;
      if(!down) continue;
      claimed=g_p1_claimed=1;
      if(i){ HostPad t=g_host[0]; g_host[0]=g_host[i]; g_host[i]=t;
        sdl.SetPlayer(g_host[0].g,0); if(g_host[i].g) sdl.SetPlayer(g_host[i].g,i);
        g_hid_rumble[0][0]=g_hid_rumble[0][1]=g_hid_rumble[i][0]=g_hid_rumble[i][1]=0.f;
        LOG("controllers: %s pressed first: it is player 1 now\n",pad_kind_name(g_host[0].kind));
        pad_set_active(g_host[0].kind); } } }
  int n=0, got=0;
  for(int i=0;i<HID_MAX_PLAYERS;i++){ HostPad* p=&g_host[i];
    if(!p->g || p->parked){ if(i){ g_players[i].connected=0; g_players[i].buttons=0; }
      if(p->g){ u64 bits=0; i32 a,c,d,e; sdl_read(p,i,&bits,&a,&c,&d,&e); }   /* (read: keeps its rumble off and its presses fresh) */
      continue; }
    n++;
    i32 a=0,c=0,d=0,e=0; u64 bits=0; sdl_read(p,i,&bits,&a,&c,&d,&e);
    if(!i){ *b|=bits; got=1; if(!*lx && !*ly){ *lx=a; *ly=c; } if(!*rx && !*ry){ *rx=d; *ry=e; } continue; }
    pad_stick_bits(&bits,a,c,d,e);
    g_players[i].buttons=bits; g_players[i].lx=a; g_players[i].ly=c; g_players[i].rx=d; g_players[i].ry=e; g_players[i].connected=1; }
  g_players_connected=n;
  return got;
}

/* The button icons one player's HUD shows (third_party/lasrecomp nvn/cmdbuf.c icons_bind): that player's controller,
   as prompt sets go (0 Nintendo, 1 Xbox, 2 PlayStation); -1 when the player has no controller of their own */
int swr_player_prompt_set(int player){
  { extern volatile int g_icon_override; if(g_icon_override>=0) return g_icon_override; }   /* PC Settings "Button pictures" */
  if(player<0 || player>=HID_MAX_PLAYERS || !g_host[player].g) return -1;
  int k=g_host[player].kind;
  return k==PAD_KIND_XBOX? 1 : k==PAD_KIND_PLAYSTATION? 2 : k==PAD_KIND_NINTENDO? 0 : -1;
}

/* PC Settings (runtime/las/pc_menu.cpp, linked from the LAS archive) */
#ifdef SWR_LAS
extern int pcmenu_is_open(void); extern void pcmenu_toggle(void); extern u64 pcmenu_input(u64 b);
#else   /* (renderers without the menu) */
static int pcmenu_is_open(void){ return 0; } static void pcmenu_toggle(void){} static u64 pcmenu_input(u64 b){ return b; }
#endif
static void set_fullscreen(int on);
/* PC Settings "Display": fullscreen, or a window whose drawing area is w x h (centred on its monitor, never larger
   than the monitor's work area). Any thread: the window thread does it (WM_APP+9). */
void backend_apply_display(int mode, int w, int h){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+9,(WPARAM)mode,MAKELPARAM(w,h)); }
static void apply_display(int mode, int w, int h){
  if(mode==2){ set_fullscreen(1); return; }
  set_fullscreen(0);
  MONITORINFO mi={sizeof mi}; if(!GetMonitorInfo(MonitorFromWindow(g_hwnd,MONITOR_DEFAULTTOPRIMARY),&mi)) return;
  g_borderless=mode==1;
  DWORD st=GetWindowLong(g_hwnd,GWL_STYLE);
  st=g_borderless?st&~WS_OVERLAPPEDWINDOW:st|WS_OVERLAPPEDWINDOW;
  SetWindowLong(g_hwnd,GWL_STYLE,st);
  int aw=mi.rcWork.right-mi.rcWork.left, ah=mi.rcWork.bottom-mi.rcWork.top;
  RECT r={0}; AdjustWindowRect(&r,st,FALSE);
  int frame_w=r.right-r.left, frame_h=r.bottom-r.top;
  if(w<320 || h<180){w=aw;h=w*9/16;}
  double scale=fmin(1.0,fmin((double)(aw-frame_w)/w,(double)(ah-frame_h)/h));
  int ww=(int)(w*scale)+frame_w, wh=(int)(h*scale)+frame_h;
  SetWindowPos(g_hwnd,NULL,mi.rcWork.left+(aw-ww)/2,mi.rcWork.top+(ah-wh)/2,ww,wh,SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_FRAMECHANGED);
  LOG("window: PC Settings asked for a %dx%d window\n",w,h);
}
static void set_fullscreen(int on){
  DWORD st=GetWindowLong(g_hwnd,GWL_STYLE);
  if(on && !g_fullscreen){
    MONITORINFO mi={sizeof mi};
    if(GetWindowPlacement(g_hwnd,&g_wp) && GetMonitorInfo(MonitorFromWindow(g_hwnd,MONITOR_DEFAULTTOPRIMARY),&mi)){
      LOG("window: fullscreen on a %ldx%ld display\n",mi.rcMonitor.right-mi.rcMonitor.left,mi.rcMonitor.bottom-mi.rcMonitor.top);
      SetWindowLong(g_hwnd,GWL_STYLE,st&~WS_OVERLAPPEDWINDOW);
      SetWindowPos(g_hwnd,HWND_TOP,mi.rcMonitor.left,mi.rcMonitor.top,mi.rcMonitor.right-mi.rcMonitor.left,mi.rcMonitor.bottom-mi.rcMonitor.top,SWP_NOOWNERZORDER|SWP_FRAMECHANGED); }
    ShowCursor(FALSE); g_fullscreen=1;
  } else if(!on && g_fullscreen){
    SetWindowLong(g_hwnd,GWL_STYLE,g_borderless?st&~WS_OVERLAPPEDWINDOW:st|WS_OVERLAPPEDWINDOW); SetWindowPlacement(g_hwnd,&g_wp);
    SetWindowPos(g_hwnd,NULL,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOZORDER|SWP_NOOWNERZORDER|SWP_FRAMECHANGED);
    ShowCursor(TRUE); g_fullscreen=0; }
}

/* optional: launch the Lossless Scaling app next to the game (lossless_scaling=1).
   This path doesn't touch its dll, the app just captures our window. */
static int file_exists_(const char* p){ DWORD a=GetFileAttributesA(p); return a!=INVALID_FILE_ATTRIBUTES && !(a&FILE_ATTRIBUTE_DIRECTORY); }
static int ls_find(char* out){
  if(g_ls_path[0] && file_exists_(g_ls_path)){ strcpy(out,g_ls_path); return 1; }
  static char libs[10][600]; int nl=0;
  typedef LONG (WINAPI*RGV)(HKEY,LPCSTR,LPCSTR,DWORD,LPDWORD,PVOID,LPDWORD);
  HMODULE a=LoadLibraryA("advapi32.dll"); RGV rgv= a? (RGV)GetProcAddress(a,"RegGetValueA") : NULL;
  char sp[600]; DWORD sz=sizeof sp;
  if(rgv && rgv(HKEY_CURRENT_USER,"Software\\Valve\\Steam","SteamPath",0x0000ffff,NULL,sp,&sz)==0 && sp[0]){ strncpy(libs[nl],sp,599); libs[nl][599]=0; nl++; }
  strcpy(libs[nl++],"C:\\Program Files (x86)\\Steam"); strcpy(libs[nl++],"C:\\Program Files\\Steam");
  { char vdf[700]; snprintf(vdf,sizeof vdf,"%s\\steamapps\\libraryfolders.vdf",libs[0]); FILE* f=fopen(vdf,"r");
    if(f){ char ln[800]; while(fgets(ln,sizeof ln,f) && nl<10){ char* p=strstr(ln,"\"path\""); if(!p) continue; p=strchr(p+6,'"'); if(!p) continue; p++; char* e=strchr(p,'"'); if(!e) continue; *e=0;
        int k=0; for(char* q=p;*q && k<599;q++){ if(q[0]=='\\' && q[1]=='\\') q++; libs[nl][k++]=*q; } libs[nl][k]=0; nl++; }
      fclose(f); } }
  for(int i=0;i<nl;i++){ char c[800]; snprintf(c,sizeof c,"%s\\steamapps\\common\\Lossless Scaling\\LosslessScaling.exe",libs[i]); for(char* q=c;*q;q++) if(*q=='/') *q='\\';
    if(file_exists_(c)){ strcpy(out,c); return 1; } }
  return 0; }
static void ls_launch(void){
  if(!g_ls_mode) return;
  if(FindWindowA(NULL,"Lossless Scaling")){ LOG("lossless scaling: already running\n"); return; }
  char p[1024]; if(!ls_find(p)){ LOG("lossless scaling: not found (install it from Steam, or set lossless_path=C:\\...\\LosslessScaling.exe in the .ini)\n"); return; }
  char dir[1024]; strcpy(dir,p); char* sl=strrchr(dir,'\\'); if(sl) *sl=0;
  STARTUPINFOA si; memset(&si,0,sizeof si); si.cb=sizeof si; si.dwFlags=STARTF_USESHOWWINDOW; si.wShowWindow=SW_SHOWMINNOACTIVE; PROCESS_INFORMATION pi;
  if(CreateProcessA(p,NULL,NULL,NULL,FALSE,0,NULL,dir,&si,&pi)){ CloseHandle(pi.hThread); CloseHandle(pi.hProcess); LOG("lossless scaling: started (%s)\n",p); }
  else LOG("lossless scaling: could not open %s (error %lu)\n",p,(unsigned long)GetLastError());
  SetForegroundWindow(g_hwnd); }

/* window title update for lsfg on/off, posted from the GPU thread */
static char g_title[256];
void backend_lsfg_state(int on, int mult){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+7,(WPARAM)on,(LPARAM)mult); }
/* F7 recording state in the title bar */
volatile int g_rec_toggle;
void backend_rec_state(int on){ if(g_hwnd) PostMessageA(g_hwnd,WM_APP+8,(WPARAM)on,0); }
static const char* HELP=
  "FUA3 - controls\n\n"
  "Controller (Xbox, PlayStation, Switch Pro and others): same as the Switch controller, buttons by position.\n\n"
  "Keyboard:\n"
  "  Arrows = D-Pad     W A S D = Left stick    I J K L = Right stick\n"
  "  X / Space = A    Z = B    C = X    V = Y\n"
  "  Q = L   E = R   1 = ZL   3 = ZR   Enter = +   Backspace = -\n\n"
  "F1 = this help   F3 = screenshot   F4 = FPS limit 60 / unlimited   F5 = diagnostic dump (trace)\n"
  "F7 = record .mp4 video (press F7 again to stop; saved in the recordings folder)\n"
  "F8 = instant full-resolution screenshot (PNG in the captures folder)\n"
  "F11 / Alt+Enter = fullscreen   Esc = quit";

static u64 keymap(WPARAM k){
  switch(k){ case 'X': case VK_SPACE: return 1ull<<0; case 'Z': return 1ull<<1; case 'C': return 1ull<<2; case 'V': return 1ull<<3;
    case 'Q': return 1ull<<6; case 'E': return 1ull<<7; case '1': return 1ull<<8; case '3': return 1ull<<9;
    case VK_RETURN: return 1ull<<10; case VK_BACK: return 1ull<<11;
    case VK_LEFT: return 1ull<<12; case VK_UP: return 1ull<<13; case VK_RIGHT: return 1ull<<14; case VK_DOWN: return 1ull<<15;
    /* stick keys, turned into axes later */
    case 'A': return 1ull<<40; case 'W': return 1ull<<41; case 'D': return 1ull<<42; case 'S': return 1ull<<43;
    case 'J': return 1ull<<44; case 'I': return 1ull<<45; case 'L': return 1ull<<46; case 'K': return 1ull<<47; }
  return 0; }

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l){
  switch(m){
  case WM_CLOSE: LOG("window: closed by the user or the system\n"); g_quit=1; return 0;
  case WM_QUERYENDSESSION: LOG("window: Windows is logging off / shutting down\n"); break;
  case WM_POWERBROADCAST: if(w==PBT_APMSUSPEND) LOG("window: the PC is going to sleep\n"); else if(w==PBT_APMRESUMEAUTOMATIC) LOG("window: the PC resumed from sleep\n"); break;
  case WM_SIZE: { int nw=LOWORD(l), nh=HIWORD(l); if(nw<1) nw=1; if(nh<1) nh=1;
      if(nw!=g_ww || nh!=g_wh){ static int said; if(said++<20) LOG("window: %dx%d%s\n",nw,nh,g_fullscreen? " (fullscreen)" : ""); }
      g_ww=nw; g_wh=nh; return 0; }
  case WM_SYSKEYDOWN: if(w==VK_RETURN){ if(!(l&(1<<30))) set_fullscreen(!g_fullscreen); return 0; } if(w==VK_F4) break; /* let Alt+F4 through */
  /* fallthrough */
  case WM_KEYDOWN:
    /* a held key auto-repeats (bit 30): the one-shot actions below only fire on the first press,
       or holding F7 would start and stop the recording every frame */
    if((l&(1<<30)) && (w==VK_ESCAPE||w==VK_F1||w==VK_F3||w==VK_F4||w==VK_F5||w==VK_F7||w==VK_F8||w==VK_F11)) return 0;
    if(w==VK_ESCAPE && pcmenu_is_open()){ pcmenu_toggle(); return 0; }   /* Esc closes PC Settings first */
    if(w==VK_ESCAPE && g_coop.open){ coop_press(COOP_KEYBOARD,2); return 0; }   /* then the co-op screen: the keyboard's B */
    if(w==VK_ESCAPE){ /* one stray key press shouldn't lose the player's progress. No is the default answer */
      int fs=g_fullscreen; if(fs) set_fullscreen(0);
      if(MessageBoxA(h,"Quit the game?\n\nAnything you haven't saved will be lost.","Quit",MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2)==IDYES){ LOG("window: Esc pressed, quitting\n"); g_quit=1; }
      else { LOG("window: Esc pressed, player chose to keep playing\n"); if(fs) set_fullscreen(1); }
      return 0; }
    if(w==VK_F9){ if(!(l&(1<<30))){ extern volatile int g_pick_req; g_pick_req=1; } return 0; }
    if(w==VK_F11){ set_fullscreen(!g_fullscreen); return 0; }
    /* F1: PC Settings (runtime/las/pc_menu.cpp); Shift+F1: the keys help */
    if(w==VK_F1 && !(GetKeyState(VK_SHIFT)&0x8000)){ pcmenu_toggle(); return 0; }
    if(w==VK_F1){ int fs=g_fullscreen; if(fs) set_fullscreen(0); MessageBoxA(h,HELP,"FUA3",MB_OK|MB_ICONINFORMATION); if(fs) set_fullscreen(1); return 0; }
    if(w==VK_F3){
#ifdef SWR_LAS
      extern void swr_las_request_screenshot(void); swr_las_request_screenshot();
#else
      g_shot_req=1;
#endif
      return 0; }
    if(w==VK_F7){ g_rec_toggle=1; return 0; }
    if(w==VK_F8){
#ifdef SWR_LAS
      extern void swr_las_request_screenshot(void); swr_las_request_screenshot();
#else
      extern volatile int g_shot8_req; g_shot8_req=1;
#endif
      return 0; }
    if(w==VK_F5){ extern void gpu_gl_dump_rts(void); extern void kernel_dump_threads(void); extern __thread FILE* g_log_redirect;
      CreateDirectoryA("captures",NULL); FILE* f=fopen("captures/threads.txt","w");   /* written next to the trace */
      if(f){ g_log_redirect=f; kernel_dump_threads(); g_log_redirect=NULL; fclose(f); }
      kernel_dump_threads(); gpu_gl_dump_rts(); return 0; }
    if(w==VK_F4){ g_opt_fps= g_opt_fps==0? 1 : 0; char t[64]; snprintf(t,sizeof t,"FPS limit: %s",g_opt_fps==0? "unlimited" : "60"); SetWindowTextA(h,t); { extern void ini_set(const char*, const char*); char v[8]; snprintf(v,sizeof v,"%d",g_opt_fps); ini_set("fps_limit",v); } return 0; }
    keys_held|=keymap(w); return 0;
  case WM_SYSKEYUP: case WM_KEYUP: keys_held&=~keymap(w); return 0;
  case WM_KILLFOCUS: keys_held=0; return 0;
  case WM_APP+8: { char t[300]; if(w) snprintf(t,sizeof t,"%s  |  RECORDING (F7 to stop)",g_title); else snprintf(t,sizeof t,"%s  |  Video saved in the recordings folder",g_title); SetWindowTextA(h,t); return 0; }
  case WM_APP+9: apply_display((int)w,LOWORD(l),HIWORD(l)); return 0;
  /* the screen changed under a fullscreen window (another display switched on, a TV instead of the monitor, a new
     desktop resolution): refit to the monitor it is on now, so "Match screen" draws at that screen's size */
  case WM_DISPLAYCHANGE: case WM_DPICHANGED:
    if(g_fullscreen){ MONITORINFO mi={sizeof mi};
      if(GetMonitorInfo(MonitorFromWindow(h,MONITOR_DEFAULTTONEAREST),&mi)){
        LOG("window: display changed, fullscreen now %ldx%ld\n",mi.rcMonitor.right-mi.rcMonitor.left,mi.rcMonitor.bottom-mi.rcMonitor.top);
        SetWindowPos(h,HWND_TOP,mi.rcMonitor.left,mi.rcMonitor.top,mi.rcMonitor.right-mi.rcMonitor.left,mi.rcMonitor.bottom-mi.rcMonitor.top,SWP_NOOWNERZORDER|SWP_FRAMECHANGED); }
      return 0; }
    break;
  case WM_APP+7: { char t[160]; if(w) snprintf(t,sizeof t,"%s  |  LSFG ON x%d (frame generation)",g_title,(int)l); else snprintf(t,sizeof t,"%s  |  LSFG standby",g_title); SetWindowTextA(h,t); return 0; }
  case WM_SETCURSOR: if(g_fullscreen && LOWORD(l)==HTCLIENT){ SetCursor(NULL); return TRUE; } break;
  }
  return DefWindowProcA(h,m,w,l);
}

static char g_title[256];
/* window + message pump on their own thread so nothing stalls them */
static void win_thread(void* arg){ (void)arg;
  HINSTANCE hi=GetModuleHandle(NULL);
  /* real pixels: without this, Windows gives a display set above 100% scaling a smaller pretend size
     (1920x1080 at 150% = 1280x720) and stretches the picture, so the game looked soft in fullscreen */
  { typedef BOOL (WINAPI *SetCtx)(HANDLE); HMODULE u=GetModuleHandleA("user32.dll");
    SetCtx f= u? (SetCtx)(void*)GetProcAddress(u,"SetProcessDpiAwarenessContext") : NULL;
    if(!(f && f((HANDLE)(INT_PTR)-4))) SetProcessDPIAware(); }   /* -4: per-monitor v2 */
  WNDCLASSA wc={0}; wc.style=CS_OWNDC; wc.lpfnWndProc=wndproc; wc.hInstance=hi; wc.hCursor=LoadCursor(NULL,IDC_ARROW);
  wc.hIcon=LoadIcon(hi,MAKEINTRESOURCE(1));
  HICON icon_small=NULL;
  if(!wc.hIcon){ /* no icon ships: the launcher makes cache\fua3.ico from the player's own game data (tools\make_steam_art.py --icon) */
    char ip[1200]; snprintf(ip,sizeof ip,"%scache\\fua3.ico",g_exedir);
    wc.hIcon=(HICON)LoadImageA(NULL,ip,IMAGE_ICON,GetSystemMetrics(SM_CXICON),GetSystemMetrics(SM_CYICON),LR_LOADFROMFILE);
    if(wc.hIcon) icon_small=(HICON)LoadImageA(NULL,ip,IMAGE_ICON,GetSystemMetrics(SM_CXSMICON),GetSystemMetrics(SM_CYSMICON),LR_LOADFROMFILE); }
  if(!wc.hIcon) wc.hIcon=LoadIcon(NULL,IDI_APPLICATION);
  wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH); wc.lpszClassName="SwitchRecompWnd";
  RegisterClassA(&wc);
  { RECT wa; if(SystemParametersInfoA(SPI_GETWORKAREA,0,&wa,0)){ int mw=wa.right-wa.left-16, mh=wa.bottom-wa.top-40;
      if(g_ww>mw || g_wh>mh){ double k= (double)mw/g_ww < (double)mh/g_wh? (double)mw/g_ww : (double)mh/g_wh;
        LOG("window: %dx%d is larger than the screen, using %dx%d\n",g_ww,g_wh,(int)(g_ww*k),(int)(g_wh*k)); g_ww=(int)(g_ww*k); g_wh=(int)(g_wh*k); } } }
  RECT r={0,0,g_ww,g_wh}; AdjustWindowRect(&r,WS_OVERLAPPEDWINDOW,FALSE);
  g_hwnd=CreateWindowA("SwitchRecompWnd",g_title,WS_OVERLAPPEDWINDOW|WS_VISIBLE,CW_USEDEFAULT,CW_USEDEFAULT,r.right-r.left,r.bottom-r.top,NULL,NULL,hi,NULL);
  if(icon_small) SendMessageA(g_hwnd,WM_SETICON,ICON_SMALL,(LPARAM)icon_small);
  g_hdc=GetDC(g_hwnd);
  PIXELFORMATDESCRIPTOR pfd={sizeof pfd,1,PFD_DRAW_TO_WINDOW|PFD_SUPPORT_OPENGL|PFD_DOUBLEBUFFER,PFD_TYPE_RGBA,32};
  pfd.cDepthBits=24; pfd.cStencilBits=8; pfd.iLayerType=PFD_MAIN_PLANE;
#ifndef SWR_LAS
  if(!angle_requested()) SetPixelFormat(g_hdc,ChoosePixelFormat(g_hdc,&pfd),&pfd);
#endif
  if(g_want_display>=0) {
#ifdef SWR_LAS
    extern int g_opt_render_h;
    apply_display(g_want_display,g_opt_render_h*16/9,g_opt_render_h);
#else
    apply_display(g_want_display,g_ww,g_wh);
#endif
  }
  else if(g_want_fs) set_fullscreen(1);
  ls_launch();
  SetEvent(g_ready);
  MSG msg; while(GetMessageA(&msg,NULL,0,0)>0){ TranslateMessage(&msg); DispatchMessageA(&msg); }
  LOG("window: message loop ended, quitting\n"); g_quit=1;
}

void video_init(const char* title){
  const char* override=getenv("SWR_RENDERER"); if(override && *override) backend_ini("renderer",override);
  snprintf(g_title,sizeof g_title,"%s - FUA3  (F1 help)",title);
  xinput_load(); if(!getenv("SWR_NO_SDL3")) sdl_load(); timeBeginPeriod(1);
  g_ready=CreateEventA(NULL,TRUE,FALSE,NULL);
  _beginthread(win_thread,1<<20,NULL);
  WaitForSingleObject(g_ready,INFINITE);
  g_start=plat_ns(); if(getenv("SWR_REC")) g_rec_toggle=1;
  { /* under Proton the driver is Mesa; glthread has to be enabled from the Steam launch options */
    HMODULE nt=GetModuleHandleA("ntdll.dll"); if(nt && GetProcAddress(nt,"wine_get_version"))
      LOG("Proton/Wine detected: for more FPS put   mesa_glthread=true %%command%%   in the game's Steam launch options (moves the OpenGL driver work to another core)\n"); }
#ifndef SWR_LAS
  extern void gpu_gl_start(void); gpu_gl_start();
#endif
}
void* backend_hwnd(void){ return g_hwnd; }
/* 1 under Wine / Proton (Steam Deck, Linux): ntdll has wine_get_version */
int plat_on_wine(void){ static int w=-1; if(w<0){ HMODULE nt=GetModuleHandleA("ntdll.dll"); w= nt && GetProcAddress(nt,"wine_get_version")!=NULL; } return w; }

/* ---------------------------------------------------------------- GL, GPU thread */
typedef HGLRC (WINAPI *CCA)(HDC,HGLRC,const int*);
typedef BOOL (WINAPI *SWI)(int);
int backend_gl_create(void){
  const char* override=getenv("SWR_RENDERER");
  if(override && *override) backend_ini("renderer",override);
  if(angle_requested()){
    extern int g_opt_vsync;
    if(!swr_angle_create(g_hwnd,g_renderer,g_opt_vsync)){
      fatal("%s: %s",g_renderer,swr_angle_error()); return 0;
    }
    LOG("renderer: %s through ANGLE (experimental)\n",g_renderer); return 1;
  }
  HGLRC tmp=wglCreateContext(g_hdc); if(!tmp) return 0;
  wglMakeCurrent(g_hdc,tmp);
  CCA cca=(CCA)wglGetProcAddress("wglCreateContextAttribsARB");
  static const int vers[4][2]={{4,6},{4,5},{4,4},{4,3}};
  for(int i=0;i<4 && !g_ctx && cca;i++){ int ca[]={0x2091,vers[i][0],0x2092,vers[i][1],0x9126,0x00000001,0}; g_ctx=cca(g_hdc,NULL,ca);
    if(g_ctx) g_wctx=cca(g_hdc,g_ctx,ca); }   /* second shared context for the shader compile thread */
  wglMakeCurrent(NULL,NULL); wglDeleteContext(tmp);
  if(!g_ctx){ fatal("Your graphics card does not support OpenGL 4.3.\nPlease update your GPU driver."); return 0; }
  wglMakeCurrent(g_hdc,g_ctx);
  SWI si=(SWI)wglGetProcAddress("wglSwapIntervalEXT"); extern int g_opt_vsync; if(si) si(g_opt_vsync?1:0);
  return 1; }
void* backend_gl_proc(const char* n){
  if(swr_angle_active()) return swr_angle_proc(n);
  void* p=(void*)wglGetProcAddress(n);
  if(!p || p==(void*)1 || p==(void*)2 || p==(void*)3 || p==(void*)-1){ static HMODULE gl; if(!gl) gl=LoadLibraryA("opengl32.dll"); p=(void*)GetProcAddress(gl,n); }
  return p; }
void backend_gl_swap(void){
  if(swr_angle_active()){ if(!swr_angle_swap()) fatal("ANGLE presentation failed: %s",swr_angle_error()); }
  else SwapBuffers(g_hdc);
}
int backend_gl_worker_current(void){ return swr_angle_active()? swr_angle_worker_current() : g_wctx && wglMakeCurrent(g_hdc,g_wctx); }
void backend_window_size(int* w, int* h){ *w=g_ww; *h=g_wh; }
void video_present_rgba(const u32* px, int w, int h, int stride){ extern void gpu_gl_present_cpu(const u32*,int,int,int); gpu_gl_present_cpu(px,w,h,stride); }

static i32 axis(u64 b, int neg, int pos){ return ((b>>pos)&1? 32767:0) - ((b>>neg)&1? 32767:0); }
void video_poll(void){
  u64 scripted=0;
  if(g_script[0]){ /* "ms:hex[+duration[/period]],..." holds buttons or keyboard stick bits for 300 ms, for the duration,
                      or for 300 ms of each period during it */
    u64 el=(plat_ns()-g_start)/1000000ull; const char* p=g_script;
    while(*p){ u64 t=strtoull(p,(char**)&p,10); if(*p!=':') break; p++; u64 m=strtoull(p,(char**)&p,16); u64 dur=300, per=0;
      if(*p=='+'){ p++; dur=strtoull(p,(char**)&p,10); if(*p=='/'){ p++; per=strtoull(p,(char**)&p,10); } }
      if(el>=t && el<t+dur && (!per || (el-t)%per<300)) scripted|=m;
      if(*p==',') p++; } }
  /* the keyboard plays player 1 unless the co-op screen gave it another slot (or none): then it goes to its slot below */
  int kb_slot=g_kb_slot, kb_p1= kb_slot==-1 || kb_slot==0;
  u64 k=(kb_p1? keys_held : 0)|scripted, b=scripted&0xFFFFFFFFull;
  b|=k&0xFFFFull;
  { static u64 prev_keys; if(kb_p1 && (keys_held&~prev_keys)) pad_set_active(PAD_KIND_KEYBOARD); prev_keys=keys_held; }
  if(g_pad_cfg_dirty){ pad_rebuild(); /* a changed layout setting applies to the controllers already open */
    for(int i=0;i<HID_MAX_PLAYERS;i++) if(g_host[i].g) g_host[i].layout=pad_pick_layout(g_host[i].g); }
  i32 lx=axis(k,40,42), ly=axis(k,43,41), rx=axis(k,44,46), ry=axis(k,47,45);
  if(!sdl_poll(&b,&lx,&ly,&rx,&ry) && !sdl.Init && xget){   /* SDL3 sees XInput pads itself: this is only for when SDL3.dll is missing */
    for(DWORD i=0;i<4;i++){ XST s; if(xget(i,&s)) continue; XGP* g=&s.Gamepad; WORD x=g->wButtons; u8 down[PH_COUNT]; memset(down,0,sizeof down);
      down[PH_SOUTH]=!!(x&0x1000); down[PH_EAST]=!!(x&0x2000); down[PH_WEST]=!!(x&0x4000); down[PH_NORTH]=!!(x&0x8000);
      down[PH_LSTICK]=!!(x&0x0040); down[PH_RSTICK]=!!(x&0x0080); down[PH_LB]=!!(x&0x0100); down[PH_RB]=!!(x&0x0200);
      down[PH_LT]=g->bLeftTrigger>60; down[PH_RT]=g->bRightTrigger>60; down[PH_START]=!!(x&0x0010); down[PH_BACK]=!!(x&0x0020);
      down[PH_LEFT]=!!(x&0x0004); down[PH_UP]=!!(x&0x0001); down[PH_RIGHT]=!!(x&0x0008); down[PH_DOWN]=!!(x&0x0002);
      u64 bits=pad_bits(down,strcmp(g_pad_layout_set,"nintendo")? LAYOUT_XBOX : LAYOUT_NINTENDO);
      { static u64 prev; if(bits&~prev) pad_set_active(PAD_KIND_XBOX); prev=bits; }
      b|=bits; g_players_connected=1;
      if(!lx&&!ly) pad_stick(g->sThumbLX,g->sThumbLY,&lx,&ly); if(!rx&&!ry) pad_stick(g->sThumbRX,g->sThumbRY,&rx,&ry);
      break; }
  }
  /* stick-as-button bits 16..23 */
  if(lx<-16000) b|=1ull<<16; if(ly>16000) b|=1ull<<17; if(lx>16000) b|=1ull<<18; if(ly<-16000) b|=1ull<<19;
  if(rx<-16000) b|=1ull<<20; if(ry>16000) b|=1ull<<21; if(rx>16000) b|=1ull<<22; if(ry<-16000) b|=1ull<<23;
  /* the co-op screen: the keyboard joins like a controller; the game gets nothing while it is up */
  { static u64 kb_prev; u64 kb=(keys_held&0xFFFFull)|(sdl.Init? 0 : b&0xFFFFull);   /* (without SDL3 the XInput pad counts as the keyboard) */
    if(g_coop.open){ coop_press(COOP_KEYBOARD,kb&~kb_prev); b=0; lx=ly=rx=ry=0; }
    kb_prev=kb; }
  /* the keyboard as player 2-4: its own slot (parked: nobody) */
  if(kb_slot>0 && kb_slot<HID_MAX_PLAYERS && !g_coop.open){
    u64 kb=keys_held&0xFFFFull; i32 a=axis(keys_held,40,42), c=axis(keys_held,43,41), d=axis(keys_held,44,46), e=axis(keys_held,47,45);
    pad_stick_bits(&kb,a,c,d,e);
    if(pcmenu_is_open()){ kb=0; a=c=d=e=0; }
    g_players[kb_slot].buttons=kb; g_players[kb_slot].lx=a; g_players[kb_slot].ly=c; g_players[kb_slot].rx=d; g_players[kb_slot].ry=e;
    g_players[kb_slot].connected=1; g_players_connected++; }
  /* PC Settings first: Plus + Minus opens it; while it is open the game gets no buttons and no sticks (the keyboard
     always works in it, whichever player it is) */
  b=pcmenu_input(!kb_p1 && pcmenu_is_open()? b|(keys_held&0xFFFFull) : b);
  if(pcmenu_is_open()){ lx=ly=rx=ry=0; }
  g_pad.buttons=b; g_pad.lx=lx; g_pad.ly=ly; g_pad.rx=rx; g_pad.ry=ry;
}

void frontend_frame(void){
  extern u64 gpu_gl_screenshot(const char* path);
  if(g_shot_req){ g_shot_req=0; char p[MAX_PATH]; SYSTEMTIME t; GetLocalTime(&t); CreateDirectoryA("captures",NULL);
    snprintf(p,sizeof p,"captures/screenshot_%04d%02d%02d_%02d%02d%02d",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond); gpu_gl_screenshot(p); }
  /* test option: --shot=path --shot_every=N saves path_<frame> every N frames */
  { static int due; if(g_shot_every>0 && g_shot[0] && g_frames>=due){ due=g_frames+g_shot_every; char p[1100]; snprintf(p,sizeof p,"%s_%05d",g_shot,g_frames); gpu_gl_screenshot(p); } }
  if(g_seconds && plat_ns()-g_start>=(u64)g_seconds*1000000000ull){
    u64 h=gpu_gl_screenshot(g_shot[0]? g_shot : NULL); fprintf(stderr,"\nframes=%d hash=%016llx\n",g_frames,(unsigned long long)h);
    extern void save_hints(void); save_hints(); { extern void gpu_gl_rec_finish(void); gpu_gl_rec_finish(); } fflush(NULL); ExitProcess(0); }
}

/* ANGLE creates an OpenGL ES context. The desktop GL call queue rejects GLES
   in gl_thread(), so starting it makes the game run headless despite a valid
   ANGLE context. Create GLES directly on the GPU thread instead. */
int backend_glq_ok(void){ return !angle_requested(); }
