#include "../../third_party/lasrecomp/runtime/nvn/maxwell/shader.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
int main(int argc,char** argv){
 uint64_t code[3]={0,0xda00000000070000ull|(8ull<<36)|(255ull<<28)|(255ull<<8)|(255ull<<20),0xe30000000007000full};
 const char* names[]={"samplerBuffer","isamplerBuffer","usamplerBuffer"};
 for(unsigned kind=0;kind<3;kind++){
  ShaderKey key={0};key.glsl=1;key.buffer_targets=1;key.buffer_sint=kind==1;key.buffer_uint=kind==2;
  ShaderInfo* info=maxwell_translate((const uint8_t*)code,sizeof code,STAGE_COMPUTE,&key);
  if(!info->msl){fprintf(stderr,"%s\n",info->error);return 1;}
  assert(info->ntex==1 && info->tex[0].type==TEXTYPE_BUFFER && info->tex[0].numeric_kind==kind);
  assert(strstr(info->msl,names[kind]));
  if(kind)assert(strstr(info->msl,kind==2?"uintBitsToFloat(texelFetch":"intBitsToFloat(texelFetch"));
  if(argc>1){char path[1024];snprintf(path,sizeof path,"%s/buffer-%u.comp",argv[1],kind);FILE* f=fopen(path,"wb");assert(f);fwrite(info->msl,1,strlen(info->msl),f);fclose(f);}
  maxwell_free(info);
 }
 ShaderKey key={0};key.glsl=1;ShaderInfo* one=maxwell_translate((const uint8_t*)code,sizeof code,STAGE_COMPUTE,&key);
 assert(one->msl && one->tex[0].type==TEXTYPE_1D);assert(strstr(one->msl,"sampler1D"));
 if(argc>1){char path[1024];snprintf(path,sizeof path,"%s/real-1d.comp",argv[1]);FILE* f=fopen(path,"wb");assert(f);fwrite(one->msl,1,strlen(one->msl),f);fclose(f);}maxwell_free(one);
 puts("PASS: real TLDS translation distinguishes float/signed/unsigned buffer fetches and real 1D textures");return 0;
}

