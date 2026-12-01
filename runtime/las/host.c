/* SwitchRecomp host layer for the imported LAS Vulkan renderer. Apache-2.0.
   The renderer's window is the runtime's Win32 window: the handful of SDL calls device.c makes are answered here, so
   no SDL ships. LAS's Zelda features (cosmetics, widescreen, menus, randomizer hooks) are off: each hook below gives
   the answer that means "feature not active". Nothing here pretends GPU work or synchronization happened. */
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include <windows.h>
#include <direct.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../cpu.h"
#include "bridge.h"
#include "../../third_party/lasrecomp/runtime/settings.h"
#include "../../third_party/lasrecomp/runtime/nvn/nvn.h"
#include "../../third_party/lasrecomp/runtime/nvn/tegra.h"
#include "../../third_party/lasrecomp/runtime/nvn/output_scale.h"
#include "../../third_party/lasrecomp/runtime/nvn/shader_prep.h"

/* Runs a console program without a window and waits for it: its exit code, -1 if it did not start or timed out. */
int swr_las_run_hidden(char* cmdline, unsigned timeout_ms){
  STARTUPINFOA si; PROCESS_INFORMATION pi; DWORD code=(DWORD)-1;
  memset(&si,0,sizeof si); si.cb=sizeof si;
  if(!CreateProcessA(NULL,cmdline,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi)) return -1;
  if(WaitForSingleObject(pi.hProcess,timeout_ms)==WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess,&code);
  else TerminateProcess(pi.hProcess,1);
  CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
  return (int)code;
}

/* SWR_LAS_SAMPLE=<ms> (diagnostics): samples every thread's instruction pointer; a present gap over <ms> writes the samples of
   that gap to las_samples.txt, one "tid module+offset" line each. */
#include <tlhelp32.h>
typedef struct { uint32_t t; DWORD tid; uint64_t rip; uint64_t f[14]; } SwrSamp;
#define SWR_SAMP_N 65536
static SwrSamp g_samp[SWR_SAMP_N];
static volatile LONG g_samp_w, g_samp_req, g_samp_label, g_samp_busy;
static const char* samp_mod(uint64_t rip, uint64_t* base){
  static struct { uint64_t b; char n[32]; } c[64]; static int nc;
  HMODULE m=NULL;
  if(!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)(uintptr_t)rip,&m) || !m){ *base=0; return "?"; }
  *base=(uint64_t)(uintptr_t)m;
  for(int i=0;i<nc;i++) if(c[i].b==*base) return c[i].n;
  if(nc==64) return "?";
  char p[MAX_PATH]; GetModuleFileNameA(m,p,sizeof p); const char* s=strrchr(p,'\\'); s=s? s+1 : p;
  c[nc].b=*base; snprintf(c[nc].n,sizeof c[nc].n,"%s",s);
  return c[nc++].n;
}
static DWORD WINAPI samp_thread(void* arg){ (void)arg;
  static HANDLE hs[512]; static DWORD ids[512]; int n=0; DWORD self=GetCurrentThreadId(), pid=GetCurrentProcessId(), last=0; int dumps=0;
  static __attribute__((aligned(16))) CONTEXT c;
  FILE* f=fopen("las_samples.txt","w");
  for(;;){
    DWORD now=GetTickCount();
    if(!n || now-last>1000){ last=now;
      for(int i=0;i<n;i++) CloseHandle(hs[i]);
      n=0; HANDLE s=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0); THREADENTRY32 te; te.dwSize=sizeof te;
      if(s!=INVALID_HANDLE_VALUE){ if(Thread32First(s,&te)) do{ if(te.th32OwnerProcessID==pid && te.th32ThreadID!=self && n<512){ HANDLE h=OpenThread(THREAD_SUSPEND_RESUME|THREAD_GET_CONTEXT|THREAD_QUERY_INFORMATION,FALSE,te.th32ThreadID); if(h){ hs[n]=h; ids[n++]=te.th32ThreadID; } } }while(Thread32Next(s,&te)); CloseHandle(s); } }
    for(int i=0;i<n;i++){
      if(SuspendThread(hs[i])==(DWORD)-1) continue;
      c.ContextFlags=CONTEXT_FULL; BOOL ok=GetThreadContext(hs[i],&c);
      if(ok){ LONG w=g_samp_w++; SwrSamp* e=&g_samp[w&(SWR_SAMP_N-1)]; e->t=GetTickCount(); e->tid=ids[i]; e->rip=c.Rip; memset(e->f,0,sizeof e->f);
        /* the stack, by unwind data (the thread is suspended, its stack stays put) */
        for(int d=0;d<14 && c.Rip;d++){ DWORD64 ib=0,est=0; PVOID hd=NULL; PRUNTIME_FUNCTION rf=RtlLookupFunctionEntry(c.Rip,&ib,NULL);
          if(!rf) break;
          e->f[d]=c.Rip; RtlVirtualUnwind(0,ib,c.Rip,rf,&c,&hd,&est,NULL); } }
      ResumeThread(hs[i]);
    }
    LONG req=InterlockedExchange(&g_samp_req,0);
    static int maxd=-1; if(maxd<0){ const char* e=getenv("SWR_LAS_SAMPLE_DUMPS"); maxd=e? atoi(e) : 14; }
    LONG busy=InterlockedExchange(&g_samp_busy,0);   /* (a busy-core stretch: its own budget, not the gap dumps') */
    if(busy){ req=busy; } else if(dumps>=maxd) req=0; else if(req) dumps++;
    if(req && f){ DWORD t2=GetTickCount(); fprintf(f,busy? "== busy %ld\n" : "== %ld\n",(long)req);
      for(LONG k=g_samp_w-1,lim=g_samp_w-SWR_SAMP_N;k>=0 && k>lim;k--){ SwrSamp* e=&g_samp[k&(SWR_SAMP_N-1)]; if(t2-e->t>(DWORD)req) break; uint64_t b; const char* m=samp_mod(e->rip,&b); fprintf(f,"%lu %s+%llx",(unsigned long)e->tid,m,(unsigned long long)(e->rip-b)); for(int d=0;d<14 && e->f[d];d++){ uint64_t b2; const char* m2=samp_mod(e->f[d],&b2); fprintf(f," %s+%llx",m2,(unsigned long long)(e->f[d]-b2)); } fputc(10,f); }
      fflush(f); }
    Sleep(3);
  }
  return 0;
}
/* (kernel_core_log, profiling) a game core ran near full for the last <ms>: dump that stretch. The first call only starts
   the sampler, so the ring holds a full stretch by the next one. */
static volatile LONG g_samp_started;
static int samp_start(void){ if(InterlockedExchange(&g_samp_started,1)) return 0; CloseHandle(CreateThread(NULL,0,samp_thread,NULL,0,NULL)); return 1; }
void swr_las_sample_request(int ms){
  static volatile LONG asked; static uint64_t t0;
  if(!t0) t0=GetTickCount64();
  if(samp_start()) return;
  if(GetTickCount64()-t0<120000) return;   /* (past the start and the first load: the core is full while loading too) */
  if(InterlockedIncrement(&asked)>4) return;   /* a few stretches are enough (each is several MB) */
  InterlockedExchange(&g_samp_busy,(LONG)ms);
}
void swr_las_sampler_tick(double gap_ms, unsigned long long frame){
  static double thr=-1; static unsigned long long from;
  if(thr<0){ const char* e=getenv("SWR_LAS_SAMPLE"); thr=e? atof(e) : 0; e=getenv("SWR_LAS_SAMPLE_FROM"); from=e? strtoull(e,0,10) : 8000; }
  /* SWR_LAS_SAMPLE_BOOT=1: the first 25 s of the start, in back-to-back 3.5 s dumps (the ring holds a few seconds) */
  { static int boot=-1; static uint64_t t0, next; if(boot<0) boot=getenv("SWR_LAS_SAMPLE_BOOT")!=NULL;
    if(boot){ uint64_t now=GetTickCount64(); if(!t0){ t0=now; next=now+3500; samp_start(); }
      else if(now>=next && now-t0<26000){ next+=3500; InterlockedExchange(&g_samp_req,3600); }
      return; } }
  if(thr<=0) return;
  samp_start();
  if(frame>from && gap_ms>thr) InterlockedExchange(&g_samp_req,(LONG)gap_ms);
  else if(frame==9000 || frame==11000) InterlockedExchange(&g_samp_req,100);  /* (baselines) */
}

