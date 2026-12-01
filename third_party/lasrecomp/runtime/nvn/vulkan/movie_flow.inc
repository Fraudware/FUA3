/* Image-only adaptation of Let's Go Recomp's flow_prepare/flow_image (MIT).
 * exec.c blob 4dde9a30610b715870c31a6e14040fc78d586425.
 * Copyright (c) 2026 raulzito12345rrs; portions Copyright (c) 2026 Peiikai.
 * See lasrecomp/LETsGO-FLOW-LICENSE.txt. This wrapper adds MUA3 movie cadence;
 * block matching, refinement, field dilation and warping use the upstream shaders.
 */
extern uint64_t renderer_exec_frame(void);
static uint64_t mf_source, mf_seen, mf_source_time;
static int mf_cut;
static TexBackend *mf_display, *mf_previous, *mf_current, *mf_generated;
static uint64_t mf_pairs, mf_outputs;
static bool mf_capture;
static int movie_flow_enabled(void) {
    static int on=-1;
    if(on<0) { const char *e=getenv("SWR_MOVIE_FLOW"); on=e && atoi(e)!=0; }
    return on;
}
/* Render-thread content hash of MUA3's copied, active movie-luma texture. */
void vk_movie_source(uint64_t hash, int cut) {
    static uint64_t last_hash;
    if(movie_flow_enabled() && hash!=last_hash) {
        last_hash=hash; mf_source++; mf_cut=cut; mf_source_time=SDL_GetTicksNS();
    }
}
/* Explicit buffer-to-texture copies refresh the movie after the initial upload. */
void vk_movie_luma(const uint8_t* pixels,uint32_t stride,uint32_t w,uint32_t h){
    extern int swr_movie_active(void);
    if(!movie_flow_enabled() || !w || !h || !swr_movie_active())return;
    static int old_hist[16]; static uint64_t last;
    int hist[16]={0},hd=0; uint64_t hash=0xcbf29ce484222325ull;
    for(uint64_t i=0;i<4096;i++){
        uint64_t p=i*(uint64_t)w*h/4096; uint8_t v=pixels[(p/w)*stride+p%w];
        hash=(hash^v)*0x100000001b3ull;hist[v>>4]++;
    }
    for(int i=0;i<16;i++){hd+=abs(hist[i]-old_hist[i]);old_hist[i]=hist[i];}
    uint64_t now=SDL_GetTicksNS();int cut=last && now-last<100000000ull && hd>2458;last=now;
    vk_movie_source(hash,cut);
    static int said;if(said++<4)LOG("movie flow: copied luma %ux%u stride %u source %llu\n",w,h,stride,(unsigned long long)mf_source);
}
TexBackend *vk_movie_display_texture(TexBackend *fallback) { return mf_display ? mf_display : fallback; }
/* Three source pictures give two pictures of lookahead (66.73ms at 29.97).
   Play originals and midpoints on a 59.94Hz timeline, independent of decode bursts. */
