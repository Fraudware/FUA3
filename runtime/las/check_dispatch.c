#include "bridge.h"
#include <assert.h>
#include <stdio.h>
static void original(CPU* c,u64 entry){(void)entry;c->x[0]=3;}
GuestFn swr_interp_entry=original;
static void adapted(LasCpu* c){uint32_t* value=swr_las_guest_pointer(c,c->x[0]);c->x[0]=*value+7;}
int main(void){
 unsigned char memory[256]={0};uint32_t value=35;memcpy(memory+64,&value,4);GuestFn slots[2]={original,original};
 CPU c={0};c.mem=memory;c.disp=slots;c.code_lo=0x1000;c.code_hi=0x1008;c.x[31]=128;
 swr_las_set_memory(memory,sizeof memory);assert(swr_las_pointer(64)==memory+64);
 swr_las_register("nvnDispatchAdapterCheck",adapted);
 assert(swr_las_bind_guest(&c,0x1000,"nvnDispatchAdapterCheck"));
 c.x[0]=64;swr_lookup(&c,0x1000)(&c,0x1000);assert(c.x[0]==42 && c.x[31]==128);
 assert(!swr_las_bind_guest(&c,0x1001,"nvnDispatchAdapterCheck"));assert(!swr_las_bind_guest(&c,0x1004,"missing"));
 swr_las_unbind_all();swr_lookup(&c,0x1000)(&c,0x1000);assert(c.x[0]==3 && slots[1]==original);
 puts("PASS: guest indirect calls enter LAS adapter; invalid bindings rejected; original guest dispatch restored");return 0;
}