extern uint64_t plat_ns(void);
extern void plat_sleep_ns(int64_t);
extern int plat_ncpu(void);
extern void backend_window_size(int*,int*);
extern void* backend_hwnd(void);
extern uint8_t* g_mem;
extern GuestFn* g_disp;
extern uint64_t g_code_lo,g_code_hi;
extern void swr_las_on_present(void);
extern void astc_decode_image(const uint8_t*,uint32_t,uint32_t,uint32_t,uint32_t,uint8_t*);

/* ---------------------------------------------------------------- SDL calls device.c makes */
static int fake_window;
bool SDL_Init(uint32_t flags){(void)flags;return true;}
const char* SDL_GetError(void){return "no SDL in this build";}
bool SDL_SetHint(const char* n,const char* v){(void)n;(void)v;return true;}
void* SDL_CreateWindow(const char* t,int w,int h,uint64_t f){(void)t;(void)w;(void)h;(void)f;return &fake_window;}
uint64_t SDL_GetWindowFlags(void* w){(void)w;return GetForegroundWindow()==(HWND)backend_hwnd()?0x200ull:0;}
bool SDL_SetWindowFullscreen(void* w,bool f){(void)w;(void)f;return true;}
bool SDL_GetWindowSizeInPixels(void* w,int* x,int* y){(void)w;backend_window_size(x,y);if(*x<1)*x=1;if(*y<1)*y=1;return true;}
const char* const* SDL_Vulkan_GetInstanceExtensions(uint32_t* n){
 static const char* const e[]={VK_KHR_SURFACE_EXTENSION_NAME,VK_KHR_WIN32_SURFACE_EXTENSION_NAME};*n=2;return e;
}
bool SDL_Vulkan_CreateSurface(void* w,VkInstance inst,const VkAllocationCallbacks* a,VkSurfaceKHR* out){
 (void)w;VkWin32SurfaceCreateInfoKHR ci={VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
 ci.hinstance=GetModuleHandleA(NULL);ci.hwnd=(HWND)backend_hwnd();
 PFN_vkCreateWin32SurfaceKHR f=(PFN_vkCreateWin32SurfaceKHR)vkGetInstanceProcAddr(inst,"vkCreateWin32SurfaceKHR");
 return f && f(inst,&ci,a,out)==VK_SUCCESS;
}
void SDL_Delay(uint32_t ms){plat_sleep_ns((int64_t)ms*1000000);}
void SDL_DelayPrecise(uint64_t ns){plat_sleep_ns((int64_t)ns);}
uint64_t SDL_GetTicksNS(void){return plat_ns();}
uint64_t SDL_GetTicks(void){return plat_ns()/1000000;}
int SDL_GetNumLogicalCPUCores(void){return plat_ncpu();}
bool SDL_WaitEventTimeout(void* e,int ms){(void)e;plat_sleep_ns((int64_t)ms*1000000);return false;}   /* input stays with the runtime's window */
/* the renderer's own test screenshots: a plain PNG (stored, not compressed) */
typedef struct {int w,h,pitch;const uint8_t* px;} ShotSurface;
void* SDL_CreateSurfaceFrom(int w,int h,uint32_t f,void* p,int s){(void)f;ShotSurface* x=malloc(sizeof *x);if(x){x->w=w;x->h=h;x->pitch=s;x->px=p;}return x;}
void SDL_DestroySurface(void* s){free(s);}
static uint32_t png_crc(uint32_t c,const uint8_t* p,size_t n){
 c=~c;for(size_t i=0;i<n;i++){c^=p[i];for(int k=0;k<8;k++)c=(c>>1)^(0xEDB88320u&-(c&1));}return ~c;
}
static void png_chunk(FILE* f,const char* t,const uint8_t* d,uint32_t n){
 uint8_t b[4]={n>>24,n>>16,n>>8,n};fwrite(b,1,4,f);fwrite(t,1,4,f);if(n)fwrite(d,1,n,f);
 uint32_t c=png_crc(0,(const uint8_t*)t,4);c=png_crc(~0u^0,(const uint8_t*)"",0)*0+c;
 c=~c;for(uint32_t i=0;i<n;i++){c^=d[i];for(int k=0;k<8;k++)c=(c>>1)^(0xEDB88320u&-(c&1));}c=~c;
 uint8_t e[4]={c>>24,c>>16,c>>8,c};fwrite(e,1,4,f);
}
bool SDL_SavePNG(void* sv,const char* path){
 ShotSurface* s=sv;if(!s)return false;FILE* f=fopen(path,"wb");if(!f)return false;
 static const uint8_t sig[8]={0x89,'P','N','G',13,10,26,10};fwrite(sig,1,8,f);
 uint8_t ih[13]={s->w>>24,s->w>>16,s->w>>8,s->w,s->h>>24,s->h>>16,s->h>>8,s->h,8,6,0,0,0};png_chunk(f,"IHDR",ih,13);
 size_t row=(size_t)s->w*4+1,raw=row*s->h,blocks=raw/65535+1;uint8_t* z=malloc(raw+blocks*5+6),*o=z;if(!z){fclose(f);return false;}
 *o++=0x78;*o++=1;uint32_t a=1,b=0;size_t y=0,x=0,left=raw;
 while(left){size_t n=left>65535?65535:left;*o++=left==n;*o++=(uint8_t)n;*o++=(uint8_t)(n>>8);*o++=(uint8_t)~n;*o++=(uint8_t)(~n>>8);
  for(size_t i=0;i<n;i++){uint8_t v=x==0?0:s->px[y*s->pitch+x-1];*o++=v;a=(a+v)%65521;b=(b+a)%65521;if(++x==row){x=0;y++;}}
  left-=n;}
 uint32_t ad=(b<<16)|a;*o++=ad>>24;*o++=ad>>16;*o++=ad>>8;*o++=ad;
 png_chunk(f,"IDAT",z,(uint32_t)(o-z));png_chunk(f,"IEND",NULL,0);free(z);fclose(f);return true;
}

/* ---------------------------------------------------------------- settings: this game's fixed choices */
Settings g_settings;
int g_opt_shadow_nearest;
float g_opt_texture_mip_bias;
/* PC Settings, all live: antialiasing, upscaling_filter, texture_quality, shadow_quality (main.c ini_apply). The
   sampler ones start a new sampler generation (LAS textures.c vk_samplers_changed). */
void las_apply_post_setting(const char* key,const char* value){
  extern void vk_samplers_changed(void);
  if(!strcmp(key,"antialiasing"))
    __atomic_store_n(&g_settings.antialias,!strcmp(value,"smaa")?AA_SMAA:!strcmp(value,"fxaa")?AA_FXAA:AA_OFF,__ATOMIC_RELAXED);
  else if(!strcmp(key,"upscaling_filter"))
    __atomic_store_n(&g_settings.upscaler,!strcmp(value,"fsr1")?UPSCALE_FSR1:UPSCALE_BILINEAR,__ATOMIC_RELAXED);
  else if(!strcmp(key,"texture_quality")){
    float b=!strcmp(value,"medium")?0.5f:!strcmp(value,"low")?1.0f:0.0f;
    if(b!=g_opt_texture_mip_bias){ g_opt_texture_mip_bias=b; vk_samplers_changed(); }
  } else if(!strcmp(key,"shadow_quality")){
    int n=!strcmp(value,"low");
    if(n!=g_opt_shadow_nearest){ g_opt_shadow_nearest=n; vk_samplers_changed(); }
  } else if(!strcmp(key,"texture_filtering")){
    extern int g_opt_tex_aniso; int a=atoi(value); if(a<0) a=0; if(a>16) a=16;
    if(a!=g_opt_tex_aniso){ g_opt_tex_aniso=a; vk_samplers_changed(); }
  }
}
void settings_load(void){
  extern const char* ini_value(const char*, const char*);
  las_apply_post_setting("antialiasing",ini_value("antialiasing","off"));
  las_apply_post_setting("upscaling_filter",ini_value("upscaling_filter","bilinear"));
  las_apply_post_setting("texture_quality",ini_value("texture_quality","high"));
  las_apply_post_setting("shadow_quality",ini_value("shadow_quality","high"));
  g_settings.res_mode=RES_MATCH;
}
void settings_resolve_defaults(bool integrated){(void)integrated;}
const char* g_romfs_dir="";
volatile int g_rt_unwind,g_debug_frame_request;
__thread uint64_t g_blocked_ns;
int rt_reboot_requested(void){return 0;}
void rt_window_icon(void* w){(void)w;}
const char* game_level_name(void){return "MUA3";}

/* image fitted 16:9 into the window, drawn at render_height (FUA3.ini; 0 = the fitted image's own height, so a
   4K window gets a 4K image), as a scale of the game's 1920x1080 sizes, 0.5x..2x */
int g_opt_render_h=0, g_opt_render_dyn=1, g_opt_render_min_h=0, g_opt_render_scale=100;
volatile uint64_t g_video_last_ns;   /* runtime/host1x.c: the latest movie picture decoded */
extern uint64_t plat_ns(void);
/* Dynamic resolution (render_dynamic=1, default): the render targets are made at the target size (ax), the frame is
   drawn into part of them (sx) - smaller while the GPU's time per frame (the game's work + the window image) is over
   15 ms (60 FPS is 16.7), back up after sustained GPU headroom and steady frame pacing. A step down is sized by
   the square root of the overrun (the work is mostly per pixel) and followed by a short hold. */
void output_scale(double dw,double dh,bool reshape,double now,double game_ms,double win_ms,OutScale* o){
 (void)reshape;(void)now;
 double w=dw,h=dw*9.0/16.0;if(h>dh){h=dh;w=dh*16.0/9.0;}
 o->vx=(dw-w)/2;o->vy=(dh-h)/2;o->vw=w;o->vh=h;
 double kmax=(g_opt_render_h>0? g_opt_render_h : h)*(g_opt_render_scale/100.0)/1080.0;   /* render_scale: share of that height */
 if(kmax<0.5)kmax=0.5;if(kmax>2.0)kmax=2.0;
 kmax=(double)(int)(kmax*1080.0+0.5)/1080.0;   /* whole pixel rows */
 double floor_scale=g_opt_render_min_h>0 ? g_opt_render_min_h/1080.0 : fmin(kmax*0.5,720.0/1080.0);
 floor_scale=fmin(kmax,fmax(0.5,floor_scale));
 static double k=-1,avg=-1,last_max=-1,fav=-1,prev_now=-1; static int hold, recovery;
 if(kmax!=last_max){last_max=kmax;k=kmax;avg=-1;hold=30;recovery=0;}
 if(k<floor_scale){k=floor_scale;hold=30;recovery=0;}
 /* Slow frames can need GPU headroom for command translation before reaching the GPU. */
 if(prev_now>0){ double f=(now-prev_now)*1000.0; if(f>0 && f<250) fav= fav<0? f : fav*0.9+f*0.1; }
 prev_now=now;
 /* movies: full size at once. They cost the GPU next to nothing, and their picture doesn't follow a reduced size
    (it showed small and grew back with the size after a fight) */
 uint64_t v=g_video_last_ns;
 bool movie=v && plat_ns()-v<500000000ull;
 if(!g_opt_render_dyn || movie){
  k=kmax;avg=-1;hold=30;recovery=0;
 } else if(game_ms>0){
  double t=game_ms+(win_ms>0? win_ms : 0);
  /* a rising load is followed within a couple of frames (a heavy attack would miss 60 before a slow average saw it),
     a falling one slowly (so the size doesn't bounce back up between two heavy moments) */
  double a= avg<0? 1.0 : t>avg? 0.45 : 0.12;
  avg= avg<0? t : avg*(1.0-a)+t*a;
  /* 15 ms: a margin under the 16.7 ms of a 60 FPS frame for the window image and frame-to-frame spread (CPU and GPU
     overlap, so the GPU may use most of the frame; the old 11 ms mark dropped 4K cutscenes that held 60) */
  double budget= (fav>17.5 && avg>13.0)? avg*0.85 : 15.0;   /* slow frames with a light GPU load are the game's own CPU time: size doesn't help */
  if(hold>0) hold--;
  else if(avg>budget){
   double nk=k*sqrt(budget/avg)*0.97;
   nk=(double)((int)(nk*1080.0/8.0)*8)/1080.0;
   if(nk<floor_scale) nk=floor_scale;
   if(nk<k){k=nk;hold=8;}   /* (8 frames: the new size's GPU time shows up, then another step if still over) */
   recovery=0;
  } else if(avg<13.0 && fav>0 && fav<=17.2 && k<kmax){
   if(++recovery>=15){
    double nk=k*1.04; nk=(double)((int)(nk*1080.0/8.0+0.999)*8)/1080.0;
    k=nk>kmax?kmax:nk;recovery=0;
   }
  } else {
   recovery=0;
  }
 } else {
  recovery=0;
 }
 if(k<0) k=kmax;
 o->ax=o->ay=kmax;o->sx=o->sy=k;o->shape=1.0;
 static double said_max=-1,said_k=-1; static unsigned long long said_at;
 unsigned long long ms=(unsigned long long)(now*1000);
 if(kmax!=said_max){said_max=kmax;said_k=k;said_at=ms;LOG("[scale] window %.0fx%.0f, game drawn at up to %.0fx%.0f%s\n",dw,dh,1920*kmax,1080*kmax,g_opt_render_dyn? " (dynamic)" : "");}
 else if(k!=said_k && ms-said_at>2000){said_k=k;said_at=ms;LOG("[scale] now %.0fx%.0f (GPU %.1f ms per frame)\n",1920*k,1080*k,avg);}
 /* (dynamic, frames slow while the GPU has room: the dip is the game's CPU work or loading, which no size fixes) */
 static unsigned long long cpu_said;
 if(g_opt_render_dyn && !movie && fav>18.0 && avg>0 && avg<13.0 && ms-cpu_said>10000){cpu_said=ms;
  LOG("[scale] frames take %.1f ms but the GPU only %.1f: not GPU-bound, resolution can't help here\n",fav,avg);}
}
void output_scale_log(unsigned long long f,double w,double h,const OutScale* o){(void)f;(void)w;(void)h;(void)o;}
void output_scale_note_split(const DynSplit* s){(void)s;}
bool widescreen_allowed(void){return false;}
void widescreen_present_crop(uint64_t f,double s,float* crop,double* x,double* y,double* w,double* h){
 (void)f;(void)s;(void)x;(void)y;(void)w;(void)h;crop[0]=crop[1]=0;crop[2]=crop[3]=1;
}
void widescreen_set_factor(float f){(void)f;}
void widescreen_frame_end(uint64_t f){(void)f;}
void widescreen_backdrop_seen(uint64_t h){(void)h;}
void widescreen_scene_ubo(const float* u,uint64_t n){(void)u;(void)n;}
float widescreen_effect_stretch(uint64_t h){(void)h;return 1.0f;}
bool widescreen_ui_pane_partial(const float* u,uint64_t n){(void)u;(void)n;return false;}

/* frame pacing stays with the game: no 30 fps fallback, report counters unchanged */
void pace_frame(void){}
uint64_t pace_end_counter(const uint64_t* s,const uint64_t* e,uint64_t v){(void)s;(void)e;return v;}
bool pace_is_slow(void){return false;}
uint64_t pace_frames_over(void){return 0;}

/* per-frame hooks: warp_frame runs once per presented frame on the presenting guest thread */
static void host_calls_log(uint64_t frame);
void warp_frame(uint64_t f){swr_las_on_present();host_calls_log(f);}
void input_frame(uint64_t f){(void)f;}
void fnprof_frame(uint64_t f){(void)f;}
void reboot_test_frame(uint64_t f){(void)f;}
void save_editor_frame(uint64_t f){(void)f;}

/* overlay and input: the runtime's window and HID own these */
/* menu_render: the PC Settings menu (runtime/las/pc_menu.cpp) */
bool menu_handle_event(const void* e){(void)e;return false;}
void menu_apply_window_requests(void* w){(void)w;}
void menu_test_open(void){}
void input_handle_event(const void* e){(void)e;}
void input_rumble_poll(void){}
void input_rumble_stop(void){}
void input_led_poll(void){}
void input_led_stop(void){}
bool input_user_blocked(const void* e){(void)e;return false;}
void input_cursor_event(const void* e){(void)e;}
void input_apply_background(void){}
void input_load_user_mappings(void){}

/* Zelda draw hooks */
bool mirror_draw(bool c){(void)c;return false;}
bool mirror_scene_size(uint32_t a,uint32_t b,uint32_t c,uint32_t d){(void)a;(void)b;(void)c;(void)d;return false;}
void scene_size_log(bool c,uint32_t a,uint32_t b,uint32_t d,uint32_t e){(void)c;(void)a;(void)b;(void)d;(void)e;}
bool pets_hide_item_cursor(void){return false;}
bool pot_glow_active(void){return false;}
bool pot_level_active(void){return false;}
bool pot_instance_gold(const float* m){(void)m;return false;}
bool pot_tint(const float* m,float* t,uint64_t x){(void)m;(void)t;(void)x;return false;}
void pot_gold_tint(float* t){(void)t;}
void escape_bottle_tint(int k,const float* u,uint32_t n,float* t){(void)k;(void)u;(void)n;(void)t;}
bool hint_sheet_icon_draw(const float* u,uint32_t n){(void)u;(void)n;return false;}
/* MUA3's button prompts follow the controller in use, live. The renderer asks which textures are known (by contents),
   patches them on upload, and re-uploads when texpatch_generation changes. The sets are the game's own file and the
   copies tools/make_mua3_prompts.py made in <data>/prompts/. No copies: nothing is known and nothing changes. */
extern char g_datadir[1024];
extern volatile int g_active_pad_kind;
#define PROMPT_TEX_MAX 256
typedef struct { uint32_t w,h; uint8_t* blocks[4]; } PromptTex;   /* 0 the game's own, 1 Xbox, 2 PlayStation, 3 Nintendo */
static PromptTex g_ptex[PROMPT_TEX_MAX]; static int g_nptex;
/* A texture one player's HUD draws is patched with that player's set (third_party/lasrecomp nvn/vulkan/textures.c
   tp_apply): it forces the set around its texpatch_apply call, on the render thread */
static int g_force_set=-1;
void texpatch_force_set(int set){ g_force_set=set; }
static int prompt_set(void){
  /* 3, the Nintendo set (the game's own icons with the PC changes: CO-OP screen, PC SETTINGS item), stands in for the
     game's own; without a prompts/nintendo copy its pictures are the game's own anyway (prompt_load_file) */
  int s;
  { extern volatile int g_icon_override; s=g_icon_override; }   /* PC Settings "Button pictures" */
  if(s<0) s=g_force_set;
  if(s<0){ int k=g_active_pad_kind; s= k==3 /* PAD_KIND_XBOX */? 1 : k==4 /* PAD_KIND_PLAYSTATION */? 2 : 0; }
  return s==0? 3 : s; }
static uint8_t* prompt_read(const char* a, const char* b, const char* rel, size_t* n){
  char p[1600]; snprintf(p,sizeof p,"%s%s%s",a,b,rel); FILE* f=fopen(p,"rb"); if(!f) return NULL;
  fseek(f,0,SEEK_END); long len=ftell(f); fseek(f,0,SEEK_SET); uint8_t* d=len>0? malloc((size_t)len) : NULL;
  if(d && fread(d,1,(size_t)len,f)!=(size_t)len){ free(d); d=NULL; } fclose(f); *n=d? (size_t)len : 0; return d; }
extern int mua3_romfs_overridden(const char*);
static void prompt_load_file(const char* rel){ if(mua3_romfs_overridden(rel)) return;   /* TLSK files: BC3 blocks 72 bytes after each texture's offset */
  size_t n[4]; uint8_t* d[4]={prompt_read(g_datadir,"romfs/",rel,&n[0]),prompt_read(g_datadir,"prompts/xbox/",rel,&n[1]),prompt_read(g_datadir,"prompts/playstation/",rel,&n[2]),
    prompt_read(g_datadir,"prompts/nintendo/",rel,&n[3])};
  if(d[3] && n[3]!=n[0]){ free(d[3]); d[3]=NULL; }
  uint8_t* nin= d[3]? d[3] : d[0];   /* (no Nintendo copy of this file: the game's own) */
  if(d[0] && d[1] && d[2] && n[0]==n[1] && n[0]==n[2] && n[0]>=0x40 && !memcmp(d[0],"TLSK",4)){
    uint32_t count; memcpy(&count,d[0]+8,4); uint64_t table=0x40+(uint64_t)count*56;
    if(count<4096 && table+(uint64_t)count*20<=n[0]) for(uint32_t i=0;i<count && g_nptex<PROMPT_TEX_MAX;i++){
      uint32_t off, fmt; uint16_t w, h; memcpy(&off,d[0]+table+i*20,4); if((uint64_t)off+72>n[0]) continue;
      memcpy(&fmt,d[0]+off,4); memcpy(&w,d[0]+off+4,2); memcpy(&h,d[0]+off+6,2);
      uint64_t size=(uint64_t)((w+3)/4)*((h+3)/4)*16; if(fmt!=3 || !size || off+72+size>n[0]) continue;
      if(!memcmp(d[0]+off+72,d[1]+off+72,size) && !memcmp(d[0]+off+72,d[2]+off+72,size) && !memcmp(d[0]+off+72,nin+off+72,size)) continue;   /* the same in every set */
      PromptTex* e=&g_ptex[g_nptex]; uint8_t* m=malloc(size*4); if(!m) continue; e->w=w; e->h=h;
      for(int s=0;s<4;s++){ e->blocks[s]=m+s*size; memcpy(e->blocks[s],(s==3? nin : d[s])+off+72,size); }
      g_nptex++; } }
  for(int s=0;s<4;s++) free(d[s]); }
static void prompt_load_all(void){
  static int done; if(done) return; done=1;
  /* prompts/files.txt: the game files that have copies, one per line (tools/make_mua3_prompts.py) */
  { char p[1200]; snprintf(p,sizeof p,"%sprompts/files.txt",g_datadir); FILE* f=fopen(p,"r");
    if(f){ char line[400]; while(fgets(line,sizeof line,f)){ line[strcspn(line,"\r\n")]=0; if(line[0]) prompt_load_file(line); } fclose(f); } }
  if(g_nptex) LOG("prompts: %d textures differ between the controller sets\n",g_nptex); }
/* The same question for linear blocks about to be copied to a texture: the game sends its UI textures this way */
/* An empty texture (all zero bytes: just created, not filled yet) is never one of ours. A blanked copy (the CO-OP
   screen's hidden ONLINE picture) is all zeros too, so without this an empty texture was taken for it - and kept the
   blank after the game filled it: the LOCAL slot's globe never showed. */
static int all_zero(const uint8_t* p, uint64_t n){ for(uint64_t i=0;i<n;i++) if(p[i]) return 0; return 1; }
int texpatch_identify_blocks(const uint8_t* lin, uint32_t w, uint32_t h){
  prompt_load_all();
  uint64_t size=(uint64_t)((w+3)/4)*((h+3)/4)*16;
  if(all_zero(lin,size)) return -1;
  /* The set in use first, over all textures: a patched picture can equal another texture's original (the CO-OP LOCAL
     slot shows ONLINE's globe), and taking that one blanked the LOCAL globe. */
  int order[4]={prompt_set(),0,0,0}, no=1; for(int s=0;s<4;s++) if(s!=order[0]) order[no++]=s;
  for(int pass=0;pass<4;pass++){ int s=order[pass];
  for(int i=0;i<g_nptex;i++){ PromptTex* e=&g_ptex[i]; if(e->w!=w || e->h!=h) continue;
    if(!memcmp(lin,e->blocks[s],size)){ static int said; if(said<4){ said++; LOG("prompts: texture %d found in a copy (%ux%u, set %d)\n",i,w,h,s); } return i; } } }
  return -1; }
int texpatch_identify(const NvnTexture* t){
  prompt_load_all();
  if(!g_nptex || !t->addr) return -1;
  const FormatInfo* fi=t->layout.fmt; if(!fi || fi->bpb!=16 || fi->bw!=4 || fi->bh!=4) return -1;
  LevelLayout l=tegra_level(&t->layout,0); uint8_t* lin=NULL; uint64_t size=(uint64_t)l.wb*l.hb*16; int found=-1;
  int order[4]={prompt_set(),0,0,0}, no=1; for(int s=0;s<4;s++) if(s!=order[0]) order[no++]=s;   /* (set in use first: as above) */
  for(int pass=0;pass<4 && found<0;pass++){ int s=order[pass];
  for(int i=0;i<g_nptex && found<0;i++){ PromptTex* e=&g_ptex[i]; if(e->w!=l.w || e->h!=l.h) continue;
    if(!lin){ const uint8_t* src=(const uint8_t*)swr_las_pointer(t->addr)+l.offset; lin=malloc(size); if(!lin) return -1;
      if(t->flags&0x10){ for(uint32_t y=0;y<l.hb;y++) memcpy(lin+(uint64_t)y*l.wb*16,src+(uint64_t)y*t->stride,(uint64_t)l.wb*16); }
      else tegra_deswizzle(src,lin,l.wb,l.hb,1,16,l.block_height_log2,l.block_depth_log2);
      if(all_zero(lin,size)){ pass=4; break; } }
    if(!memcmp(lin,e->blocks[s],size)) found=i; } }
  free(lin);
  if(found>=0){ static int said; if(said<4){ said++; LOG("prompts: texture %d found in graphics memory (%ux%u)\n",found,l.w,l.h); } }
  return found; }
void texpatch_apply(int i,uint32_t lv,uint8_t* b,uint32_t w,uint32_t h,uint32_t r){
  if(i<0 || i>=g_nptex || lv) return; PromptTex* e=&g_ptex[i]; if(e->w!=w || e->h!=h) return;
  int s=prompt_set(); uint32_t wb=(w+3)/4, hb=(h+3)/4;
  for(uint32_t y=0;y<hb;y++) memcpy(b+(uint64_t)y*r,e->blocks[s]+(uint64_t)y*wb*16,(uint64_t)wb*16);
  { static int last=-1, said; if(s!=last){ last=s; said=0; } if(said<2){ said++; LOG("prompts: showing set %d on texture %d\n",s,i); } } }
int texpatch_bottle_kind(int i){(void)i;return 0;}
int texpatch_heart_kind(int i){(void)i;return 0;}
void texpatch_heart_tint(int k,float* t){(void)k;(void)t;}
NvnTexture* texpatch_hint_icon(void){return NULL;}
bool texpatch_is_item_cursor(int i){(void)i;return false;}
uint32_t texpatch_generation(void){return (uint32_t)prompt_set();}
int recolour_class_of(int i){(void)i;return 0;}
void recolour_add(int* cls,int c){(void)cls;(void)c;}
void recolour_tint_draw(const int* cls,float* t){(void)cls;(void)t;}

/* slow-frame statistics are off; the translator still runs */
extern void* maxwell_translate(const uint8_t*,size_t,int,const void*);
void* slow_translate(const uint8_t* code,size_t n,int stage,const void* key){return maxwell_translate(code,n,stage,key);}
void slow_note_build(const char* w,uint64_t ns){(void)w;(void)ns;}
void slow_note_cache_hit(void){}
void slow_note_full_hash(void){}
void slow_note_upload(uint64_t b){(void)b;}

/* ---------------------------------------------------------------- shader identity and caches */
static SRWLOCK hash_lock=SRWLOCK_INIT;
static struct {const NvnShaderStage* s;uint64_t code,hash;} hash_tab[8192];
uint64_t shader_stage_hash(const NvnShaderStage* s){
 if(!s || !s->code_addr)return 0;
 unsigned k=(unsigned)(((uintptr_t)s>>4)^(s->code_addr>>4))&8191;uint64_t h=0;
 AcquireSRWLockShared(&hash_lock);
 for(unsigned i=0;i<16;i++){unsigned j=(k+i)&8191;if(hash_tab[j].s==s && hash_tab[j].code==s->code_addr){h=hash_tab[j].hash;break;}}
 ReleaseSRWLockShared(&hash_lock);
 if(h)return h;
 uint64_t n=(uint64_t)s->const_offset+s->const_size;if(!s->const_offset || n>(64u<<20))return 0;  /* (no constants: the code alone) */
 const uint8_t* p=(const uint8_t*)swr_las_pointer(s->code_addr);
 h=0xcbf29ce484222325ull;for(uint64_t i=0;i<n;i++){h^=p[i];h*=0x100000001b3ull;}
 if(!h)h=1;
 AcquireSRWLockExclusive(&hash_lock);
 for(unsigned i=0;i<16;i++){unsigned j=(k+i)&8191;if(!hash_tab[j].s || i==15){hash_tab[j].s=s;hash_tab[j].code=s->code_addr;hash_tab[j].hash=h;break;}}
 ReleaseSRWLockExclusive(&hash_lock);
 return h;
}
uint8_t shader_topo_class(uint32_t m){return m==0?0:m<=2?1:2;}
void shader_fp_check(ShaderFp* fp,const struct NvnShaderStage* s,const char* st){(void)fp;(void)s;(void)st;}
/* ---- shader pre-loading. Every program, pipeline and compute program the game builds is recorded in cache/prep (the code comes from
   the player's own game; nothing ships); the next start builds them on a background thread through renderer_prepare, so the first
   use finds them ready. SWR_NO_SHADER_PREP=1: neither. */
static int prep_off(void){ static int v=-1; if(v<0) v=getenv("SWR_NO_SHADER_PREP")!=NULL; return v; }
#define PREP_LIST "cache/prep/list.v2.bin"
const ShaderBlob* swr_prep_gs_blob;
static SRWLOCK prep_rec_lock=SRWLOCK_INIT;
static uint64_t prep_seen[1<<16];  /* (open addressing: records and blobs already on disk) */
static int prep_seen_add(uint64_t h){ if(!h)h=1; unsigned j=(unsigned)(h^(h>>31))&0xFFFF;
 for(unsigned k=0;k<0x10000;k++,j=(j+1)&0xFFFF){ if(prep_seen[j]==h)return 0; if(!prep_seen[j]){ prep_seen[j]=h; return 1; } } return 0; }
static uint64_t prep_fnv(const void* p,size_t n){ uint64_t h=0xcbf29ce484222325ull; const uint8_t* b=p; for(size_t i=0;i<n;i++){h^=b[i];h*=0x100000001b3ull;} return h; }
static void prep_path(char* o,size_t n,uint64_t h){ snprintf(o,n,"cache/prep/%016llx.bin",(unsigned long long)h); }
/* the stage's code for the record's hash (exec.c, before shader_rec_note) */
void swr_prep_blob(const NvnShaderStage* s){
 if(prep_off())return; uint64_t h=shader_stage_hash(s); if(!h)return;
 AcquireSRWLockExclusive(&prep_rec_lock); int fresh=prep_seen_add(h^0x5bd1e995u);
 if(fresh){ char path[64]; prep_path(path,sizeof path,h); _mkdir("cache"); _mkdir("cache/prep");
   if(GetFileAttributesA(path)==INVALID_FILE_ATTRIBUTES){ FILE* f=fopen(path,"wb"); if(f){ uint32_t hd[2]={s->const_offset,s->const_size}; fwrite(hd,4,2,f); fwrite(swr_las_pointer(s->code_addr),1,(size_t)s->const_offset+s->const_size,f); fclose(f); } } }
 ReleaseSRWLockExclusive(&prep_rec_lock); }
bool shader_rec_recording(void){ return !prep_off(); }
void shader_rec_note(const ShaderRec* r){
 uint64_t h=prep_fnv(r,sizeof *r); AcquireSRWLockExclusive(&prep_rec_lock);
 if(prep_seen_add(h)){ _mkdir("cache"); _mkdir("cache/prep"); FILE* f=fopen(PREP_LIST,"ab"); if(f){ fwrite(r,sizeof *r,1,f); fclose(f); } }
 ReleaseSRWLockExclusive(&prep_rec_lock); }
void shader_rec_format(const ShaderRec* r,char* o,size_t n){(void)r;if(n)o[0]=0;}
void shader_first_visit(const char* w,uint64_t a,uint64_t b,uint64_t i){ (void)a;(void)b;(void)i;
 static volatile LONG np,nc,nl; volatile LONG* c=w[1]=='r'?&np:w[1]=='i'?&nl:&nc; LONG v=InterlockedIncrement(c);
 if(v==1 || v%100==0) fprintf(stderr,"[prep] first visits built in play: %s %ld\n",w,(long)v); }
static ShaderBlob prep_load(uint64_t h){ ShaderBlob b={0}; char path[64]; prep_path(path,sizeof path,h); FILE* f=fopen(path,"rb"); if(!f)return b;
 uint32_t hd[2]; if(fread(hd,4,2,f)==2){ size_t n=(size_t)hd[0]+hd[1]; uint8_t* d=malloc(n?n:1); if(d && fread(d,1,n,f)==n){ b.code=d; b.size=(uint32_t)n; b.const_offset=hd[0]; b.const_size=hd[1]; } else free(d); } fclose(f); return b; }
/* (FUA3.exe --prepare-shaders) the launcher's progress line: cache/prepare.progress holds the percentage done */
static int prep_pct_base=0,prep_pct_span=100;  /* (the two phases share the bar) */
static uint8_t prep_flags_major;              /* the window / depth flags most recorded pipelines have (extraction's key) */
static void prep_progress(int on,int pct){ if(!on)return; FILE* f=fopen("cache/prepare.progress","w"); if(f){ fprintf(f,"%d\n",prep_pct_base+pct*prep_pct_span/100); fclose(f); } }
/* percent of n records finished: queued (q) minus those still building; never backwards, 99 at most until all are
   built (100 is written once the preparation really ends) */
static int prep_done_pct(int q,int n){
 static int last; int pend=renderer_prepare_pending(); int done=q-(pend>0?pend:0); if(done<0)done=0;
 int p=n>0? (int)((long long)done*100/n) : 100; if(p>99)p=99; if(p<last)p=last; last=p; return p; }
static DWORD WINAPI prep_thread(void* arg){ int progress=arg!=NULL;
 FILE* f=fopen(PREP_LIST,"rb"); if(!f)return 0; fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
 size_t n=(size_t)sz/sizeof(ShaderRec); ShaderRec* rs=malloc(n*sizeof *rs+1); n=fread(rs,sizeof *rs,n,f); fclose(f);
 if(!progress) SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
 if(!renderer_prepare_begin()){ free(rs); return 0; }
 { int cnt[8]={0}; for(size_t i=0;i<n;i++) if(rs[i].kind=='G') cnt[rs[i].flags&7]++; int b=0; for(int k=1;k<8;k++) if(cnt[k]>cnt[b]) b=k; prep_flags_major=(uint8_t)b; }
 uint64_t t0=plat_ns(),tp=0; int ok=0,miss=0;
 for(size_t i=0;i<n;i++){ const ShaderRec* r=&rs[i]; prep_seen_add(prep_fnv(r,sizeof *r));
   ShaderBlob v=prep_load(r->vs),b={0},g={0}; if(r->kind=='G') b=prep_load(r->fs); if(r->gs) g=prep_load(r->gs);
   swr_prep_gs_blob=g.code? &g : NULL;
   if(!v.code || (r->kind=='G' && !b.code) || (r->gs && !g.code)) miss++; else if(renderer_prepare(r,&v,&b)) ok++; else miss++;
   free((void*)v.code); free((void*)b.code); free((void*)g.code);
   /* progress: records finished (queued and built), not just queued - the workers build while this loop queues, so
      "queued" ran ahead of the real work and the bar then jumped to the end */
   if(progress && plat_ns()-tp>250000000ull){ tp=plat_ns(); prep_progress(1,prep_done_pct((int)i+1,(int)n)); } }
 free(rs);
 fprintf(stderr,"[prep] %d of %d recorded shaders and pipelines queued in %.1f s (%d not built)\n",ok,(int)n,(double)(plat_ns()-t0)/1e9,miss);
 while(renderer_prepare_pending()>0){ Sleep(50); prep_progress(progress,prep_done_pct((int)n,(int)n)); }
 renderer_prepare_end();
 fprintf(stderr,"[prep] all built, %.1f s after the start\n",(double)(plat_ns()-t0)/1e9);
 return 0; }
/* (--prepare-shaders) every shader in the game's own shader files (FUA3_data/romfs/SHADER: .spkg / .kps packages,
   each NVN shader at a 0x12345678 header), also those no recorded pipeline met yet: as pairs from the same package
   (a vertex and a fragment shader; libraries don't depend on the pairing) through the draw path's own translation,
   with the usual keys, into the shader caches and the driver's library cache (record kind 'L': no pipeline). A first
   visit in play then translates in a few ms and links its pipeline from cached libraries. Nothing of the game is
   written anywhere but the player's own caches. */
typedef struct { uint8_t* code; uint32_t size; } PrepSh;
static int prep_list_dir(const char* dir,char*** out,int n){
 char pat[MAX_PATH*2]; snprintf(pat,sizeof pat,"%s\\*",dir); WIN32_FIND_DATAA fd; HANDLE h=FindFirstFileA(pat,&fd); if(h==INVALID_HANDLE_VALUE)return n;
 do{ if(fd.cFileName[0]=='.')continue; char p[MAX_PATH*2]; snprintf(p,sizeof p,"%s\\%s",dir,fd.cFileName);
   if(fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) n=prep_list_dir(p,out,n); else { *out=realloc(*out,(n+1)*sizeof **out); (*out)[n++]=_strdup(p); } }
 while(FindNextFileA(h,&fd)); FindClose(h); return n; }
static int prep_split(uint8_t* d,size_t len,PrepSh* vs,int* nv,PrepSh* fs,int* nf,int max){
 size_t off[4096]; int no=0; *nv=*nf=0;
 for(size_t i=0;i+0x80<=len && no<4096;i+=4){ uint32_t w; memcpy(&w,d+i,4); if(w!=0x12345678u)continue;
   int z=1; for(size_t k=4;k<0x30;k++) if(d[i+k]){z=0;break;} if(z) off[no++]=i; }
 for(int j=0;j<no;j++){ size_t e=j+1<no? off[j+1] : len; uint32_t sz=(uint32_t)(e-off[j]); if(sz<0x100)continue;
   uint32_t sph; memcpy(&sph,d+off[j]+0x30,4); int t=(sph>>10)&0xF;
   if(t==1 && *nv<max){ vs[*nv].code=d+off[j]; vs[*nv].size=sz; (*nv)++; }
   else if(t==5 && *nf<max){ fs[*nf].code=d+off[j]; fs[*nf].size=sz; (*nf)++; } }
 return no; }
static void prep_game_shaders(void){
 /* <exe name>_data\romfs\SHADER (FUA3_data for FUA3.exe) */
 char sdir[MAX_PATH]="FUA3"; { char m[MAX_PATH]; DWORD n=GetModuleFileNameA(NULL,m,MAX_PATH);
   if(n && n<MAX_PATH){ char* b=strrchr(m,'\\'); b=b? b+1 : m; char* dot=strrchr(b,'.'); if(dot) *dot=0; snprintf(sdir,sizeof sdir,"%s",b); } }
 strncat(sdir,"_data\\romfs\\SHADER",sizeof sdir-strlen(sdir)-1);
 char** files=NULL; int nfiles=prep_list_dir(sdir,&files,0);
 if(!nfiles){ fprintf(stderr,"[prep] no game shader files found (%s)\n",sdir); return; }
 uint64_t t0=plat_ns(),tp=0; int pairs=0,ok=0,shaders=0;
 static PrepSh vs[2048],fs[2048]; uint8_t *fbv=NULL,*fbf=NULL; uint32_t fbvn=0,fbfn=0;  /* (a partner for packages with one stage only) */
 for(int pass=0;pass<2;pass++) for(int i=0;i<nfiles;i++){
   FILE* f=fopen(files[i],"rb"); if(!f)continue; fseek(f,0,SEEK_END); long len=ftell(f); fseek(f,0,SEEK_SET);
   uint8_t* d=malloc(len>0?len:1); if(fread(d,1,len,f)!=(size_t)len){ fclose(f); free(d); continue; } fclose(f);
   int nv,nf; prep_split(d,(size_t)len,vs,&nv,fs,&nf,2048);
   if(!pass){ if(nv && !fbv){ fbv=malloc(vs[0].size); memcpy(fbv,vs[0].code,vs[0].size); fbvn=vs[0].size; }
              if(nf && !fbf){ fbf=malloc(fs[0].size); memcpy(fbf,fs[0].code,fs[0].size); fbfn=fs[0].size; }
              free(d); continue; }
   shaders+=nv+nf;
   int m=nv>nf? nv : nf;
   for(int k=0;k<m;k++){
     const uint8_t* vc= nv? vs[k%nv].code : fbv; uint32_t vn= nv? vs[k%nv].size : fbvn;
     const uint8_t* fc= nf? fs[k%nf].code : fbf; uint32_t fn= nf? fs[k%nf].size : fbfn;
     if(!vc || !fc)continue;
     ShaderRec r; memset(&r,0,sizeof r); r.kind='L'; r.vs=prep_fnv(vc,vn); r.fs=prep_fnv(fc,fn); r.flags=prep_flags_major; r.samples=1; r.topo=2; r.poly_fill=1;
     if(!prep_seen_add(r.vs*31^r.fs^0x4c))continue;
     ShaderBlob v={vc,vn,NULL,vn,0},b={fc,fn,NULL,fn,0};
     pairs++; if(renderer_prepare(&r,&v,&b)) ok++; }
   free(d);
   if(plat_ns()-tp>250000000ull){ tp=plat_ns(); prep_progress(1,(i+1)*80/nfiles); } }
 for(int i=0;i<nfiles;i++) free(files[i]); free(files); free(fbv); free(fbf);
 int p0=renderer_prepare_pending(); if(p0<1)p0=1;
 while(renderer_prepare_pending()>0){ Sleep(50); int p=renderer_prepare_pending(); prep_progress(1,80+(int)(20.0*(p0-(p<p0?p:p0))/p0)); }
 renderer_prepare_end();
 fprintf(stderr,"[prep] game shader files: %d shaders, %d pairs translated (%d ok) in %.1f s\n",shaders,pairs,ok,(double)(plat_ns()-t0)/1e9); }
/* FUA3.exe --prepare-shaders [--if-needed]: the launcher's "Preparing shaders" step, before the game starts (as Astral
   Chain's installer step). A hidden window and the GPU device, then every recorded shader and pipeline translated,
   compiled and built into the disk caches on every core; cache/prepared.key records the runtime and the GPU driver they
   were built for, so --if-needed returns at once while neither changed. The game's own start then finds them in the
   caches. exe_id: the runtime build (main.c: its size and time). */
int swr_las_prepare_only(const char* exe_id,int if_needed){
 extern void ui_window_init(void); extern void vk_gpu_identity(char*,size_t);
 _mkdir("cache"); _mkdir("cache/prep");
 freopen("prepare.log","w",stderr); setvbuf(stderr,NULL,_IONBF,0);
 _putenv("LARECOMP_HIDDEN=1"); _putenv("LARECOMP_PREP_ALL=1"); _putenv("LARECOMP_NO_SWAPCHAIN=1");
 prep_progress(1,0);
 ui_window_init();
 char gpu[512],key[1024],old[1024]={0}; vk_gpu_identity(gpu,sizeof gpu);
 FILE* lf=fopen(PREP_LIST,"rb"); long lsz=0; if(lf){ fseek(lf,0,SEEK_END); lsz=ftell(lf); fclose(lf); }
 extern int mua3_mod_fingerprint(uint64_t*);
 uint64_t mods;
 int mod_key_ok=mua3_mod_fingerprint(&mods);
 if(!mod_key_ok) fprintf(stderr,"[prep] could not read mod assets; the preparation marker will not be reused\n");
 snprintf(key,sizeof key,"%s|%s|mods-v1:%016llx",exe_id,gpu,(unsigned long long)mods);
 FILE* kf=fopen("cache/prepared.key","rb"); if(kf){ size_t r=fread(old,1,sizeof old-1,kf); old[r]=0; fclose(kf); }
 if(if_needed && mod_key_ok && !strcmp(old,key)){ fprintf(stderr,"[prep] shaders already prepared for this runtime and driver\n"); prep_progress(1,100); return 0; }
 fprintf(stderr,"[prep] preparing shaders for %s (%ld bytes of records)\n",key,lsz);
 /* the recorded shaders take the whole bar, unless the (experimental) game shader files phase follows: then half each */
 int game_files=getenv("LARECOMP_PREP_GAME_SHADERS")!=NULL;
 prep_pct_base=0; prep_pct_span=game_files? 50 : 100;
 prep_thread((void*)1);
 prep_pct_base=game_files? 50 : 0; prep_pct_span=game_files? 50 : 100;
 if(game_files) prep_game_shaders();  /* (experimental: too slow and memory-hungry for the launcher yet) */
 if(mod_key_ok){ kf=fopen("cache/prepared.key","wb"); if(kf){ fputs(key,kf); fclose(kf); } }
 prep_progress(1,100);
 return 0; }
/* (main.c, a start without the launcher) runs "<exe> --prepare-shaders --if-needed" and waits for it, as the launcher
   does. About a second when nothing changed; otherwise a small window shows the percent (cache/prepare.progress)
   until the shaders are built, then the game starts. The window only opens after 1.5 s, so a quick check shows none. */
static LRESULT CALLBACK prep_wnd(HWND h,UINT m,WPARAM w,LPARAM l){
 if(m==WM_CLOSE) return 0;   /* (stays until the preparation ends) */
 if(m==WM_CTLCOLORSTATIC){ SetTextColor((HDC)w,RGB(218,240,221)); SetBkColor((HDC)w,RGB(6,21,14)); static HBRUSH b; if(!b) b=CreateSolidBrush(RGB(6,21,14)); return (LRESULT)b; }
 return DefWindowProcA(h,m,w,l); }
void swr_las_prepare_before_play(const char* exe){
 char cmd[1600]; snprintf(cmd,sizeof cmd,"\"%s\" --prepare-shaders --if-needed",exe);
 STARTUPINFOA si; PROCESS_INFORMATION pi; memset(&si,0,sizeof si); si.cb=sizeof si;
 DeleteFileA("cache/prepare.progress");
 if(!CreateProcessA(NULL,cmd,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi)) return;
 CloseHandle(pi.hThread);
 HWND win=NULL,text=NULL; DWORD t0=GetTickCount(); int shown_pct=-2;
 for(;;){
   if(WaitForSingleObject(pi.hProcess,100)==WAIT_OBJECT_0) break;
   if(!win && GetTickCount()-t0>1500){
     WNDCLASSA wc; memset(&wc,0,sizeof wc); wc.lpfnWndProc=prep_wnd; wc.hInstance=GetModuleHandleA(NULL); wc.hCursor=LoadCursorA(NULL,(LPCSTR)IDC_WAIT);
     wc.hbrBackground=CreateSolidBrush(RGB(6,21,14)); wc.lpszClassName="FUA3PrepareShaders"; RegisterClassA(&wc);
     int sw=GetSystemMetrics(SM_CXSCREEN), sh=GetSystemMetrics(SM_CYSCREEN), ww=520, wh=130;
     win=CreateWindowExA(WS_EX_TOPMOST,wc.lpszClassName,"FUA3",WS_POPUP|WS_BORDER|WS_VISIBLE,(sw-ww)/2,(sh-wh)/2,ww,wh,NULL,NULL,wc.hInstance,NULL);
     text=CreateWindowA("STATIC","Preparing shaders for this PC...",WS_CHILD|WS_VISIBLE|SS_CENTER,20,30,ww-40,70,win,NULL,wc.hInstance,NULL);
     HFONT f=CreateFontA(-20,0,0,0,FW_BOLD,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,"Segoe UI"); if(f && text) SendMessageA(text,WM_SETFONT,(WPARAM)f,TRUE);
   }
   if(win){
     int pct=-1; FILE* f=fopen("cache/prepare.progress","r"); if(f){ if(fscanf(f,"%d",&pct)!=1) pct=-1; fclose(f); }
     if(pct!=shown_pct && text){ char t[200];
       if(pct>=0) snprintf(t,sizeof t,"Preparing shaders for this PC: %d%%\nThis runs after updates or driver changes.",pct>100?100:pct);
       else snprintf(t,sizeof t,"Preparing shaders for this PC...\nThis runs after updates or driver changes.");
       SetWindowTextA(text,t); shown_pct=pct; }
     MSG msg; while(PeekMessageA(&msg,NULL,0,0,PM_REMOVE)){ TranslateMessage(&msg); DispatchMessageA(&msg); }
   }
 }
 CloseHandle(pi.hProcess);
 if(win){ SetWindowTextA(text,"Shaders ready (100%). Starting the game..."); UpdateWindow(text); Sleep(500); DestroyWindow(win); }
}
void shader_prep_boot(const char* r){ (void)r; if(prep_off())return; CloseHandle(CreateThread(NULL,0,prep_thread,NULL,0,NULL)); }
void shader_cache_tag(char* out,size_t n,const char* gpu){snprintf(out,n,"mua3-las-1|%s",gpu);}
bool shader_cache_tag_ok(const char* path,const char* tag){
 char b[512]={0};FILE* f=fopen(path,"rb");if(!f)return false;size_t r=fread(b,1,sizeof b-1,f);fclose(f);b[r]=0;return !strcmp(b,tag);
}
bool shader_cache_write(const char* path,const void* d,size_t n){
 char t[1024];snprintf(t,sizeof t,"%s.tmp",path);FILE* f=fopen(t,"wb");if(!f)return false;
 size_t w=fwrite(d,1,n,f);int c=fclose(f);if(w!=n || c){remove(t);return false;}
 return MoveFileExA(t,path,MOVEFILE_REPLACE_EXISTING)!=0;
}
void shader_cache_tag_write(const char* path,const char* tag){shader_cache_write(path,tag,strlen(tag));}

/* ---------------------------------------------------------------- platform */
void astc_decode_ldr(const uint8_t* b,uint32_t w,uint32_t h,uint32_t bw,uint32_t bh,bool srgb,uint8_t* out){(void)srgb;astc_decode_image(b,w,h,bw,bh,out);}
void plat_thread_perf_core(int role){(void)role;}
uint64_t kernel_current_thread_id(void){return GetCurrentThreadId();}
void kernel_hang_hooks(bool (*c)(uint64_t,char*,size_t),void (*s)(const char*)){(void)c;(void)s;}

/* ---------------------------------------------------------------- NVN entry points
   Host functions get guest addresses in slots appended past the end of the code range, so the recompiled code's
   ordinary indirect call (swr_lookup) lands on them. */
#define HOST_SLOTS 2048u
static uint64_t host_lo;static LasHostFn host_fn[HOST_SLOTS];static const char* host_name[HOST_SLOTS];static unsigned host_n;
static SRWLOCK host_lock=SRWLOCK_INIT;
static volatile uint64_t host_calls[HOST_SLOTS];
/* SWR_LAS_CALLS=<frames>: every so many presented frames, the NVN entry points the game called and how often */
static void host_calls_log(uint64_t frame){
 static long every=-1;if(every<0){const char* e=getenv("SWR_LAS_CALLS");every=e?atol(e):0;}
 if(!every || frame%every)return;
 fprintf(stderr,"[nvn calls] frame %llu:",(unsigned long long)frame);
 for(unsigned i=0;i<host_n;i++)if(host_calls[i])fprintf(stderr," %s=%llu",host_name[i],(unsigned long long)host_calls[i]);
 fprintf(stderr,"\n");
}
static void host_dispatch(CPU* c,uint64_t entry){
 static long trace=-1;if(trace<0){const char* e=getenv("SWR_LAS_TRACE");trace=e?atol(e):0;}
 unsigned i=(unsigned)((entry-host_lo)/4);
 host_calls[i]++;
 if(trace>0){trace--;fprintf(stderr,"[nvn %lu] %s x0=%llx x1=%llx x2=%llx\n",GetCurrentThreadId(),host_name[i],(unsigned long long)c->x[0],(unsigned long long)c->x[1],(unsigned long long)c->x[2]);}
 swr_las_invoke(c,host_fn[i]);
}
static uint64_t host_resolver(const char* name,LasHostFn fn){
 uint64_t r=0;AcquireSRWLockExclusive(&host_lock);
 for(unsigned i=0;i<host_n;i++)if(host_fn[i]==fn){r=host_lo+i*4;break;}
 if(!r && host_n<HOST_SLOTS){host_name[host_n]=name;host_fn[host_n]=fn;g_disp[(host_lo+host_n*4-g_code_lo)/4]=host_dispatch;r=host_lo+host_n*4;host_n++;}
 ReleaseSRWLockExclusive(&host_lock);
 return r;
}
extern int ui_run(void);
static DWORD WINAPI ui_thread(void* a){(void)a;ui_run();return 0;}
/* main: 'E853...' 4.0.1 module list is checked by the caller; bootstrap = sdk + this offset */
#define SDK_NVN_BOOTSTRAP 0x430b80ull
void swr_las_start(uint64_t sdk_base){
 char p[64];_mkdir("cache");
 freopen("las.log","w",stderr);setvbuf(stderr,NULL,_IONBF,0);
 uint64_t n=(g_code_hi-g_code_lo)/4;
 host_lo=(g_code_hi+0xfffull)&~0xfffull;
 uint64_t total=(host_lo+HOST_SLOTS*4-g_code_lo)/4;
 GuestFn* d=calloc(total,sizeof *d);if(!d)abort();
 memcpy(d,g_disp,n*sizeof *d);free(g_disp);g_disp=d;g_code_hi=host_lo+HOST_SLOTS*4;
 swr_las_set_memory(g_mem,1ull<<39);
 swr_las_set_resolver(host_resolver);
 uint64_t boot=sdk_base+SDK_NVN_BOOTSTRAP;
 if(boot<g_code_lo || boot>=host_lo || !g_disp[(boot-g_code_lo)/4]){fprintf(stderr,"[las] bootstrap entry not found at %llx\n",(unsigned long long)boot);abort();}
 LasHostFn fn=swr_las_find("nvnBootstrapLoader");if(!fn)abort();
 host_fn[HOST_SLOTS-1]=fn;host_name[HOST_SLOTS-1]="nvnBootstrapLoader";
 extern void swr_las_bootstrap_entry(CPU*,uint64_t);
 g_disp[(boot-g_code_lo)/4]=swr_las_bootstrap_entry;
 snprintf(p,sizeof p,"%llx",(unsigned long long)boot);
 fprintf(stderr,"[las] nvnBootstrapLoader override at %s, host slots at %llx\n",p,(unsigned long long)host_lo);
 HANDLE t=CreateThread(NULL,1u<<20,ui_thread,NULL,0,NULL);if(!t)abort();CloseHandle(t);
}
void swr_las_bootstrap_entry(CPU* c,uint64_t entry){
 (void)entry;static int n;
 if(n<8){n++;fprintf(stderr,"[las] bootstrap(%s) x0=%llx lr=%llx\n",(const char*)c->mem+c->x[0],(unsigned long long)c->x[0],(unsigned long long)c->x[30]);
  if(n<=3){for(int i=0;i<31;i++)fprintf(stderr,"x%d=%llx ",i,(unsigned long long)c->x[i]);fprintf(stderr,"sp=%llx\n",(unsigned long long)c->x[31]);
   const uint32_t* w=(const uint32_t*)(c->mem+c->x[30]-0xc0);for(int i=0;i<96;i++)fprintf(stderr,"%08x%c",w[i],(i&7)==7?'\n':' ');}}
 swr_las_invoke(c,host_fn[HOST_SLOTS-1]);
 if(n<8)fprintf(stderr,"[las] bootstrap returned %llx\n",(unsigned long long)c->x[0]);
}
