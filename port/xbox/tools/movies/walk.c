#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include "xmvdemux.h"
int main(int argc,char**argv){FILE*f=fopen(argv[1],"rb");fseek(f,0,2);long n=ftell(f);fseek(f,0,0);uint8_t*b=malloc(n);fread(b,1,n,f);
static uint8_t scratch[1<<20]; XmvDemux d; int rc=XmvDemuxOpen(&d,b,n,scratch,sizeof scratch); printf("open %d %ux%u fps %u tracks %d\n",rc,d.width,d.height,d.fps,d.audio_track_count);
const uint8_t*p;uint32_t sz,pts;int kf,frames=0,keys=0;unsigned long audio=0;
for(;;){int r=XmvDemuxNextVideoFrame(&d,&p,&sz,&kf,&pts); if(r!=1){printf("end %d\n",r);break;} frames++; keys+=kf; while(XmvDemuxAudioFrame(&d,0,&p,&sz)==1){audio+=sz;break;}}
printf("frames %d keyframes %d last pts %u ms audio %lu bytes\n",frames,keys,pts,audio);}
