/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt.
   Direct Vulkan foundation. Does not call GLES, ANGLE or link their libraries.
   This module is not yet connected to Maxwell draws or game presentation. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "native.h"
#define INSTANCE_FUNCS(X) \
 X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties) \
 X(GetPhysicalDeviceFeatures) X(GetPhysicalDeviceQueueFamilyProperties) X(GetPhysicalDeviceMemoryProperties) X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE_FUNCS(X) \
 X(DestroyDevice) X(GetDeviceQueue) X(DeviceWaitIdle) X(CreateCommandPool) X(DestroyCommandPool) \
 X(AllocateCommandBuffers) X(ResetCommandPool) X(BeginCommandBuffer) X(EndCommandBuffer) \
 X(CreateFence) X(DestroyFence) X(WaitForFences) X(ResetFences) X(QueueSubmit) \
 X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) \
 X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(CmdCopyBuffer) X(CmdPipelineBarrier) \
 X(CreateDescriptorPool) X(DestroyDescriptorPool) X(ResetDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CmdBindDescriptorSets) X(CmdDispatch) \
 X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateComputePipelines) \
 X(CreateShaderModule) X(DestroyShaderModule) X(CreateImageView) X(DestroyImageView) \
 X(CreateRenderPass) X(DestroyRenderPass) X(CreateFramebuffer) X(DestroyFramebuffer) \
 X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateGraphicsPipelines) X(DestroyPipeline) \
 X(CmdBeginRenderPass) X(CmdEndRenderPass) X(CmdBindPipeline) X(CmdDraw) \
 X(CreateImage) X(DestroyImage) X(GetImageMemoryRequirements) X(BindImageMemory) X(CmdClearColorImage) X(CmdCopyImageToBuffer)
#define DECL(n) PFN_vk##n n;
typedef struct { VkBuffer handle; VkDeviceMemory memory; void* mapped; } Buffer;
typedef struct { VkCommandPool pool; VkCommandBuffer command; VkFence fence; VkDescriptorPool descriptors; Buffer upload, readback; int pending, recording; } Frame;
struct SwrVk { HMODULE loader; PFN_vkGetInstanceProcAddr get;
 INSTANCE_FUNCS(DECL)
 DEVICE_FUNCS(DECL)
 VkInstance instance; VkPhysicalDevice physical; VkDevice device; VkQueue queue;
 VkPhysicalDeviceMemoryProperties memory; uint32_t family; Frame frames[2]; char name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
};
#undef DECL
#define CHECK(x) do { VkResult result_=(x); if(result_!=VK_SUCCESS){fprintf(stderr,"native Vulkan: %s failed (%d)\n",#x,result_);goto fail;} }while(0)
static void buffer_free(SwrVk* v, Buffer* b){
 if(b->mapped)v->UnmapMemory(v->device,b->memory);
 if(b->handle)v->DestroyBuffer(v->device,b->handle,NULL);
 if(b->memory)v->FreeMemory(v->device,b->memory,NULL);
 memset(b,0,sizeof *b);
}
static int buffer_make(SwrVk* v, Buffer* b, VkBufferUsageFlags usage, size_t bytes){
 VkBufferCreateInfo ci={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=bytes,.usage=usage,.sharingMode=VK_SHARING_MODE_EXCLUSIVE};
 CHECK(v->CreateBuffer(v->device,&ci,NULL,&b->handle));
 VkMemoryRequirements req;v->GetBufferMemoryRequirements(v->device,b->handle,&req);
 uint32_t type=UINT32_MAX;
 for(uint32_t i=0;i<v->memory.memoryTypeCount;i++)if((req.memoryTypeBits&(1u<<i)) &&
   (v->memory.memoryTypes[i].propertyFlags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))==
   (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){type=i;break;}
 if(type==UINT32_MAX){fprintf(stderr,"native Vulkan: no coherent host-visible buffer memory\n");goto fail;}
 VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=type};
 CHECK(v->AllocateMemory(v->device,&ai,NULL,&b->memory));CHECK(v->BindBufferMemory(v->device,b->handle,b->memory,0));
 CHECK(v->MapMemory(v->device,b->memory,0,VK_WHOLE_SIZE,0,&b->mapped));return 1;
