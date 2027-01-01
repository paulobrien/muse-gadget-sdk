// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "muse_glass.h"
#include <string.h>

/* Physical coordinates with exclusive upper bounds. The panel worker
 * owns the shadow. A session starts completely unseeded, so partial
 * refreshes can never expose content from an earlier screen. */
typedef struct { int x,y,w,h,at; } glass_window_t;
#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
#if defined(CONFIG_MUSE_BOARD_WAVESHARE_S3_175C) && CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
enum { EDGE_WINDOWS=40, EDGE_PIXELS=42000 };
#elif CONFIG_MUSE_AMOLED_BT_VOICE
enum { EDGE_WINDOWS=10, EDGE_PIXELS=44032 }; /* 8 windows, 43936 pixels */
#else
enum { EDGE_WINDOWS=40, EDGE_PIXELS=60000 };
#endif
typedef struct {
    muse_glass_t lens;
    glass_window_t win[EDGE_WINDOWS];
    int count, size, missing;
    unsigned epoch;
    uint16_t pixel[EDGE_PIXELS];
    uint8_t seeded[EDGE_PIXELS/8],ink[EDGE_PIXELS/8];
} glass_edge_t;

static inline bool glass_edge_init(glass_edge_t *e,int w,int h,int radius)
{
    if(!e || !muse_glass_init(&e->lens,w,h,radius)) return false;
    /* Each non-empty round window fits one four-row DMA buffer.
     * The two blank caps need no transfer. Mirror about the equator. */
    static const int circle[]={0,4,12,22,30,42,54,72,92,116,136,162,198,
                               268,304,330,350,374,394,412,426,436,444,454,462,466};
    static const int panel[]={0,34,50,398,414,448};
    if(!((w==466 && h==466) || (w==368 && h==448))) return false;
    const int *split=w==h?circle:panel;
    e->lens.panel_order=true;
    e->size=e->count=0;
    e->epoch=0;
    for(int k=0;split[k]<h;k++) {
        int y=split[k],end=split[k+1],lo=w,hi=0;
        for(int j=y;j<end;j++) {
            const glass_row_t *row=&e->lens.rows[j<h/2?j:h-1-j];
            if(row->end && row->start<lo) lo=row->start;
            if(row->end>hi) hi=row->end;
        }
        if(!hi) continue;
        lo&=~1;
        hi=(hi+1)&~1;
        int halves=hi>=w/2?1:2;
        for(int n=0;n<halves;n++) {
            int x=n?w-hi:lo,cols=halves==2?hi-lo:w-2*lo;
            int stop=e->size+cols*(end-y);
            if(e->count>=EDGE_WINDOWS || stop>EDGE_PIXELS) return false;
            e->win[e->count++]=(glass_window_t){x,y,cols,end-y,e->size};
            e->size=stop;
        }
    }
    return e->size>0;
}

/* Each cell holds either an immutable optical coordinate or an exact
 * foreground colour in wire order. Two bitmaps keep the states distinct,
 * including pure black and every valid coordinate. */
static inline uint16_t glass_edge_sample(const muse_glass_t *g,int x,int y)
{
    bool bottom=y>=g->h/2,right=x>=g->w/2;
    const glass_row_t *row=&g->rows[bottom?g->h-1-y:y];
    int dx=right?g->w-1-x:x;
    if(dx<row->start || dx>=row->end) return 0;
    unsigned s=g->samples[row->offset+dx-row->start];
    return (uint16_t)(s^((right?511:0)<<6)^((bottom?1023:0)<<6));
}

static inline uint16_t glass_edge_colour(const muse_glass_t *g,unsigned sample)
{
    if(!sample) return 0;
    unsigned d=sample&63;
    return g->film[g->rays[sample>>6][d>=4]+d];
}

static inline void glass_edge_fill(const glass_edge_t *e,uint16_t *dst,int start,int n)
{
    const uint16_t *p=e->pixel+start;
    for(int t=0;t<n;) {
        unsigned at=start+t, mask=e->ink[at>>3];
        int count=8-(at&7);
        if(count>n-t) count=n-t;
        /* Most of the perimeter is clear. Read the PSRAM bitmap once per
         * group, including partial groups at either end of a DMA piece. */
        if(!mask) {
            for(int end=t+count;t<end;t++) dst[t]=glass_edge_colour(&e->lens,p[t]);
        } else {
            for(int end=t+count;t<end;t++)
                dst[t]=(mask&(1u<<((start+t)&7)))?p[t]:glass_edge_colour(&e->lens,p[t]);
        }
    }
}

static inline void glass_edge_capture(glass_edge_t *e,unsigned epoch,uint16_t *src,
                                     int x,int y,int width,int height)
{
    if(epoch!=e->epoch) {
        memset(e->seeded,0,sizeof(e->seeded));
        e->epoch=epoch;
        e->missing=e->size;
    }
    for(int i=0;i<e->count;i++) {
        const glass_window_t *w=e->win+i;
        if(y>=w->y+w->h || y+height<=w->y || x>=w->x+w->w || x+width<=w->x) continue;
        int start=x>w->x?x:w->x,stop=x+width<w->x+w->w?x+width:w->x+w->w;
        int top=y>w->y?y:w->y,end=y+height<w->y+w->h?y+height:w->y+w->h;
        bool show=!e->missing && e->lens.mode!=GLASS_OFF;
        for(int j=top;j<end;j++) {
            int pos=w->at+(j-w->y)*w->w+(start-w->x);
            uint16_t *line=src+(j-y)*width+(start-x);
            for(int u=0;u<stop-start;u++) {
                unsigned at=pos+u,idx=at>>3,bit=1u<<(at&7);
                bool fresh=!(e->seeded[idx]&bit);
                if(fresh) {e->missing--;e->seeded[idx]|=bit;}
                if(line[u]) {
                    e->ink[idx]|=bit;
                    e->pixel[at]=line[u];
                } else {
                    if(fresh || (e->ink[idx]&bit)) {
                        e->ink[idx]&=~bit;
                        e->pixel[at]=glass_edge_sample(&e->lens,start+u,j);
                    }
                    if(show) line[u]=glass_edge_colour(&e->lens,e->pixel[at]);
                }
            }
        }
    }
}
