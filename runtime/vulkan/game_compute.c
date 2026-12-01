/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt.
   Transitional bridge: native Vulkan buffer-only compute, existing graphics.
   This does not constitute a full native Vulkan graphics renderer. */
#include "../gpu.h"
#include "../shader.h"
#include "native.h"
typedef struct NativeCompute { u64 key; SwrVkProgram* program; SwrVkBuffer* buffers[24]; size_t sizes[24]; unsigned n; struct NativeCompute* next; } NativeCompute;
static SwrVk* device;static int init;static NativeCompute* programs;
int swr_vk_game_compute(u64 key,const ShaderInfo* si,const u8 cb[8][65536],const u32 cbn[8],u32 x,u32 y,u32 z){
 if(si->ntex || si->nimg || si->ngbuf>16 || (si->cbuf_mask&~255u))return 0;
 const char* dir=getenv("SWR_NATIVE_SHADER_DIR");if(!dir || !*dir)return 0;
 if(!init){init=1;device=swr_vk_create();if(device)LOG("native Vulkan compute: %s (graphics remain on existing renderer)\n",swr_vk_device_name(device));}
 if(!device)return 0;
 NativeCompute* p=programs;while(p && p->key!=key)p=p->next;
 if(!p){
  p=calloc(1,sizeof *p);if(!p)return 0;p->key=key;p->next=programs;programs=p;
  char path[2048];snprintf(path,sizeof path,"%s/shader_%016llx_cs.spv",dir,(unsigned long long)key);
  FILE* f=fopen(path,"rb");if(!f)return 0;fseek(f,0,SEEK_END);long bytes=ftell(f);rewind(f);
  if(bytes<20 || bytes>(4<<20) || bytes%4){fclose(f);return 0;}
  u32* words=malloc(bytes);if(!words){fclose(f);return 0;}size_t got=fread(words,1,bytes,f);fclose(f);
  if(got!=(size_t)bytes){free(words);return 0;}
  SwrVkResourceBinding bindings[24];unsigned n=0;
  for(int i=0;i<8;i++)if(si->cbuf_mask&(1u<<i))bindings[n++]=(SwrVkResourceBinding){2,(u32)i,0};
  for(int i=0;i<si->ngbuf;i++)bindings[n++]=(SwrVkResourceBinding){2,(u32)(32+i),1};
  p->program=swr_vk_compute_program(device,words,bytes,bindings,n);free(words);p->n=n;
 }
 if(!p->program)return 0;
 u64 addr[16]={0};u32 sizes[16]={0};
 for(int i=0;i<si->ngbuf;i++){
  u32 off=si->gbuf_cbuf_off[i],v[3]={0};
  if(off+12<=cbn[0])memcpy(v,cb[0]+off,12);
  addr[i]=((u64)v[1]<<32)|v[0];sizes[i]=v[2]?v[2]:16;if(sizes[i]>(16u<<20))sizes[i]=16u<<20;sizes[i]=(sizes[i]+3)&~3u;
 }
 SwrVkBufferBinding binds[24];unsigned n=0;
 /* No pending native submissions survive this call. Reuse buffers and pipelines. */
 for(int i=0;i<8;i++)if(si->cbuf_mask&(1u<<i)){
  if(!p->buffers[n]){p->buffers[n]=swr_vk_buffer_create(device,65536);p->sizes[n]=65536;}if(!p->buffers[n])return 0;
  void* out=swr_vk_buffer_mapped(p->buffers[n]);memset(out,0,65536);memcpy(out,cb[i],cbn[i]>65536?65536:cbn[i]);
  binds[n]=(SwrVkBufferBinding){2,(u32)i,p->buffers[n],0,65536};n++;
 }
 for(int i=0;i<si->ngbuf;i++){
  if(p->sizes[n]<sizes[i]){swr_vk_buffer_destroy(p->buffers[n]);p->buffers[n]=NULL;p->sizes[n]=0;}
  if(!p->buffers[n]){p->buffers[n]=swr_vk_buffer_create(device,sizes[i]);p->sizes[n]=sizes[i];}if(!p->buffers[n])return 0;
  void* out=swr_vk_buffer_mapped(p->buffers[n]);if(addr[i])gmem_read(addr[i],out,sizes[i]);else memset(out,0,sizes[i]);
  binds[n]=(SwrVkBufferBinding){2,(u32)(32+i),p->buffers[n],0,sizes[i]};n++;
 }
 if(!swr_vk_begin(device,0) || !swr_vk_dispatch(device,0,p->program,binds,n,x,y,z) || !swr_vk_submit(device,0) || !swr_vk_wait(device,0,NULL,0))
  fatal("Native Vulkan compute failed; stopping before using incomplete GPU results.");
 unsigned base=n-si->ngbuf;
 for(int i=0;i<si->ngbuf;i++)if((si->gbuf_wmask&(1u<<i)) && addr[i])gmem_write(addr[i],swr_vk_buffer_mapped(p->buffers[base+i]),sizes[i]);
 static u64 runs;if(++runs<=10 || runs%1000==0)LOG("native Vulkan game compute: shader=%016llx dispatches=%llu\n",(unsigned long long)key,(unsigned long long)runs);
 return 1;
}
