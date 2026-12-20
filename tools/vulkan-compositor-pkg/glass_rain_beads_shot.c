/* Host reference picture of the stateful rain (glass_rain_beads.h): steps
 * the model over a launcher-sized pane and a taskbar, then shades the
 * beads with the lens of quad.frag's glass_rain (clear water magnified
 * 1.1x from the sharp scene, dark rim heavier below, glint at the upper
 * left, caustic crescent at the lower right) on a frosted, tinted pane.
 * CPU only, for a side-by-side with an RTX frame of the procedural rain;
 * the GPU shading pass is not wired yet.
 *   glass_rain_beads_shot in.ppm out.ppm seconds intensity scale
 * in.ppm is the sharp scene (binary P6); out.ppm has the same size. */
#define _POSIX_C_SOURCE 200809L
#include "glass_rain_beads.h"
#include <stdio.h>
#include <stdlib.h>

static struct GlassBeads g_m;
typedef struct { float r,g,b; } rgb;

static float *load_ppm(const char *path,int *w,int *h)
{
    FILE *f=fopen(path,"rb");if(!f)return NULL;
    int max=0;if(fscanf(f,"P6 %d %d %d",w,h,&max)!=3 || max!=255){fclose(f);return NULL;}
    fgetc(f);
    const size_t n=(size_t)*w*(size_t)*h*3;unsigned char *b=malloc(n);float *o=malloc(n*sizeof(float));
    if(!b || !o || fread(b,1,n,f)!=n){fclose(f);free(b);free(o);return NULL;}
    fclose(f);
    for(size_t i=0;i<n;++i)o[i]=b[i]/255.0f;
    free(b);return o;
}
static void box_blur(float *img,int w,int h,int r)
{
    float *tmp=malloc((size_t)w*h*3*sizeof(float));
    for(int pass=0;pass<3;++pass){
        for(int y=0;y<h;++y)for(int x=0;x<w;++x)for(int c=0;c<3;++c){float s=0;int n=0;
            for(int k=-r;k<=r;++k){int xx=x+k;if(xx<0)xx=0;if(xx>=w)xx=w-1;s+=img[((size_t)y*w+xx)*3+c];++n;}
            tmp[((size_t)y*w+x)*3+c]=s/n;}
        for(int y=0;y<h;++y)for(int x=0;x<w;++x)for(int c=0;c<3;++c){float s=0;int n=0;
            for(int k=-r;k<=r;++k){int yy=y+k;if(yy<0)yy=0;if(yy>=h)yy=h-1;s+=tmp[((size_t)yy*w+x)*3+c];++n;}
            img[((size_t)y*w+x)*3+c]=s/n;}
    }
    free(tmp);
}
static float clampf(float v,float a,float b){return v<a?a:v>b?b:v;}
static float smooth(float a,float b,float x){const float t=clampf((x-a)/(b-a),0.0f,1.0f);return t*t*(3.0f-2.0f*t);}
static rgb at(const float *img,int w,int h,float x,float y)
{
    int xi=(int)x,yi=(int)y;if(xi<0)xi=0;if(yi<0)yi=0;if(xi>=w)xi=w-1;if(yi>=h)yi=h-1;
    const float *p=&img[((size_t)yi*w+xi)*3];return (rgb){p[0],p[1],p[2]};
}

