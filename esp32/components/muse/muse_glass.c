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
    unsigned n=0;
    for(int y=0;y<h/2;y++) {
        glass_row_t *row=g->rows+y;
        row->offset=n;
        float dy=fmaxf(0,radius-y-.5f);
        for(int x=0;x<w/2;x++) {
            float dx=fmaxf(0,radius-x-.5f);
            float d=radius-sqrtf(dx*dx+dy*dy)-GLASS_INSET;
            if(d<0) continue;
            if(d>=GLASS_DEPTH) break;
            if(n>=GLASS_PIXELS) return false;
            if(row->offset==n) row->start=x;
            row->end=x+1;
            unsigned a=(unsigned)(atan2f(h-2*y-1,w-2*x-1)*(GLASS_ANGLES/6.28318531f));
            g->samples[n++]=(uint16_t)((min_i(255,a)<<6)|(unsigned)(2*d));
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

/* Rebuild the optical strip only when the outfit changes. The edge has
 * opposing white specular lobes. Beneath it two tapered caustics cross,
 * with a slight colour separation on either side of the focus. Distance
 * is in half pixels, at 1/16 resolution for subpixel highlights. */
static void tint(muse_glass_t *g,uint32_t p,uint32_t q)
{
    g->primary=p;g->secondary=q;
    for(int a=0;a<512;a++) {
        int t=2*a;
        int u=crest(wave(g,2*t+70)), v=crest(wave(g,3*t-85));
        int m=(1024+wave(g,t*3-310))>>3;
        int r=blend((p>>16)&255,(q>>16)&255,m);
        int b=blend(p&255,q&255,m);
        int green=blend((p>>8)&255,(q>>8)&255,m);
        int peak=max_i(96,max_i(r,max_i(green,b)));
        r=24+r*222/peak;green=25+green*228/peak;b=37+b*216/peak;
        int f=315+(wave(g,2*t+130)*160+wave(g,3*t-120)*86)/1024;
        int back=230+wave(g,3*t+146)*157/1024;
        int spec=u*u>>8;
        for(int d=0;d<64;d++) {
            int k,white,red,blue;
            if(d<14) {
                int x=d*16+8;
                int lip=48+wave(g,t*2+143)/48;
                int glass=lens(x-lip,106);
                int glint=lens(x-lip,32);
                k=(glass*(140+u)+lens(x-131,83)*(29+v/3))>>8;
                white=(glint*(25+spec*2)+lens(x-26,18)*u)>>8;
                red=glass*v>>10;
                blue=lens(x-lip-37,43)*(62+u)>>8;
            } else {
                int x=(d-14)*16+8;
                int focus=abs(x-f);
                int fringe=lens(focus,43);
                int core=lens(focus,108+u/2);
                int broad=lens(focus,286+u/3);
                int inner=lens(x-back,28+v/7);
                int light=53+(3*u+2*v)/4;
                int fade=min_i(min_i(256,x*3), (800-x)*2);
                int depth=(broad*148+core*111+fringe*38+inner*v/2)>>8;
                k=(depth*light*fade)>>16;
                white=((fringe*spec/2+inner*v/3)*fade)>>16;
                red=(lens(x-f+64,96)*v*fade)>>16;
                blue=(lens(x-f-62,86)*(50+u)*fade)>>16;
                /* A broad, low-intensity bloom recedes into OLED black. */
                k+=(lens(x-140,565)*(24+v/5)*fade)>>16;
            }
            g->film[a][d]=rgb((r*k>>8)+white+red,(green*k>>8)+white+blue/3,(b*k>>8)+white+blue);
        }
    }
}

bool muse_glass_wave(glass_mode_t mode) {return mode==GLASS_LISTEN || mode==GLASS_NOTE;}
static void ribbon(muse_glass_t *g,int phase)
{
    for(int x=0;x<GLASS_WAVE;x++) {
        int env=wave(g,x*512/(GLASS_WAVE-1));
        int amp=env*(22+(int)g->level/3)>>10;
        int a=wave(g,x*7+phase)*amp>>10;
        int b=wave(g,x*11-phase+168)*amp>>10;
        int r=blend(g->primary>>16,g->secondary>>16,x*256/GLASS_WAVE);
        int v=blend(g->primary>>8&255,g->secondary>>8&255,x*256/GLASS_WAVE);
        int blue=blend(g->primary&255,g->secondary&255,x*256/GLASS_WAVE);
        for(int y=-GLASS_HALF;y<=GLASS_HALF;y++) {
            int da=abs(y*16-a),db=abs(y*16-b);
            int k=(max_i(0,144-2*da)+max_i(0,122-2*db))*env>>10;
            int white=(max_i(0,22-da)*6+max_i(0,18-db)*5)*env>>10;
            g->ribbon[x][y+GLASS_HALF]=rgb((r*k>>8)+white,(v*k>>8)+white,(blue*k>>8)+white);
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
    g->phase+=min_i(160,dt)*(mode==GLASS_BUSY?146:mode==GLASS_HOME?19:42);
    int phase=(g->phase>>8)&1023;
    int tx=g->follow_x,ty=g->follow_y;
    int rot=(tx*4-ty*3)/19;
    int fx=tx/9,fy=ty/9;
    int amp=g->level/4;
    for(int i=0;i<GLASS_ANGLES;i++) {
        int tilt=(wave(g,i)*fx+wave(g,i+256)*fy)>>10;
        int drift=wave(g,i*2-phase*3)>>5;
        int pulse=(wave(g,4*i-7*phase)*amp)>>10;
        int outer=i+phase+rot+tilt+drift+pulse/2;
        int inner=i-2*phase-rot+tilt/2-drift+pulse;
        g->rays[i][0]=(uint16_t)(((unsigned)outer&1023)>>1<<6);
        g->rays[i][1]=(uint16_t)(((unsigned)inner&1023)>>1<<6);
    }
    if(muse_glass_wave(mode)) ribbon(g,(ms*2u)&1023);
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
        for(int right=0;right<2;right++) {
            int start=max_i(x,right?g->w-row->end:row->start);
            int end=min_i(x+width,right?g->w-row->start:row->end);
            unsigned flip=(right?511:0)^(bottom?1023:0);
            for(int i=start;i<end;i++) {
                unsigned sample=g->samples[row->offset+(right?g->w-1-i:i)-row->start];
                unsigned d=sample&63;
                unsigned ray=g->rays[(sample>>6)^flip][d>=14];
                apply(line+i-x,g->film[ray>>6][d],swapped);
            }
        }
        int dy=j-g->wave_y+GLASS_HALF;
        if(muse_glass_wave(g->mode) && dy>=0 && dy<=GLASS_HALF*2) {
            for(int i=max_i(x,mid);i<min_i(x+width,mid+GLASS_WAVE);i++)
                apply(line+i-x,g->ribbon[i-mid][dy],swapped);
        }
    }
}
