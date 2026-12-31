// SPDX-License-Identifier: Apache-2.0
#include "muse_glass.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

static int min_i(int a,int b) {return a<b?a:b;}
static int max_i(int a,int b) {return a>b?a:b;}
static int limit(int a) {return min_i(255,max_i(0,a));}
static uint16_t rgb(int r,int g,int b)
{
    return (uint16_t)(((limit(r)&248)<<8)|((limit(g)&252)<<3)|(limit(b)>>3));
}

bool muse_glass_init(muse_glass_t *g,int w,int h,int radius)
{
    if(!g || w<256 || h<256 || w>466 || h>466 || (w|h)&1 ||
       radius<GLASS_INSET+GLASS_DEPTH || radius>w/2 || radius>h/2) return false;
    memset(g,0,sizeof(*g));
    g->w=w;g->h=h;
    for(int i=0;i<1024;i++) g->sine[i]=(int16_t)lroundf(1024*sinf(i*0.00613592315f));
    /* Keep both optical surfaces and the falloff. Compress their radial
     * coordinate together instead of slicing off the inner reflection. */
    const int depth=w==466 && h==466 && radius==233 ? GLASS_ROUND_DEPTH :
                      (w==368 && h==448 ? 23 : GLASS_DEPTH);
    const float radial=1.6f*((float)GLASS_DEPTH/depth);
    unsigned n=0;
    for(int y=0;y<h/2;y++) {
        glass_row_t *row=g->rows+y;
        row->offset=n;
        float dy=fmaxf(0,radius-y-.5f);
        for(int x=0;x<w/2;x++) {
            float dx=fmaxf(0,radius-x-.5f);
            float d=radius-sqrtf(dx*dx+dy*dy)-GLASS_INSET;
            if(d<0) continue;
            if(d>=depth) break;
            if(n>=GLASS_PIXELS) return false;
            if(row->offset==n) row->start=x;
            row->end=x+1;
            unsigned a=(unsigned)(atan2f(h-2*y-1,w-2*x-1)*(GLASS_ANGLES/6.28318531f));
            g->samples[n++]=(uint16_t)((min_i(255,a)<<6)|(unsigned)(d*radial));
        }
    }
    return n>0;
}

static inline int wave(const muse_glass_t *g,int a) {return g->sine[(unsigned)a&1023];}
static int crest(int a) {int q=(1024+a)>>3;return q*q>>8;}
static int blend(int a,int b,int t) {return a+(((b-a)*t)>>8);}
static int lens(int distance,int width)
{
    int t=max_i(0,256-abs(distance)*256/width);
    return t*t>>8;
}

/* The lookup is an unrolled view of a curved lens. Its brightest part
 * is a broad white crescent with amber and blue refracted edges. The far
 * side falls away to black. Colour from the outfit lives in the spill.
 * Only palette changes need this pass. All radial distances are Q5. */
static void tint(muse_glass_t *g,uint32_t p,uint32_t q)
{
    g->primary=p;g->secondary=q;
    for(int a=0;a<128;a++) {
        int t=8*a;
        int light=crest(wave(g,t+256));
        int amber=crest(wave(g,t+407));
        int ice=crest(wave(g,t+60));
        int flare=amber*amber>>8;
        int secondary=crest(wave(g,t-225));
        int m=(1024+wave(g,t*2+180))>>3;
        int r=blend((p>>16)&255,(q>>16)&255,m);
        int b=blend(p&255,q&255,m);
        int green=blend((p>>8)&255,(q>>8)&255,m);
        int peak=max_i(96,max_i(r,max_i(green,b)));
        r=r*210/peak;green=green*210/peak;b=b*210/peak;
        int f=145+(light*6+flare*2)/4+wave(g,t*2+5)/30;
        int width=69+light+flare/3;
        for(int d=0;d<GLASS_DEPTH*1.6f;d++) {
            int x=d*20+10;
            int lip=lens(x-34,31);
            int core=lens(x-f,width);
            int shade=lens(x-f,2*width+110);
            int edge=lens(x-f-129,125+light/2);
            int focus=lens(x-f+134,158);
            int echo=lens(x-216-wave(g,2*t)/9,112);
            int tail=lens(x-395,900);
            int haze=(tail*(light+amber+ice/2)+shade*147)>>9;
            int white=(light*(core+shade/2)+core*light/4)>>9;
            int k=(shade*light/12+echo*secondary/4)/256+haze/3;
            int blue=(edge*(ice+light/3)+shade*ice/2+echo*secondary/3)>>8;
            int gold=(focus*(amber+light/4)+shade*flare/3)>>8;
            int spec=(lip*(42+light/2+secondary/4)+echo*(secondary/3))>>8;
            int fade=limit(min_i(x*7,(GLASS_DEPTH*32-x)*2));
            int rr=(r*k>>8)+spec+white+gold+blue/6;
            int gg=(green*k>>8)+spec+white+gold*3/8+blue/3;
            int bb=(b*k>>8)+spec+white+blue+gold/9;
            if(p==0x26efa3 && q==0x59ffe1) {
                gg+=gold+blue/2;rr=white+spec+k/4;bb+=gold/2;
            }
            uint16_t pixel=rgb(rr*fade>>8,gg*fade>>8,bb*fade>>8);
            g->film[a*80+10+d]=g->panel_order?__builtin_bswap16(pixel):pixel;
        }
    }
}

