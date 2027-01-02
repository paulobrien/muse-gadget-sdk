/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include "muse_avatar_motion.h"
#include "muse_avatar_fade.h"
#include "muse_mem.h"
#include "muse_vdec.h"
#include "muse_vstream.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "freertos/idf_additions.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PACK_FILE "/files/.muse-avatar-v1/motion.dat"
#define PACK_TMP "/files/.muse-avatar-v1/motion.tmp"
/* PSRAM left free for the rest of the firmware. Online with the wake word, the
 * Waveshare 1.75C idles at 1.07-1.39 MB free: a 1 MiB reserve plus the decoder's
 * old fixed 768 KiB margin never fit there, so clips played only in the seconds
 * after boot. */
#define RESERVE (512*1024)
#define MOTION_STACK_BYTES 6144
#if CONFIG_MUSE_ENHANCED_UI
/* An online S3-18 can have 54 KiB of DMA-capable SRAM before task
 * creation. Count the stack and task overhead once in the 48 KiB budget.
 * Recheck inside the task, keeping 8 KiB above tinyh264's 32 KiB floor. */
#define MOTION_SRAM_MIN (40*1024)
#else
#define MOTION_SRAM_MIN (48*1024)
#endif
/* How long a pause keeps the decoder and pack: briefly for a trip to Settings,
 * longer during a voice call, whose listening and speaking pauses come between
 * short working turns that reloading the pack from flash would miss. */
#define HOLD_US 5000000
#define CALL_HOLD_US 60000000
typedef struct { muse_avatar_image_t view; unsigned refs; int clip; unsigned epoch; } frame_t;
static portMUX_TYPE s_guard=portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_source[32],s_binding[32];
static bool s_bound;
static unsigned s_epoch=1;
static frame_t *s_frame;
#if CONFIG_MUSE_AMOLED_BT_VOICE
/* Only frames with zero readers may enter this single-entry recycle slot. */
static frame_t *s_spare;
static bool s_recycle;
#endif
static atomic_uint s_yields;
static atomic_bool s_enabled=true,s_running,s_failed,s_installing;
static atomic_bool s_swiping;
static atomic_int s_want=-1;
static atomic_int s_finished=-1;
static atomic_uint s_preview;
static atomic_int_fast64_t s_preview_until;
static atomic_int_fast64_t s_last_ui;
static atomic_uint s_ui_frames;
static atomic_int_fast64_t s_retry_after;
static uint32_t s_seen_revision;
void muse_avatar_motion_seen(uint32_t revision) {
    if(revision!=s_seen_revision) {s_seen_revision=revision;atomic_fetch_add(&s_ui_frames,1);}
}
static atomic_uint s_frames,s_errors,s_dec_us,s_peak_us,s_loaded,s_allocated,s_late,s_decoded,s_skipped;
static atomic_uint s_coverage;
static atomic_uint s_call_frames;
#if CONFIG_MUSE_ENHANCED_UI
/* Volatile trial setting. Zero restores the usual audio-only pause. */
static atomic_uint s_call_fps=8;
bool muse_avatar_motion_set_call_fps(unsigned fps) {
    if(fps!=0 && fps!=6 && fps!=8)return false;
    atomic_store(&s_call_fps,fps);
    return true;
}
static unsigned call_fps(void) {return atomic_load(&s_call_fps);}
#else
static unsigned call_fps(void) {return 0;}
#endif
static bool voice_phase(muse_mode_t mode) {
    return mode==MUSE_MODE_LISTENING || mode==MUSE_MODE_SPEAKING;
}
static unsigned voice_rate(muse_mode_t mode) {
    return voice_phase(mode) && muse_voice_animating()?call_fps():0;
}
static uint8_t *s_upload;
static size_t s_upload_size,s_upload_offset;
static uint8_t s_upload_source[32],s_upload_binding[32];
static unsigned s_upload_epoch;
static atomic_flag s_upload_guard=ATOMIC_FLAG_INIT;
static TimerHandle_t s_upload_timer;
static int64_t s_upload_deadline;
static void upload_lock(void) {while(atomic_flag_test_and_set(&s_upload_guard))vTaskDelay(1);}
static void upload_unlock(void) {atomic_flag_clear(&s_upload_guard);}
static bool voice_busy(void) {
    muse_mode_t mode=muse_state_mode(NULL);
    return muse_voice_in_call() || mode==MUSE_MODE_LISTENING || mode==MUSE_MODE_SPEAKING || mode==MUSE_MODE_THINKING;
}
static uint32_t s_revision=0x80000000u;

