#include "bridge.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
static void unexpected_guest(CPU* c,u64 e){(void)c;(void)e;abort();}
GuestFn swr_interp_entry=unexpected_guest;
static void sample(LasCpu* a){(void)a;}
static uint64_t resolver(const char* name,LasHostFn fn){assert(!strcmp(name,"nvnAdapterCheck"));assert(fn==sample);return 0x12345678;}
int main(void){
 unsigned char memory[4096]={0};CPU c={0};c.mem=memory;c.x[31]=0x888;c.x[7]=0x123;c.n=1;c.cf=1;c.v[3].d[1]=0xaabbccdd;
 strcpy((char*)memory+512,"nvnAdapterCheck");swr_las_register("nvnAdapterCheck",sample);swr_las_set_resolver(resolver);
 LasHostFn boot=swr_las_find("nvnBootstrapLoader"),get=swr_las_find("nvnDeviceGetProcAddress");assert(boot && get);
 c.x[0]=512;swr_las_invoke(&c,boot);assert(c.x[0]==0x12345678);
 c.x[0]=0x900;c.x[1]=512;swr_las_invoke(&c,get);assert(c.x[0]==0x12345678);
 assert(c.x[31]==0x888 && c.x[7]==0x123 && c.n==1 && c.cf==1 && c.v[3].d[1]==0xaabbccdd);
 c.x[0]=0;swr_las_invoke(&c,boot);assert(c.x[0]==0);
 puts("PASS: imported LAS bootstrap and device resolver execute through SwitchRecomp CPU/memory adapter; registers, flags, vectors and stack preserved");return 0;
}