fail:return 0;
}
void swr_vk_destroy(SwrVk* v){
 if(!v)return;
 if(v->device && v->DeviceWaitIdle)v->DeviceWaitIdle(v->device);
 if(v->device){for(int i=0;i<2;i++){Frame* f=&v->frames[i];buffer_free(v,&f->upload);buffer_free(v,&f->readback);
  if(f->descriptors)v->DestroyDescriptorPool(v->device,f->descriptors,NULL);
  if(f->fence)v->DestroyFence(v->device,f->fence,NULL);if(f->pool)v->DestroyCommandPool(v->device,f->pool,NULL);}
  if(v->DestroyDevice)v->DestroyDevice(v->device,NULL);}
 if(v->instance && v->DestroyInstance)v->DestroyInstance(v->instance,NULL);
 if(v->loader)FreeLibrary(v->loader);free(v);
}
SwrVk* swr_vk_create(void){
 SwrVk* v=calloc(1,sizeof *v);if(!v)return NULL;
 v->loader=LoadLibraryA("vulkan-1.dll");if(!v->loader)goto fail;
 FARPROC entry=GetProcAddress(v->loader,"vkGetInstanceProcAddr"); _Static_assert(sizeof entry==sizeof v->get,"function pointer size"); memcpy(&v->get,&entry,sizeof entry); if(!v->get)goto fail;
 PFN_vkCreateInstance create=(PFN_vkCreateInstance)v->get(NULL,"vkCreateInstance");if(!create)goto fail;
 VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="SwitchRecomp native Vulkan",.apiVersion=VK_API_VERSION_1_1};
 VkInstanceCreateInfo ci={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};CHECK(create(&ci,NULL,&v->instance));
#define LOAD_I(n) v->n=(PFN_vk##n)v->get(v->instance,"vk" #n);if(!v->n)goto fail;
 INSTANCE_FUNCS(LOAD_I)
#undef LOAD_I
 uint32_t count=0;CHECK(v->EnumeratePhysicalDevices(v->instance,&count,NULL));if(!count)goto fail;
 VkPhysicalDevice* devices=calloc(count,sizeof *devices);if(!devices)goto fail;
 VkResult enum_result=v->EnumeratePhysicalDevices(v->instance,&count,devices);if(enum_result!=VK_SUCCESS){free(devices);goto fail;}
 int best=-1;
 for(uint32_t d=0;d<count;d++){
  VkPhysicalDeviceProperties props;v->GetPhysicalDeviceProperties(devices[d],&props);
  uint32_t n=0;v->GetPhysicalDeviceQueueFamilyProperties(devices[d],&n,NULL);
  VkQueueFamilyProperties* qs=calloc(n,sizeof *qs);if(!qs)continue;v->GetPhysicalDeviceQueueFamilyProperties(devices[d],&n,qs);
  for(uint32_t j=0;j<n;j++)if(qs[j].queueCount && (qs[j].queueFlags&(VK_QUEUE_GRAPHICS_BIT|VK_QUEUE_COMPUTE_BIT))==(VK_QUEUE_GRAPHICS_BIT|VK_QUEUE_COMPUTE_BIT)){
   int score=props.deviceType==VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU?2:1;
   if(score>best){best=score;v->physical=devices[d];v->family=j;memcpy(v->name,props.deviceName,sizeof v->name);}break;}
  free(qs);
 }
 free(devices);if(best<0)goto fail;
 float priority=1;VkDeviceQueueCreateInfo qi={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=v->family,.queueCount=1,.pQueuePriorities=&priority};
 VkPhysicalDeviceFeatures features;v->GetPhysicalDeviceFeatures(v->physical,&features);
 VkDeviceCreateInfo di={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&qi,.pEnabledFeatures=&features};CHECK(v->CreateDevice(v->physical,&di,NULL,&v->device));
#define LOAD_D(n) v->n=(PFN_vk##n)v->GetDeviceProcAddr(v->device,"vk" #n);if(!v->n)goto fail;
 DEVICE_FUNCS(LOAD_D)