static bool keys(uint8_t source[32],uint8_t binding[32],unsigned *epoch) {
    portENTER_CRITICAL(&s_guard);
    bool ok=s_bound;
    if(ok) { memcpy(source,s_source,32);memcpy(binding,s_binding,32); }
    *epoch=s_epoch;
    portEXIT_CRITICAL(&s_guard);return ok;
}
static bool current(unsigned epoch) {
    portENTER_CRITICAL(&s_guard);bool ok=s_bound && s_epoch==epoch;portEXIT_CRITICAL(&s_guard);
    return ok && atomic_load(&s_enabled) && muse_avatar_personal_allowed();
}
static void release_frame(const muse_avatar_image_t *view) {
    frame_t *f=(frame_t *)view;
    portENTER_CRITICAL(&s_guard);
    bool last=--f->refs==0;
#if CONFIG_MUSE_AMOLED_BT_VOICE
    if(last && s_recycle && f->epoch==s_epoch && !s_spare) {
        s_spare=f;
        last=false;
    }
#endif
    portEXIT_CRITICAL(&s_guard);
    if(last) { heap_caps_free((void *)f->view.data.pixels);heap_caps_free(f); }
}
static void publish(frame_t *f) {
    portENTER_CRITICAL(&s_guard);frame_t *old=s_frame;s_frame=f;portEXIT_CRITICAL(&s_guard);
    if(old) release_frame(&old->view);
}
const muse_avatar_image_t *muse_avatar_motion_acquire(void) {
    if(!muse_avatar_personal_allowed()) return NULL;
    if (atomic_load(&s_want)<0 && !(atomic_load(&s_coverage)&1u)) return NULL;
    portENTER_CRITICAL(&s_guard);
    frame_t *f=s_frame;
    if(!s_bound || !atomic_load(&s_enabled) || !f || f->epoch!=s_epoch) f=NULL;
    if(f) f->refs++;
    portEXIT_CRITICAL(&s_guard);return f?&f->view:NULL;
}
void muse_avatar_motion_bind(const uint8_t source[32],const uint8_t binding[32]) {
    frame_t *old=NULL;
    portENTER_CRITICAL(&s_guard);
    bool bound=source && binding;
    if(bound!=s_bound || (bound && (memcmp(source,s_source,32)||memcmp(binding,s_binding,32)))) {
        s_bound=bound;s_epoch++;
        old=s_frame;s_frame=NULL;
        if(bound) {memcpy(s_source,source,32);memcpy(s_binding,binding,32);}
        atomic_store(&s_failed,false);atomic_store(&s_coverage,0);
    }
    portEXIT_CRITICAL(&s_guard);
    if(old)release_frame(&old->view);
}
void muse_avatar_motion_swiping(bool active) { atomic_store(&s_swiping, active); }

void muse_avatar_motion_enable(bool enabled) { atomic_store(&s_enabled,enabled); if(!enabled) {atomic_store(&s_want,-1);publish(NULL);} else {atomic_store(&s_failed,false);atomic_store(&s_retry_after,0);} }
static uint8_t *load_pack(const uint8_t source[32],const uint8_t binding[32],muse_avatar_pack_t *p,bool *low_memory) {
#if defined(MUSE_AVATAR_BUILTIN_PACK)
    /* A development pack built into the app (MUSE_AVATAR_ANIMATIONS_PACK).
     * It has no paired-VM binding and plays whatever the current avatar, so
     * neither its source nor a binding is checked; the parse still validates
     * every length and CRC before the decoder sees a byte. */
    extern const uint8_t pack_start[] asm("_binary_avatar_motion_mav_start");
    extern const uint8_t pack_end[] asm("_binary_avatar_motion_mav_end");
    size_t size=(size_t)(pack_end-pack_start);
    (void)source;(void)binding;
    uint8_t *data=size>96 && size<=MUSE_AVATAR_PACK_MAX &&
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>size+RESERVE?
        heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT):NULL;
    if(!data) {if(low_memory)*low_memory=true;return NULL;}
    memcpy(data,pack_start,size);
    if(!muse_avatar_pack_parse(data,size,data+28,p)) {heap_caps_free(data);return NULL;}
    return data;
#else
    if(!muse_avatar_files_mount()) return NULL;
    FILE *f=fopen(PACK_FILE,"rb");if(!f)return NULL;
    uint8_t stored_binding[32];
    bool ok=!fseek(f,0,SEEK_END);long length=ok?ftell(f):-1;
    ok=ok && length>96 && length<=MUSE_AVATAR_PACK_MAX+32 && !fseek(f,0,SEEK_SET);
    size_t size=ok?(size_t)length-32:0;
    if(ok) ok=fread(stored_binding,1,32,f)==32 && !memcmp(stored_binding,binding,32);
    uint8_t *data=ok && heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>size+RESERVE?
        heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT):NULL;
    if(ok && !data && low_memory)*low_memory=true;
    ok=data && fread(data,1,size,f)==size && !ferror(f);
    fclose(f);
    if(ok) ok=muse_avatar_pack_parse(data,size,source,p);
    if(!ok) {heap_caps_free(data);return NULL;}
    return data;
#endif
}
/* The decoder and the background flood fill use this buffer at different times.
 * Budget the same size we allocate, including the enhanced matte queue. */
