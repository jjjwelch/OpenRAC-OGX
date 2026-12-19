#include "xmv_movie.c"
int main(int c,char**v){int w,h;double fps;XmvMovie*m=openrac_xmv_open(v[1],&w,&h,&fps);FILE*o=fopen(v[2],"wb");int n=0;
while(decode_next(m)==1){for(int y=0;y<h;y++)fwrite(m->core->pYDisplayed+y*m->core->MBWidth*16,1,w,o);n++;}fclose(o);printf("%d frames\n",n);}