#undef LOAD_D
 v->GetDeviceQueue(v->device,v->family,0,&v->queue);v->GetPhysicalDeviceMemoryProperties(v->physical,&v->memory);
 for(int i=0;i<2;i++){
  Frame* f=&v->frames[i];VkCommandPoolCreateInfo pi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=v->family};CHECK(v->CreateCommandPool(v->device,&pi,NULL,&f->pool));
  VkCommandBufferAllocateInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=f->pool,.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};CHECK(v->AllocateCommandBuffers(v->device,&bi,&f->command));
  VkFenceCreateInfo fi={.sType=VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,.flags=VK_FENCE_CREATE_SIGNALED_BIT};CHECK(v->CreateFence(v->device,&fi,NULL,&f->fence));
  VkDescriptorPoolSize sizes[]={{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,8192},{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,8192},{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,8192},{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,2048}};
  VkDescriptorPoolCreateInfo dpi={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,.maxSets=4096,.poolSizeCount=4,.pPoolSizes=sizes};CHECK(v->CreateDescriptorPool(v->device,&dpi,NULL,&f->descriptors));
  if(!buffer_make(v,&f->upload,VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,SWR_VK_UPLOAD_BYTES) || !buffer_make(v,&f->readback,VK_BUFFER_USAGE_TRANSFER_DST_BIT,SWR_VK_UPLOAD_BYTES))goto fail;
 }
 return v;
fail:swr_vk_destroy(v);return NULL;
}
const char* swr_vk_device_name(const SwrVk* v){return v->name;}
int swr_vk_wait(SwrVk* v,unsigned slot,void* output,size_t bytes){
 if(slot>=2 || bytes>SWR_VK_UPLOAD_BYTES)return 0;Frame* f=&v->frames[slot];
 if(v->WaitForFences(v->device,1,&f->fence,VK_TRUE,5000000000ull)!=VK_SUCCESS)return 0;
 if(output && bytes)memcpy(output,f->readback.mapped,bytes);f->pending=0;return 1;
}
int swr_vk_transfer(SwrVk* v,unsigned slot,const void* input,size_t bytes){
 if(slot>=2 || !input || !bytes || bytes>SWR_VK_UPLOAD_BYTES || bytes%4)return 0;
 Frame* f=&v->frames[slot];if(f->pending || !swr_vk_wait(v,slot,NULL,0))return 0;
 CHECK(v->ResetCommandPool(v->device,f->pool,0));memcpy(f->upload.mapped,input,bytes);
 VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};CHECK(v->BeginCommandBuffer(f->command,&bi));
 VkMemoryBarrier before={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_HOST_WRITE_BIT,.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,1,&before,0,NULL,0,NULL);
 VkBufferCopy region={.size=bytes};v->CmdCopyBuffer(f->command,f->upload.handle,f->readback.handle,1,&region);
 VkMemoryBarrier after={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&after,0,NULL,0,NULL);
 CHECK(v->EndCommandBuffer(f->command));CHECK(v->ResetFences(v->device,1,&f->fence));
 VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&f->command};CHECK(v->QueueSubmit(v->queue,1,&si,f->fence));f->pending=1;return 1;
