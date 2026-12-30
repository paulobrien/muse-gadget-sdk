// SPDX-License-Identifier: Apache-2.0
// Volatile personal wake phrase. Same feature and streaming DTW as
// experiments/wake-word/matcher.mjs. All scratch lives in the caller's arena.
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>

enum { PH_LEN = 90, PH_TAKE = 115, PH_DIM = 12, PH_N = 3 };
typedef struct { int8_t v[PH_DIM]; float power; } ph_frame;
typedef struct {
    ph_frame v[PH_LEN];
    int len;
    float row[3][PH_LEN+1], prior[PH_LEN+1];
} ph_example;
typedef struct {
    ph_example ex[PH_N];
    ph_frame take[PH_TAKE];
    int count, pos, index;
    float cutoff;
    float x[512], y[512], win[400], re[256], im[256], bin[256], dct[12][24];
    int16_t pcm[401];
} ph_matcher;

static void ph_reset(ph_matcher *m)
{
    m->pos = m->index = 0;
    memset(m->pcm, 0, sizeof(m->pcm));
    for (int k=0; k<PH_N; k++) {
        ph_example *t = &m->ex[k];
        for (int j=1; j<=PH_LEN; j++) {
            t->prior[j] = 1000;
            for (int r=0; r<3; r++) t->row[r][j] = 1000;
        }
    }
}

static void ph_init(ph_matcher *m)
{
    const float tau = 6.28318531f;
    memset(m, 0, sizeof(*m));
    for (int i=0; i<400; i++) m->win[i] = .54f - .46f*cosf(tau*i/399);
    for (int i=0; i<256; i++) {
        m->re[i] = cosf(tau*i/512);
        m->im[i] = -sinf(tau*i/512);
        m->bin[i] = logf((700.f + i*31.25f)/825.f) * (25.f/logf(8200.f/825.f));
    }
    for (int i=0; i<12; i++)
        for (int j=0; j<24; j++) m->dct[i][j] = cosf(tau*(i+1)*(j+.5f)/48);
    ph_reset(m);
}

static ph_frame ph_extract(ph_matcher *m, const int16_t *pcm)
{
    memmove(m->pcm, m->pcm+320, 81*sizeof(int16_t));
    memcpy(m->pcm+81, pcm, 320*sizeof(int16_t));
    float *x = m->x, *y = m->y;
    ph_frame f = {0};
    memset(y, 0, sizeof(m->y));
    memset(x, 0, sizeof(m->x));
    for (int i=0,j=0; i<400; i++) {
        float a = m->pcm[i+1]/32768.f;
        f.power += a*a;
        x[j] = m->win[i]*(a-.97f*m->pcm[i]/32768.f);
        int mask=256;
        while (j & mask) { j ^= mask; mask >>= 1; }
        j |= mask;
    }
    for (int n=1; n<512; n*=2) {
        for (int i=0; i<512; i+=2*n) {
            for (int j=0,k=0; j<n; j++,k+=256/n) {
                int a=i+j,b=a+n;
                float u=m->re[k]*x[b]-m->im[k]*y[b];
                float v=m->re[k]*y[b]+m->im[k]*x[b];
                x[b]=x[a]-u; y[b]=y[a]-v;
                x[a]+=u; y[a]+=v;
            }
        }
    }
    float spec[26]={0};
    for (int i=1; i<256; i++) {
        float bin=m->bin[i];
        if (bin<0 || bin>=25) continue;
        int j=(int)bin;
        float p=x[i]*x[i]+y[i]*y[i];
        spec[j]+=p*(1-(bin-j));
        spec[j+1]+=p*(bin-j);
    }
    float sum=1e-7f;
    for (int i=1; i<=24; i++) sum+=spec[i];
    for (int i=1; i<=24; i++) spec[i]=logf(.0001f+spec[i]/sum);
    float vec[12]={0}, norm=1e-6f;
    for (int i=0; i<12; i++) {
        for (int j=0; j<24; j++) vec[i]+=spec[j+1]*m->dct[i][j];
        norm+=vec[i]*vec[i];
    }
    float scale=100/sqrtf(norm);
    for (int i=0; i<12; i++) f.v[i]=(int8_t)roundf(vec[i]*scale);
    return f;
}

static float ph_step(ph_matcher *m, ph_frame f, int skip)
{
    float a=1000, b=1000;
    int ix=m->index;
    m->index=(ix+1)%3;
    for (int k=0; k<m->count; k++) {
        if (k==skip) continue;
        ph_example *e=&m->ex[k];
        float *row=e->row[ix], *prev=e->row[(ix+2)%3], *older=e->row[(ix+1)%3];
        float last=1000;
        for (int j=1; j<=e->len; j++) {
            int sum=0;
            for (int i=0; i<PH_DIM; i++) {
                int delta=e->v[j-1].v[i]-f.v[i];
                sum+=delta*delta;
            }
            float d=f.power<.00004f ? 1.f : sum*.00005f;
            float score=prev[j-1]+d;
            float slow=older[j-1]+(e->prior[j]+d)*.5f+.025f;
            if (slow<score) score=slow;
            if (j>=2) {
                float fast=prev[j-2]+last+d+.05f;
                if (fast<score) score=fast;
            }
            row[j]=score;
            last=e->prior[j]=d;
        }
        float score=row[e->len]/e->len;
        if (score<a) { b=a; a=score; }
        else if (score<b) b=score;
    }
    return (a+b)*.5f;
}

// Trim the prompt's quiet edges. Reject silence, taps and continuous noise.
static int ph_enrol(ph_matcher *m)
{
    if (m->count>=PH_N || m->pos<16) return -1;
    float peak=0;
    for (int i=0; i<m->pos; i++) if (m->take[i].power>peak) peak=m->take[i].power;
    if (peak<.004f) return -1;
    int lo=0, hi=m->pos;
    float gate=peak*.005f;
    while (lo<hi && m->take[lo].power<=gate) lo++;
    while (hi>lo && m->take[hi-1].power<=gate) hi--;
    if (hi-lo<16 || hi-lo>PH_LEN) return -2;
    ph_example *e=&m->ex[m->count++];
    e->len=hi-lo;
    memcpy(e->v, m->take+lo, e->len*sizeof(ph_frame));
    memset(m->take, 0, sizeof(m->take));
    if (m->count==PH_N) {
        float worst=0;
        for (int i=0; i<PH_N; i++) {
            ph_reset(m);
            float best=1000;
            for (int j=0; j<m->ex[i].len; j++) {
                float score=ph_step(m,m->ex[i].v[j],i);
                if (score<best) best=score;
            }
            if (best>worst) worst=best;
        }
        m->cutoff=fminf(.155f,fmaxf(.034f,worst*1.16f+.006f));
    }
    ph_reset(m);
    return m->count;
}