static size_t workspace_bytes(int w,int h) {
    size_t n=MUSE_AVATAR_FRAME_MAX;
#if CONFIG_MUSE_ENHANCED_UI && CONFIG_MUSE_AVATAR_WHITE_MATTE
    size_t queue=(size_t)w*h*sizeof(uint16_t);
    if(queue>n)n=queue;
#else
    (void)w;(void)h;
#endif
    return n;
}
/* Two YUV 4:2:0 pictures and two RGB565 frames, plus shared workspace. */
static size_t decoder_bytes(int w,int h) {return (size_t)w*h*7+workspace_bytes(w,h);}
static uint16_t rgb(int y,int u,int v) {
    int c=298*(y-16),r=(c+409*(v-128)+128)>>8,g=(c-100*(u-128)-208*(v-128)+128)>>8,b=(c+516*(u-128)+128)>>8;
    r=r<0?0:r>255?255:r;g=g<0?0:g>255?255:g;b=b<0?0:b>255?255:b;
    return (uint16_t)(((r&248)<<8)|((g&252)<<3)|(b>>3));
}
unsigned muse_avatar_motion_cached_coverage(const uint8_t source[32],const uint8_t binding[32]) {
    muse_avatar_pack_t pack;
    bool low_memory=false;
    uint8_t *bytes=load_pack(source,binding,&pack,&low_memory);
    if(low_memory && muse_avatar_motion_playing()) {
        /* A busy decoder can crowd out the cache check. Retry without it
         * before treating an installed animation as a cache miss. */
        if(muse_avatar_motion_yield(true)) bytes=load_pack(source,binding,&pack,NULL);
        muse_avatar_motion_yield(false);
    }
    if(!bytes)return 0;
    heap_caps_free(bytes);
    return pack.coverage;
}
#if CONFIG_MUSE_ENHANCED_UI && CONFIG_MUSE_AVATAR_WHITE_MATTE
/* The enhanced canvas is black. A paused call can keep the last video frame,
 * so composite its white surround before publication, never in the UI. */