fail:return 0;
}
/* Native image allocation and layout transitions, verified without the game. */
int swr_vk_image_check(SwrVk* v){
 VkImage image=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;int success=0;
 Frame* f=&v->frames[0];if(!swr_vk_wait(v,0,NULL,0))return 0;
 VkImageCreateInfo ci={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,
  .format=VK_FORMAT_R8G8B8A8_UNORM,.extent={64,64,1},.mipLevels=1,.arrayLayers=1,.samples=VK_SAMPLE_COUNT_1_BIT,
  .tiling=VK_IMAGE_TILING_OPTIMAL,.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
  .sharingMode=VK_SHARING_MODE_EXCLUSIVE,.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED};
 CHECK(v->CreateImage(v->device,&ci,NULL,&image));
 VkMemoryRequirements req;v->GetImageMemoryRequirements(v->device,image,&req);uint32_t type=UINT32_MAX;
 for(uint32_t i=0;i<v->memory.memoryTypeCount;i++)if((req.memoryTypeBits&(1u<<i)) && (v->memory.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){type=i;break;}
 if(type==UINT32_MAX)goto fail;
 VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=type};
 CHECK(v->AllocateMemory(v->device,&ai,NULL,&memory));CHECK(v->BindImageMemory(v->device,image,memory,0));
 CHECK(v->ResetCommandPool(v->device,f->pool,0));
 VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};CHECK(v->BeginCommandBuffer(f->command,&bi));
 VkImageSubresourceRange range={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.levelCount=1,.layerCount=1};
 VkImageMemoryBarrier to_clear={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
  .oldLayout=VK_IMAGE_LAYOUT_UNDEFINED,.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
  .srcQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED,.image=image,.subresourceRange=range};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&to_clear);
 VkClearColorValue color={.float32={1,0,1,1}};v->CmdClearColorImage(f->command,image,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,&color,1,&range);
 VkImageMemoryBarrier to_copy=to_clear;to_copy.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;to_copy.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
 to_copy.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;to_copy.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,NULL,0,NULL,1,&to_copy);
 VkBufferImageCopy copy={.imageSubresource={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.layerCount=1},.imageExtent={64,64,1}};
 v->CmdCopyImageToBuffer(f->command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,f->readback.handle,1,&copy);
 VkMemoryBarrier host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&host,0,NULL,0,NULL);
 CHECK(v->EndCommandBuffer(f->command));CHECK(v->ResetFences(v->device,1,&f->fence));
 VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&f->command};CHECK(v->QueueSubmit(v->queue,1,&si,f->fence));f->pending=1;
 unsigned char pixels[64*64*4];if(!swr_vk_wait(v,0,pixels,sizeof pixels))goto fail;
 for(unsigned i=0;i<sizeof pixels;i+=4)if(pixels[i]!=255 || pixels[i+1]!=0 || pixels[i+2]!=255 || pixels[i+3]!=255)goto fail;
 success=1;
fail:
 if(v->device)v->DeviceWaitIdle(v->device);
 if(image)v->DestroyImage(v->device,image,NULL);if(memory)v->FreeMemory(v->device,memory,NULL);return success;
}
#include "compute.inc"

/* Direct Vulkan graphics path: shader modules, render pass, pipeline, draw/readback.
   Fixed RGBA8 target for independent validation before Maxwell state is connected. */