bool muse_glass_wave(glass_mode_t mode) {return mode==GLASS_LISTEN || mode==GLASS_NOTE;}
/* An energy envelope, never audio samples. Keep the narrow Voice Notes
 * meter in the note selector row while recording. */
static void ribbon(muse_glass_t *g,int phase)
{
    int power=g->level;
    for(int x=0;x<GLASS_WAVE;x++) {
        int env=wave(g,x*512/(GLASS_WAVE-1));
        int amp=(env*(40+power*2/3))>>10;
        if(g->mode==GLASS_NOTE) amp=amp*2/3;
        int a=(wave(g,x*4+phase)*amp)>>10;
        int b=(wave(g,x*5+phase+342)*amp)>>10;
        int top=min_i(a,b),bottom=max_i(a,b);
        int tint_amt=wave(g,x*4+phase)/8+128;
        int r=blend(g->primary>>16,g->secondary>>16,tint_amt);
        int v=blend(g->primary>>8&255,g->secondary>>8&255,tint_amt);
        int blue=blend(g->primary&255,g->secondary&255,tint_amt);
        for(int y=-GLASS_HALF;y<=GLASS_HALF;y++) {
            int z=y*16;
            int d=max_i(top-z,z-bottom);
            int k=min_i(220,max_i(0,120-2*d));
            int w=max_i(0,36-abs(d))*5+max_i(0,80-d*3)/2;
            int amber=max_i(0,116-2*abs(z-a))*2;
            int cool=max_i(0,125-2*abs(z-b))*2;
            int fade=env*min_i(64,(GLASS_HALF-abs(y))*16)>>6;
            g->ribbon[x][y+GLASS_HALF]=rgb(((r*k/256+w+amber)*fade)>>10,
                ((v*k/256+w+amber/2+cool/3)*fade)>>10,((blue*k/256+w+cool)*fade)>>10);
        }
    }
}

unsigned muse_glass_period(muse_glass_t *g,uint32_t now,int x,int y,bool powered)
{
    if(abs(x-g->anchor_x)+abs(y-g->anchor_y)>32) {
        g->anchor_x=x;g->anchor_y=y;g->moving_ms=now;
    }
    if(powered || g->mode!=GLASS_HOME || now-g->moving_ms<1250) return 31;
    return 120;
}

/* A damped two-stage follower interpolates sensor samples. Vary angular
 * speed, width and refraction independently without tracing rays at flush. */