int main(int argc,char **argv)
{
    if(argc!=6){fprintf(stderr,"usage: %s in.ppm out.ppm seconds intensity scale\n",argv[0]);return 2;}
    int w=0,h=0;float *sharp=load_ppm(argv[1],&w,&h);
    if(!sharp){fprintf(stderr,"cannot read %s\n",argv[1]);return 1;}
    const float seconds=strtof(argv[3],NULL),I=strtof(argv[4],NULL),scale=strtof(argv[5],NULL);
    float *frost=malloc((size_t)w*h*3*sizeof(float));memcpy(frost,sharp,(size_t)w*h*3*sizeof(float));
    box_blur(frost,w,h,(int)(10*scale));
    const int bar=(int)(28*scale);
    const struct GlassBeadPane panes[]={{0,h-bar,w,h,1},{(int)(5*scale),(int)(5*scale),w-(int)(5*scale),h-bar-(int)(4*scale),2}};
    glass_beads_init(&g_m,20261220,scale);
    glass_beads_set_panes(&g_m,panes,2);
    for(float t=0;t<seconds;t+=1.0f/30.0f){glass_beads_step(&g_m,1.0f/30.0f,I);glass_beads_bin(&g_m);}
    unsigned char *out=malloc((size_t)w*h*3);
    const rgb tint={0.07f,0.10f,0.30f};const float ta=0.55f;
    for(int y=0;y<h;++y)for(int x=0;x<w;++x){
        const rgb B=at(frost,w,h,x,y),S=at(sharp,w,h,x,y);
        const int glass=glass_beads_pane_at(&g_m,x+0.5f,y+0.5f)>=0;
        rgb G=glass?(rgb){tint.r*ta+B.r*(1-ta),tint.g*ta+B.g*(1-ta),tint.b*ta+B.b*(1-ta)}:S;
        rgb g=G;
        if(glass){
            /* The largest covering bead in this bin is on top. */
            const int bx=x/GLASS_BEAD_BIN_PX,by=y/GLASS_BEAD_BIN_PX;
            float bestR=0,bl=0,dx=0,dy=0,cx=0,cy=0;int slider=0;
            for(unsigned k=0;k<g_m.binCount[by][bx];++k){const struct GlassBead *b=&g_m.bead[g_m.binList[by][bx][k]];
                const float px=b->px,py=b->py,r=b->pr;
                float ex=(x+0.5f-px)/r,ey=(y+0.5f-py)/r;
                /* Flattened and bottom-heavy; a slider is drawn drawn out upwards. */
                ey/=ey<0?(b->state==GLASS_BEAD_SLIDE?1.6f:0.82f):0.92f;
                ex/=1.04f+0.08f*(float)((b->seed>>8)&15)/15.0f;
                const float l=sqrtf(ex*ex+ey*ey);
                if(clampf((1-l)*r+0.5f,0,1)>0 && r>bestR){bestR=r;bl=l;dx=ex;dy=ey;cx=px;cy=py;slider=b->state==GLASS_BEAD_SLIDE;}
            }
            if(bestR>0){
                const float cov=clampf((1-bl)*bestR+0.5f,0,1),clear=0.85f,shade=1.0f;
                const rgb s=at(sharp,w,h,cx+(x+0.5f-cx)/1.1f,cy+(y+0.5f-cy)/1.1f);
                rgb wv={s.r*0.93f,s.g*0.97f,s.b*1.02f};
                wv.r=clampf(wv.r,G.r*0.82f,G.r*1.08f+0.03f);wv.g=clampf(wv.g,G.g*0.82f,G.g*1.08f+0.03f);wv.b=clampf(wv.b,G.b*0.82f,G.b*1.08f+0.03f);
                const float a=0.8f*clear*cov;
                g=(rgb){g.r+(wv.r-g.r)*a,g.g+(wv.g-g.g)*a,g.b+(wv.b-g.b)*a};
                const float edge=smooth(0.8f,1.0f,bl)*cov*smooth(1.5f,5.0f,bestR);
                const float dark=1.0f-shade*edge*(0.10f+0.26f*clampf(dy,0,1));
                g.r*=dark;g.g*=dark;g.b*=dark;
                const float big=smooth(2.5f,6.0f,bestR),hx=dx+0.32f,hy=dy+0.42f;
                const float gl=shade*cov*big*0.8f*expf(-90.0f*(hx*hx+hy*hy))*(slider?0.6f:1.0f);
                g.r+=gl;g.g+=0.99f*gl;g.b+=0.96f*gl;
                const float n=sqrtf(dx*dx+dy*dy)+1e-4f;
                const float cr=smooth(0.55f,0.8f,bl)*(1-smooth(0.82f,0.95f,bl))*clampf((dx*0.55f+dy*0.83f)/n,0,1)*shade*cov*smooth(1.5f,4.0f,bestR)*0.7f;
                g.r+=(0.10f+0.6f*G.r)*cr;g.g+=(0.10f+0.6f*G.g)*cr;g.b+=(0.10f+0.6f*G.b)*cr;
            }
        }
        unsigned char *o=&out[((size_t)y*w+x)*3];
        o[0]=(unsigned char)(clampf(g.r,0,1)*255+0.5f);o[1]=(unsigned char)(clampf(g.g,0,1)*255+0.5f);o[2]=(unsigned char)(clampf(g.b,0,1)*255+0.5f);
    }
    FILE *f=fopen(argv[2],"wb");if(!f)return 1;
    fprintf(f,"P6 %d %d 255\n",w,h);fwrite(out,1,(size_t)w*h*3,f);fclose(f);
    fprintf(stderr,"beads=%u landed=%llu merged=%llu slides=%llu drips=%llu splashes=%llu\n",g_m.used,
        (unsigned long long)g_m.stats.landed,(unsigned long long)g_m.stats.merged,(unsigned long long)g_m.stats.slides,
        (unsigned long long)g_m.stats.drips,(unsigned long long)g_m.stats.splashes);
    return 0;
}
