/* SwitchRecomp - Copyright 2026 MZ Labs
   Licensed under the Apache License 2.0. See LICENSE.txt and NOTICE.txt;
   any copy or derived work must keep the credit to SwitchRecomp by MZ Labs. */
#define _GNU_SOURCE
/* startup: load GAME_code.dll/.so, set up memory + services + main thread, then run the frontend
   loop (window, input, vsync). */
#include "rt.h"
#include <sys/stat.h>

const SwrModule* g_mod;
GuestFn* g_disp;
GuestFn swr_interp_entry;
char g_datadir[1024], g_exename[256], g_exedir[1024];
volatile int g_quit;
int g_frames;
int g_opt_diag=0;
int g_opt_docked=1, g_opt_lang=1, g_opt_res=1, g_opt_fps=1, g_opt_vsync=0, g_opt_drs=0;
float g_opt_resf=1.0f; int g_opt_shadows=1; int g_opt_cmp_low=1; int g_opt_resdyn=0; int g_opt_prof=0; float g_opt_resmin=0.6f;
static char g_hints_path[1200];

/* ============================================================ exports for the generated code */
static PMutex g_hint_lock; static u64* g_hints; static int g_nhints, g_caphints, g_hints_dirty;
static void rt_note_hint(u64 pc){
  pm_lock(&g_hint_lock);
  for(int i=g_nhints-1;i>=0 && i>=g_nhints-64;i--) if(g_hints[i]==pc){ pm_unlock(&g_hint_lock); return; }
  int found=0; for(int i=0;i<g_nhints;i++) if(g_hints[i]==pc){ found=1; break; }
  if(!found){ if(g_nhints==g_caphints){ g_caphints=g_caphints?g_caphints*2:256; g_hints=realloc(g_hints,8*g_caphints); } g_hints[g_nhints++]=pc; g_hints_dirty=1;
    LOG("INTERPRETER: game function %llx is not recompiled (%d so far; add it to the recompile through the .hints file)\n",(unsigned long long)pc,g_nhints); }
  pm_unlock(&g_hint_lock); }
void save_hints(void){
  if(!g_hints_dirty) return; FILE* f=fopen(g_hints_path,"w"); if(!f) return;
  pm_lock(&g_hint_lock); for(int i=0;i<g_nhints;i++) fprintf(f,"%llx\n",(unsigned long long)g_hints[i]); g_hints_dirty=0; pm_unlock(&g_hint_lock); fclose(f); }
static void load_hints(void){ FILE* f=fopen(g_hints_path,"r"); if(!f) return; char ln[64]; while(fgets(ln,sizeof ln,f)){ u64 v=strtoull(ln,NULL,16); if(v){ if(g_nhints==g_caphints){ g_caphints=g_caphints?g_caphints*2:256; g_hints=realloc(g_hints,8*g_caphints);} g_hints[g_nhints++]=v; } } fclose(f); }

void kernel_dump_regs(CPU* c);
static void rt_undef(CPU* c, u64 pc, u32 w){
  WARN("\nUnsupported instruction %08x at %llx\n",w,(unsigned long long)pc); c->pc=pc; kernel_dump_regs(c);
  save_hints(); fatal("Unsupported instruction %08x at %llx",w,(unsigned long long)pc); }
static void rt_brk(CPU* c, u64 pc, u32 imm){ WARN("\nBRK #%u at %llx\n",imm,(unsigned long long)pc); c->pc=pc; kernel_dump_regs(c); save_hints(); fatal("The game executed BRK at %llx",(unsigned long long)pc); }
static u64 g_t0;
u64 g_t0_ns(void){ return g_t0; }
/* guest clock. Normally == real time. In smooth recording mode (F7) it runs slower than real time so that
   every frame spans ~1/recording_fps of guest time, which gives a steady video even when the PC can't keep up.
   It never stops, so guest timeouts still fire. vsync follows it too. */
