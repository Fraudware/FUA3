/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt. */
#include "bridge.h"
#include <string.h>
static struct { const char* name;LasHostFn fn; } entries[1024];static unsigned count;
void swr_las_register(const char* name,LasHostFn fn){
 if(!name || !fn)return;
 for(unsigned i=0;i<count;i++)if(!strcmp(name,entries[i].name)){entries[i].fn=fn;return;}
 if(count<1024){entries[count].name=name;entries[count++].fn=fn;}
}
LasHostFn swr_las_find(const char* name){if(name)for(unsigned i=0;i<count;i++)if(!strcmp(name,entries[i].name))return entries[i].fn;return NULL;}
static __thread CPU* active_cpu;
static __thread LasCpu* active_las;
static uint8_t* renderer_memory;static uint64_t renderer_memory_size;
void swr_las_set_memory(uint8_t* base,uint64_t bytes){
 if(!base || !bytes || bytes>(1ull<<39))abort();
 renderer_memory_size=bytes;__atomic_store_n(&renderer_memory,base,__ATOMIC_RELEASE);
}
/* SwitchRecomp: the game's GPU thread makes ~hundreds of thousands of these calls a second (every NVN command); copying
   all 32 vector registers both ways and zeroing the whole 1.4 KB struct first was ~5% of that thread in fights. The
   host functions take and return floats in v0-v7 only (AAPCS64: v8-v15 are callee-saved, v16-v31 scratch), so only
   v0-v7 travel; v8-v31 of `a` are never read. swr_las_guest_call copies the same eight. */
#define LAS_NV 8
void swr_las_invoke(CPU* c,LasHostFn fn){
 LasCpu a;memcpy(a.x,c->x,sizeof a.x);a.sp=c->x[31];a.pc=c->pc;a.nzcv=get_nzcv(c);a.thread=NULL;
 a.tpidr=c->tpidr;a.tpidrro=c->tpidrro;a.fpcr=c->fpcr;a.fpsr=c->fpsr;
 a.excl_addr=c->excl_addr;a.excl_val=c->excl_val;memcpy(a.v,c->v,LAS_NV*sizeof a.v[0]);a.guest_memory=c->mem;
 CPU* previous_cpu=active_cpu;LasCpu* previous_las=active_las;active_cpu=c;active_las=&a;
 fn(&a);
 active_cpu=previous_cpu;active_las=previous_las;
 memcpy(c->x,a.x,sizeof a.x);c->x[31]=a.sp;c->pc=a.pc;set_nzcv(c,(u32)(a.nzcv>>28));
 c->tpidr=a.tpidr;c->tpidrro=a.tpidrro;c->fpcr=(u32)a.fpcr;c->fpsr=(u32)a.fpsr;
 c->excl_addr=a.excl_addr;c->excl_val=a.excl_val;memcpy(c->v,a.v,LAS_NV*sizeof a.v[0]);
 c->pc=c->x[30];   /* what a recompiled RET does: callers compare c->pc with their return address */
}

static LasGuestResolver resolve;
void swr_las_set_resolver(LasGuestResolver fn){resolve=fn;}
uint64_t swr_las_guest_function(const char* name,LasHostFn fn){
 if(!fn && name)fprintf(stderr,"[las] no implementation for %s\n",name);
 return resolve && fn?resolve(name,fn):0;
}

void* swr_las_pointer(uint64_t address){
 if(!address)return NULL;
 if(active_las){if(address>MP_MASK)abort();   /* the real reservation (mem.c), not 2^39 */return active_las->guest_memory+address;}
 uint8_t* base=__atomic_load_n(&renderer_memory,__ATOMIC_ACQUIRE);
 if(!base || address>=renderer_memory_size)abort();
 return base+address;
}
void swr_las_guest_call(LasCpu* a,uint64_t target){
 CPU* c=active_cpu;if(!c || !target)abort();
 memcpy(c->x,a->x,sizeof a->x);c->x[31]=a->sp;memcpy(c->v,a->v,LAS_NV*sizeof a->v[0]);set_nzcv(c,(u32)(a->nzcv>>28));
 c->fpcr=(u32)a->fpcr;c->fpsr=(u32)a->fpsr;
 swr_lookup(c,target)(c,target);
 memcpy(a->x,c->x,sizeof a->x);a->sp=c->x[31];memcpy(a->v,c->v,LAS_NV*sizeof a->v[0]);a->nzcv=get_nzcv(c);a->fpcr=c->fpcr;a->fpsr=c->fpsr;
}
static void(*resetters[64])(void);static unsigned reset_count;
void swr_las_reset_register(void(*fn)(void)){if(reset_count>=64)abort();resetters[reset_count++]=fn;}
void swr_las_reset(void){for(unsigned i=0;i<reset_count;i++)resetters[i]();}

/* Install only once a complete backend is ready. No automatic game activation. */
static struct {uint64_t address;GuestFn* slot;GuestFn original;LasHostFn host;} bindings[1024];
static unsigned binding_count;
/* (the bound address -> its host function, open addressing; was a scan of every binding on each NVN call) */
#define BHASH 4096
static struct {uint64_t address;LasHostFn host;} bhash[BHASH];
static unsigned bslot(uint64_t a){return (unsigned)((a>>2)*0x9E3779B1u)&(BHASH-1);}
static void bhash_put(uint64_t a,LasHostFn h){unsigned s=bslot(a);while(bhash[s].address&&bhash[s].address!=a)s=(s+1)&(BHASH-1);bhash[s].address=a;bhash[s].host=h;}
static void las_dispatch(CPU* c,uint64_t entry){
 for(unsigned s=bslot(entry);bhash[s].address;s=(s+1)&(BHASH-1))if(bhash[s].address==entry){swr_las_invoke(c,bhash[s].host);return;}
 for(unsigned i=0;i<binding_count;i++)if(bindings[i].address==entry){swr_las_invoke(c,bindings[i].host);return;}
 abort();
}
int swr_las_bind_guest(CPU* c,uint64_t address,const char* name){
 if(!c || !c->disp || address<c->code_lo || address>=c->code_hi || (address&3))return 0;
 LasHostFn host=swr_las_find(name);if(!host)return 0;
 GuestFn* slot=&c->disp[(address-c->code_lo)/4];if(!*slot)return 0;
 for(unsigned i=0;i<binding_count;i++)if(bindings[i].address==address)return bindings[i].host==host && bindings[i].slot==slot;
 if(binding_count>=1024)return 0;
 unsigned i=binding_count++;bindings[i].address=address;bindings[i].slot=slot;bindings[i].original=*slot;bindings[i].host=host;
 bhash_put(address,host);*slot=las_dispatch;return 1;
}
void swr_las_unbind_all(void){
 while(binding_count){unsigned i=--binding_count;if(*bindings[i].slot==las_dispatch)*bindings[i].slot=bindings[i].original;}
 memset(bhash,0,sizeof bhash);
}
