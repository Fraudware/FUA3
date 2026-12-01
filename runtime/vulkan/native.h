/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt. */
#ifndef SWR_VK_NATIVE_H
#define SWR_VK_NATIVE_H
#include <stddef.h>
#include <stdint.h>
#define SWR_VK_UPLOAD_BYTES 65536u
typedef struct SwrVk SwrVk;
typedef struct SwrVkProgram SwrVkProgram;
typedef struct SwrVkBuffer SwrVkBuffer;
typedef struct { uint32_t set,binding; SwrVkBuffer* buffer; size_t offset,bytes; } SwrVkBufferBinding;
SwrVkBuffer* swr_vk_buffer_create(SwrVk*,size_t bytes);
void swr_vk_buffer_destroy(SwrVkBuffer*);
void* swr_vk_buffer_mapped(SwrVkBuffer*);
/* Single owner; wait for prior GPU use before changing mapped contents. */
int swr_vk_begin(SwrVk*,unsigned slot);
int swr_vk_submit(SwrVk*,unsigned slot);
int swr_vk_dispatch(SwrVk*,unsigned slot,SwrVkProgram*,const SwrVkBufferBinding*,unsigned count,uint32_t x,uint32_t y,uint32_t z);
/* kind:0 uniform buffer,1 storage buffer,2 combined sampler,3 storage image */
typedef struct { uint32_t set,binding,kind; } SwrVkResourceBinding;
SwrVkProgram* swr_vk_compute_program(SwrVk*,const uint32_t*,size_t,const SwrVkResourceBinding*,unsigned);
/* Caller must ensure all commands using the program have completed. */
void swr_vk_program_destroy(SwrVkProgram*);
SwrVk* swr_vk_create(void);
void swr_vk_destroy(SwrVk*);
int swr_vk_draw_check(SwrVk*,const uint32_t*,size_t,const uint32_t*,size_t);
int swr_vk_image_check(SwrVk*);
const char* swr_vk_device_name(const SwrVk*);
/* Single owning thread. Consume each slot with wait before submitting it again. */
int swr_vk_transfer(SwrVk*,unsigned slot,const void* input,size_t bytes);
int swr_vk_wait(SwrVk*,unsigned slot,void* output,size_t bytes);
#endif
