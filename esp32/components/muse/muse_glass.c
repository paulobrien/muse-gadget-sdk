// SPDX-License-Identifier: Apache-2.0
#include "muse_glass.h"
#include <math.h>
#include <string.h>

static int min_i(int a,int b) {return a<b?a:b;}
static int max_i(int a,int b) {return a>b?a:b;}
static int limit(int a) {return min_i(255,max_i(0,a));}
static uint16_t rgb(int r,int g,int b)
{
    return (uint16_t)(((limit(r)&248)<<8)|((limit(g)&252)<<3)|(limit(b)>>3));
}

/* Each row stores just the left strip. Mirror across both axes when
 * flushing. Pixel-centre distances give the same contour in every turn. */
bool muse_glass_init(muse_glass_t *g,int w,int h,int radius)
{
    if(!g || w<256 || h<256 || w>466 || h>466 || (w|h)&1 ||
       radius<GLASS_INSET+GLASS_DEPTH || radius>w/2 || radius>h/2) return false;
    memset(g,0,sizeof(*g));
    g->w=w;g->h=h;
    for(int i=0;i<256;i++) g->sine[i]=(int8_t)lroundf(127*sinf(i*0.024543693f));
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
            unsigned angle=(unsigned)(atan2f(h-2*y-1,w-2*x-1)*(GLASS_ANGLES/6.28318531f));
            g->samples[n++]=(uint16_t)((angle<<4)|(unsigned)d);
        }
    }
    return n>0;
}

bool muse_glass_wave(glass_mode_t mode) {return mode==GLASS_LISTEN || mode==GLASS_NOTE;}
static int wave(const muse_glass_t *g,int a) {return g->sine[(unsigned)a&255];}
static int peak(int v) {int p=(v+127)*(v+127)>>8;return p*p>>8;}

static void ribbon(muse_glass_t *g,int phase)
{
    /* Continuous envelope. The meter reflects energy, never stores PCM. */
    for(int x=0;x<GLASS_WAVE;x++) {
        int env=wave(g,x*128/(GLASS_WAVE-1));
        int amp=(env*(42+g->level*7/10))>>7;
        int y0=wave(g,x*2+phase)*amp/3260;
        int y1=wave(g,x+phase+90)*amp/3900;
        int lo=min_i(y0,y1),hi=max_i(y0,y1);
        const uint16_t *p=g->lut[16+x*96/GLASS_WAVE];
        for(int y=-GLASS_HALF;y<=GLASS_HALF;y++) {
            int dist=max_i(y-hi,lo-y);
            int d=dist>0 ? min_i(15,4+dist*3) : dist==0 ? 2 : 5;
            g->ribbon[x][y+GLASS_HALF]=p[d];
        }
    }
}

void muse_glass_frame(muse_glass_t *g,glass_mode_t mode,uint32_t ms,unsigned level,
                      int x_mg,int y_mg,uint32_t primary,uint32_t secondary,int wave_y)
{
    g->mode=mode;g->ms=ms;g->wave_y=wave_y;
    if(mode==GLASS_OFF) return;
    if(mode==GLASS_SAVED) {primary=0x26efa3;secondary=0x59ffe1;}
    if(!primary) primary=0x689dff;
    if(!secondary || secondary==primary) secondary=0xffb57f;
    int r=primary>>16&255,b=primary&255,v=primary>>8&255;
    int sr=secondary>>16&255,sb=secondary&255,sv=secondary>>8&255;
    int target=level>255?255:(int)level;
    g->level=(g->level*(target>(int)g->level?1:3)+target)/(target>(int)g->level?2:4);
    g->tilt_x+=(max_i(-1000,min_i(1000,x_mg))-g->tilt_x)/3;
    g->tilt_y+=(max_i(-1000,min_i(1000,y_mg))-g->tilt_y)/3;
    int phase=(int)((ms/(mode==GLASS_BUSY?5:mode==GLASS_HOME?62:16))&511);
    int brightness=mode==GLASS_HOME?115:mode==GLASS_BUSY?190:mode==GLASS_SAVED?220:145+g->level/2;
    /* Cool inner caustic, a narrow white glint and a warmer second lip. */
    static const uint8_t glow[16]={18,80,198,169,133,99,84,70,58,46,36,27,19,12,6,1};
    static const uint8_t shine[16]={18,88,188,66,21,7,3,1};
    for(int a=0;a<GLASS_ANGLES;a++) {
        int t=a*2;
        int tilt=(wave(g,t+64)*g->tilt_x+wave(g,t)*g->tilt_y)/3400;
        int caustic=peak(wave(g,2*t-phase+tilt));
        int glint=peak(wave(g,t+phase+tilt+70));
        int mix=127+wave(g,3*t+phase/2+tilt);
        int strength=(brightness*(76+caustic+glint/2))>>8;
        int cr=45+(r*(256-mix)+sr*mix)/310;
        int cg=46+(v*(256-mix)+sv*mix)/310;
        int cb=57+(b*(256-mix)+sb*mix)/310;
        for(int d=0;d<GLASS_DEPTH;d++) {
            int k=glow[d]*strength>>8;
            int white=shine[d]*(strength+glint/2)>>8;
            g->lut[a][d]=rgb((cr*k>>8)+white,(cg*k>>8)+white,
                             (cb*k>>8)+white+(d>=4 && d<7?k/5:0));
        }
    }
    if(muse_glass_wave(mode)) ribbon(g,(ms/4)&255);
}

static inline void apply(uint16_t *p,uint16_t px,bool swapped)
{
    /* Fill black and near-black only. Preserve text, avatar, controls
     * and the red capture outline. */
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
            unsigned flip=(right?63:0)^(bottom?127:0);
            for(int i=start;i<end;i++) {
                unsigned sample=g->samples[row->offset+(right?g->w-1-i:i)-row->start];
                apply(line+i-x,g->lut[(sample>>4)^flip][sample&15],swapped);
            }
        }
        int dy=j-g->wave_y+GLASS_HALF;
        if(muse_glass_wave(g->mode) && dy>=0 && dy<=GLASS_HALF*2) {
            for(int i=max_i(x,mid);i<min_i(x+width,mid+GLASS_WAVE);i++)
                apply(line+i-x,g->ribbon[i-mid][dy],swapped);
        }
    }
}
