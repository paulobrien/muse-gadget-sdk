// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "muse_glass.h"

/* Physical coordinates with exclusive upper bounds. The panel worker
 * owns the shadow. A session starts completely unseeded, so partial
 * refreshes can never expose content from an earlier screen. */
typedef struct { int x,y,w,h,at; } glass_window_t;
enum { EDGE_WINDOWS=28, EDGE_PIXELS=77000 };
typedef struct {
    muse_glass_t lens;
    glass_window_t win[EDGE_WINDOWS];
    int count, size, missing;
    unsigned epoch;
    uint32_t pixel[EDGE_PIXELS];
} glass_edge_t;

static inline bool glass_edge_init(glass_edge_t *e,int w,int h,int radius)
{
    if(!e || !muse_glass_init(&e->lens,w,h,radius)) return false;
    static const int circle[]={0,46,62,84,114,148,190,276,318,352,382,404,420,466};
    static const int panel[]={0,46,58,390,402,448};
    if(!((w==466 && h==466) || (w==368 && h==448))) return false;
    const int *split=w==h?circle:panel;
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
            for(int j=y;j<end;j++) {
                int bottom=j>=h/2;
                const glass_row_t *row=e->lens.rows+(bottom?h-1-j:j);
                for(int i=x;i<x+cols;i++) {
                    int right=i>=w/2, dx=right?w-1-i:i;
                    unsigned value=0;
                    if(dx>=row->start && dx<row->end) {
                        unsigned s=e->lens.samples[row->offset+dx-row->start];
                        unsigned a=(s>>6)^(right?511:0)^(bottom?1023:0);
                        /* 512 directions, 64 depths. Reserve zero for a
                         * border pixel that must pass through unchanged. */
                        value=((a>>1)<<6)|(s&63);
                    }
                    e->pixel[e->size++]=value;
                }
            }
        }
    }
    return e->size>0;
}

/* Low 15 bits contain the immutable optical coordinate. Bit 15 means
 * LVGL supplied this pixel in this session, high bits hold its RGB565. */
static inline uint16_t glass_edge_colour(const muse_glass_t *g,uint32_t p)
{
    unsigned sample=p&32767;
    if((p>>16) || !sample) return p>>16;
    unsigned d=sample&63;
    return __builtin_bswap16(g->film[g->rays[sample>>6<<1][d>=4]+d]);
}

static inline void glass_edge_capture(glass_edge_t *e,unsigned epoch,uint16_t *src,
                                     int x,int y,int width,int height)
{
    if(epoch!=e->epoch) {
        for(int i=0;i<e->size;i++) e->pixel[i]&=32767;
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
            uint32_t *p=e->pixel+w->at+(j-w->y)*w->w+(start-w->x);
            uint16_t *line=src+(j-y)*width+(start-x);
            for(int u=0;u<stop-start;u++) {
                uint32_t prev=p[u];
                if(!(prev&32768)) e->missing--;
                p[u]=(prev&32767)|32768|((uint32_t)line[u]<<16);
                if(show) line[u]=glass_edge_colour(&e->lens,p[u]);
            }
        }
    }
}
