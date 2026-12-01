/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt.
   ABI adapter for the imported MIT-licensed LAS NVN implementation. */
#ifndef SWR_LAS_BRIDGE_H
#define SWR_LAS_BRIDGE_H
#include "../cpu.h"
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
typedef struct __attribute__((aligned(16))) LasCpu {
 uint64_t x[32],sp,pc,nzcv,tpidr,tpidrro,excl_addr,excl_val;
 void* thread;uint64_t fpcr,fpsr;uint8_t pad[512-336];
 __uint128_t v[32];
 /* Adapter-owned extension; upstream fields retain their original offsets. */
 uint8_t* guest_memory;
} LasCpu;
#ifndef __cplusplus   /* (C++ includers: the ImGui glue; the checks run in the C files) */
_Static_assert(offsetof(LasCpu,v)==512,"LAS vector ABI");
_Static_assert(offsetof(LasCpu,sp)==256,"LAS stack ABI");
#endif
typedef void (*LasHostFn)(LasCpu*);
typedef uint64_t (*LasGuestResolver)(const char*,LasHostFn);
void swr_las_set_resolver(LasGuestResolver);
uint64_t swr_las_guest_function(const char*,LasHostFn);
void swr_las_set_memory(uint8_t*,uint64_t bytes);
void* swr_las_pointer(uint64_t);
void swr_las_guest_call(LasCpu*,uint64_t);
void swr_las_reset_register(void(*)(void));
void swr_las_reset(void);
void swr_las_register(const char*,LasHostFn);
LasHostFn swr_las_find(const char*);
void swr_las_invoke(CPU*,LasHostFn);
int swr_las_bind_guest(CPU*,uint64_t address,const char* name);
void swr_las_unbind_all(void);
static inline void* swr_las_guest_pointer(LasCpu* c,uint64_t address){return address?c->guest_memory+address:NULL;}
#endif