void muse_glass_frame(muse_glass_t *g,glass_mode_t mode,uint32_t ms,unsigned level,
                      int x_mg,int y_mg,uint32_t primary,uint32_t secondary,int wave_y)
{
    unsigned dt=ms-g->ms;
    bool reset=!g->mode || dt>400;
    g->mode=mode;g->ms=ms;g->wave_y=wave_y;
    if(mode==GLASS_OFF) return;
    if(!primary) primary=0x538aff;
    if(!secondary || secondary==primary) secondary=0xff68b6;
    if(mode==GLASS_SAVED) {primary=0x26efa3;secondary=0x59ffe1;}
    if(g->primary!=primary || g->secondary!=secondary) tint(g,primary,secondary);
    int target=level>255?255:(int)level;
    int alpha=reset?256:min_i(245,(int)dt*5);
    g->level=blend(g->level,target,target>(int)g->level?184:min_i(256,alpha/2));
    g->tilt_x=blend(g->tilt_x,max_i(-1000,min_i(1000,x_mg)),alpha);
    g->tilt_y=blend(g->tilt_y,max_i(-1000,min_i(1000,y_mg)),alpha);
    g->follow_x=blend(g->follow_x,g->tilt_x,alpha);
    g->follow_y=blend(g->follow_y,g->tilt_y,alpha);
    g->phase+=min_i(160,dt)*(mode==GLASS_BUSY?335:mode==GLASS_HOME?87:143);
    int phase=(g->phase>>8)&1023;
    if(g->ribbon_only) {
        if(muse_glass_wave(mode)) ribbon(g,(ms*5u/4u)&1023);
        return;
    }
    int tx=g->follow_x,ty=g->follow_y;
    int rot=(tx*5-ty*3)/15;
    int fx=tx/12,fy=ty/12;
    int amp=g->level/6;
    int stretch=50+wave(g,phase*2)/12-amp;
    int open=5+wave(g,phase*2+50)/92-amp/10;
    int fold=(1024+wave(g,phase-110))/10;
    for(int i=0;i<GLASS_ANGLES;i++) {
        int tilt=(wave(g,i)*fx+wave(g,i+256)*fy)>>10;
        int drift=wave(g,i*2-phase*3)>>5;
        int pulse=(wave(g,3*i-6*phase)*amp)>>10;
        int outer=i-2*phase-rot+tilt+drift+pulse;
        int inner=i-phase-rot+tilt/2-drift+pulse;
        inner+=(wave(g,inner)*stretch+wave(g,2*inner+phase)*fold)>>10;
        int shift=((open+2)*crest(wave(g,inner+256)))>>8;
        g->rays[i][0]=(uint16_t)(((unsigned)outer&1023)>>3)*80+10;
        g->rays[i][1]=(uint16_t)(((unsigned)inner&1023)>>3)*80+10+shift;
    }
    if(!g->panel_order && muse_glass_wave(mode)) ribbon(g,(ms*5u/4u)&1023);
}

static inline void apply(uint16_t *p,uint16_t px,bool swapped)
{
    /* Keep the original content over the light, including labels and badges. */
    uint16_t old=swapped?__builtin_bswap16(*p):*p;
    if(!(old&0xe71c)) *p=swapped?__builtin_bswap16(px):px;
}

void muse_glass_paint(const muse_glass_t *g,void *base,int stride,int x,int y,int width,int height,bool swapped)
{
    if(!g || g->mode==GLASS_OFF || !base || x<0 || y<0 || width<=0 || height<=0 ||
       width>g->w-x || height>g->h-y || stride<width*2 || (stride&1)) return;
    int mid=(g->w-GLASS_WAVE)/2;
    for(int j=y;j<y+height;j++) {
        uint16_t *line=(uint16_t *)((uint8_t *)base+(j-y)*stride);
        int bottom=j>=g->h/2;
        const glass_row_t *row=g->rows+(bottom?g->h-1-j:j);
        for(int right=0;!g->ribbon_only && right<2;right++) {
            int start=max_i(x,right?g->w-row->end:row->start);
            int end=min_i(x+width,right?g->w-row->start:row->end);
            unsigned flip=(right?511:0)^(bottom?1023:0);
            for(int i=start;i<end;i++) {
                unsigned sample=g->samples[row->offset+(right?g->w-1-i:i)-row->start];
                unsigned d=sample&63;
                unsigned ray=g->rays[(sample>>6)^flip][d>=4];
                apply(line+i-x,g->film[ray+d],swapped);
            }
        }
        int dy=j-g->wave_y+GLASS_HALF;
        if(muse_glass_wave(g->mode) && dy>=0 && dy<=GLASS_HALF*2) {
            for(int i=max_i(x,mid);i<min_i(x+width,mid+GLASS_WAVE);i++)
                apply(line+i-x,g->ribbon[i-mid][dy],swapped);
        }
    }
}