volatile int g_vt_on, g_rec_active; int g_opt_rec_smooth=1, g_opt_rec_fps=60;
static PMutex g_vt_m; static int g_vt_mi;
static u64 g_vt_ar, g_vt_av, g_vt_lastfr; static double g_vt_s=1.0, g_vt_fr=0;   /* anchor + rate */
static volatile u64 g_vt_max;
static u64 guest_ns_raw(u64 r){ return g_vt_av+(u64)((double)(r-g_vt_ar)*g_vt_s); }
u64 guest_ns(void){
  u64 r=plat_ns()-g_t0, v;
  if(!g_vt_mi){ v=r; } else { pm_lock(&g_vt_m); v=guest_ns_raw(r); pm_unlock(&g_vt_m); }
  u64 m=__atomic_load_n(&g_vt_max,__ATOMIC_RELAXED);
  while(v>m){ if(__atomic_compare_exchange_n(&g_vt_max,&m,v,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) return v; }
  return m; }
static void vt_rebase(u64 r, double s){ g_vt_av=guest_ns_raw(r); g_vt_ar=r; g_vt_s=s; }
static void vt_frame(void){
  if(!g_vt_mi) return;
  u64 r=plat_ns()-g_t0; pm_lock(&g_vt_m);
  /* cost per frame = GPU thread busy time. don't use full frame time, the game's own waits
     would feed back and slow the clock further */
  { extern u64 gpu_busy_ns(void); u64 b=gpu_busy_ns(); static u64 lb;
    if(g_vt_lastfr){ double d=(double)(b-lb); if(d>2e9) d=2e9;
      /* attack fast, release slow */
      if(g_vt_fr<=0 || d>g_vt_fr) g_vt_fr=d; else g_vt_fr=g_vt_fr*0.92+d*0.08; } lb=b; }
  g_vt_lastfr=r;
  double s=1.0; if(g_vt_on && g_vt_fr>0){ s=(1e9/(double)g_opt_rec_fps)/(g_vt_fr*1.25); if(s>1) s=1; if(s<0.02) s=0.02; }
  vt_rebase(r,s); pm_unlock(&g_vt_m); }
void vt_set(int on){
  if(!g_vt_mi){ pm_init(&g_vt_m); u64 r=plat_ns()-g_t0; g_vt_ar=r; g_vt_av=r; g_vt_s=1.0; g_vt_mi=1; }
  pm_lock(&g_vt_m); vt_rebase(plat_ns()-g_t0,1.0); g_vt_fr=0; g_vt_lastfr=0; pm_unlock(&g_vt_m);
  g_vt_on= on && g_opt_rec_smooth; }
/* vsync ticks on guest time */
static void vsync_tick_vt(void){
  static u64 next; if(!g_vt_on){ next=0; vi_vsync_tick(); return; }
  u64 v=guest_ns(); if(!next) next=v;
  if(v>=next){ vi_vsync_tick(); next+=16666667ull; if(v>next+50000000ull) next=v; } }
static u64 rt_ticks(void){ return (u64)((double)guest_ns()*0.0192); }
void swr_fpcr_apply(CPU* c){
#if defined(__aarch64__)
  /* arm64 host: just load the guest FPCR (FZ, rounding, DN, AHP) */
  u64 v=(u64)(c->fpcr&0x07C00000u); __asm__ __volatile__("msr fpcr, %0"::"r"(v));
#elif defined(__x86_64__) || defined(_M_X64)
  u32 mx; __asm__ __volatile__("stmxcsr %0":"=m"(mx));
  mx&=~(0x8040u|0x6000u);
  if(c->fpcr&(1u<<24)) mx|=0x8040;                        /* FZ -> FTZ+DAZ */
  static const u32 rm[4]={0,0x4000,0x2000,0x6000}; mx|=rm[(c->fpcr>>22)&3];
  __asm__ __volatile__("ldmxcsr %0"::"m"(mx));
#else
  (void)c;
#endif
}
static void rt_fpcr(CPU* c){ swr_fpcr_apply(c); }
static void rt_sev(void){}
static void rt_wfe(CPU* c){ (void)c; extern void core_yield_cur(void); core_yield_cur(); plat_yield(); }
static int mua3_costume_step(CPU* c, u64 pc);
const RtAPI g_rtapi={swr_svc,rt_undef,rt_note_hint,rt_ticks,rt_brk,rt_fpcr,rt_sev,rt_wfe,mua3_costume_step};

/* ============================================================ system errors */
void crash_report(void* host_pc, void* fault, int sig){
  KThread* t=kthread_cur();
  u64 ga=(u64)((u8*)fault-g_mem);
  logf_(0,"\n*** Crash (signal %d) at host pc=%p, access to %p (game address %llx) ***\n",sig,host_pc,fault,(unsigned long long)ga);
  { extern void mem_report(char*,int); char mr[200]; mem_report(mr,sizeof mr); logf_(0,"  memory: %s\n",mr);
#ifdef _WIN32
    { extern char __ImageBase; u64 b=(u64)(size_t)&__ImageBase, p=(u64)(size_t)host_pc; if(p>=b && p<b+0x10000000ull) logf_(0,"  in the runtime itself (exe offset +%llx), thread %s\n",(unsigned long long)(p-b), kthread_cur()? "of the game" : "of the runtime (GPU, audio or window)"); }
#endif
    /* NULL plus or minus a small offset: an allocation that failed, often because the memory ran out */
    { extern int mem_nearly_full(void); int full=mem_nearly_full();
      if(full) logf_(0,"  the game had used nearly all of its memory: it probably ran out. Set memory_gb=8 in the .ini (or 6)\n");
      else if((ga && ga<0x1000000ull) || ga>=0xFFFFFFFFFF000000ull) logf_(0,"  the address is a null pointer plus or minus an offset: the game probably got NULL from its allocator (out of memory?). Try memory_gb=6 in the .ini\n"); } }
  if(g_mod){ /* closest recompiled fn below host pc */
    u64 best=0, ga2=0; for(u32 i=0;i<g_mod->nentries;i++){ u64 f=(u64)(size_t)g_mod->entry_fn[i]; if(f<=(u64)(size_t)host_pc && f>best){ best=f; ga2=g_mod->entry_addr[i]; } }
    if(best && (u64)(size_t)host_pc-best<0x100000) logf_(0,"  inside the recompiled code of game function %llx (+%llx on the host)\n",(unsigned long long)ga2,(unsigned long long)((u64)(size_t)host_pc-best)); }
  if(t){ logf_(0,"  thread %llu (%s)\n",(unsigned long long)t->id,t->name); kernel_dump_regs(&t->cpu); }
  save_hints();
  fatal("The game crashed (invalid memory access). See the .log.");
}

/* ============================================================ options */
/* legacy (spanish) key names -> current ones */
static const char* const INI_ALIAS[][2]={
  {"modo_tv","docked"},{"idioma","language"},{"resolucion","resolution"},{"resolucion_dinamica","dynamic_resolution"},
  {"resolucion_minima","dynamic_resolution_min"},{"resolucion_dinamica_del_juego","game_dynamic_resolution"},{"sombras","shadows"},
  {"perfil","profile"},{"compilador_prioridad_baja","low_priority_shader_compiler"},{"vsync_forzado","forced_vsync"},
  {"grabacion_fluida","smooth_recording"},{"grabacion_fps","recording_fps"},{"lsfg_objetivo","lsfg_target"},
  {"lsfg_multiplicador","lsfg_multiplier"},{"lsfg_flujo","lsfg_flow"},{"lsfg_resolucion","lsfg_resolution"},
  {"lossless_ruta","lossless_path"},{"controles","touch_controls"},{"controles_opacidad","touch_controls_opacity"},{NULL,NULL}};
static const char* ini_norm(const char* k){ for(int i=0;INI_ALIAS[i][0];i++) if(!strcmp(k,INI_ALIAS[i][0])) return INI_ALIAS[i][1]; return k; }
/* everything we read, so the rewrite keeps unknown keys */
#define INI_MAXK 128
static char g_ini_k[INI_MAXK][64], g_ini_v[INI_MAXK][1024]; static int g_ini_n;
static void ini_store(const char* k, const char* v){ for(int i=0;i<g_ini_n;i++) if(!strcmp(g_ini_k[i],k)){ strncpy(g_ini_v[i],v,1023); return; }
  if(g_ini_n<INI_MAXK){ strncpy(g_ini_k[g_ini_n],k,63); strncpy(g_ini_v[g_ini_n],v,1023); g_ini_n++; } }
static const char* ini_get(const char* k, const char* def){ for(int i=0;i<g_ini_n;i++) if(!strcmp(g_ini_k[i],k)) return g_ini_v[i]; return def; }
volatile int g_opt_show_fps;            /* show_fps: the PC Settings menu's FPS counter */
volatile int g_opt_show_frame_time;
volatile int g_opt_brightness=100, g_opt_gamma=100;   /* brightness / gamma: percent, applied in the present pass (screen_filter.h) */
int g_opt_fsr_sharpening=80;
int g_opt_present_mode;
volatile int g_icon_override=-1;        /* button_icons: -1 follow the controller, 0 Nintendo, 1 Xbox, 2 PlayStation */
static void ini_apply(const char* k, const char* v){
    if(!strcmp(k,"docked")) g_opt_docked=atoi(v);
    else if(!strcmp(k,"language")) g_opt_lang=atoi(v);
    else if(!strcmp(k,"log")) g_verbose=atoi(v);
    else if(!strcmp(k,"diag")) g_opt_diag=atoi(v);
    else if(!strcmp(k,"smooth_recording")) g_opt_rec_smooth=atoi(v);
    else if(!strcmp(k,"recording_fps")){ g_opt_rec_fps=atoi(v); if(g_opt_rec_fps<15) g_opt_rec_fps=15; if(g_opt_rec_fps>60) g_opt_rec_fps=60; }
    else if(!strcmp(k,"fps_limit")) g_opt_fps=atoi(v);
    else if(!strcmp(k,"resolution")){ g_opt_resf=(float)atof(v); if(g_opt_resf<0.25f) g_opt_resf=0.25f; if(g_opt_resf>4) g_opt_resf=4; }
    else if(!strcmp(k,"render_height")){ extern int g_opt_render_h; g_opt_render_h=atoi(v); if(g_opt_render_h<0) g_opt_render_h=0; if(g_opt_render_h>2160) g_opt_render_h=2160; }
    else if(!strcmp(k,"render_dynamic")){ extern int g_opt_render_dyn; g_opt_render_dyn=atoi(v)!=0; }
    else if(!strcmp(k,"render_min_height")){ extern int g_opt_render_min_h; int h=atoi(v); g_opt_render_min_h=h<0?0:h>2160?2160:h; }
    else if(!strcmp(k,"fsr_sharpening")){ int pct=atoi(v); __atomic_store_n(&g_opt_fsr_sharpening,pct<0?0:pct>100?100:pct,__ATOMIC_RELAXED); }
    else if(!strcmp(k,"shadows")) g_opt_shadows=atoi(v);
    else if(!strcmp(k,"profile")) g_opt_prof=atoi(v);
    else if(!strcmp(k,"low_priority_shader_compiler")) g_opt_cmp_low=atoi(v);
    else if(!strcmp(k,"dynamic_resolution")) g_opt_resdyn=atoi(v);
    else if(!strcmp(k,"dynamic_resolution_min")){ g_opt_resmin=(float)atof(v); if(g_opt_resmin<0.25f) g_opt_resmin=0.25f; if(g_opt_resmin>1) g_opt_resmin=1; }
    else if(!strcmp(k,"forced_vsync")) g_opt_vsync=atoi(v);
    /* vsync: on = no tearing with low delay (mailbox, else FIFO), off = immediate (may tear), fifo = classic (ini only) */
    else if(!strcmp(k,"vsync")) __atomic_store_n(&g_opt_present_mode,!strcmp(v,"fifo")?1:!strcmp(v,"off")?2:0,__ATOMIC_RELAXED);
    else if(!strcmp(k,"render_scale")){ extern int g_opt_render_scale; int p=atoi(v); g_opt_render_scale=p<50?50:p>100?100:p; }
#ifdef SWR_LAS
    else if(!strcmp(k,"antialiasing") || !strcmp(k,"upscaling_filter") || !strcmp(k,"texture_quality") ||
            !strcmp(k,"shadow_quality") || !strcmp(k,"texture_filtering")){
      extern void las_apply_post_setting(const char*,const char*);
      las_apply_post_setting(k,v);
    }
#endif
    else if(!strcmp(k,"game_dynamic_resolution")) g_opt_drs=atoi(v);   /* 1 = let the game's own DRS work */
    else if(!strcmp(k,"memory_gb")){ extern int g_opt_mem_gb; g_opt_mem_gb=atoi(v); }
    else if(!strcmp(k,"volume")){ extern int g_opt_volume; g_opt_volume=atoi(v); }
    else if(!strcmp(k,"heap_max_mb")){ extern u64 g_heap_max; g_heap_max=(u64)atoi(v)<<20; }
    /* PC Settings (runtime/las/pc_menu.cpp) */
    else if(!strcmp(k,"show_fps")) g_opt_show_fps=atoi(v)!=0;
    else if(!strcmp(k,"brightness")){ int p=atoi(v); g_opt_brightness=p<50?50:p>150?150:p; }
    else if(!strcmp(k,"gamma")){ int p=atoi(v); g_opt_gamma=p<50?50:p>150?150:p; }
    else if(!strcmp(k,"show_frame_time")) g_opt_show_frame_time=atoi(v)!=0;
    else if(!strcmp(k,"button_icons")) g_icon_override= !strcmp(v,"nintendo")? 0 : !strcmp(v,"xbox")? 1 : !strcmp(v,"playstation")? 2 : -1;
    { extern void lsfg_ini(const char*, const char*); lsfg_ini(k,v); }
    backend_ini(k,v); }
void ini_load(const char* path){
  FILE* f=fopen(path,"r"); if(!f) return; char ln[1200];
  int first=1;
  while(fgets(ln,sizeof ln,f)){
    if(first){ first=0; if(!memcmp(ln,"\xEF\xBB\xBF",3)) memmove(ln,ln+3,strlen(ln+3)+1); }   /* a UTF-8 BOM (PowerShell's utf8) */
    char* eq=strchr(ln,'='); if(!eq||ln[0]==';'||ln[0]=='#'||ln[0]=='[') continue; *eq=0; char* v=eq+1; char* nl=strpbrk(v,"\r\n"); if(nl) *nl=0;
    char* k=ln; while(*k==' '||*k=='\t') k++; char* ke=k+strlen(k); while(ke>k && (ke[-1]==' '||ke[-1]=='\t')) *--ke=0; while(*v==' '||*v=='\t') v++;
    { char* ve=v+strlen(v); while(ve>v && (ve[-1]==' '||ve[-1]=='\t')) *--ve=0; }
    const char* kn=ini_norm(k);
    /* older PC Settings keys and values -> the current ones */
    if(!strcmp(kn,"texture_mip_detail")){ kn="texture_quality"; v=!strcmp(v,"reduced")?"medium":!strcmp(v,"low")?"low":"high"; }
    else if(!strcmp(kn,"shadow_filtering")){ kn="shadow_quality"; v=!strcmp(v,"nearest")?"low":"high"; }
    else if(!strcmp(kn,"vsync") && (!strcmp(v,"fast") || !strcmp(v,"on"))) v="on";
    ini_store(kn,v); ini_apply(kn,v); }
  fclose(f); }
/* rewrite the ini on every start: sorted, all keys, with help text */
typedef struct { const char* key; const char* def; const char* help; } IniOpt;
typedef struct { const char* title; const IniOpt* o; } IniSec;
static const IniOpt INI_DISPLAY[]={
  {"docked","1","1 = TV mode (1920x1080 / 1600x900 games), 0 = handheld mode (1280x720)"},
  {"display_mode","auto","Windowed, borderless or fullscreen. Auto reads the legacy fullscreen key"},
  {"fullscreen","1","1 = start in fullscreen (F11 or Alt+Enter toggles it in game)"},
  {"window_size","1280x720","Window size when not in fullscreen, as WIDTHxHEIGHT (restart to change)"},
  {"language","1","Game language: 0 Japanese, 1 English (US), 2 French, 3 German, 4 Italian, 5 Spanish,\n;   6 Chinese, 7 Korean, 8 Dutch, 9 Portuguese, 10 Russian, 11 Taiwanese, 12 English (UK),\n;   13 French (Canada), 14 Spanish (Latin America)"},
  {NULL,NULL,NULL}};
static const IniOpt INI_GRAPHICS[]={
  {"renderer","opengl","Windows renderer (restart required): opengl, vulkan (ANGLE), d3d11 or d3d11-warp (ANGLE compatibility mode)"},
  {"render_dynamic","1","Vulkan: 1 = draw smaller for a moment when the GPU can't hold 60 FPS at render_height, 0 = always the full size"},
  {"render_min_height","0","Vulkan dynamic resolution minimum height in pixels. 0 = automatic"},
  {"antialiasing","off","Vulkan anti-aliasing: off, fxaa (fast) or smaa (sharper). Applies live"},
  {"render_scale","100","Vulkan render scale in percent of the resolution (50 to 100). Applies live"},
  {"texture_quality","high","Vulkan texture quality: high, medium or low (softer distant textures, a bit less GPU work). Applies live"},
  {"texture_upscale","auto","Vulkan: character textures made 2x sharper for high resolutions. auto = above 1440p, on, off (restart to change)"},
  {"shadow_quality","high","Vulkan shadow quality: high (the game's soft edges) or low (harder edges, a bit faster). Applies live"},
  {"upscaling_filter","bilinear","Vulkan upscaling filter: bilinear or fsr1"},
  {"fsr_sharpening","80","FSR 1 sharpening from 0 to 100. Zero skips the sharpening pass"},
  {"render_height","0","Vulkan: the height the game draws at, 0 = match the window (up to 2160 = 4K), or 720 / 900 / 1080 / 1440 / 2160"},
  {"resolution","1","Internal 3D resolution: 1 = native, 2 = double, 0.75 / 0.5 = faster (applies live)"},
  {"dynamic_resolution","0","1 = lower the resolution automatically when the GPU can't keep up (down to dynamic_resolution_min)"},
  {"dynamic_resolution_min","0.6","Lowest internal resolution allowed by dynamic_resolution"},
  {"game_dynamic_resolution","0","1 = let the game lower its own resolution like on the console (0 = always full resolution)"},
  {"shadows","1","Legacy OpenGL only: 0 disables shadow maps"},
  {NULL,NULL,NULL}};
static const IniOpt INI_PERF[]={
  {"fps_limit","1","1 = 60 FPS (the speed of a Switch), 0 = unlimited (the game runs faster). Values under 60 are treated as 60: the game advances one step per image, so 30 meant half speed. F4 changes it in game"},
  {"vsync","on","Vulkan V-Sync: on = no tearing, low delay; off = lowest delay, may tear; fifo = classic V-Sync (can slow the game). Applies live"},
  {"forced_vsync","0","Older renderers only. 1 = always wait for vsync (can lower FPS a lot on slow PCs)"},
  {"memory_gb","0","Memory the game sees: 0 = automatic (3.2 GB like the console, more for games that need it,\n;   e.g. Tears of the Kingdom), 4 = console (3.2 GB), 6 or 8 = extended (like yuzu's extended memory layout)"},
  {"low_priority_shader_compiler","1","1 = compile shaders at low priority (less stutter on weak CPUs)"},
  {NULL,NULL,NULL}};
static const IniOpt INI_AUDIO[]={
  {"volume","100","Game volume, 0 to 100 (0 = muted, applies live)"},
  {NULL,NULL,NULL}};
static const IniOpt INI_PAD[]={
  {"pad_layout","auto","Which face button is which (applies live). auto = follow each controller's own labels (the button marked A does A;\n;   cross is A and circle is B on a PlayStation pad; a Switch Pro Controller stays as it is),\n;   nintendo = by position like a Switch pad, xbox = always the Xbox arrangement"},
  {"stick_deadzone","20","How far a stick must move before the game sees it, in percent, 0 to 50. Raise it if your character drifts"},
  {"rumble_strength","100","Controller vibration strength from 0 to 100 (applies live)"},
  {"bind_a","","Remapping (applies live). Empty = the default. Otherwise the buttons that do this action, separated by commas:\n;   south east west north lb rb lt rt start back lstick rstick up down left right paddle1 paddle2 paddle3 paddle4 misc guide\n;   A button you give to an action stops doing what it did before. none = no button"},
  {"bind_b","","As bind_a"},{"bind_x","","As bind_a"},{"bind_y","","As bind_a"},
  {"bind_l","","As bind_a"},{"bind_r","","As bind_a"},{"bind_zl","","As bind_a"},{"bind_zr","","As bind_a"},
  {"bind_plus","","As bind_a"},{"bind_minus","","As bind_a"},{"bind_lstick","","As bind_a"},{"bind_rstick","","As bind_a"},
  {"bind_up","","As bind_a"},{"bind_down","","As bind_a"},{"bind_left","","As bind_a"},{"bind_right","","As bind_a"},
  {NULL,NULL,NULL}};
static const IniOpt INI_FG[]={
  {"lsfg","1","In-game frame generation (LSFG). Uses the Lossless.dll from YOUR Lossless Scaling\n;   (copy it into this folder or set lsfg_dll). Only generates frames when the game is below lsfg_target"},
  {"lsfg_target","60","Target FPS for frame generation"},
  {"lsfg_multiplier","2","2 = x2, 3 = x3, 4 = x4"},
  {"lsfg_flow","0.5","Flow scale: 1 = best quality, 0.5 = faster (recommended on integrated GPUs)"},
  {"lsfg_resolution","720","Resolution (height) used for frame generation"},
  {"lsfg_dll","","Path to Lossless.dll (empty = search automatically)"},
  {"lossless_scaling","0","1 = also launch the Lossless Scaling app with the game (not needed when using lsfg)"},
  {"lossless_path","","Path to LosslessScaling.exe (empty = search in Steam)"},
  {NULL,NULL,NULL}};
static const IniOpt INI_REC[]={
  {"smooth_recording","1","1 = F7 recordings are always smooth: the game runs in slow motion while recording\n;   if the PC can't keep up, but the exported video plays at normal speed with no stutter"},
  {"recording_fps","60","FPS of the exported video (constant)"},
  {NULL,NULL,NULL}};
static const IniOpt INI_DBG[]={
  {"log","1","Log detail: 1 = normal, 2 = everything (slow)"},
  {"diag","0","1 = automatic diagnostic dumps (F5 always works)"},
  {"profile","0","1 = write profile.txt every 10 seconds (CPU profiler)"},
  {NULL,NULL,NULL}};
static const IniOpt INI_PCMENU[]={
  {"texture_filtering","0","Anisotropic texture filtering: 0 = as the game asks, 2 / 4 / 8 / 16 = sharper textures at an angle (applies live)"},
  {"brightness","100","Picture brightness in percent, 50 to 150 (100 = as the game draws it, applies live)"},
  {"gamma","100","Picture gamma in percent, 50 to 150: above 100 brightens the mid-tones, below darkens them (applies live)"},
  {"show_fps","0","1 = a frame-rate counter in the top-left corner (applies live)"},
  {"show_frame_time","0","1 = show average and maximum frame times (applies live)"},
  {"button_icons","auto","Button pictures: auto = follow the controller in use, xbox, playstation, nintendo = the game's original icons"},
  {NULL,NULL,NULL}};
static const IniOpt INI_ONLINE[]={
  {"profile_name","Player","Your name in co-op rooms: other players see it in the room list and lobby (up to 32 bytes of UTF-8)"},
  {"online_join","","Co-op over the internet: the address of the friend who hosts (e.g. 203.0.113.7 or 203.0.113.7:39100),\n;   several separated by commas. Empty = search this PC and the home network only. Set it in the launcher's ONLINE window"},
  {"online_password","","Room password. Host and friends must use the same one (strongly recommended over the internet).\n;   The launcher saves it encrypted for this Windows account (dpapi:...); a plain value typed here works too"},
  {"online_port","39100","UDP port for hosting (the first free of this and the next 7). Friends behind the internet need it open on the host's router"},
  {"online_upnp","1","1 = while hosting, ask the router to open the port automatically (UPnP) and close it afterwards. 0 = never"},
  {NULL,NULL,NULL}};
static const IniSec INI_SECS[]={{"Display",INI_DISPLAY},{"Graphics",INI_GRAPHICS},{"Performance",INI_PERF},{"Audio",INI_AUDIO},{"PC Settings",INI_PCMENU},{"Online",INI_ONLINE},{"Controller",INI_PAD},{"Frame generation",INI_FG},{"Recording",INI_REC},{"Debug",INI_DBG},{NULL,NULL}};
static char g_ini_path[1400]; static u64 g_ini_mtime;
static u64 file_mtime(const char* p){ struct stat st; if(stat(p,&st)) return 0; return (u64)st.st_mtime; }
static int ini_known(const char* k){ for(int s=0;INI_SECS[s].title;s++) for(const IniOpt* o=INI_SECS[s].o;o->key;o++) if(!strcmp(o->key,k)) return 1; return 0; }
/* the name shown in the window title and the ini header: this PC build is Fraudware's Ultimate Alliance 3 (FUA3).
   Game code built before the rename says "MUA3", so both map to it without rebuilding. */
static const char* game_title(void){
  const char* t= g_mod && g_mod->title? g_mod->title : g_exename;
  if(!strcmp(t,"MUA3") || !strcmp(t,"FUA3")) return "Fraudware's Ultimate Alliance 3";
  return t;
}
void ini_write(void){
  if(!g_ini_path[0]) return;
  char tmp[1450]; snprintf(tmp,sizeof tmp,"%s.tmp",g_ini_path); FILE* f=fopen(tmp,"w"); if(!f) return;
  fprintf(f,"; =====================================================================\n");
  fprintf(f,";  %s - settings\n",game_title());
  fprintf(f,";  Edit a value and save: most settings apply live while the game runs\n");
  fprintf(f,";  (docked, language, fullscreen and frame generation apply on restart).\n");
  fprintf(f,";  Keys in game: F1 help, F3 screenshot, F4 FPS limit, F5 trace,\n");
  fprintf(f,";  F7 record video, F8 full-res screenshot, F11 fullscreen.\n");
  fprintf(f,"; =====================================================================\n");
  for(int s=0;INI_SECS[s].title;s++){
    fprintf(f,"\n[%s]\n",INI_SECS[s].title);
    for(const IniOpt* o=INI_SECS[s].o;o->key;o++) fprintf(f,"; %s\n%s=%s\n",o->help,o->key,ini_get(o->key,o->def)); }
  int other=0; for(int i=0;i<g_ini_n;i++) if(!ini_known(g_ini_k[i])){ if(!other){ fprintf(f,"\n[Other]\n"); other=1; } fprintf(f,"%s=%s\n",g_ini_k[i],g_ini_v[i]); }
  fclose(f);
  remove(g_ini_path); if(rename(tmp,g_ini_path)) { remove(tmp); return; }
  g_ini_mtime=file_mtime(g_ini_path); }
/* in-game toggles (F4) get persisted */
volatile int g_ini_dirty;
void ini_set(const char* k, const char* v){ ini_store(k,v); g_ini_dirty=1; }
/* the PC Settings menu: a value as the ini has it, and a change applied at once (as a hand edit of the ini would be) */
const char* ini_value(const char* k, const char* def){ return ini_get(k,def); }
void ini_set_apply(const char* k, const char* v){ ini_store(k,v); ini_apply(k,v); g_ini_dirty=1; }
/* <name>.default.ini (shipped in the release) first, then the player's <name>.ini over it. Releases never ship
   <name>.ini, so unpacking an update over the folder (RecompLauncher, or by hand) keeps the player's settings. */
static void ini_load_layers(const char* path){
  char def[1450]; size_t n=strlen(path);
  if(n>4 && !strcmp(path+n-4,".ini")){ snprintf(def,sizeof def,"%.*s.default.ini",(int)(n-4),path); ini_load(def); }
  ini_load(path); }
void ini_open(const char* path){ strncpy(g_ini_path,path,sizeof g_ini_path-1); ini_load_layers(path); ini_write(); }
/* ini edited while running: reload and apply what we can live */
void ini_poll(void){
  if(!g_ini_path[0]) return; if(g_ini_dirty){ g_ini_dirty=0; ini_write(); return; } u64 m=file_mtime(g_ini_path); if(!m || m==g_ini_mtime) return;
  g_ini_mtime=m; g_ini_n=0; ini_load_layers(g_ini_path); LOG("settings: %s reloaded\n",g_ini_path); ini_write(); }

/* ============================================================ present */
static u32* g_frame; static int g_fw, g_fh; static PMutex g_flock;
static u64 g_last_present;
void vi_convert_cpu(u64 a, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt, u32* out){
  u32 bpp= (fmt==4||fmt==6||fmt==7)? 2 : 4;
  u8* lin=malloc((size_t)w*h*bpp);
  if(layout==3 || layout==2){
    extern void deswizzle(u8* dst, u32 dst_pitch, const u8* src, u32 w_bytes, u32 h, u32 bh_log2);
    deswizzle(lin,w*bpp,GP(a),w*bpp,h,bhl);
  } else { for(u32 y=0;y<h;y++) memcpy(lin+(size_t)y*w*bpp,GP(a+(u64)y*pitch),w*bpp); }
  if(bpp==4){ if(fmt==5){ for(size_t i=0;i<(size_t)w*h;i++){ u32 p=((u32*)lin)[i]; out[i]=(p&0xFF00FF00u)|((p>>16)&0xFF)|((p&0xFF)<<16); } } else memcpy(out,lin,(size_t)w*h*4); }
  else { u16* s=(u16*)lin; for(size_t i=0;i<(size_t)w*h;i++){ u32 p=s[i], r,g,b;
      if(fmt==4){ r=(p>>11)&31; g=(p>>5)&63; b=p&31; r=(r<<3)|(r>>2); g=(g<<2)|(g>>4); b=(b<<3)|(b>>2); }
      else if(fmt==6){ r=(p>>11)&31; g=(p>>6)&31; b=(p>>1)&31; r=(r<<3)|(r>>2); g=(g<<3)|(g>>2); b=(b<<3)|(b>>2); }
      else { r=((p>>12)&15)*17; g=((p>>8)&15)*17; b=((p>>4)&15)*17; }
      out[i]=r|(g<<8)|(b<<16)|0xFF000000u; } }
  free(lin);
}
/* Opt-in MUA3 4.0.1 timing data, matching FPSLocker-Warehouse/Hazerou.
   Source: v4/SaltySD/plugins/FPSLocker/patches/010060700AC50000/E853C44FDF18B88F.yaml.
   No guest instructions are patched; recompiled code reads these mutable globals. */
/* Gameplay buttons on Xbox and PlayStation pads: bottom jumps and right interacts, while menus keep bottom to confirm and
   right to go back. Menus and gameplay share Switch A and B in our input layer, so this swaps them in the game's own table of
   action buttons (read-only data in main, 4.0.1 only; values checked first). A real Nintendo pad keeps the original.
   SWR_MUA3_KEEP_ACTION_BUTTONS turns it off. */
/* Title menu without the Nintendo eShop item (nothing behind it on PC). It is the menu's last item: its cursor
   (vtable main+0x2107fd8, count at +8 and +0x28, position at +0x10 and +0x20) gets 10 items instead of 11, so it
   can't be reached; its label is blanked in the text (tools/make_mua3_prompts.py). The title menu's input method
   (F_872D6D0, a virtual call: main+0x7286d0) is wrapped through the dispatch table; the object is checked to be the
   title menu (vtable main+0x210ee80) holding that cursor at +176. 4.0.1 only; SWR_MUA3_KEEP_ESHOP=1 turns it off. */
static u64 eshop_base; static GuestFn eshop_orig;
static void eshop_menu_input(CPU* c, u64 e){
  u64 obj=c->x[0];
  if(obj>=HEAP_BASE && obj<HEAP_BASE+g_heap_size && *(u64*)GP(obj)==eshop_base+0x210ee80){
    u64 cur=*(u64*)GP(obj+176);
    if(cur>=HEAP_BASE && cur<HEAP_BASE+g_heap_size && *(u64*)GP(cur)==eshop_base+0x2107fd8){
      u32* f=(u32*)GP(cur);
      if(f[2]==11 && f[3]==1 && f[10]==11){ f[2]=10; f[10]=10;
        if(f[4]>9) f[4]=9; if(f[8]>9) f[8]=9;
        static int said; if(!said++) LOG("menu: title menu without the Nintendo eShop item\n"); } } }
  eshop_orig(c,e);
}
/* CO-OP screen (vtable main+0x2113d60; input method F_872D790, main+0x728790): OFFLINE | ONLINE | LOCAL becomes
   OFFLINE | (hidden) | LOCAL, with LOCAL (our rooms) showing ONLINE's globe, name and description (prompt copies).
   The cursor (at obj+176, 3 items in a row, position at +0x10 and +0x20) skips the middle slot: a move onto it
   goes on to the next one in the same direction. SWR_MUA3_COOP_AS_SHIPPED=1 turns it off. */
static GuestFn coop_orig;
static u32* coop_cursor(u64 obj){
  if(obj<HEAP_BASE || obj>=HEAP_BASE+g_heap_size || *(u64*)GP(obj)!=eshop_base+0x2113d60) return NULL;
  u64 cur=*(u64*)GP(obj+176);
  if(cur<HEAP_BASE || cur>=HEAP_BASE+g_heap_size || *(u64*)GP(cur)!=eshop_base+0x2107fd8) return NULL;
  u32* f=(u32*)GP(cur);
  return (f[2]==1 && f[3]==3)? f : NULL;   /* one row of three (the title menu's cursor is eleven rows of one) */
}
static void coop_menu_input(CPU* c, u64 e){
  u64 obj=c->x[0];
  u32* f=coop_cursor(obj); u32 before= f? f[5] : 0;   /* column at +0x14 (previous at +0x24); rows at +0x10/+0x20 */
  if(f && before==1){ f[5]=f[9]=2; before=2; }      /* never resting on the hidden slot */
  coop_orig(c,e);
  f=coop_cursor(obj);
  if(f && f[5]==1){
    /* landed on the hidden slot: only the current column moves on. +0x24 keeps the column the move came from, so
       the game animates one highlight from there straight to the new one (setting both, or running the input twice,
       left a second highlight behind) */
    f[5]= before==0? 2 : 0;
    static int said; if(!said++) LOG("co-op: cursor skips the hidden ONLINE slot\n"); }
}
static void hook_fn(u64 fn, GuestFn wrap, GuestFn* orig, const char* what){
  if(fn<g_code_lo || fn>=g_code_hi || !g_disp[(fn-g_code_lo)/4]){ LOG("menu: %s not found, left as shipped\n",what); return; }
  *orig=g_disp[(fn-g_code_lo)/4]; g_disp[(fn-g_code_lo)/4]=wrap;
}

#include "mua3_costume_slots.inc"

/* Opt-in trace of the 4.0.1 costume picker and Thor's asset requests. */
static u64 costume_trace_base;
static GuestFn costume_picker_orig, costume_model_orig, costume_texture_orig;
static GuestFn costume_populate_orig, costume_confirm_orig, costume_confirm_pending_orig;
static GuestFn costume_resource_orig, costume_save_record_orig;

static void costume_picker_trace(CPU* c, u64 e){
  LOG("costume trace: picker caller=%llx object=%llx arg=%llx\n",
      (unsigned long long)(c->x[30]-costume_trace_base), (unsigned long long)c->x[0],
      (unsigned long long)c->x[1]);
  costume_picker_orig(c,e);
}

static void costume_asset_trace(CPU* c, const char* asset){
  u32 index=(u32)c->x[1];
  if(index==11 || (index>=370 && index<=374))
    LOG("costume trace: Thor %s index=%u caller=%llx args=%llx,%llx,%llx\n",asset,index,
        (unsigned long long)(c->x[30]-costume_trace_base), (unsigned long long)c->x[4],
        (unsigned long long)c->x[5], (unsigned long long)c->x[6]);
}

static void costume_model_trace(CPU* c, u64 e){
  costume_asset_trace(c,"model");
  costume_model_orig(c,e);
}

static void costume_texture_trace(CPU* c, u64 e){
  costume_asset_trace(c,"texture");
  costume_texture_orig(c,e);
}

static void costume_populate_trace(CPU* c, u64 e){
  u64 picker=c->x[0];
  costume_populate_orig(c,e);
  u64 parent=gr64(picker+0x30);
  if(!parent) return;
  LOG("costume trace: populated player=%u cursor=%u slots=",gr32(parent+0x214),gr32(picker+0xc0));
  for(unsigned i=0;i<12;i++){
    u64 row=picker+0x2a8+8*i;
    LOG("%s%u/%u",i?",":"",gr32(row),gr32(row+4));
  }
  LOG("\n");
}

static void costume_confirm_trace(CPU* c, u64 e){
  u64 picker=c->x[0];
  u64 parent=gr64(picker+0x30);
  if(parent)
    LOG("costume trace: confirm player=%u caller=%llx\n",gr32(parent+0x214),
        (unsigned long long)(c->x[30]-costume_trace_base));
  costume_confirm_orig(c,e);
}

static void costume_confirm_pending_trace(CPU* c, u64 e){
  u64 picker=c->x[0];
  if(gr32(picker+0x308))
    LOG("costume trace: applying delayed selection picker=%llx\n",(unsigned long long)picker);
  costume_confirm_pending_orig(c,e);
}

static void costume_resource_trace(CPU* c, u64 e){
  u32 key=(u32)c->x[0];
  if(key==0xc5ce8 || key==0xafc6e)
    LOG("costume trace: Thor alternate %s caller=%llx\n",key==0xc5ce8?"model":"texture",
        (unsigned long long)(c->x[30]-costume_trace_base));
  costume_resource_orig(c,e);
}

static void costume_save_record_trace(CPU* c, u64 e){
  u64 caller=c->x[30]-costume_trace_base;
  if(caller==0x63af5c || caller==0x63b3a4){
    u32 slot=(u32)c->x[caller==0x63af5c?22:23];
    LOG("costume trace: saving player=%u slot=%u\n",(u32)c->x[0],slot);
  }
  costume_save_record_orig(c,e);
}

static void mua3_costume_trace_init(void){
  const char* enabled=getenv("SWR_MUA3_COSTUME_TRACE");
  if(!enabled || strcmp(enabled,"1")) return;
  const char* romfs=getenv("SWR_MUA3_COSTUME_TRACE_ROMFS");
  extern char g_romfs_dir_override[1024];
  if(romfs && strlen(romfs)<sizeof g_romfs_dir_override && plat_is_dir(romfs))
    strcpy(g_romfs_dir_override,romfs);
  static const u8 build_id[32]={
    0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15
  };
  for(u32 i=0;i<g_mod->nmods;i++){
    const SwrModInfo* mod=&g_mod->mods[i];
    if(strcmp(mod->name,"main") || memcmp(mod->build_id,build_id,sizeof build_id) ||
       mod->size<=0x63b1a0) continue;
    costume_trace_base=mod->base;
    hook_fn(mod->base+0x28b900,costume_picker_trace,&costume_picker_orig,"costume picker trace");
    hook_fn(mod->base+0x55c010,costume_model_trace,&costume_model_orig,"costume model trace");
    hook_fn(mod->base+0x55b8b0,costume_texture_trace,&costume_texture_orig,"costume texture trace");
    hook_fn(mod->base+0x639ab0,costume_populate_trace,&costume_populate_orig,"costume list population trace");
    hook_fn(mod->base+0x63b1a0,costume_confirm_trace,&costume_confirm_orig,"costume confirm trace");
    hook_fn(mod->base+0x63aec0,costume_confirm_pending_trace,&costume_confirm_pending_orig,"costume delayed confirm trace");
    hook_fn(mod->base+0x173bb0,costume_resource_trace,&costume_resource_orig,"costume resource trace");
    hook_fn(mod->base+0x3d0d60,costume_save_record_trace,&costume_save_record_orig,"costume save trace");
    LOG("costume trace: picker=%s model=%s texture=%s list=%s confirm=%s delayed=%s\n",
        costume_picker_orig?"on":"unavailable",costume_model_orig?"on":"unavailable",
        costume_texture_orig?"on":"unavailable",costume_populate_orig?"on":"unavailable",
        costume_confirm_orig?"on":"unavailable",costume_confirm_pending_orig?"on":"unavailable");
    return;
  }
  LOG("costume trace: unrecognized game build\n");
}

static void mua3_eshop_hook(u64 base){
  static int done; if(done) return; done=1;
  eshop_base=base;
  /* the eShop slot is now PC SETTINGS (its label from tools/make_mua3_prompts.py; svc_core.c opens the menu instead of
     the shop), so it stays; SWR_MUA3_HIDE_ESHOP=1 cuts the menu to 10 items again */
  if(getenv("SWR_MUA3_HIDE_ESHOP")) hook_fn(base+0x7286d0,eshop_menu_input,&eshop_orig,"title menu input");
  if(!getenv("SWR_MUA3_COOP_AS_SHIPPED")) hook_fn(base+0x728790,coop_menu_input,&coop_orig,"CO-OP menu input");}

/* LOCAL on the CO-OP screen: the game greys it out from a flag in its state (bank selected by bit 0 of
   state+0xF0688: +0xE9628 or +0x9C8A4; ONLINE at +0, LOCAL at +1; state = *(*(main+0x2187000+3264))).
   With the room system on, LOCAL is set every frame, as the co-op tests did with read_mode_gate.py. */
static u64 g_mua3_base;   /* main's base once the verified 4.0.1 build is seen (mua3_action_buttons_tick) */
static void mua3_local_tick(u64 base){
  static int on=-1; if(on<0){ const char* e=getenv("SWR_LDN_PROBE"); on= e && !strcmp(e,"1") && !getenv("SWR_MUA3_LOCAL_AS_SHIPPED"); }
  if(!on) return;
  u64 p=*(u64*)GP(base+0x2187000+3264);   /* a pointer into main's data or the heap; anything else: not set up yet */
  if(!((p>=base && p<base+0x4600000ull) || (p>=HEAP_BASE && p<HEAP_BASE+g_heap_size))) return;
  u64 st=*(u64*)GP(p); if(st<HEAP_BASE || st>=HEAP_BASE+g_heap_size) return;
  u8 sel=*(u8*)GP(st+0xF0688); u8* local=(u8*)GP(st+((sel&1)? 0xE9628 : 0x9C8A4)+1);
  if(*local==0){ *local=1; static int said; if(!said++) LOG("co-op: LOCAL enabled (room system on)\n"); }
}

static void mua3_action_buttons_tick(void){
  static int mode=-1, want_said=-1; static u32* t; static i32* icon; static u32 *prompt_hold, *prompt_tap;
  /* icon picker for the action tags L_ATK..GUARD (F_8608BB0): a jump table of 5 cases, relative to the table.
     The floating interact prompt (F_8631B50) and ~JUMP_BTN~/~INTERACT_BTN~ go through it, so jump's and
     interact's cases are swapped together with the action table */
  static const i32 icon_jump=(i32)0xfebce844, icon_interact=(i32)0xfebce8e0;
  if(mode<0){ mode=!getenv("SWR_MUA3_KEEP_ACTION_BUTTONS"); u64 base=0;
    static const u8 bid[32]={0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15};
    if(mode) for(u32 i=0;i<g_mod->nmods;i++){ const SwrModInfo* m=&g_mod->mods[i];
      if(!strcmp(m->name,"main") && !memcmp(m->build_id,bid,32) && m->size>=0x1a63c30ull){ base=m->base; break; } }
    if(base){ g_mua3_base=base; mua3_eshop_hook(base); t=(u32*)GP(base+0x19f31c0);
      if(!(t[0]==8 && t[1]==4 && ((t[2]==2 && t[3]==1) || (t[2]==1 && t[3]==2)) && t[4]==0x40)){ LOG("buttons: action table not as expected, left alone\n"); t=NULL; }
      icon=(i32*)GP(base+0x1a35484);
      if(!(icon[0]==(i32)0xfebce784 && icon[1]==(i32)0xfebce82c && icon[4]==(i32)0xfebce8f8 &&
           ((icon[2]==icon_jump && icon[3]==icon_interact) || (icon[2]==icon_interact && icon[3]==icon_jump)))){
        LOG("buttons: prompt icon table not as expected, left alone\n"); icon=NULL; }
      prompt_hold=(u32*)GP(base+0x1a63bf0); prompt_tap=(u32*)GP(base+0x1a63c10);
      if(!(((prompt_hold[0]==1 && prompt_hold[3]==2) || (prompt_hold[0]==2 && prompt_hold[3]==1)) && prompt_hold[1]==5 && prompt_hold[2]==3 && prompt_hold[4]==7 &&
           ((prompt_tap[0]==0 && prompt_tap[3]==2) || (prompt_tap[0]==2 && prompt_tap[3]==0)) && prompt_tap[1]==4 && prompt_tap[2]==3 && prompt_tap[4]==6)){
        LOG("buttons: world prompt tables not as expected, left alone\n"); prompt_hold=prompt_tap=NULL; } }
    else if(mode) LOG("buttons: not the verified 4.0.1 build, action table left alone\n"); }
  if(g_mua3_base) mua3_local_tick(g_mua3_base);
  if(!mode || !t) return;
  int swap= g_icon_override>=0? g_icon_override!=0   /* PC Settings "Button pictures" chosen: Nintendo keeps the original */
          : g_active_pad_kind!=PAD_KIND_NINTENDO && g_active_pad_kind!=PAD_KIND_NONE;
  u32 a= swap? 1 : 2, b= swap? 2 : 1;
  if(t[2]!=a) t[2]=a; if(t[3]!=b) t[3]=b;
  if(icon){ i32 j= swap? icon_interact : icon_jump, k= swap? icon_jump : icon_interact;
    if(icon[2]!=j) icon[2]=j; if(icon[3]!=k) icon[3]=k; }
  /* floating world prompts (F_8631B50): button tag by prompt type, hold and tap tables. Tags: 0 A, 1 A hold, 2 B.
     Type 0 (interact) shipped as A, type 3 as B; swapped with the buttons. B has no hold icon, so B is used for both. */
  if(prompt_hold){ u32 h0= swap? 2 : 1, h3= swap? 1 : 2, t0= swap? 2 : 0, t3= swap? 0 : 2;
    if(prompt_hold[0]!=h0) prompt_hold[0]=h0; if(prompt_hold[3]!=h3) prompt_hold[3]=h3;
    if(prompt_tap[0]!=t0) prompt_tap[0]=t0; if(prompt_tap[3]!=t3) prompt_tap[3]=t3; }
  if(want_said!=swap){ want_said=swap; LOG("buttons: action table %s\n",swap? "jump on bottom, interact on right" : "as the game shipped"); } }
static void mua3_fps60_tick(void){
  static int mode=-1, ready, logged;static u64 base;
  mua3_action_buttons_tick();
  if(mode<0){mode=getenv("SWR_MUA3_FPS60")!=NULL;
    static const u8 bid[32]={0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15};
    if(mode){for(u32 i=0;i<g_mod->nmods;i++){const SwrModInfo* m=&g_mod->mods[i];
      if(!strcmp(m->name,"main") && !memcmp(m->build_id,bid,32) && m->size>=0x45a7418ull){base=m->base;break;}}
      if(!base){LOG("FPS60: refused, executable build does not match verified 4.0.1 offsets\n");mode=0;}}
  }
  if(!mode) return;
  u32* speed=(u32*)GP(base+0x45a71f0);u32* cap=(u32*)GP(base+0x45a7410);
  u32 a=__atomic_load_n(speed,__ATOMIC_RELAXED), b=__atomic_load_n(cap,__ATOMIC_RELAXED), c=__atomic_load_n(cap+1,__ATOMIC_RELAXED);
  if(!ready){if((a!=0x41f00000u && a!=0x42700000u) || b<1 || b>2 || c<1 || c>2){
      if(!logged++){LOG("FPS60: waiting for initialized timing globals: speed=%08x vsync=%u,%u\n",a,b,c);}return;}
    ready=1;LOG("FPS60: verified timing globals; applying speed=60 and vsync=1,1 (was %08x,%u,%u)\n",a,b,c);}
  __atomic_store_n(speed,0x42700000u /* 60.0f */,__ATOMIC_RELAXED);
  __atomic_store_n(cap,1u,__ATOMIC_RELAXED);__atomic_store_n(cap+1,1u,__ATOMIC_RELAXED);
}
void vi_show_buffer(u32 nvmap_id, u32 offset, u32 w, u32 h, u32 pitch, u32 layout, u32 bhl, u32 fmt){
  extern u64 nvmap_addr_by_id(u32 id); extern int g_gl;
  u64 a=nvmap_addr_by_id(nvmap_id); if(!a){ WARN("vi: buffer without memory (nvmap %u)\n",nvmap_id); return; }
  a+=offset;
  if(g_gl){ extern void gpu_gl_present_buffer(u64,u32,u32,u32,u32,u32,u32); gpu_gl_present_buffer(a,w,h,pitch,layout,bhl,fmt); }
  else {
    pm_lock(&g_flock);
    if(g_fw!=(int)w || g_fh!=(int)h){ free(g_frame); g_frame=malloc((size_t)w*h*4); g_fw=(int)w; g_fh=(int)h; }
    vi_convert_cpu(a,w,h,pitch,layout,bhl,fmt,g_frame);
    video_present_rgba(g_frame,(int)w,(int)h,(int)w);
    pm_unlock(&g_flock);
  }
  mua3_fps60_tick();
  g_frames++; vt_frame();
  /* fps_limit: 1 = 60, otherwise N fps */
  /* in smooth recording the limiter has to count guest time, not real time.
     games that tick once per frame would otherwise run sped up in the video */
  if(g_vt_on){ u64 per= g_opt_fps>=60 && g_opt_fps<=240? 1000000000ull/(u64)g_opt_fps : 16666667ull;
    static u64 last_g; u64 g=guest_ns(), next=last_g+per, t0=plat_ns();
    if(last_g && g<next && next-g<per*2){ while(g<next && plat_ns()-t0<1000000000ull){ plat_sleep_ns(500000); g=guest_ns(); } }
    g=guest_ns(); last_g= (last_g && g-last_g<2*per)? next : g; g_last_present=plat_ns(); return; }
  /* while recording keep at least the 60 cap, uncapped + per-frame logic = sped up video */
  if(g_opt_fps || g_rec_active){ u64 per= g_opt_fps>=60 && g_opt_fps<=240? 1000000000ull/(u64)g_opt_fps : 16666667ull;
    if(g_opt_fps>=10 && g_opt_fps<60){ static int said; if(!said){ said=1; WARN("fps_limit=%d would run the game at %d%% speed (one game step per image): using 60\n",g_opt_fps,g_opt_fps*100/60); } }
    u64 now=plat_ns(); u64 next=g_last_present+per;
    if(g_last_present && now<next) plat_sleep_ns((i64)(next-now));
    now=plat_ns(); g_last_present= (g_last_present && now-g_last_present<2*per)? next : now; }
}

#ifdef SWR_LAS
/* direct Vulkan: the renderer presents, so the frame bookkeeping of vi_show_buffer happens here */
void swr_las_on_present(void){ mua3_fps60_tick(); g_frames++; vt_frame(); }
static void las_start_checked(void){
  extern void swr_las_start(u64);
  static const u8 main_id[32]={0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15};
  static const u8 sdk_id[32]={0xb2,0x87,0x2a,0x7b,0xcc,0x58,0x99,0x69,0xfb,0x7a,0xfb,0x8e,0x37,0x24,0x14,0xe4,0xfa,0xc5,0xa7,0x50};
  u64 sdk=0; int main_ok=0;
  for(u32 i=0;i<g_mod->nmods;i++){ const SwrModInfo* m=&g_mod->mods[i];
    if(!strcmp(m->name,"main") && !memcmp(m->build_id,main_id,32)) main_ok=1;
    if(!strcmp(m->name,"sdk") && !memcmp(m->build_id,sdk_id,32)) sdk=m->base; }
  if(!main_ok || !sdk) fatal("The direct Vulkan renderer only supports Marvel Ultimate Alliance 3 version 4.0.1.");
  swr_las_start(sdk); }
#endif

/* ============================================================ code module */
typedef const SwrModule* (*ModFn)(void);
#if !defined(_WIN32)
__attribute__((weak)) const SwrModule* swr_module_static(void);
#else
const SwrModule* swr_module_static(void) __attribute__((weak));
#endif
int g_code_tcc;
static int load_code(void){
  if(swr_module_static){ g_mod=swr_module_static(); return g_mod? 0 : -1; }
  char p[1200];
#if defined(_WIN32)
  snprintf(p,sizeof p,"%s%s_code.dll",g_exedir,g_exename);
#elif defined(__ANDROID__)
  snprintf(p,sizeof p,"lib%s_code.so",g_exename);   /* lives in the apk's lib dir */
#else
  snprintf(p,sizeof p,"%s%s_code.so",g_exedir,g_exename);
#endif
  void* h=plat_dl_open(p);
  if(!h){
#if !defined(_WIN32)
    extern char* dlerror(void); WARN("dlopen: %s\n",dlerror());
#endif
    WARN("Cannot find the recompiled code: %s\n",p); return -1; }
  ModFn f=(ModFn)plat_dl_sym(h,"swr_module"); if(!f){ WARN("%s is not a SwitchRecomp module\n",p); return -1; }
#if defined(_WIN32)
  { /* tell gcc from tcc builds by the PE linker version (ld 2.x vs tcc 6.0). tcc code is a lot slower */
    const u8* b=(const u8*)h; u32 lf; memcpy(&lf,b+0x3C,4); u8 mj=b[lf+24+2], mn=b[lf+24+3];
    g_code_tcc= mj==6 && mn==0;
    if(g_code_tcc) LOG("code: %s_code.dll was compiled with TCC. It runs several times slower than with GCC: recompile with GCC (SwitchRecomp, compiler GCC) for much better performance\n",g_exename);
    else LOG("code: %s_code.dll compiled with GCC (linker %u.%u)\n",g_exename,mj,mn); }
#endif
  g_mod=f(); return 0; }

/* MUA3 4.0.1: the game's memcpy (guest 0xE412B10: x0 dst, x1 src, x2 bytes, forward 32-byte loop, returns x0) is its
   hottest function in fights, and translated it moves 32 bytes per ~40 host instructions through the register file in
   memory. Its native entry is redirected to a host memmove; resumes inside the function (pc != entry) still run the
   translated body. Only for the verified build, only when the translated prologue is the expected one, in memory only
   (the code DLL on disk is untouched). SWR_NO_NATIVE_MEMCPY=1 turns it off. */
#ifdef _WIN32
static void mua3_memcpy_native(CPU* c){   /* x0 dst, x1 src, x2 bytes; returns x0 (left as it is) */
  u8* m=c->mem;
  memmove(m+(c->x[0]&MP_MASK),m+(c->x[1]&MP_MASK),(size_t)c->x[2]);
  c->pc=c->x[30]; }
static void mua3_memset_native(CPU* c){   /* x0 dst, w1 byte, x2 bytes; returns x0 */
  memset(c->mem+(c->x[0]&MP_MASK),(int)(u8)c->x[1],(size_t)c->x[2]);
  c->pc=c->x[30]; }
/* the translated entry: <pro> (its pushes, mov rax,[rcx+0x350], cmp rdx,<entry>), then jne to its resume table. The first
   12 bytes become movabs rax,stub; jmp rax. The stub: entry -> the native function; else <pro> again, then the jne. */
static int mua3_redirect(u64 entry, const u8* pro, int npro, void (*nat)(CPU*), const char* what){
  u8* fn=NULL; for(u32 i=0;i<g_mod->nentries;i++) if(g_mod->entry_addr[i]==entry){ fn=(u8*)g_mod->entry_fn[i]; break; }
  if(!fn || npro<12 || memcmp(fn,pro,npro)){ LOG("%s: translated code is not the expected one, left as it is\n",what); return 0; }
  u8* st=VirtualAlloc(NULL,4096,MEM_COMMIT|MEM_RESERVE,PAGE_EXECUTE_READWRITE); if(!st) return 0;
  u8* p=st; u64 na=(u64)(uintptr_t)nat, cont=(u64)(uintptr_t)(fn+npro);
  *p++=0x48; *p++=0x81; *p++=0xfa; { u32 e=(u32)entry; memcpy(p,&e,4); p+=4; }   /* cmp rdx,entry */
  *p++=0x75; *p++=12;                                                             /* jne resume */
  *p++=0x48; *p++=0xb8; memcpy(p,&na,8); p+=8; *p++=0xff; *p++=0xe0;            /* movabs rax,native; jmp rax */
  memcpy(p,pro,npro); p+=npro;                                                    /* resume: the prologue and its cmp */
  *p++=0xff; *p++=0x25; *p++=0; *p++=0; *p++=0; *p++=0; memcpy(p,&cont,8);        /* jmp [rip]: the original's jne (flags kept) */
  DWORD old; if(!VirtualProtect(fn,16,PAGE_EXECUTE_READWRITE,&old)) return 0;
  u64 sa=(u64)(uintptr_t)st; u8 j[12]={0x48,0xb8}; memcpy(j+2,&sa,8); j[10]=0xff; j[11]=0xe0;
  memcpy(fn,j,12); VirtualProtect(fn,16,old,&old);
  FlushInstructionCache(GetCurrentProcess(),fn,16); FlushInstructionCache(GetCurrentProcess(),st,4096);
  return 1; }
static void mua3_native_memcpy_install(void){
  if(getenv("SWR_NO_NATIVE_MEMCPY")) return;
  static const u8 bid[32]={0xe8,0x53,0xc4,0x4f,0xdf,0x18,0xb8,0x8f,0x43,0x59,0x25,0xba,0x22,0xea,0xd1,0x15};
  int ok=0; for(u32 i=0;i<g_mod->nmods;i++){ const SwrModInfo* m=&g_mod->mods[i]; if(!strcmp(m->name,"main") && !memcmp(m->build_id,bid,32)) ok=1; }
  if(!ok || offsetof(CPU,mem)!=0x350) return;
  /* memcpy: push r14,rsi,rdi,rbp,rbx; mov rax,[rcx+0x350]; cmp rdx,0xE412B10 */
  static const u8 cpy[20]={0x41,0x56,0x56,0x57,0x55,0x53, 0x48,0x8b,0x81,0x50,0x03,0x00,0x00, 0x48,0x81,0xfa,0x10,0x2b,0x41,0x0e};
  /* memset: push rsi,rdi,rbx; mov rax,[rcx+0x350]; cmp rdx,0xE43EF60 */
  static const u8 set[17]={0x56,0x57,0x53, 0x48,0x8b,0x81,0x50,0x03,0x00,0x00, 0x48,0x81,0xfa,0x60,0xef,0x43,0x0e};
  int a=mua3_redirect(0xE412B10ull,cpy,sizeof cpy,mua3_memcpy_native,"memcpy");
  int b=mua3_redirect(0xE43EF60ull,set,sizeof set,mua3_memset_native,"memset");
  LOG("game memory routines run natively: memcpy %s, memset %s\n",a?"yes":"no",b?"yes":"no"); }
#endif
static void build_dispatch(void){
  g_code_lo=g_mod->code_lo; g_code_hi=g_mod->code_hi;
  u64 n=(g_code_hi-g_code_lo)/4;
  g_disp=calloc(n?n:1,sizeof(GuestFn));
  for(u32 i=0;i<g_mod->nentries;i++){ u64 a=g_mod->entry_addr[i]; if(a>=g_code_lo && a<g_code_hi) g_disp[(a-g_code_lo)/4]=g_mod->entry_fn[i]; }
  swr_interp_entry=g_mod->interp;
#ifdef _WIN32
  mua3_native_memcpy_install();
#endif
}

void services_init(void){
  extern void svc_core_init(void), svc_hid_init(void), svc_fs_init(void), svc_vi_init(void), svc_pl_init(void);
  svc_core_init(); svc_hid_init(); svc_fs_init(); svc_vi_init(); nv_init(); svc_pl_init();
}

static void split_path(const char* argv0){
  char p[1024]; strncpy(p,argv0?argv0:"",1023); p[1023]=0;
  char* s1=strrchr(p,'/'), *s2=strrchr(p,'\\'), *s=s1>s2? s1 : s2;
  const char* base= s? s+1 : p;
  strncpy(g_exename,base,255); char* dot=strrchr(g_exename,'.'); if(dot && (!strcmp(dot,".exe")||!strcmp(dot,".EXE"))) *dot=0;
  if(s){ s[1]=0; strncpy(g_exedir,p,1023); } else g_exedir[0]=0;
}

/* The settings the launcher gives the game, also when the exe is started on its own (a Steam shortcut, a desktop
   link): each only where the environment doesn't already have it, so the launcher's and a tester's values win.
   SWR_NO_LAUNCH_DEFAULTS=1 leaves the environment as it is. */
static void env_default(const char* k, const char* v){
  if(getenv(k)) return;
#ifdef _WIN32
  _putenv_s(k,v);
#else
  setenv(k,v,0);
#endif
}
static void launch_defaults(void){
  if(getenv("SWR_NO_LAUNCH_DEFAULTS")) return;
  env_default("LARECOMP_VK_RECORDER_WAIT_PIPES","1");
  env_default("LARECOMP_BUILD_WAIT_MS","4");
  env_default("LARECOMP_GPU_OVERLAP_DEPTH","2");
  env_default("SWR_MUA3_FPS60","1");
  env_default("SWR_MUA3_LOCAL_EVENTS","1");
  env_default("SWR_WW","1");
  env_default("SWR_VIDEO_RELEASE_CORE","1");
  env_default("SWR_VIDEO_FIFO","1");
  env_default("SWR_MOVIE_FLOW", strcmp(ini_get("launcher_movie_smoothing","1"),"0")? "1" : "0");
  /* (not under Proton / Wine: there the implicit layers are Steam's own - gamescope's display layer on the Steam Deck,
     the overlay - and the native loader is theirs to configure) */
#ifdef _WIN32
  { extern int plat_on_wine(void); if(!plat_on_wine()) env_default("VK_LOADER_LAYERS_DISABLE","~implicit~"); }
#else
  env_default("VK_LOADER_LAYERS_DISABLE","~implicit~");
#endif
  { const char* u=ini_get("texture_upscale","auto");   /* character texture upscaling (vulkan/textures.c) */
    env_default("SWR_TEX_UPSCALE", !strcmp(u,"off")||!strcmp(u,"0")? "0" : !strcmp(u,"on")||!strcmp(u,"1")? "1" : "2"); }
  /* LOCAL co-op: the room system (rooms on this PC, the home network and the internet; virtual sockets for room members) and the account checks
     answered locally, as in the two-copy co-op tests. Nothing is sent to Nintendo. */
  env_default("SWR_LDN_PROBE","1");
  env_default("SWR_ACCT","1");
  env_default("SWR_PROFILE_NAME",ini_get("profile_name","Player"));   /* the account's nickname: what room members see */
  /* online co-op between PCs (runtime/net_room.c): friend's address, room password, port, router port opening */
  env_default("SWR_ROOM_JOIN",ini_get("online_join",""));
  env_default("SWR_ROOM_PORT",ini_get("online_port","39100"));
  env_default("SWR_ROOM_UPNP",ini_get("online_upnp","1"));
#ifdef _WIN32
  if(!getenv("SWR_ROOM_PASSWORD")){ extern int room_password_decode(const char*, char*, int); char pw[256];
    const char* v=ini_get("online_password","");
    if(*v && !room_password_decode(v,pw,sizeof pw)){ env_default("SWR_ROOM_PASSWORD",pw); SecureZeroMemory(pw,sizeof pw); }
    else if(*v) LOG("net: online_password could not be read (saved by another Windows account?): type it again in the launcher\n"); }
#endif
  { char p[1100]; snprintf(p,sizeof p,"%sruntime\\dotnet",g_exedir); env_default("DOTNET_ROOT",p); env_default("DOTNET_ROOT_X64",p); }
  if(!strcmp(ini_get("launcher_profile","0"),"1")){
    env_default("LARECOMP_VK_PROF","1"); env_default("LARECOMP_LOG_HITCH_MS","100");
    env_default("SWR_LAS_GPUPROF_HITCH","18.2"); env_default("SWR_LAS_GPUPROF_SLOW","30"); env_default("SWR_LAS_GPUPROF_MAX","20");
    /* (no thread sampler here: it suspends every thread every 3 ms and its dumps hold the loader lock - it cost
       frames in fights. SWR_LAS_SAMPLE=<ms> / SWR_LAS_SAMPLE_BUSY=1 still turn it on for a diagnosis) */
    env_default("LARECOMP_LOG_PACE","1"); }   /* the game's frame-fence waits: for translation vs for the GPU ("[rq] fence waits") */
}

int swr_main(int argc, char** argv){
  split_path(argv[0]);
  char ini[1400];
  snprintf(ini,sizeof ini,"%s%s.ini",g_exedir,g_exename); ini_open(ini);
  launch_defaults();
  for(int i=1;i<argc;i++){ if(!strcmp(argv[i],"-v")) g_verbose=2; else if(!strncmp(argv[i],"--",2) && strchr(argv[i],'=')){ char k[256]; snprintf(k,sizeof k,"%s",argv[i]+2); char* e=strchr(k,'='); if(!e) continue; *e=0; backend_ini(k,e+1); if(!strcmp(k,"docked")) g_opt_docked=atoi(e+1); if(!strcmp(k,"fps_limit")) g_opt_fps=atoi(e+1); } }
  snprintf(g_datadir,sizeof g_datadir,"%s%s_data/",g_exedir,g_exename);
  snprintf(g_hints_path,sizeof g_hints_path,"%s%s.hints",g_exedir,g_exename);
#ifdef SWR_LAS
  /* the launcher's "Preparing shaders" step (las/host.c swr_las_prepare_only): no game, every recorded shader and
     pipeline built into the caches, then exit. The runtime build is told apart by its exe's size and time. */
  for(int i=1;i<argc;i++) if(!strcmp(argv[i],"--prepare-shaders")){
    int need=0; for(int j=1;j<argc;j++) if(!strcmp(argv[j],"--if-needed")) need=1;
    char exe[1400], id[96]; struct stat sb; snprintf(exe,sizeof exe,"%s%s.exe",g_exedir,g_exename);
    if(stat(exe,&sb)) snprintf(id,sizeof id,"unknown"); else snprintf(id,sizeof id,"%lld-%lld",(long long)sb.st_size,(long long)sb.st_mtime);
    extern int swr_las_prepare_only(const char*,int);
    exit(swr_las_prepare_only(id,need)); }
#ifdef _WIN32
  /* started on its own (a Steam shortcut, a desktop link): the launcher's "Preparing shaders" step first, in a small
     progress window (las/host.c). Without it a first start built every shader behind a black window at the title
     for a minute or more, which looked stuck. The launcher sets FUA3_LAUNCHER=1: it has just done this. */
  if(!getenv("FUA3_LAUNCHER") && !getenv("SWR_NO_LAUNCH_DEFAULTS")){
    extern void swr_las_prepare_before_play(const char*); char exe[1400]; snprintf(exe,sizeof exe,"%s%s.exe",g_exedir,g_exename);
    swr_las_prepare_before_play(exe); }
#endif
#endif
#ifdef _WIN32
  /* FUA3 uses about 9 GB of RAM while playing (6 GB of game memory, plus the renderer's copies, shaders and the
     game code). An 8 GB PC runs out and the game crashes with "invalid memory access", which says nothing useful:
     say so before the game starts. Asked once; "continue" is remembered (low_ram_ok=1). */
  { MEMORYSTATUSEX ms; memset(&ms,0,sizeof ms); ms.dwLength=sizeof ms;
    if(GlobalMemoryStatusEx(&ms)){
      double gb=ms.ullTotalPhys/1073741824.0;
      LOG("PC memory: %.1f GB installed, %.1f GB free\n",gb,ms.ullAvailPhys/1073741824.0);
      if(gb<11.5 && strcmp(ini_get("low_ram_ok","0"),"1")){
        char msg[700];
        snprintf(msg,sizeof msg,"This PC has %.0f GB of memory (RAM).\n\nFUA3 uses about 9 GB while playing, so 16 GB is "
                 "recommended. With %.0f GB the game will probably run out of memory and close.\n\nClosing other programs "
                 "(browsers especially) gives it the best chance.\n\nStart anyway?",gb,gb);
        if(MessageBoxA(NULL,msg,"FUA3 - not enough memory",MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON1)!=IDYES) exit(0);
        ini_set("low_ram_ok","1"); } } }
#endif
  pm_init(&g_hint_lock); pm_init(&g_flock);
  plat_install_crash_handler();
  g_t0=plat_ns();
  LOG("SwitchRecomp - %s\n",g_exename);
  if(load_code()) fatal("Could not load the game's recompiled code.");
  if(g_mod->abi!=1 && g_mod->abi!=2) fatal("The recompiled code is from another SwitchRecomp version.");
  g_title_id=g_mod->title_id;
  mem_init(); kernel_init(); build_dispatch();
  if(g_mod->init) g_mod->init(&g_rtapi);
  load_hints();
  if(loader_load()) fatal("Could not load the game executables from %sexefs/",g_datadir);
  mua3_costume_trace_init();
  { /* npdm SystemResourceSize; newer SDKs only init their VM allocator when > 0 */
    extern u64 g_sysres_size; char q[1200]; snprintf(q,sizeof q,"%sexefs/main.npdm",g_datadir); FILE* f=fopen(q,"rb");
    if(f){ u8 h[0x20]; if(fread(h,1,0x20,f)==0x20 && !memcmp(h,"META",4)){ u32 v; memcpy(&v,h+0x14,4); g_sysres_size=v; } fclose(f); }
    LOG("npdm: system resource %.1f MB\n",g_sysres_size/1048576.0); }
  services_init(); romfs_init();
#if defined(_WIN32)
  { extern void ach_init(void); ach_init(); }   /* RecompLauncher achievements (nothing outside RecompLauncher) */
#endif
  if(g_mod->abi>=2) mua3_costume_slots_init();
  gpu_init();
  video_init(game_title());
#ifdef SWR_LAS
  las_start_checked();
#endif
  { extern void plat_prof_start(int); if(g_opt_prof){ plat_prof_start(0); LOG("profile: active (profile.txt every 10 s)\n"); } }
  kernel_run_main(g_mod->mods[0].base+g_mod->mods[0].text_off,g_mod->main_stack?g_mod->main_stack:0x100000,(int)g_mod->main_prio,(int)g_mod->main_core);
  /* 60Hz frontend loop */
  u64 next=plat_ns(); int tick=0;
  while(!g_quit){
    video_poll(); hid_update(); vsync_tick_vt();
#if defined(SWR_LAS) && defined(_WIN32)
    /* the co-op screen: the game waits for it and stops presenting, so its last image is shown again (with the
       screen drawn over it, pc_menu.cpp coop_draw) whenever no new one came for a few ticks */
    { extern int coop_screen_is_open(void); extern unsigned long long renderer_present_count(void); extern void backend_represent(void);
      static unsigned long long seen; static int still;
      if(coop_screen_is_open()){ unsigned long long n=renderer_present_count(); if(n!=seen){ seen=n; still=0; } else if(++still>=3) backend_represent(); }
      else still=0; }
#endif
    if(tick%60==0) ini_poll();
    { extern void kernel_heal_mutexes(void); kernel_heal_mutexes(); }
    /* bail out of the slow clock if nothing was presented for 3s */
    { static int lf=-1, still; if(g_vt_on){ if(g_frames!=lf){ lf=g_frames; still=0; } else if(++still==180){ vt_set(0); WARN("smooth recording: the game stopped presenting images; back to the normal clock (recording continues)\n"); } } else { lf=-1; still=0; } }
    frontend_frame();
    if(++tick%300==0) save_hints();
    /* dump thread states to threads.txt every 15s, useful when something hangs */
    if(tick%900==0){ extern __thread FILE* g_log_redirect; extern void kernel_dump_threads(void); char p[1200]; snprintf(p,sizeof p,"%sthreads.txt",g_exedir);
      FILE* f=fopen(p,"w"); if(f){ fprintf(f,"second %d, frames %d\n",tick/60,g_frames); g_log_redirect=f; kernel_dump_threads(); g_log_redirect=NULL; fclose(f); } }
    /* auto diag only with diag=1, F5 always works */
    { extern int g_opt_diag; if(g_opt_diag && (tick==60*20 || tick==60*40)){ extern void gpu_gl_dump_rts(void); gpu_gl_dump_rts(); } }
    { static int last_frames=-1, still=0, dumps=0; if(g_frames!=last_frames){ last_frames=g_frames; still=0; }
      else if(++still==60*15 && dumps<4){ dumps++; still=0; extern void kernel_dump_threads(void);
        LOG("warning: %d s without a new image (frames=%d, GPU submits=%llu)\n",15,g_frames,(unsigned long long)g_gpu_submits); kernel_dump_threads(); } }
    next+=16666667ull; u64 now=plat_ns(); if(next>now) plat_sleep_ns((i64)(next-now)); else if(now-next>100000000ull) next=now;
  }
  save_hints(); { extern void gpu_gl_rec_finish(void); gpu_gl_rec_finish(); } LOG("Exit.\n"); fflush(NULL);
#if defined(_WIN32)
  TerminateProcess(GetCurrentProcess(),0);   /* don't join the guest threads */
#endif
  _exit(0);
}

#if !defined(_WIN32)
#include <dlfcn.h>
int dladdr_name(void* pc, char* out, int n){ Dl_info i; if(dladdr(pc,&i) && i.dli_sname){ snprintf(out,n,"%s+%lx",i.dli_sname,(unsigned long)((u8*)pc-(u8*)i.dli_saddr)); return 1; } return 0; }
#endif

/* pl:u shared fonts. We don't ship Nintendo's: use GAME_data/fonts/<Name>.bfttf|.ttf if there,
   else a system ttf (Arial, Segoe UI, DejaVu) wrapped in BFTTF. */
static const char* g_font_names[6]={"FontStandard","FontChineseSimplified","FontExtendedChineseSimplified","FontChineseTraditional","FontKorean","FontNintendoExtended"};
static u32 g_font_off[6], g_font_size[6]; static int g_fonts_ready;
static u8* read_file_all(const char* path, u64* size){
  FILE* f=fopen(path,"rb"); if(!f) return NULL; fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET);
  if(n<=0){ fclose(f); return NULL; } u8* d=malloc((size_t)n+4); memset(d+n,0,4); if(fread(d,1,(size_t)n,f)!=(size_t)n){ fclose(f); free(d); return NULL; } fclose(f); *size=(u64)n; return d; }