int swr_vk_draw_check(SwrVk* v,const uint32_t* vs,size_t vs_bytes,const uint32_t* fs,size_t fs_bytes){
 VkImage image=VK_NULL_HANDLE;VkDeviceMemory memory=VK_NULL_HANDLE;VkImageView view=VK_NULL_HANDLE;
 VkRenderPass pass=VK_NULL_HANDLE;VkFramebuffer fb=VK_NULL_HANDLE;VkPipelineLayout layout=VK_NULL_HANDLE;
 VkPipeline pipeline=VK_NULL_HANDLE;VkShaderModule modules[2]={0};int success=0;
 Frame* f=&v->frames[0];if(!swr_vk_wait(v,0,NULL,0))return 0;
 if(!vs || !fs || vs_bytes<20 || fs_bytes<20 || vs_bytes%4 || fs_bytes%4)return 0;
 VkImageCreateInfo ci={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,
  .format=VK_FORMAT_R8G8B8A8_UNORM,.extent={64,64,1},.mipLevels=1,.arrayLayers=1,.samples=VK_SAMPLE_COUNT_1_BIT,
  .tiling=VK_IMAGE_TILING_OPTIMAL,.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
  .sharingMode=VK_SHARING_MODE_EXCLUSIVE};CHECK(v->CreateImage(v->device,&ci,NULL,&image));
 VkMemoryRequirements req;v->GetImageMemoryRequirements(v->device,image,&req);uint32_t type=UINT32_MAX;
 for(uint32_t i=0;i<v->memory.memoryTypeCount;i++)if((req.memoryTypeBits&(1u<<i)) && (v->memory.memoryTypes[i].propertyFlags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)){type=i;break;}
 if(type==UINT32_MAX)goto fail;
 VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=req.size,.memoryTypeIndex=type};
 CHECK(v->AllocateMemory(v->device,&ai,NULL,&memory));CHECK(v->BindImageMemory(v->device,image,memory,0));
 VkImageViewCreateInfo vi={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=image,.viewType=VK_IMAGE_VIEW_TYPE_2D,
  .format=VK_FORMAT_R8G8B8A8_UNORM,.subresourceRange={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.levelCount=1,.layerCount=1}};
 CHECK(v->CreateImageView(v->device,&vi,NULL,&view));
 VkAttachmentDescription attachment={.format=VK_FORMAT_R8G8B8A8_UNORM,.samples=VK_SAMPLE_COUNT_1_BIT,
  .loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR,.storeOp=VK_ATTACHMENT_STORE_OP_STORE,.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE,
  .stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE,.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED,.finalLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
 VkAttachmentReference color={.attachment=0,.layout=VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
 VkSubpassDescription subpass={.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS,.colorAttachmentCount=1,.pColorAttachments=&color};
 VkSubpassDependency deps[2]={{.srcSubpass=VK_SUBPASS_EXTERNAL,.dstSubpass=0,.srcStageMask=VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
  .dstStageMask=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,.dstAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT},
  {.srcSubpass=0,.dstSubpass=VK_SUBPASS_EXTERNAL,.srcStageMask=VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
  .dstStageMask=VK_PIPELINE_STAGE_TRANSFER_BIT,.srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT}};
 VkRenderPassCreateInfo ri={.sType=VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,.attachmentCount=1,.pAttachments=&attachment,.subpassCount=1,.pSubpasses=&subpass,.dependencyCount=2,.pDependencies=deps};
 CHECK(v->CreateRenderPass(v->device,&ri,NULL,&pass));
 VkFramebufferCreateInfo fi={.sType=VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,.renderPass=pass,.attachmentCount=1,.pAttachments=&view,.width=64,.height=64,.layers=1};CHECK(v->CreateFramebuffer(v->device,&fi,NULL,&fb));
 VkShaderModuleCreateInfo mi={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=vs_bytes,.pCode=vs};CHECK(v->CreateShaderModule(v->device,&mi,NULL,&modules[0]));
 mi.codeSize=fs_bytes;mi.pCode=fs;CHECK(v->CreateShaderModule(v->device,&mi,NULL,&modules[1]));
 VkPipelineShaderStageCreateInfo stages[2]={{.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_VERTEX_BIT,.module=modules[0],.pName="main"},
  {.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_FRAGMENT_BIT,.module=modules[1],.pName="main"}};
 VkPipelineLayoutCreateInfo li={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};CHECK(v->CreatePipelineLayout(v->device,&li,NULL,&layout));
 VkPipelineVertexInputStateCreateInfo vertex={.sType=VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
 VkPipelineInputAssemblyStateCreateInfo assembly={.sType=VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
 VkViewport viewport={.width=64,.height=64,.maxDepth=1};VkRect2D scissor={.extent={64,64}};
 VkPipelineViewportStateCreateInfo vp={.sType=VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,.viewportCount=1,.pViewports=&viewport,.scissorCount=1,.pScissors=&scissor};
 VkPipelineRasterizationStateCreateInfo raster={.sType=VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,.polygonMode=VK_POLYGON_MODE_FILL,.cullMode=VK_CULL_MODE_NONE,.frontFace=VK_FRONT_FACE_COUNTER_CLOCKWISE,.lineWidth=1};
 VkPipelineMultisampleStateCreateInfo ms={.sType=VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT};
 VkPipelineColorBlendAttachmentState blend={.colorWriteMask=15};VkPipelineColorBlendStateCreateInfo blending={.sType=VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,.attachmentCount=1,.pAttachments=&blend};
 VkGraphicsPipelineCreateInfo pi={.sType=VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,.stageCount=2,.pStages=stages,.pVertexInputState=&vertex,
  .pInputAssemblyState=&assembly,.pViewportState=&vp,.pRasterizationState=&raster,.pMultisampleState=&ms,.pColorBlendState=&blending,.layout=layout,.renderPass=pass};
 CHECK(v->CreateGraphicsPipelines(v->device,VK_NULL_HANDLE,1,&pi,NULL,&pipeline));
 CHECK(v->ResetCommandPool(v->device,f->pool,0));VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};CHECK(v->BeginCommandBuffer(f->command,&bi));
 VkClearValue clear={.color={.float32={0,0,0,1}}};VkRenderPassBeginInfo begin={.sType=VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,.renderPass=pass,.framebuffer=fb,.renderArea={.extent={64,64}},.clearValueCount=1,.pClearValues=&clear};
 v->CmdBeginRenderPass(f->command,&begin,VK_SUBPASS_CONTENTS_INLINE);v->CmdBindPipeline(f->command,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);v->CmdDraw(f->command,3,1,0,0);v->CmdEndRenderPass(f->command);
 VkBufferImageCopy copy={.imageSubresource={.aspectMask=VK_IMAGE_ASPECT_COLOR_BIT,.layerCount=1},.imageExtent={64,64,1}};
 v->CmdCopyImageToBuffer(f->command,image,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,f->readback.handle,1,&copy);
 VkMemoryBarrier host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&host,0,NULL,0,NULL);
 CHECK(v->EndCommandBuffer(f->command));CHECK(v->ResetFences(v->device,1,&f->fence));
 VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&f->command};CHECK(v->QueueSubmit(v->queue,1,&si,f->fence));f->pending=1;
 unsigned char pixels[64*64*4];if(!swr_vk_wait(v,0,pixels,sizeof pixels))goto fail;
 for(unsigned i=0;i<sizeof pixels;i+=4)if(pixels[i]!=0 || pixels[i+1]!=255 || pixels[i+2]!=255 || pixels[i+3]!=255)goto fail;
 success=1;
fail:
 v->DeviceWaitIdle(v->device);
 if(pipeline)v->DestroyPipeline(v->device,pipeline,NULL);if(layout)v->DestroyPipelineLayout(v->device,layout,NULL);
 for(int i=0;i<2;i++)if(modules[i])v->DestroyShaderModule(v->device,modules[i],NULL);
 if(fb)v->DestroyFramebuffer(v->device,fb,NULL);if(pass)v->DestroyRenderPass(v->device,pass,NULL);
 if(view)v->DestroyImageView(v->device,view,NULL);if(image)v->DestroyImage(v->device,image,NULL);if(memory)v->FreeMemory(v->device,memory,NULL);return success;
}
#ifdef SWR_VK_SELFTEST
#include "check_shaders.h"
int main(void){
 SwrVk* v=swr_vk_create();if(!v)return 1;printf("Direct Vulkan device: %s\n",swr_vk_device_name(v));
 uint32_t expected[2][SWR_VK_UPLOAD_BYTES/4],actual[SWR_VK_UPLOAD_BYTES/4];
 for(unsigned batch=0;batch<64;batch++){
  for(unsigned slot=0;slot<2;slot++){for(unsigned j=0;j<SWR_VK_UPLOAD_BYTES/4;j++)expected[slot][j]=(batch*2+slot)*2654435761u+j;
   if(!swr_vk_transfer(v,slot,expected[slot],sizeof expected[slot])){swr_vk_destroy(v);return 2;}}
  for(unsigned slot=0;slot<2;slot++)if(!swr_vk_wait(v,slot,actual,sizeof actual)||memcmp(actual,expected[slot],sizeof actual)){swr_vk_destroy(v);return 3;}
 }
 if(!swr_vk_draw_check(v,check_vert,sizeof check_vert,check_frag,sizeof check_frag)){swr_vk_destroy(v);return 5;}
 printf("PASS: native Vulkan graphics pipeline drew a triangle; all4096 output pixels verified\n");
 if(!swr_vk_image_check(v)){swr_vk_destroy(v);return 4;}
 printf("PASS: native optimal-tiled RGBA8 image allocation, clear, layout transitions, and all4096 pixels verified\n");
 printf("PASS: 128 direct Vulkan submissions, two reusable frame slots, full 64KiB upload/readback verified; no ANGLE or GLES\n");swr_vk_destroy(v);return 0;
}
#endif

