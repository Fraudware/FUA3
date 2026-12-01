/* SwitchRecomp host services for the imported LAS renderer. Apache-2.0. */
#include "../../third_party/lasrecomp/runtime/platform.h"
#include "../../third_party/lasrecomp/runtime/kernel.h"
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
extern uint64_t plat_ns(void);
extern void plat_sleep_ns(int64_t);
extern int plat_ncpu(void);
extern uint8_t* g_mem;
extern uint64_t g_heap_size,g_heap_max;
uint64_t swr_las_heap_limit(void){return g_heap_max;}
uint64_t plat_now_ns(void){return plat_ns();}
int plat_cpu_count(void){return plat_ncpu();}
uint64_t kernel_heap_size(void){return g_heap_size;}
void plat_sleep_until_ns(uint64_t target){
 for(;;){uint64_t now=plat_ns();if(now>=target)return;uint64_t left=target-now;plat_sleep_ns((int64_t)(left>1000000?left-500000:left));}
}
void plat_commit(uint64_t address,uint64_t bytes){
 if(!bytes)return;
 if(!g_mem || address>=(1ull<<37) || bytes>(1ull<<37)-address)FATAL("LAS: invalid guest commit range\n");
 if(!VirtualAlloc(g_mem+address,(SIZE_T)bytes,MEM_COMMIT,PAGE_READWRITE))FATAL("LAS: guest commit failed (%lu)\n",GetLastError());
}
int plat_written_pages(uint64_t address,uint64_t bytes,uint64_t* pages,int max,uint64_t* page){
 if(!g_mem || !bytes || max<=0 || !pages || !page || address>=(1ull<<37) || bytes>(1ull<<37)-address)return -1;   /* mem.c reserves 2^37 */
 void** host=malloc((size_t)max*sizeof *host);if(!host)return -1;
 ULONG_PTR count=(ULONG_PTR)max;ULONG granularity=0;
 UINT result=GetWriteWatch(WRITE_WATCH_FLAG_RESET,g_mem+address,(SIZE_T)bytes,host,&count,&granularity);
 if(result){free(host);return -1;}
 for(ULONG_PTR i=0;i<count;i++)pages[i]=(uint64_t)((uint8_t*)host[i]-g_mem);
 *page=granularity;free(host);return (int)count;
}
void plat_thread_guest(int priority){SetThreadPriority(GetCurrentThread(),priority<32?THREAD_PRIORITY_ABOVE_NORMAL:THREAD_PRIORITY_NORMAL);}
void plat_terminate(void){ExitProcess(0);}
void rt_fatal_msg(const char* format,...){va_list ap;va_start(ap,format);vfprintf(stderr,format,ap);va_end(ap);}
void rt_fatal_trace(void){abort();}