static u32 bswap32_(u32 v){ return (v>>24)|((v>>8)&0xFF00)|((v<<8)&0xFF0000)|(v<<24); }
static u8* font_fallback(u64* size){
  const char* cands[8]; int n=0; char w1[512], w2[512], w3[512];
#if defined(_WIN32)
  const char* wd=getenv("WINDIR"); if(!wd) wd="C:\\Windows";
  snprintf(w1,sizeof w1,"%s\\Fonts\\arial.ttf",wd); snprintf(w2,sizeof w2,"%s\\Fonts\\segoeui.ttf",wd); snprintf(w3,sizeof w3,"%s\\Fonts\\tahoma.ttf",wd);
  cands[n++]=w1; cands[n++]=w2; cands[n++]=w3;
#else
  (void)w1; (void)w2; (void)w3;
  cands[n++]="/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf"; cands[n++]="/usr/share/fonts/TTF/DejaVuSans.ttf"; cands[n++]="/usr/share/fonts/truetype/freefont/FreeSans.ttf";
#endif
  for(int i=0;i<n;i++){ u8* d=read_file_all(cands[i],size); if(d){ LOG("pl: system font -> %s\n",cands[i]); return d; } }
  return NULL; }
static void fonts_fill(u8* shm, u64 cap){
  if(g_fonts_ready) return; g_fonts_ready=1;
  const u32 RESULT=0x7f9a0218u, MAGIC=0x36f81a1eu; u32 key=bswap32_(RESULT^MAGIC);
  u64 off=0; u8* fb=NULL; u64 fbs=0; u32 fb_off=0, fb_size=0;
  for(int i=0;i<6;i++){
    char p[1200]; u64 sz=0; u8* d=NULL; int is_bfttf=0;
    snprintf(p,sizeof p,"%sfonts/%s.bfttf",g_datadir,g_font_names[i]); d=read_file_all(p,&sz); if(d) is_bfttf=1;
    if(!d){ snprintf(p,sizeof p,"%sfonts/%s.ttf",g_datadir,g_font_names[i]); d=read_file_all(p,&sz); }
    if(!d){ /* one fallback font for every slot */
      if(fb_size){ g_font_off[i]=fb_off; g_font_size[i]=fb_size; continue; }
      if(!fb) fb=font_fallback(&fbs); if(!fb){ WARN("pl: no TTF font found; system text will not be shown\n"); return; }
      d=fb; sz=fbs; }
    else LOG("pl: %s <- %s\n",g_font_names[i],p);
    u64 words=(sz+3)/4;
    if(off+8+words*4>cap){ WARN("pl: font %s does not fit\n",g_font_names[i]); if(d!=fb) free(d); continue; }
    u32 h0=bswap32_(MAGIC), h1=bswap32_((u32)(words*4))^key; memcpy(shm+off,&h0,4); memcpy(shm+off+4,&h1,4);
    if(is_bfttf){ /* bfttf -> decrypt, shmem holds plain ttf */
      u32 w0, w1; memcpy(&w0,d,4); memcpy(&w1,d+4,4); u32 k2=w0^RESULT; u32 tsz=bswap32_(w1^k2); if(tsz>sz-8) tsz=(u32)(sz-8);
      for(u64 k=0;k+8<sz;k+=4){ u32 w; memcpy(&w,d+8+k,4); w=bswap32_(w^k2); memcpy(shm+off+8+k,&w,4); }
      g_font_off[i]=(u32)off+8; g_font_size[i]=tsz; }
    else { memcpy(shm+off+8,d,sz); g_font_off[i]=(u32)off+8; g_font_size[i]=(u32)sz; }
    if(d==fb){ fb_off=g_font_off[i]; fb_size=g_font_size[i]; }
    off=(off+8+words*4+0xF)&~0xFull;
    if(d!=fb) free(d);
  }
  if(fb) free(fb);
}
static int pl_disp(SvcObj* o, IpcCtx* c){
  static KShmem* shm; extern KShmem* kshmem_new(u64,const char*); extern u8* kshmem_ptr(KShmem*);
  if(!shm){ shm=kshmem_new(0x1100000,"font"); kobj_ref(&shm->o); fonts_fill(kshmem_ptr(shm),0x1100000); }
  u32 id=in32(c,0); if(id>5) id=0;
  switch(c->cmd){
    case 0: return 0;                                                       /* RequestLoad */
    case 1: out32(c,1); return 0;                                           /* GetLoadState: loaded */
    case 2: out32(c,g_font_size[id]); return 0;                             /* GetSize */
    case 3: out32(c,g_font_off[id]); return 0;                              /* GetSharedMemoryAddressOffset */
    case 4: out_copy_h(c,h_new(&shm->o)); return 0;
    case 5: case 6: {                                                       /* GetSharedFontInOrderOfPriority */
      u64 a0,s0,a1,s1,a2,s2; buf_out(c,0,&a0,&s0); buf_out(c,1,&a1,&s1); buf_out(c,2,&a2,&s2);
      u32 n=6; for(u32 i=0;i<n;i++){ if(a0 && (i+1)*4<=s0) gw32(a0+i*4,i); if(a1 && (i+1)*4<=s1) gw32(a1+i*4,g_font_off[i]); if(a2 && (i+1)*4<=s2) gw32(a2+i*4,g_font_size[i]); }
      out8(c,1); c->out_size=4; out32(c,n); return 0; }
  }
  return stub_ok(o,c); }
static SvcObj* new_pl(void){ return svcobj_new("pl:u",pl_disp,0); }
void svc_pl_init(void){ svc_register("pl:u",new_pl); svc_register("pl:s",new_pl); }
