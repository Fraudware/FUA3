/* CPU-only verification of imported LAS command recording with nonidentity memory. */
#include "../../third_party/lasrecomp/runtime/nvn/nvn.h"
#include <assert.h>
#include <stdio.h>
static void unexpected(CPU* c,u64 e){(void)c;(void)e;abort();}
GuestFn swr_interp_entry=unexpected;
void backend_texture_view_format(NvnTexture* t,uint32_t f){(void)t;(void)f;abort();}
static void call(CPU* c,const char* name){LasHostFn f=swr_las_find(name);assert(f);swr_las_invoke(c,f);}
int main(void){
 unsigned char memory[8192]={0};CPU c={0};c.mem=memory;c.x[31]=8000;
 NvnPool pool={.storage=2048,.size=4096};uint64_t hp=(uint64_t)(uintptr_t)&pool;memcpy(memory+512,&hp,8);
 c.x[0]=256;call(&c,"nvnCommandBufferInitialize");assert(c.x[0]==1);
 c.x[0]=256;c.x[1]=512;c.x[2]=0;c.x[3]=4096;call(&c,"nvnCommandBufferAddCommandMemory");
 c.x[0]=256;call(&c,"nvnCommandBufferBeginRecording");
 c.x[0]=256;c.x[1]=17;c.x[2]=3;c.x[3]=2;call(&c,"nvnCommandBufferDispatchCompute");
 c.x[0]=256;c.x[1]=4;c.x[2]=9;c.x[3]=6;call(&c,"nvnCommandBufferDrawArrays");
 c.x[0]=256;call(&c,"nvnCommandBufferEndRecording");assert(c.x[0]==2048);
 CmdRec* r=(CmdRec*)(memory+2048);assert(r->op==CMD_BARRIER);r=(CmdRec*)((unsigned char*)r+r->size);
 assert(r->op==CMD_DISPATCH && r->x[0]==17 && r->x[1]==3 && r->x[2]==2);r=(CmdRec*)((unsigned char*)r+r->size);
 assert(r->op==CMD_DRAW_ARRAYS && r->x[0]==4 && r->x[1]==9 && r->x[2]==6);r=(CmdRec*)((unsigned char*)r+r->size);assert(r->op==CMD_END);
 c.x[0]=256;call(&c,"nvnCommandBufferFinalize");assert(c.x[31]==8000);
 puts("PASS: imported LAS records barrier, compute, draw and end commands in translated guest memory; object lifecycle and guest stack preserved");return 0;
}
