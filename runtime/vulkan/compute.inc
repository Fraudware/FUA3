/* Native compute pipeline ownership and descriptor layouts. Included by native.c. */
struct SwrVkProgram { SwrVk* owner; VkShaderModule shader; VkPipelineLayout layout; VkPipeline pipeline; VkDescriptorSetLayout sets[3]; SwrVkResourceBinding bindings[128]; unsigned count; };
void swr_vk_program_destroy(SwrVkProgram* p){
 if(!p)return;SwrVk* v=p->owner;
 if(p->pipeline)v->DestroyPipeline(v->device,p->pipeline,NULL);
 if(p->layout)v->DestroyPipelineLayout(v->device,p->layout,NULL);
 for(int i=0;i<3;i++)if(p->sets[i])v->DestroyDescriptorSetLayout(v->device,p->sets[i],NULL);
 if(p->shader)v->DestroyShaderModule(v->device,p->shader,NULL);free(p);
}
SwrVkProgram* swr_vk_compute_program(SwrVk* v,const uint32_t* code,size_t bytes,const SwrVkResourceBinding* bindings,unsigned count){
 if(!v || !code || bytes<20 || bytes%4 || count>128 || (count && !bindings))return NULL;
 SwrVkProgram* p=calloc(1,sizeof *p);if(!p)return NULL;p->owner=v;p->count=count;if(count)memcpy(p->bindings,bindings,count*sizeof *bindings);
 static const VkDescriptorType types[]={VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,VK_DESCRIPTOR_TYPE_STORAGE_IMAGE};
 for(unsigned i=0;i<count;i++){
  if(bindings[i].set>=3 || bindings[i].kind>=4)goto fail;
  for(unsigned j=0;j<i;j++)if(bindings[i].set==bindings[j].set && bindings[i].binding==bindings[j].binding)goto fail;
 }
 for(unsigned set=0;set<3;set++){
  VkDescriptorSetLayoutBinding entries[128];unsigned n=0;
  for(unsigned i=0;i<count;i++)if(bindings[i].set==set)entries[n++]=(VkDescriptorSetLayoutBinding){.binding=bindings[i].binding,.descriptorType=types[bindings[i].kind],.descriptorCount=1,.stageFlags=VK_SHADER_STAGE_COMPUTE_BIT};
  VkDescriptorSetLayoutCreateInfo ci={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,.bindingCount=n,.pBindings=entries};CHECK(v->CreateDescriptorSetLayout(v->device,&ci,NULL,&p->sets[set]));
 }
 VkPipelineLayoutCreateInfo li={.sType=VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,.setLayoutCount=3,.pSetLayouts=p->sets};CHECK(v->CreatePipelineLayout(v->device,&li,NULL,&p->layout));
 VkShaderModuleCreateInfo mi={.sType=VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,.codeSize=bytes,.pCode=code};CHECK(v->CreateShaderModule(v->device,&mi,NULL,&p->shader));
 VkComputePipelineCreateInfo ci={.sType=VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
  .stage={.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,.stage=VK_SHADER_STAGE_COMPUTE_BIT,.module=p->shader,.pName="main"},.layout=p->layout};
 CHECK(v->CreateComputePipelines(v->device,VK_NULL_HANDLE,1,&ci,NULL,&p->pipeline));return p;
fail:swr_vk_program_destroy(p);return NULL;
}

