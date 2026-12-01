/* Test-only: unexpected renderer calls abort; no production stubs. */
#include <stdlib.h>
#include <stdint.h>
void backend_execute(void){abort();}
void backend_init(void){abort();}
void backend_present(void){abort();}
void backend_texture_destroyed(void){abort();}
void backend_texture_view_format(void){abort();}
void renderer_fence_seq(void){abort();}
void renderer_flush(void){abort();}
void renderer_present_count(void){abort();}
void renderer_sync(void){abort();}
void renderer_wait_seq(void){abort();}
void rq_current_item(void){abort();}
void rq_destroy_texture(void){abort();}
void rq_drain(void){abort();}
void rq_fence_info(void){abort();}
void rq_fence_seq(void){abort();}
void rq_fence_times(void){abort();}
void rq_flush(void){abort();}
void rq_hang_watch_start(void){abort();}
void rq_on(void){abort();}
void rq_submit(void){abort();}
void rq_wait_item(void){abort();}
void rq_watch(void){abort();}
const char* g_romfs_dir="";uint64_t rq_trace_t0;
uint64_t plat_now_ns(void){return 0;}
void shader_prep_boot(void){abort();}
uint64_t check_write_address,check_write_bytes;
void backend_pool_written(uint64_t a,uint64_t n){check_write_address=a;check_write_bytes=n;}

void rt_fatal_msg(const char* format,...){(void)format;abort();}
void rt_fatal_trace(void){abort();}