static inline bool paper_white(uint16_t p) {
    return (p>>11)>=29 && ((p>>5)&63)>=58 && (p&31)>=29;
}
static inline void visit_white(uint16_t *p,uint16_t *queue,unsigned *tail,unsigned i) {
    if(paper_white(p[i])) {
        p[i]=0; /* Mark on enqueue so no pixel can enter the queue twice. */
        queue[(*tail)++]=(uint16_t)i;
    }
}
static void black_surround(uint16_t *p,unsigned w,unsigned h,uint16_t *queue) {
    /* Pack validation caps both dimensions at 240, so every index fits. */
    unsigned n=w*h;
    if(!paper_white(p[0]) || !paper_white(p[w-1]) ||
       !paper_white(p[n-w]) || !paper_white(p[n-1])) return;
    unsigned white=0;
    for(unsigned x=0;x<w;x++) white+=paper_white(p[x])+paper_white(p[n-w+x]);
    for(unsigned y=1;y+1<h;y++) white+=paper_white(p[y*w])+paper_white(p[y*w+w-1]);
    /* Leave room for a character overlapping the lower edge. */
    if(white*4 < 3*(2*w+2*h-4)) return;
    unsigned tail=0;
    for(unsigned x=0;x<w;x++) {
        visit_white(p,queue,&tail,x);
        visit_white(p,queue,&tail,n-w+x);
    }
    for(unsigned y=1;y+1<h;y++) {
        visit_white(p,queue,&tail,y*w);
        visit_white(p,queue,&tail,y*w+w-1);
    }
    for(unsigned head=0;head<tail;head++) {
        unsigned i=queue[head],x=i%w;
        if(x) visit_white(p,queue,&tail,i-1);
        if(x+1<w) visit_white(p,queue,&tail,i+1);
        if(i>=w) visit_white(p,queue,&tail,i-w);
        if(i+w<n) visit_white(p,queue,&tail,i+w);
    }
}
#if CONFIG_MUSE_S3_CONVERSATION
static void fade_movie_edges(uint16_t *pixels,int w,int h) {
    // Constant, narrow smoothstep ramps. No per-frame edge detection to flicker.
    static const unsigned char side[5]={0,27,90,166,229};
    static const unsigned char hem[12]={0,5,19,40,66,96,128,160,190,216,237,251};
    for(int y=0;y<h;y++) {
        unsigned v=y<5?side[y]:h-1-y<12?hem[h-1-y]:256;
        for(int x=0;x<w;x++) {
            if(v==256 && x==5)x=w-5;
            unsigned u=x<5?side[x]:x>=w-5?side[w-1-x]:256;
            unsigned vertical=v;
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C || CONFIG_MUSE_BOARD_WAVESHARE_S3_18
            /* Hands reach the bottom at either side of the source frame.
             * Use the short side ramp there, blending across the sleeves
             * into the longer centre fade. No frame-dependent thresholds. */
            if(w>=12 && y>=h-12) {
                int edge=x<w/2?x:w-1-x;
                int t=(edge-w/6)*256/(w/6);
                if(t<0)t=0;
                if(t>256)t=256;
                unsigned hand=h-1-y<5?side[h-1-y]:256;
                vertical=(hand*(256-t)+v*t+128)>>8;
            }
#endif
            unsigned a=(vertical*u+128)>>8;
            uint16_t *p=pixels+y*w+x;
            *p=muse_avatar_fade_rgb565(*p,a);
        }
    }
}
#endif
#endif
static frame_t *make_frame(const muse_pic_t *pic,int w,int h,int clip,unsigned epoch,uint8_t *scratch) {
    if(!pic->y || !pic->u || !pic->v || pic->w!=w || pic->h!=h || pic->y_stride<w || pic->c_stride<w/2) return NULL;
    frame_t *f=NULL;
#if CONFIG_MUSE_AMOLED_BT_VOICE
    portENTER_CRITICAL(&s_guard);
    s_recycle=true;
    f=s_spare;
    s_spare=NULL;
    portEXIT_CRITICAL(&s_guard);
    if(f && (f->epoch!=epoch || f->view.data.width!=w || f->view.data.height!=h)) {
        heap_caps_free((void *)f->view.data.pixels);
        heap_caps_free(f);
        f=NULL;
    }
#endif
    if(!f) f=heap_caps_calloc(1,sizeof(*f),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    uint16_t *pixels=f?(uint16_t *)f->view.data.pixels:NULL;
    if(f && !pixels) pixels=heap_caps_malloc((size_t)w*h*2,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!pixels) {heap_caps_free(f);return NULL;}
    for(int y=0;y<h;y++) for(int x=0;x<w;x++)
        pixels[(size_t)y*w+x]=rgb(pic->y[(size_t)y*pic->y_stride+x],pic->u[(size_t)(y/2)*pic->c_stride+x/2],pic->v[(size_t)(y/2)*pic->c_stride+x/2]);
#if CONFIG_MUSE_ENHANCED_UI && CONFIG_MUSE_AVATAR_WHITE_MATTE
    /* The decoder input can be reused after copying the complete picture. */
    black_surround(pixels,w,h,(uint16_t *)scratch);
#if CONFIG_MUSE_S3_CONVERSATION
    fade_movie_edges(pixels,w,h);
#endif
#else
    (void)scratch;
#endif
    f->view=(muse_avatar_image_t){.data={pixels,w,h},.revision=++s_revision,.release=release_frame};
    f->refs=1;f->clip=clip;f->epoch=epoch;return f;
}
bool muse_avatar_motion_yield(bool yield) {
    /* Counted: the identity probe and the sync worker can overlap, and one
     * finishing must not restart playback under the other. */
    if(!yield) {
        unsigned held=atomic_load(&s_yields);
        while(held && !atomic_compare_exchange_weak(&s_yields,&held,held-1)) {}
        return true;
    }
    atomic_fetch_add(&s_yields,1);
    /* The worker checks between pictures and in its pauses; a decode in
     * flight finishes first. Bounded: sync proceeds either way. */
    for(int i=0;i<300 && atomic_load(&s_running);i++) vTaskDelay(pdMS_TO_TICKS(10));
    return !atomic_load(&s_running);
}
bool muse_avatar_motion_playing(void) { return atomic_load(&s_running); }

/* Worker, or app task with the worker parked. At a normal pause keep
 * the last frame. Under pressure
 * detach it too, without recycling it or invalidating a display reader. */
static bool release_cached_frames(bool drop_picture) {
    frame_t *picture=NULL,*spare=NULL;
    portENTER_CRITICAL(&s_guard);
#if CONFIG_MUSE_AMOLED_BT_VOICE
    s_recycle=false;
    spare=s_spare;
    s_spare=NULL;
#endif
    if(drop_picture) {picture=s_frame;s_frame=NULL;}
    portEXIT_CRITICAL(&s_guard);
    bool had=picture || spare;
    if(spare) {
        heap_caps_free((void *)spare->view.data.pixels);
        heap_caps_free(spare);
    }
    if(picture) {
        /* We still own the publication reference. Give the current refresh
         * time to finish, but never stall the worker waiting for a reader. */
        for(unsigned i=0;i<pdMS_TO_TICKS(100);i++) {
            portENTER_CRITICAL(&s_guard);
            bool pinned=picture->refs>1;
            portEXIT_CRITICAL(&s_guard);
            if(!pinned)break;
            vTaskDelay(1);
        }
        release_frame(&picture->view);
    }
    return had;
}

void muse_avatar_motion_drop_picture(void) {
    /* A counted hold blocks new workers. Readers of the detached frame still
     * own their references, even if a panel refresh takes more than 100 ms. */
    if(atomic_load(&s_yields) && !atomic_load(&s_running))release_cached_frames(true);
}

/* The decoder and workspace have already been freed. A validated pack
 * that fit at cold start may now be crowded out by the retained picture.
 * Only retry an allocation failure, never a bad binding or corrupt pack. */
static uint8_t *load_worker_pack(const uint8_t source[32],const uint8_t binding[32],
                                 unsigned epoch,muse_avatar_pack_t *pack) {
    bool low=false;
    uint8_t *bytes=load_pack(source,binding,pack,&low);
    if(!bytes && low && release_cached_frames(true) && current(epoch) && !atomic_load(&s_yields)) {
        low=false;
        bytes=load_pack(source,binding,pack,&low);
    }
    if(!bytes && !low && current(epoch))atomic_store(&s_failed,true);
    return bytes;
}

static void run(void *arg) {
    (void)arg;
    uint8_t source[32],binding[32];unsigned epoch=0;
    muse_avatar_pack_t pack={0};uint8_t *bytes=NULL,*scratch=NULL;
    muse_vdec_t *dec=NULL;int clip=-1;uint32_t cursor=0,frame=0;
    int64_t due=0,paused_since=0,last_pub=0,voice_next=0;
    bool idle_stop=false,reload=false;
    int resident=-1;
    for(;;) {
        unsigned wanted_epoch;bool bound=keys(source,binding,&wanted_epoch);
        if(!bound || !atomic_load(&s_enabled) || !muse_avatar_personal_allowed()) break;
        if(atomic_load(&s_yields)) { epoch=wanted_epoch; idle_stop=true; break; }
        if(wanted_epoch!=epoch || reload) {
            reload=false;
            muse_vdec_close(dec);dec=NULL;heap_caps_free(bytes);bytes=NULL;clip=-1;
            heap_caps_free(scratch);scratch=NULL;
            atomic_store(&s_loaded,0);atomic_store(&s_allocated,0);epoch=wanted_epoch;
            resident=-1;
            bytes=load_worker_pack(source,binding,epoch,&pack);
            if(!bytes)break;
            if(!current(epoch) || atomic_load(&s_yields))continue;
            atomic_store(&s_coverage,pack.coverage);atomic_store(&s_loaded,(unsigned)pack.size);
        }
        int want=atomic_load(&s_want);
        int64_t now=esp_timer_get_time();
        muse_mode_t mode=muse_state_mode(NULL);
        unsigned fps=voice_rate(mode);
        bool paused=atomic_load(&s_swiping) || muse_state_asleep() || now-atomic_load(&s_last_ui)>200000 || want<0 ||
                    (voice_phase(mode) && !fps) || mode==MUSE_MODE_OFF || atomic_load(&s_installing);
        if(paused) {
            if(!paused_since)paused_since=now;
            /* Freeze in place during a short trip to Settings. Retain the
             * decoder cursor, and do not expose the different still image. */
            if(now-paused_since>(muse_voice_animating()?CALL_HOLD_US:HOLD_US) || muse_state_asleep()) {idle_stop=true;break;}
            vTaskDelay(pdMS_TO_TICKS(40));continue;
        }
        if(paused_since)due=now;
        paused_since=0;
        if(want>=MUSE_AVATAR_CLIPS || !(pack.coverage&(1u<<want))) {vTaskDelay(pdMS_TO_TICKS(40));continue;}
        /* Pace the decoder itself. Discarding RGB output alone still costs
         * a full H.264 decode. Keep every reference and slow the source clock.
         * Check again in at most 20 ms for sleep, a new clip or a voice change. */
        if(fps && now<voice_next) {
            int64_t ms=(voice_next-now+999)/1000;
            TickType_t ticks=pdMS_TO_TICKS(ms>20?20:ms);
            vTaskDelay(ticks?ticks:1);
            continue;
        }
        if(fps || voice_next)due=0;
        if(!fps)voice_next=0;
        if(want!=clip || !dec) {
            bool different=want!=clip;
            muse_vdec_close(dec);dec=NULL;
            size_t workspace=workspace_bytes(pack.width,pack.height);
            size_t need=RESERVE+decoder_bytes(pack.width,pack.height)-(scratch?workspace:0);
            /* Keep the validated clip across loops on memory-constrained boards.
             * Reload and validate the full pack only on a change of pose. */
            if(resident>=0 && resident!=want) {reload=true;continue;}
            if(heap_caps_get_free_size(MUSE_SIMD_CAPS)<MOTION_SRAM_MIN)break;
            size_t available=heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            /* Shrink in place only if it can actually admit this decoder.
             * A full pack that fits avoids another flash read at the next pose. */
            if(resident<0 && available<need && need-available<=pack.size-pack.clip[want].bytes) {
                muse_avatar_clip_t *selected=&pack.clip[want];
                memmove(bytes,bytes+selected->offset,selected->bytes);
                uint8_t *smaller=heap_caps_realloc(bytes,selected->bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
                if(smaller) {bytes=smaller;pack.size=selected->bytes;}
                pack.data=bytes;
                selected->offset=0;
                resident=want;
                atomic_store(&s_loaded,(unsigned)pack.size);
            }
            if(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)<need ||
               heap_caps_get_free_size(MUSE_SIMD_CAPS)<MOTION_SRAM_MIN) break;
            if(!scratch) scratch=heap_caps_malloc(workspace,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
            if(!scratch) {atomic_store(&s_failed,true);break;}
            dec=muse_vdec_open(MUSE_VIDEO_CODEC_H264,pack.width,pack.height);
            if(!dec) {atomic_store(&s_failed,true);break;}
            muse_vdec_limit_refs(dec,1);
            clip=want;cursor=0;frame=0;if(different)due=0;
        }
        const uint8_t *data;uint32_t size;
        if(frame==pack.clip[clip].frames) {
            /* No prediction across loop boundaries; every clip starts with an IDR. */
            if(!pack.clip[clip].loop) {
                atomic_store(&s_finished,clip);
                int old=clip;
                atomic_compare_exchange_strong(&s_want,&old,(pack.coverage&1u)?MUSE_CLIP_IDLE:-1);
                muse_vdec_close(dec);dec=NULL;clip=-1;
                vTaskDelay(1);
                continue;
            }
            muse_vdec_close(dec);dec=NULL;continue;
        }
        if(!muse_avatar_pack_frame(&pack,(unsigned)clip,&cursor,&data,&size)) {atomic_fetch_add(&s_errors,1);atomic_store(&s_failed,true);break;}
        int64_t started=esp_timer_get_time();muse_pic_t pic;
        /* tinyh264 unescapes NAL bytes in place. The pack stays immutable,
         * including across loops and CRC validation. */
        memcpy(scratch,data,size);
        muse_vdec_result_t result=muse_vdec_decode(dec,scratch,size,&pic);frame++;
        if(result!=MUSE_VDEC_PICTURE) {atomic_fetch_add(&s_errors,1);atomic_store(&s_failed,true);break;}
        atomic_fetch_add(&s_decoded,1);
        int64_t decoded_at=esp_timer_get_time();
        if(!due)due=decoded_at;
        if(decoded_at>due+1000000/pack.fps && decoded_at-last_pub<3*(1000000/pack.fps)) {
            /* Preserve every H.264 prediction reference, but omit RGB output
             * for an overdue picture so the clip does not become slow motion. */
            atomic_fetch_add(&s_skipped,1);due+=1000000/pack.fps;
            vTaskDelay(pdMS_TO_TICKS(1));continue;
        }
        /* Decoding can't keep up at all (an S3 in a voice call decodes ~11
         * pictures a second): skipping every overdue picture would show none,
         * so show this one, at least every third interval, and restart the
         * timeline here. */
        if(decoded_at>due+1000000/pack.fps) due=decoded_at;
        frame_t *f=make_frame(&pic,pack.width,pack.height,clip,epoch,scratch);
        if(!f) {atomic_store(&s_failed,true);break;}
        unsigned elapsed=(unsigned)(esp_timer_get_time()-started);
        atomic_store(&s_dec_us,elapsed);if(elapsed>atomic_load(&s_peak_us)) atomic_store(&s_peak_us,elapsed);
        if(fps) {
            /* Never accelerate a slower pack or chase a missed deadline.
             * Give audio at least 20 ms of decoder downtime after a slow frame. */
            unsigned rate=fps<pack.fps?fps:pack.fps;
            voice_next=started+1000000/rate;
            int64_t rest=esp_timer_get_time()+20000;
            if(voice_next<rest)voice_next=rest;
        }
        /* Keep the source timeline. The next iteration can decode an overdue
         * reference without converting it, rather than stretching the clip. */
        if(!fps && esp_timer_get_time()>due)atomic_fetch_add(&s_late,1);
        while(!atomic_load(&s_yields) && esp_timer_get_time()<due && current(epoch) && atomic_load(&s_want)==clip)
            vTaskDelay(pdMS_TO_TICKS(2));
        if(current(epoch) && atomic_load(&s_want)==clip) {
            publish(f);atomic_fetch_add(&s_frames,1);last_pub=esp_timer_get_time();
            if(fps)atomic_fetch_add(&s_call_frames,1);
        }
        else release_frame(&f->view);
        due+=1000000/pack.fps;
        atomic_store(&s_allocated,(unsigned)pack.size+(unsigned)pack.width*pack.height*2);
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    /* Long hidden/voice/sleep pauses release decoding resources but retain one
     * bounded RGB frame to bridge the next decoder warm-up. */
    release_cached_frames(false);
    bool retained=current(epoch);
    if(!retained)publish(NULL);
    muse_vdec_close(dec);heap_caps_free(bytes);heap_caps_free(scratch);
    atomic_store(&s_loaded,0);atomic_store(&s_allocated,0);atomic_store(&s_retry_after,retained && idle_stop?0:esp_timer_get_time()+1000000);atomic_store(&s_running,false);
    vTaskDeleteWithCaps(NULL);
}
bool muse_avatar_motion_preview(unsigned clip) {
    if(clip>=MUSE_AVATAR_CLIPS || !(atomic_load(&s_coverage)&(1u<<clip)))return false;
    atomic_store(&s_preview,clip);atomic_store(&s_preview_until,esp_timer_get_time()+8000000);return true;
}
// UI task only. An explicit screen wake is distinct from returning from Settings.
static int64_t waking_until;
void muse_avatar_motion_wake(void) {
    waking_until=esp_timer_get_time()+3000000;
    atomic_store(&s_finished,-1);
}
void muse_avatar_motion_tick(const muse_pose_t *pose) {
    if(!atomic_load(&s_enabled) || !muse_avatar_personal_allowed()) {atomic_store(&s_want,-1);return;}
    unsigned coverage=atomic_load(&s_coverage);
    int clip=pose->mode==MUSE_MODE_BOOT && (coverage&(1u<<MUSE_CLIP_WAKING))?MUSE_CLIP_WAKING:
        pose->mode==MUSE_MODE_THINKING && pose->working>0 && (coverage&(1u<<MUSE_CLIP_WORKING))?MUSE_CLIP_WORKING:MUSE_CLIP_IDLE;
#if CONFIG_MUSE_S3_CONVERSATION
    static int64_t thinking_since, happy_until;
    static bool was_happy,boot;
    int64_t now=esp_timer_get_time();
    if(!boot) { boot=true; muse_avatar_motion_wake(); }
    if(pose->mode!=MUSE_MODE_THINKING) thinking_since=0;
    else if(!thinking_since) thinking_since=now;
    if(pose->happy>0.1f && !was_happy) {
        happy_until=now+2800000;
        atomic_store(&s_finished,-1);
    }
    was_happy=pose->happy>0.1f;
    // Elapsed time is a local animation cue, never a claim about server tools.
    if(thinking_since) {
        int64_t elapsed=now-thinking_since;
        if(elapsed>=7000000 && (coverage&(1u<<MUSE_CLIP_WAITING))) clip=MUSE_CLIP_WAITING;
        else if(elapsed>=3000000 && (coverage&(1u<<MUSE_CLIP_MAKING))) clip=MUSE_CLIP_MAKING;
        else if(coverage&(1u<<MUSE_CLIP_WORKING)) clip=MUSE_CLIP_WORKING;
        waking_until=happy_until=0;
    } else if(pose->mode==MUSE_MODE_IDLE || pose->mode==MUSE_MODE_BOOT) {
        if(now<happy_until && (coverage&(1u<<MUSE_CLIP_CELEBRATE))) {
            clip=MUSE_CLIP_CELEBRATE;
            waking_until=0;
        } else if(now<waking_until && (coverage&(1u<<MUSE_CLIP_WAKING))) clip=MUSE_CLIP_WAKING;
    } else waking_until=happy_until=0;
#endif
    if(pose->mode==MUSE_MODE_IDLE && pose->happy<=0.01f && esp_timer_get_time()<atomic_load(&s_preview_until)) clip=(int)atomic_load(&s_preview);
    if(atomic_load(&s_finished)==clip) clip=MUSE_CLIP_IDLE;
    else atomic_store(&s_finished,-1);
    // Load once to discover coverage. A missing idle uses the breathing still
    // and allows the decoder to shut down until another pose is requested.
    if(coverage && !(coverage&(1u<<clip))) clip=-1;
    atomic_store(&s_want,clip);atomic_store(&s_last_ui,esp_timer_get_time());
    if(clip<0)return;
    if((voice_phase(pose->mode) && !voice_rate(pose->mode)) ||
       pose->mode==MUSE_MODE_OFF || atomic_load(&s_installing))return;
    portENTER_CRITICAL(&s_guard);bool bound=s_bound;portEXIT_CRITICAL(&s_guard);
    if(bound && !atomic_load(&s_failed) && !atomic_load(&s_yields) && esp_timer_get_time()>=atomic_load(&s_retry_after)) {
#if CONFIG_MUSE_ENHANCED_UI
        /* Avoid repeatedly creating a task and reading flash during a
         * transfer when the decoder cannot start yet. */
        if(atomic_load(&s_running))return;
        if(heap_caps_get_free_size(MUSE_SIMD_CAPS)<MOTION_SRAM_MIN+MOTION_STACK_BYTES+2048) {
            atomic_store(&s_retry_after,esp_timer_get_time()+1000000);
            return;
        }
#endif
        bool expected=false;
        if(atomic_compare_exchange_strong(&s_running,&expected,true)) {
            /* Close the race with a refresh that acquired its hold after the UI check. */
            if(atomic_load(&s_yields)) {atomic_store(&s_running,false);return;}
            /* Match the SDK video decoder: core 0 leaves the UI/audio core
             * free, rather than letting first FPU use pin this task to it,
             * and the decoder works in this stack, so main SRAM, never LP RAM
             * (muse_mem.h). */
            if(xTaskCreatePinnedToCoreWithCaps(run,"avatar_motion",MOTION_STACK_BYTES,NULL,1,NULL,0,MUSE_SIMD_CAPS)!=pdPASS)
                atomic_store(&s_running,false);
        }
    }
}
void muse_avatar_motion_status(void) {
    upload_lock();unsigned upload=(unsigned)s_upload_size;upload_unlock();
    portENTER_CRITICAL(&s_guard);
    unsigned retained=s_frame?(unsigned)s_frame->view.data.width*s_frame->view.data.height*2:0;
    unsigned revision=s_frame?s_frame->view.revision:0;
    portEXIT_CRITICAL(&s_guard);
    printf("@avatar_motion {\"enabled\":%s,\"running\":%s,\"failed\":%s,\"coverage\":%u,\"clip\":%d,\"frames\":%u,\"ui_frames\":%u,\"decode_us\":%u,\"peak_decode_us\":%u,\"errors\":%u,\"pack_bytes\":%u,\"pack_frame_bytes\":%u,\"upload_bytes\":%u,\"retained_bytes\":%u,\"frame_revision\":%u,\"late_frames\":%u,\"decoded_frames\":%u,\"skipped_frames\":%u,\"call_fps\":%u,\"call_frames\":%u,\"parity_complete\":false}\n",
        atomic_load(&s_enabled)?"true":"false",atomic_load(&s_running)?"true":"false",atomic_load(&s_failed)?"true":"false",
        atomic_load(&s_coverage),atomic_load(&s_want),atomic_load(&s_frames),atomic_load(&s_ui_frames),atomic_load(&s_dec_us),atomic_load(&s_peak_us),atomic_load(&s_errors),atomic_load(&s_loaded),atomic_load(&s_allocated),upload,retained,revision,atomic_load(&s_late),atomic_load(&s_decoded),atomic_load(&s_skipped),call_fps(),atomic_load(&s_call_frames));
}
static void upload_release(void) {
    heap_caps_free(s_upload);s_upload=NULL;s_upload_size=s_upload_offset=0;
    atomic_store(&s_installing,false);
    if(s_upload_timer)xTimerStop(s_upload_timer,0);
}
static void upload_expire(TimerHandle_t timer) {
    (void)timer;
    /* The timer task never waits behind a flash commit or frees a buffer
     * being copied by the serial task. A later tick can reclaim it. */
    if(atomic_flag_test_and_set(&s_upload_guard))return;
    if(s_upload && (esp_timer_get_time()>s_upload_deadline || !current(s_upload_epoch))) upload_release();
    upload_unlock();
}
void muse_avatar_motion_install_abort(void) {upload_lock();upload_release();upload_unlock();}
bool muse_avatar_motion_install_begin(size_t size) {
    upload_lock();
    if(s_upload) {upload_unlock();return false;}
    bool ok=size>=64 && size<=MUSE_AVATAR_PACK_MAX && !voice_busy() &&
        keys(s_upload_source,s_upload_binding,&s_upload_epoch) && muse_avatar_files_mount() &&
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>=size+RESERVE && muse_avatar_files_space(size+32+64*1024);
    if(ok && !s_upload_timer)s_upload_timer=xTimerCreate("avatar_upload",pdMS_TO_TICKS(5000),pdTRUE,NULL,upload_expire);
    if(ok && s_upload_timer)s_upload=heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    ok=ok && s_upload;
    if(ok) {
        s_upload_size=size;s_upload_deadline=esp_timer_get_time()+30000000;
        atomic_store(&s_installing,true);
        ok=xTimerStart(s_upload_timer,0)==pdPASS;
    }
    if(!ok)upload_release();
    upload_unlock();return ok;
}
bool muse_avatar_motion_install_chunk(size_t off,const uint8_t *data,size_t size) {
    upload_lock();
    bool ok=s_upload && off==s_upload_offset && data && size && size<=s_upload_size-s_upload_offset && current(s_upload_epoch);
    if(ok) {memcpy(s_upload+off,data,size);s_upload_offset+=size;s_upload_deadline=esp_timer_get_time()+30000000;}
    upload_unlock();return ok;
}
bool muse_avatar_motion_install_commit(void) {
    upload_lock();
    muse_avatar_pack_t pack;
    bool complete=s_upload && s_upload_offset==s_upload_size;
    bool context=current(s_upload_epoch),voice=voice_busy();
    bool ok=complete && context && !voice && muse_avatar_pack_parse(s_upload,s_upload_size,s_upload_source,&pack);
    const char *reason=!complete?"incomplete":!context?"context_changed":voice?"voice_busy":"invalid_pack";
    FILE *f=NULL;
    if(ok) {reason="open_failed";mkdir("/files/.muse-avatar-v1",0700);f=fopen(PACK_TMP,"wb");ok=f!=NULL;}
    if(ok) {reason="write_failed";ok=fwrite(s_upload_binding,1,32,f)==32 && fwrite(s_upload,1,s_upload_size,f)==s_upload_size && !fflush(f) && !fsync(fileno(f));}
    if(f && fclose(f)) {ok=false;reason="close_failed";}
    if(ok) {context=current(s_upload_epoch);reason=context?"rename_failed":"context_changed";ok=context && !rename(PACK_TMP,PACK_FILE);}
    if(!ok) {unlink(PACK_TMP);printf("@avatar_install_error %s\n",reason);fflush(stdout);}
    upload_release();upload_unlock();
    if(ok) {
        portENTER_CRITICAL(&s_guard);s_epoch++;portEXIT_CRITICAL(&s_guard);
        atomic_store(&s_coverage,0);
        atomic_store(&s_finished,-1);
        atomic_store(&s_failed,false);
    }
    return ok;
}
void muse_avatar_motion_clear(void) {
    /* Upload RAM is owned only by the serial task. Binding invalidation
     * rejects its next chunk/commit without freeing it on another task. */
    if(muse_avatar_files_mount()) {unlink(PACK_FILE);unlink(PACK_TMP);}
    portENTER_CRITICAL(&s_guard);s_epoch++;portEXIT_CRITICAL(&s_guard);
    atomic_store(&s_failed,false);atomic_store(&s_coverage,0);
}