struct SwrVkBuffer { SwrVk* owner; Buffer storage; size_t bytes; };
SwrVkBuffer* swr_vk_buffer_create(SwrVk* v,size_t bytes){
 if(!v || !bytes || bytes>(64u<<20))return NULL;SwrVkBuffer* b=calloc(1,sizeof *b);if(!b)return NULL;b->owner=v;b->bytes=bytes;
 if(!buffer_make(v,&b->storage,VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT|VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|VK_BUFFER_USAGE_INDEX_BUFFER_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT,bytes)){buffer_free(v,&b->storage);free(b);return NULL;}return b;
}
void swr_vk_buffer_destroy(SwrVkBuffer* b){if(b){buffer_free(b->owner,&b->storage);free(b);}}
void* swr_vk_buffer_mapped(SwrVkBuffer* b){return b?b->storage.mapped:NULL;}
int swr_vk_begin(SwrVk* v,unsigned slot){
 if(!v || slot>=2)return 0;Frame* f=&v->frames[slot];if(f->recording || !swr_vk_wait(v,slot,NULL,0))return 0;
 CHECK(v->ResetCommandPool(v->device,f->pool,0));CHECK(v->ResetDescriptorPool(v->device,f->descriptors,0));
 VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};CHECK(v->BeginCommandBuffer(f->command,&bi));f->recording=1;return 1;
fail:return 0;
}
int swr_vk_submit(SwrVk* v,unsigned slot){
 if(!v || slot>=2)return 0;Frame* f=&v->frames[slot];if(!f->recording)return 0;
 VkMemoryBarrier host={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT,.dstAccessMask=VK_ACCESS_HOST_READ_BIT};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&host,0,NULL,0,NULL);
 CHECK(v->EndCommandBuffer(f->command));f->recording=0;CHECK(v->ResetFences(v->device,1,&f->fence));
 VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&f->command};CHECK(v->QueueSubmit(v->queue,1,&si,f->fence));f->pending=1;return 1;
fail:return 0;
}
int swr_vk_dispatch(SwrVk* v,unsigned slot,SwrVkProgram* p,const SwrVkBufferBinding* binds,unsigned count,uint32_t x,uint32_t y,uint32_t z){
 if(!v || slot>=2 || !p || p->owner!=v || !v->frames[slot].recording || count!=p->count || count>128 || (count && !binds) || !x || !y || !z)return 0;
 Frame* f=&v->frames[slot];VkDescriptorBufferInfo infos[128];VkWriteDescriptorSet writes[128];
 for(unsigned i=0;i<count;i++){
  const SwrVkBufferBinding* b=&binds[i];if(!b->buffer || b->buffer->owner!=v || b->offset>b->buffer->bytes || !b->bytes || b->bytes>b->buffer->bytes-b->offset)return 0;
  unsigned k;for(k=0;k<p->count;k++)if(p->bindings[k].set==b->set && p->bindings[k].binding==b->binding)break;
  if(k==p->count || p->bindings[k].kind>1)return 0;
  for(unsigned j=0;j<i;j++)if(binds[j].set==b->set && binds[j].binding==b->binding)return 0;
  infos[i]=(VkDescriptorBufferInfo){.buffer=b->buffer->storage.handle,.offset=b->offset,.range=b->bytes};
  writes[i]=(VkWriteDescriptorSet){.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,.dstBinding=b->binding,.descriptorCount=1,
    .descriptorType=p->bindings[k].kind==0?VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,.pBufferInfo=&infos[i]};
 }
 VkDescriptorSet sets[3];VkDescriptorSetAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,.descriptorPool=f->descriptors,.descriptorSetCount=3,.pSetLayouts=p->sets};CHECK(v->AllocateDescriptorSets(v->device,&ai,sets));
 for(unsigned i=0;i<count;i++)writes[i].dstSet=sets[binds[i].set];v->UpdateDescriptorSets(v->device,count,writes,0,NULL);
 VkMemoryBarrier before={.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT|VK_ACCESS_HOST_WRITE_BIT,.dstAccessMask=VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT};
 v->CmdPipelineBarrier(f->command,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&before,0,NULL,0,NULL);
 v->CmdBindPipeline(f->command,VK_PIPELINE_BIND_POINT_COMPUTE,p->pipeline);v->CmdBindDescriptorSets(f->command,VK_PIPELINE_BIND_POINT_COMPUTE,p->layout,0,3,sets,0,NULL);v->CmdDispatch(f->command,x,y,z);return 1;
fail:return 0;
}
