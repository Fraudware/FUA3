#include "../../third_party/lasrecomp/runtime/nvn/vulkan/shaders.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
VkG g_vk;
void vk_device_fault_report(void){fprintf(stderr,"Vulkan device fault in LAS shader verification\n");}
int main(void){
 VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.pApplicationName="LAS adapter verification",.apiVersion=VK_API_VERSION_1_3};
 VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};assert(vkCreateInstance(&ici,NULL,&g_vk.inst)==VK_SUCCESS);
 uint32_t n=0;assert(vkEnumeratePhysicalDevices(g_vk.inst,&n,NULL)==VK_SUCCESS && n);VkPhysicalDevice* devices=calloc(n,sizeof *devices);assert(devices);assert(vkEnumeratePhysicalDevices(g_vk.inst,&n,devices)==VK_SUCCESS);g_vk.phys=devices[0];free(devices);
 uint32_t nq=0;vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys,&nq,NULL);VkQueueFamilyProperties* qs=calloc(nq,sizeof *qs);assert(qs);vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys,&nq,qs);uint32_t q=0;for(;q<nq;q++)if(qs[q].queueFlags&VK_QUEUE_COMPUTE_BIT)break;free(qs);assert(q<nq);
 float priority=1;VkDeviceQueueCreateInfo qi={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueFamilyIndex=q,.queueCount=1,.pQueuePriorities=&priority};
 VkDeviceCreateInfo di={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&qi};assert(vkCreateDevice(g_vk.phys,&di,NULL,&g_vk.dev)==VK_SUCCESS);

 const char* src="#version 460\nlayout(local_size_x=1)in;layout(set=0,binding=3,std140)uniform C{uvec4 v;};layout(set=0,binding=17,std430)buffer O{uint data[];};void main(){data[0]=v.x;}";
 size_t words=0;vk_shaders_init();uint32_t* spv=vk_glsl_to_spirv(src,STAGE_COMPUTE,"adapter-check",&words);assert(spv && words>5 && spv[0]==0x07230203);
 VkBindingInfo b[8];int count=vk_reflect(spv,words,b,8);assert(count==2);int ub=0,sb=0;
 for(int i=0;i<count;i++){if(b[i].set==0 && b[i].binding==3 && b[i].type==VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER)ub=1;if(b[i].set==0 && b[i].binding==17 && b[i].type==VK_DESCRIPTOR_TYPE_STORAGE_BUFFER)sb=1;}
 assert(ub && sb);
 VkShaderModule module=vk_module(spv,words);assert(module);vkDestroyShaderModule(g_vk.dev,module,NULL);
 VkDescriptorSetLayout layout=vk_set_layout(b,count,0,VK_SHADER_STAGE_COMPUTE_BIT);assert(layout);vkDestroyDescriptorSetLayout(g_vk.dev,layout,NULL);

 const struct {const char* declaration;const char* body;VkDescriptorType expected;} cases[]={
  {"layout(set=0,binding=32) uniform samplerBuffer t;", "data[0]=floatBitsToUint(texelFetch(t,0).x);", VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER},
  {"layout(set=0,binding=32) uniform sampler2D t;", "data[0]=floatBitsToUint(texelFetch(t,ivec2(0),0).x);", VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
  {"layout(set=0,binding=32,rgba32f) writeonly uniform image2D t;", "imageStore(t,ivec2(0),vec4(1));", VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
  {"layout(set=0,binding=32,rgba32f) writeonly uniform imageBuffer t;", "imageStore(t,0,vec4(1));", VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER}
 };
 for(unsigned test=0;test<sizeof cases/sizeof cases[0];test++){
  char text[1024];snprintf(text,sizeof text,"#version 460\nlayout(local_size_x=1)in;layout(set=0,binding=17,std430)buffer O{uint data[];};%s void main(){%s}",cases[test].declaration,cases[test].body);
  size_t length=0;uint32_t* code=vk_glsl_to_spirv(text,STAGE_COMPUTE,"descriptor-regression",&length);assert(code);
  VkBindingInfo bindings[8];int found=0,total=vk_reflect(code,length,bindings,8);
  for(int k=0;k<total;k++)if(bindings[k].binding==32){assert(bindings[k].type==cases[test].expected);found=1;}
  assert(found);
  VkShaderModule sm=vk_module(code,length);assert(sm);
  VkDescriptorSetLayout sl=vk_set_layout(bindings,total,0,VK_SHADER_STAGE_COMPUTE_BIT);assert(sl);
  VkPipelineLayoutCreateInfo lci={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=1,.pSetLayouts=&sl};VkPipelineLayout pl;
  assert(vkCreatePipelineLayout(g_vk.dev,&lci,NULL,&pl)==VK_SUCCESS);
  VkComputePipelineCreateInfo pci={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,.stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=sm,.pName="main"},.layout=pl};VkPipeline pipeline;
  assert(vkCreateComputePipelines(g_vk.dev,VK_NULL_HANDLE,1,&pci,NULL,&pipeline)==VK_SUCCESS);
  vkDestroyPipeline(g_vk.dev,pipeline,NULL);vkDestroyPipelineLayout(g_vk.dev,pl,NULL);vkDestroyDescriptorSetLayout(g_vk.dev,sl,NULL);vkDestroyShaderModule(g_vk.dev,sm,NULL);free(code);
 }
 puts("PASS: uniform/storage texel buffers, combined image samplers and storage images reflect correct descriptor types");
 free(spv);vkDestroyDevice(g_vk.dev,NULL);vkDestroyInstance(g_vk.inst,NULL);puts("PASS: imported LAS shader compiler produces SPIR-V and reflects native Vulkan resource bindings");return 0;
}
