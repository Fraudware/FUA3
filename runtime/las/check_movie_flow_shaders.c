/* Compile every imported optical-flow stage before a live game test. */
#include <shaderc/shaderc.h>
#include <stdio.h>
#include <string.h>
#define STAGE_FRAGMENT 1
static const char* source(const char* name,int* stage){
#include "../../third_party/lasrecomp/runtime/nvn/vulkan/movie_flow_shaders.inc"
#include "../../third_party/lasrecomp/runtime/nvn/vulkan/movie_flow_adapter_shaders.inc"
 return NULL;
}
int main(void){
 const char* names[]={"flow_luma.frag","flow_match.frag","flow_refine.frag","flow_pick.frag","flow_field.frag","flow_dilate.frag","flow_warp.frag","flow_sharp.frag","movie_copy.frag","movie_mask.frag","movie_dense.frag"};
 shaderc_compiler_t c=shaderc_compiler_initialize();
 shaderc_compile_options_t o=shaderc_compile_options_initialize();
 shaderc_compile_options_set_target_env(o,shaderc_target_env_vulkan,shaderc_env_version_vulkan_1_3);
 for(unsigned i=0;i<sizeof names/sizeof names[0];i++){
  int stage=0;const char* s=source(names[i],&stage);if(!s)return 1;
  shaderc_compilation_result_t r=shaderc_compile_into_spv(c,s,strlen(s),shaderc_fragment_shader,names[i],"main",o);
  if(shaderc_result_get_compilation_status(r)!=shaderc_compilation_status_success){fprintf(stderr,"%s: %s\n",names[i],shaderc_result_get_error_message(r));return 1;}
  printf("PASS %s: %zu SPIR-V bytes\n",names[i],shaderc_result_get_length(r));shaderc_result_release(r);
 }
 shaderc_compile_options_release(o);shaderc_compiler_release(c);return 0;
}