static struct {TexBackend* tex;int cut;} mf_queue[8];
static unsigned mf_head,mf_count,mf_write,mf_underflow,mf_overflow;
static TexBackend* mf_play;
static TexBackend* mf_last_display;
static uint64_t mf_next;
static bool mf_mid,mf_first;
static TexBackend *vk_movie_flow(VkCommandBuffer cb, TexBackend *b) {
    static FILE *trace; static bool opened;
    mf_display=NULL;
    if(!movie_flow_enabled())return b;
    uint64_t now=SDL_GetTicksNS(),started=now;
    if(!opened){opened=true;trace=fopen("movie_flow.csv","w");
      if(trace){setvbuf(trace,NULL,_IOFBF,65536);fprintf(trace,"frame,now_ns,source_seq,kind,pair,cpu_ns\n");}
      LOG("movie flow: image-only Let's Go flow, buffered 29.97->59.94Hz, nominal audio/video delay 66.73ms\n");}
    const char* kind="source";
    extern void vk_frame_suspend(void),vk_frame_resume(void);
    if(!mf_source_time || now-mf_source_time>200000000ull ||
       (mf_play && (mf_play->width!=b->width || mf_play->height!=b->height))){
      mf_play=NULL;mf_count=mf_head=0;mf_next=0;mf_seen=mf_source;return b;
    }
    vk_frame_suspend(); post_area_w=post_area_h=0;
    float copy_pc[8]={1.0f/b->width,1.0f/b->height};
    if(mf_seen!=mf_source){
      mf_seen=mf_source;
      if(mf_count>=7){mf_overflow++;mf_head=(mf_head+1)%8;mf_count--;}
      TexBackend* pic=post_image(16+(mf_write++%8),b->width,b->height);
      VkImageView input[1]={raw_view(b)};
      post_pass(cb,"movie_copy.frag",input,1,pic,copy_pc,false);
      unsigned q=(mf_head+mf_count)%8;mf_queue[q].tex=pic;mf_queue[q].cut=mf_cut;mf_count++;
    }
    if(!mf_play && mf_count>=3){
      mf_play=mf_queue[mf_head].tex;mf_head=(mf_head+1)%8;mf_count--;mf_mid=false;mf_first=true;mf_next=now;
    }
    if(mf_play){
      mf_display=mf_play;
      if(now>=mf_next){
        mf_next+=16683333ull;
        if(now-mf_next>100000000ull && now>mf_next)mf_next=now+16683333ull;
        if(mf_mid){
          if(mf_count){
            mf_previous=mf_play;mf_current=mf_queue[mf_head].tex;
            if(!mf_queue[mf_head].cut){
            uint32_t lw=b->width<640?b->width:640;
            uint32_t lh=(uint32_t)lround((double)b->height*lw/b->width); if(lh<8)lh=8;
            uint32_t gw=(lw+3)/4,gh=(lh+3)/4;
            VkFormat hf=VK_FORMAT_R16G16B16A16_SFLOAT;
            TexBackend *l=post_image_fmt(7,lw,lh,hf),*m=post_image_fmt(8,gw,gh,hf),*r=post_image_fmt(9,gw,gh,hf);
            TexBackend *pick=post_image_fmt(10,lw,lh,hf),*field=post_image_fmt(11,lw,lh,hf),*dilate=post_image_fmt(12,lw,lh,hf);
            TexBackend *warp=post_image(13,b->width,b->height),*sharp=post_image(14,b->width,b->height);
            VkImageView dummy=post_view(mf_current);
            TexBackend *mask=post_image(15,b->width,b->height);
            VkImageView mask_in[2]={post_view(mf_current),post_view(mf_previous)};
            /* (SwitchRecomp) the caption mask's reach: 4 texels per step at 1080p, 8 at 4K (+-32 x +-16 texels at 4K).
               SWR_MOVIE_CAPTION_NARROW=1: the old 3-texel mask. */
            static int narrow=-1; if(narrow<0)narrow=getenv("SWR_MOVIE_CAPTION_NARROW")!=NULL;
            float mask_pc[8]={1.0f/b->width,1.0f/b->height,(float)b->height/270.0f};
            post_pass(cb,narrow?"movie_mask_narrow.frag":"movie_mask.frag",mask_in,2,mask,narrow?copy_pc:mask_pc,false);
            VkImageView li[3]={post_view(mf_current),post_view(mf_previous),post_view(mask)};
            float pl[8]={1.0f/lw,1.0f/lh,1};
            post_pass(cb,"flow_luma.frag",li,3,l,pl,false);
            float pm[8]={1.0f/lw,1.0f/lh,8,4,0};
            VkImageView mi[3]={post_view(l),dummy,dummy};
            post_pass(cb,"flow_match.frag",mi,3,m,pm,false);
            VkImageView ri[3]={post_view(l),dummy,post_view(m)};
            post_pass(cb,"flow_refine.frag",ri,3,r,pm,false);
            /* With no engine vectors, stabilize the block estimates and use
               their dense field, rather than switching each pixel between flow and zero. */
            pick=post_image_fmt(10,gw,gh,hf);
            VkImageView pi[1]={post_view(r)};
            float pd[8]={1.0f/gw,1.0f/gh};
            post_pass(cb,"movie_dense.frag",pi,1,pick,pd,false);
            float pf[12]={0,0,0,1,0,1,0,1,0,0,(float)lw,(float)lh};
            VkImageView fi[4]={post_view(pick),dummy,dummy,post_view(mask)};
            post_pass(cb,"flow_field.frag",fi,4,field,pf,false);
            float zero[8]={0}; VkImageView di[1]={post_view(field)};
            post_pass(cb,"flow_dilate.frag",di,1,dilate,zero,false);
            /* No depth/previous-field test: MP4 pictures have neither. */
            float pw[12]={0.5f,0,1,0,1.0f/b->width,1.0f/b->height,0,0,0};
            VkImageView wi[6]={post_view(mf_previous),post_view(mf_current),post_view(field),post_view(dilate),dummy,post_view(mask)};
            post_pass(cb,"flow_warp.frag",wi,6,warp,pw,false);
            float ps[8]={0.2f}; VkImageView si[1]={post_view(warp)};
            post_pass(cb,"flow_sharp.frag",si,1,sharp,ps,false);
            mf_display=mf_generated=sharp; mf_pairs++; kind="midpoint";
                static long shot=-1;
                if(shot<0)shot=getenv("SWR_MOVIE_FLOW_SHOT")?atol(getenv("SWR_MOVIE_FLOW_SHOT")):0;
                if(shot>0 && mf_pairs==(uint64_t)shot)mf_capture=true;
            }else {mf_display=mf_play;kind="cut-hold";}
          }else {mf_underflow++;kind="buffer-wait";}
          mf_mid=false;
        }else{
          if(!mf_first && mf_count){mf_play=mf_queue[mf_head].tex;mf_head=(mf_head+1)%8;mf_count--;}
          mf_display=mf_play;mf_mid=true;mf_first=false;
        }
      }else {mf_display=mf_last_display?mf_last_display:mf_play;kind="pace-repeat";}
    }else {mf_display=mf_count?mf_queue[mf_head].tex:b;kind="buffer-fill";}
    vk_full_barrier(cb);vk_frame_resume();
    mf_last_display=mf_display;
    mf_outputs++;
    if(trace){fprintf(trace,"%llu,%llu,%llu,%s,%llu,%llu\n",(unsigned long long)renderer_exec_frame(),
      (unsigned long long)now,(unsigned long long)mf_source,kind,(unsigned long long)mf_pairs,
      (unsigned long long)(SDL_GetTicksNS()-started));if(mf_outputs%120==0)fflush(trace);}
    if(mf_outputs%120==0)LOG("movie flow: %llu midpoints, %llu presents, source %llu, queued %u underflows %u overflows %u\n",
      (unsigned long long)mf_pairs,(unsigned long long)mf_outputs,(unsigned long long)mf_source,mf_count,mf_underflow,mf_overflow);
    return mf_display?mf_display:b;
}
void vk_movie_capture(void) {
    if(!mf_capture || !mf_previous || !mf_current || !mf_generated)return;
    mf_capture=false; mkdir("captures",0755);
    renderer_save_texture_tex(mf_previous,"captures/movie_flow_previous.png");
    renderer_save_texture_tex(mf_generated,"captures/movie_flow_midpoint.png");
    renderer_save_texture_tex(mf_current,"captures/movie_flow_current.png");
    LOG("movie flow: saved previous/midpoint/current triplet, pair %llu\n",(unsigned long long)mf_pairs);
}
