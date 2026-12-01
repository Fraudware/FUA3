/* SwitchRecomp compatibility declarations. Apache-2.0; see LICENSE.txt.
   Upstream NVN source remains MIT-licensed; see ../LICENSE. */
#pragma once
#include "../../../runtime/las/bridge.h"
typedef LasCpu Cpu;
typedef LasHostFn HostFn;
#define HLE_FUNC(sym,fn) \
 static void fn(Cpu*); \
 static void __attribute__((constructor)) register_##fn(void){swr_las_register(sym,fn);} \
 static void fn(Cpu* c)
#define hle_lookup_impl swr_las_find
#define hle_register swr_las_guest_function

#define LOG(...) fprintf(stderr,__VA_ARGS__)
#define FATAL(...) do { fprintf(stderr,__VA_ARGS__); abort(); } while(0)
#define guest_call swr_las_guest_call
#define RT_ON_RESET(fn) \
 static void fn(void); \
 static void __attribute__((constructor)) register_reset_##fn(void){swr_las_reset_register(fn);} \
 static void fn(void)

#ifdef _WIN32
#include "platform.h"
#endif
