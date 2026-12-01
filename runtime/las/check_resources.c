#include "../../third_party/lasrecomp/runtime/nvn/nvn.h"
#include <assert.h>
#include <stdio.h>
static void unexpected(CPU* c,u64 e){(void)c;(void)e;abort();}
GuestFn swr_interp_entry=unexpected;
extern uint64_t check_write_address,check_write_bytes;
static void call(CPU* c,const char* n){LasHostFn f=swr_las_find(n);assert(f);swr_las_invoke(c,f);}
int main(void){
 unsigned char memory[16384]={0};CPU c={0};c.mem=memory;c.x[31]=16000;
 c.x[0]=128;call(&c,"nvnMemoryPoolBuilderSetDefaults");
 c.x[0]=128;c.x[1]=4096;c.x[2]=8192;call(&c,"nvnMemoryPoolBuilderSetStorage");
 c.x[0]=256;c.x[1]=128;call(&c,"nvnMemoryPoolInitialize");assert(c.x[0]==1);
 c.x[0]=256;call(&c,"nvnMemoryPoolMap");assert(c.x[0]==4096);
 c.x[0]=512;call(&c,"nvnBufferBuilderSetDefaults");
 c.x[0]=512;c.x[1]=256;c.x[2]=64;c.x[3]=1024;call(&c,"nvnBufferBuilderSetStorage");
 c.x[0]=768;c.x[1]=512;call(&c,"nvnBufferInitialize");assert(c.x[0]==1);
 c.x[0]=768;call(&c,"nvnBufferGetAddress");assert(c.x[0]==4160);
 c.x[0]=768;call(&c,"nvnBufferGetSize");assert(c.x[0]==1024);
 c.x[0]=768;c.x[1]=16;c.x[2]=32;call(&c,"nvnBufferFlushMappedRange");assert(check_write_address==4176 && check_write_bytes==32);
 c.x[0]=256;call(&c,"nvnMemoryPoolFinalize");assert(c.x[31]==16000);
 puts("PASS: imported LAS memory pools and buffers preserve guest addresses, offsets, sizes, write notifications and stack");return 0;
}
