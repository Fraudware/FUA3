/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0; see LICENSE.txt and NOTICE.txt.
   Compare decoded pixel hashes across OpenH264 builds using upstream test streams.
   Timing covers decoder calls only, not the checksum or file reads. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <windows.h>
#include "wels/codec_api.h"

static uint64_t hash = 14695981039346656037ull;
static unsigned frames;
static void picture(unsigned char **planes, const SBufferInfo *info) {
    if (!info->iBufferStatus || !planes[0]) return;
    int w=info->UsrData.sSystemBuffer.iWidth, h=info->UsrData.sSystemBuffer.iHeight;
    for(int p=0;p<3;p++) {
        int width=p?(w+1)/2:w, height=p?(h+1)/2:h;
        int stride=info->UsrData.sSystemBuffer.iStride[p?1:0];
        for(int y=0;y<height;y++) for(int x=0;x<width;x++) {
            hash ^= planes[p][(size_t)y*stride+x]; hash *= 1099511628211ull;
        }
    }
    frames++;
}
static size_t start(const unsigned char *b,size_t n,size_t i) {
    for(;i+3<n;i++) if(!b[i] && !b[i+1] && (b[i+2]==1 || (!b[i+2] && b[i+3]==1))) return i;
    return n;
}
int main(int argc,char **argv) {
    if(argc!=2) { fprintf(stderr,"usage: check_video_decoder stream.264\n"); return 2; }
    FILE *f=fopen(argv[1],"rb"); if(!f) return 2;
    fseek(f,0,SEEK_END); long len=ftell(f); rewind(f);
    if(len<=0 || len>128*1024*1024) { fclose(f); return 2; }
    unsigned char *data=malloc((size_t)len); if(!data) return 2;
    if(fread(data,1,(size_t)len,f)!=(size_t)len) return 2; fclose(f);
    ISVCDecoder *d=NULL; if(WelsCreateDecoder(&d) || !d) return 3;
    SDecodingParam param; memset(&param,0,sizeof param);
    param.sVideoProperty.eVideoBsType=VIDEO_BITSTREAM_AVC;
    param.eEcActiveIdc=ERROR_CON_SLICE_COPY;
    if((*d)->Initialize(d,&param)) return 3;
    LARGE_INTEGER frequency, a,b; QueryPerformanceFrequency(&frequency);
    uint64_t ticks=0; unsigned errors=0, calls=0;
    size_t pos=start(data,(size_t)len,0);
    while(pos<(size_t)len) {
        size_t next=start(data,(size_t)len,pos+(data[pos+2]==1?3:4));
        unsigned char *planes[3]={0}; SBufferInfo info; memset(&info,0,sizeof info);
        QueryPerformanceCounter(&a);
        DECODING_STATE state=(*d)->DecodeFrameNoDelay(d,data+pos,(int)(next-pos),planes,&info);
        QueryPerformanceCounter(&b); ticks+=(uint64_t)(b.QuadPart-a.QuadPart); calls++;
        if(state) errors++; picture(planes,&info); pos=next;
    }
    int eos=1; (*d)->SetOption(d,DECODER_OPTION_END_OF_STREAM,&eos);
    int remain=0; (*d)->GetOption(d,DECODER_OPTION_NUM_OF_FRAMES_REMAINING_IN_BUFFER,&remain);
    for(int i=0;i<remain;i++) {
        unsigned char *planes[3]={0}; SBufferInfo info; memset(&info,0,sizeof info);
        QueryPerformanceCounter(&a); (*d)->FlushFrame(d,planes,&info); QueryPerformanceCounter(&b);
        ticks+=(uint64_t)(b.QuadPart-a.QuadPart); picture(planes,&info);
    }
    (*d)->Uninitialize(d); WelsDestroyDecoder(d); free(data);
    printf("frames=%u hash=%016llx errors=%u calls=%u decode_ms=%.3f\n",frames,
           (unsigned long long)hash,errors,calls,1000.0*ticks/frequency.QuadPart);
    return frames && !errors ? 0 : 1;
}
