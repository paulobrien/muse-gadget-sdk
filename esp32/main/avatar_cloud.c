// SPDX-License-Identifier: Apache-2.0
// Runs on the existing personal-avatar worker. No Muse credentials leave
// the SDK transport. Only an authenticated cache miss can upload one MP4 at a time.
#include "avatar_motion_console.h"
#include "avatar_sync.h"
#include "avatar_clip_refs.h"
#include "avatar_request.h"
#include "config_store.h"
#include "muse_avatar_motion.h"
#include "muse_avatar.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "noise_control.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define STORE "avatar_cloud"
#define HEX "0123456789abcdef"
enum { BLOCK=4096, PARTS=512, CONFIG_BYTES=256 };
static _Atomic(const char *) state="waiting";
static atomic_uint received, installed, changes;
static atomic_int http;
static atomic_bool writing;
static unsigned generation;
static bool seen; /* Worker-only marker for the current retry schedule. */
static uint8_t source[32], owner[32];

static void hex(char out[65],const uint8_t in[32]) {
    for(int i=0;i<32;i++)sprintf(out+2*i,"%02x",in[i]);
}
// The SDK pack binding includes a rotating refresh token. Pin the persistent
// credential to the paired VM, while still checking the full binding in flight.
static bool service_owner(char out[65]) {
    uint8_t digest[32];
    char vm[128]={0};
    if(!noise_ctrl_copy_vm_id(vm,sizeof(vm)) || !vm[0] ||
       mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),(const uint8_t *)vm,
                  strlen(vm),digest))return false;
    hex(out,digest);
    return true;
}
static bool valid(const char *value) {
    const char prefix[]="muse-avatar-sync.",suffix[]=".workers.dev ";
    if(strncmp(value,prefix,sizeof(prefix)-1))return false;
    const char *sub=value+sizeof(prefix)-1;
    size_t n=strspn(sub,"abcdefghijklmnopqrstuvwxyz0123456789-");
    if(!n || n>63 || strncmp(sub+n,suffix,sizeof(suffix)-1))return false;
    const char *key=sub+n+sizeof(suffix)-1;
    return strlen(key)==64 && strspn(key,HEX)==64;
}
/* Keep the owner's existing record intact apart from the separator.
 * A space means enabled (legacy format). A colon means paused, so an
 * older build also fails closed. Only the avatar worker handles UI writes. */
enum { UNKNOWN, UNSET, ENABLED, PAUSED, PAUSING, RESUMING, SAVE_FAILED };
static atomic_int updates;
static atomic_flag editing = ATOMIC_FLAG_INIT;

static int read_service(char config[CONFIG_BYTES]) {
    char binding[65];
    if(!service_owner(binding))return UNKNOWN;
    if(!config_get_str(STORE,config,CONFIG_BYTES) || strlen(config)<66 ||
       memcmp(config,binding,64) || !valid(config+65))return UNSET;
    return config[64]==' '?ENABLED:config[64]==':'?PAUSED:UNSET;
}

// USB power is sufficient even once charging has finished. Respect bench sleep.
bool avatar_cloud_background(void) {
    return updates == ENABLED && muse_avatar_mode() == MUSE_AVATAR_PERSONAL &&
           muse_state_power().usb && !muse_state_on_battery();
}

const char *muse_avatar_auto_updates(void) {
    switch(atomic_load(&updates)) {
    case ENABLED: return "On";
    case PAUSED: return "Off";
    case UNSET: return "USB setup";
    case UNKNOWN: return "Waiting";
    case SAVE_FAILED: return "Retry";
    default: return "Saving";
    }
}

void muse_avatar_toggle_updates(void) {
    int before=atomic_load(&updates);
    if(before!=ENABLED && before!=PAUSED && before!=SAVE_FAILED)return;
    int next=before==ENABLED?PAUSING:before==PAUSED?RESUMING:UNKNOWN;
    if(atomic_compare_exchange_strong(&updates,&before,next))muse_state_nudge();
}

void avatar_cloud_settings(bool recheck) {
    int action=atomic_load(&updates);
    if(!recheck && action!=UNKNOWN && action!=PAUSING && action!=RESUMING)return;
    if(atomic_flag_test_and_set(&editing))return;
    action=atomic_load(&updates);
    char config[CONFIG_BYTES]={0};
    int saved=read_service(config);
    if((action==PAUSING && saved==ENABLED) || (action==RESUMING && saved==PAUSED)) {
        config[64]=action==PAUSING?':':' ';
        if(config_set_str(STORE,config)) {
            saved=action==PAUSING?PAUSED:ENABLED;
            state=saved==PAUSED?"paused":"queued";
        } else saved=SAVE_FAILED;
    }
    memset(config,0,sizeof(config));
    if(saved!=action)seen=false;
    atomic_compare_exchange_strong(&updates,&action,saved);
    atomic_flag_clear(&editing);
}

bool avatar_cloud_console(const char *line) {
    if(atomic_load(&writing) && !strncmp(line,"avatar.motion.",14)) {
        printf("@avatar_install busy\n");
        return true;
    }
    if(strncmp(line,"avatar.cloud",12))return false;
    if(atomic_flag_test_and_set(&editing)) {
        printf("@avatar_cloud {\"state\":\"busy\"}\n");
        return true;
    }
    bool ok=true;
    if(!strcmp(line,"avatar.cloud.off")) {
        ok=config_erase_key(STORE);
        if(ok) {updates=UNSET;atomic_fetch_add(&changes,1); state="off";}
    } else if(!strcmp(line,"avatar.cloud.sync") || !strncmp(line,"avatar.cloud.set=",17)) {
        if(!strncmp(line,"avatar.cloud.set=",17)) {
            uint8_t a[32],b[32];
            char binding[65],config[CONFIG_BYTES];
            ok=valid(line+17) && avatar_sync_motion_keys(a,b) && service_owner(binding);
            if(ok) {
                snprintf(config,sizeof(config),"%s %s",binding,line+17);
                ok=config_set_str(STORE,config);
                if(ok) {
                    updates=ENABLED;
                    /* USB provisioning explicitly opts into animation sync. */
                    if(muse_avatar_mode()==MUSE_AVATAR_STILL)muse_avatar_select(MUSE_AVATAR_PERSONAL);
                }
                memset(config,0,sizeof(config));
            }
        }
        if(updates==PAUSED || updates==PAUSING || muse_avatar_mode()!=MUSE_AVATAR_PERSONAL)ok=false;
        if(ok) {
            state="queued"; http=0; received=0; installed=0;
            atomic_fetch_add(&changes,1);
            muse_state_poke();
            muse_avatar_refresh();
        }
    } else if(strcmp(line,"avatar.cloud"))ok=false;
    atomic_flag_clear(&editing);
    printf("@avatar_cloud {\"state\":\"%s\",\"http\":%d,\"received\":%u,\"installed\":%u}\n",
           ok?atomic_load(&state):"rejected",atomic_load(&http),atomic_load(&received),atomic_load(&installed));
    return true;
}
static bool stop(uintptr_t unused) {
    (void)unused;
    uint8_t a[32],b[32];
    muse_mode_t mode=muse_state_mode(NULL);
    return (muse_state_asleep() && !avatar_cloud_background()) ||
        muse_avatar_mode()!=MUSE_AVATAR_PERSONAL || updates!=ENABLED || generation!=atomic_load(&changes) || !noise_ctrl_is_connected() || muse_voice_in_call() ||
        mode==MUSE_MODE_LISTENING || mode==MUSE_MODE_SPEAKING || mode==MUSE_MODE_THINKING ||
        !avatar_sync_motion_keys(a,b) || memcmp(a,source,32) || memcmp(b,owner,32);
}
static void *alloc(size_t n) {return heap_caps_malloc(n,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
static void pause_request(void) {vTaskDelay(pdMS_TO_TICKS(20));}
static const avatar_request_ops_t ops={
    noise_ctrl_req_open_gadget_api,noise_ctrl_req_cancel,alloc,heap_caps_free,esp_timer_get_time,
    pause_request,stop,noise_ctrl_req_open_gadget_api_hdr
};
static bool identity(avatar_clip_refs_t *refs) {
    uint8_t key[32];
    avatar_response_t *r=avatar_request_get(AVATAR_IDENTITY_PATH,NULL,8192,0,&ops);
    bool ok=r && avatar_clip_refs_parse((const char *)r->body,r->len,refs) &&
        avatar_clip_source_key(&refs->identity,key) && !memcmp(source,key,32);
    avatar_request_release(r);
    return ok;
}

typedef struct {
    avatar_response_t *part[PARTS];
    unsigned size;
    bool held, preserve_idle;
} clip_t;

/* Keep showing the current frame, and give back the rest of the
 * decoder only if a missing clip is about to hit the PSRAM guard.
 * A timed-out yield also owns a hold, balanced by release_clip. */
static bool clip_room(clip_t *clip) {
    if(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>=768*1024)return true;
    if(clip->held || clip->preserve_idle)return false;
    clip->held=true;
    return muse_avatar_motion_yield(true) && !stop(0) &&
           heap_caps_get_free_size(MALLOC_CAP_SPIRAM)>=768*1024;
}

static void release_clip(clip_t *clip) {
    for(unsigned j=0;j<PARTS;j++)avatar_request_release(clip->part[j]);
    if(clip->held)muse_avatar_motion_yield(false);
    heap_caps_free(clip);
}

static unsigned available(const avatar_clip_refs_t *refs) {
    unsigned mask=0;
    for(unsigned i=0;i<MUSE_AVATAR_CLIPS;i++)
        if(refs->path[i][0] && avatar_identity_url_ok(refs->path[i],sizeof(refs->path[i])))mask|=1u<<i;
    return mask;
}

static bool download(clip_t *clip,unsigned kind,unsigned expected) {
    avatar_clip_refs_t *refs=alloc(sizeof(*refs));
    char etag[96]={0},url[512];
    state="metadata";
    bool ok=refs && identity(refs) && (available(refs)&(1u<<kind)) && (expected&(1u<<kind));
    if(ok)strcpy(url,refs->path[kind]);
    for(unsigned i=0;ok;i++) {
        state="clip";
        if(stop(0) || !clip_room(clip)) {ok=false;break;}
        char range[48];
        snprintf(range,sizeof(range),"bytes=%u-%u",i*BLOCK,i*BLOCK+BLOCK-1);
        const char *headers[]={"Range",range,NULL};
        avatar_response_t *r=avatar_request_get_status(url,headers,BLOCK,0,&ops);
        if(r && r->status==416 && i>0) {avatar_request_release(r);break;}
        if(!r || i>=PARTS || (r->status!=206 && (i || r->status!=200)) ||
           !r->len || r->len>BLOCK || (i && strcmp(etag,r->etag))) {
            avatar_request_release(r);
            ok=false;break;
        }
        if(!i)strcpy(etag,r->etag);
        clip->part[i]=r;
        clip->size+=r->len;
        received+=(unsigned)r->len;
        if(r->status==200 || r->len<BLOCK)break;
    }
    // Recheck the still revision after fetching all ranges.
    ok=ok && clip->size>=12 && identity(refs) && (available(refs)&(1u<<kind)) && (expected&(1u<<kind)) && !stop(0);
    heap_caps_free(refs);
    return ok;
}
static bool install(esp_http_client_handle_t c,int64_t length,unsigned expected) {
    uint8_t *buf=alloc(BLOCK);
    if(!buf)return false;
    enum { HEADER=MUSE_AVATAR_PACK_HEADER };
    size_t off=0,size=HEADER;
    bool begun=false;
    while(off<size && !stop(0)) {
        int n=esp_http_client_read(c,(char *)buf+(begun?0:off),size-off>BLOCK?BLOCK:size-off);
        if(n<=0)break;
        if(!begun) {
            off+=n;
            if(off<HEADER)continue;
            uint32_t total,mask;
            memcpy(&total,buf+8,sizeof(total));
            memcpy(&mask,buf+20,sizeof(mask));
            if(memcmp(buf,"MAVPK01\0",8) || mask!=expected || memcmp(buf+28,source,32) || total<94 || total>MUSE_AVATAR_PACK_MAX ||
               (length>0 && total!=length) || !muse_avatar_motion_install_begin(total))break;
            begun=true;size=total;
            if(!muse_avatar_motion_install_chunk(0,buf,HEADER))break;
        } else {
            if(!muse_avatar_motion_install_chunk(off,buf,n))break;
            off+=n;
        }
        installed=off;
    }
    heap_caps_free(buf);
    if(begun && off==size && !stop(0))return muse_avatar_motion_install_commit();
    if(begun)muse_avatar_motion_install_abort();
    return false;
}

// Result 404 is reserved for a confirmed cache miss.
static int exchange_pack(const char *url,const char *auth,clip_t *clip,unsigned expected,unsigned *missing) {
    esp_http_client_config_t cfg={
        .url=url,.crt_bundle_attach=esp_crt_bundle_attach,.disable_auto_redirect=true,
        .timeout_ms=clip?50000:12000,.buffer_size=4096,.buffer_size_tx=1024,
        .method=clip?HTTP_METHOD_PUT:HTTP_METHOD_GET
    };
    state=clip?"upload":"lookup";
    http=0;
    esp_http_client_handle_t c=esp_http_client_init(&cfg);
    if(!c)return 0;
    int result=0;
    if(esp_http_client_set_header(c,"Authorization",auth)!=ESP_OK ||
       (clip && esp_http_client_set_header(c,"Content-Type","video/mp4")!=ESP_OK) ||
       stop(0) || esp_http_client_open(c,clip?clip->size:0)!=ESP_OK)goto done;
    for(unsigned i=0;clip && i<PARTS && clip->part[i];i++) {
        avatar_response_t *r=clip->part[i];
        for(size_t sent=0;sent<r->len;) {
            if(stop(0))goto done;
            int n=esp_http_client_write(c,(char *)r->body+sent,r->len-sent);
            if(n<=0)goto done;
            sent+=n;
        }
        avatar_request_release(r);
        clip->part[i]=NULL;
    }
    if(clip)state="converting";
    int64_t len=esp_http_client_fetch_headers(c);
    if(len<0 || stop(0))goto done;
    int status=esp_http_client_get_status_code(c);
    http=status;
    if(!clip && status==404 && len==1 && missing) {
        uint8_t bits;
        if(esp_http_client_read(c,(char *)&bits,1)==1 && bits && !(bits&~expected)) {
            *missing=bits;
            result=404;
        }
    }
    if(clip && status==204)result=204;
    if(!clip && status==200) {
        state="install";
        writing=true;
        /* The decoder may have resumed after a PUT. Hold it through
         * the final allocation and atomic install, even on a cache hit. */
        bool ready=muse_avatar_motion_yield(true);
        if(ready && !stop(0) && install(c,len,expected))result=200;
        muse_avatar_motion_yield(false);
        writing=false;
    }
done:
    esp_http_client_cleanup(c);
    return result;
}
/* Upload only the missing variants. Each successful PUT is a restart point.
 * No raw clip or signed Muse URL is written to local flash. */
static bool sync_pack(char *host,unsigned mask,unsigned cached) {
    char *key=strchr(host,' ');
    *key++=0;
    char url[208],auth[72],hash[65];
    hex(hash,source);
    snprintf(auth,sizeof(auth),"Bearer %.64s",key);
    bool ok=false;
    for(int pass=0;pass<2 && !stop(0);pass++) {
        snprintf(url,sizeof(url),"https://%.92s/v2/pack/%s/%u",host,hash,mask);
        unsigned missing=0;
        int status=exchange_pack(url,auth,NULL,mask,&missing);
        if(status==200) {ok=true;break;}
        if(status!=404 || pass || !missing)break;
        for(unsigned i=0;i<MUSE_AVATAR_CLIPS;i++) {
            if(!(missing&(1u<<i)))continue;
            if(stop(0))goto done;
            clip_t *clip=heap_caps_calloc(1,sizeof(*clip),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
            if(!clip)goto done;
            /* Extra poses must not freeze a playing idle for a long download.
             * They can be collected when the user visits another page. */
            clip->preserve_idle=(cached&1u)!=0;
            snprintf(url,sizeof(url),"https://%.92s/v2/clip/%s/%u",host,hash,i);
            bool sent=download(clip,i,mask) && exchange_pack(url,auth,clip,mask,NULL)==204;
            release_clip(clip);
            if(!sent) {
                // One bad source must not block unrelated clips. Never replace
                // a previously installed pose with a narrower set.
                if(stop(0))goto done;
                mask&=~(1u<<i);
                if(!mask || (cached&~mask) || mask==cached)goto done;
            }
        }
    }
done:
    memset(auth,0,sizeof(auth));
    return ok;
}
void avatar_cloud_tick(void) {
    static bool force;
    static int64_t retry;
    static unsigned delay=60;
    uint8_t a[32],b[32];
    if(muse_avatar_mode()!=MUSE_AVATAR_PERSONAL || updates!=ENABLED) {
        seen=false;
        if(updates==PAUSED)state="paused";
        return;
    }
    if(!avatar_sync_motion_keys(a,b))return;
    unsigned current=atomic_load(&changes);
    if(current!=generation) {generation=current;force=true;seen=false;}
    if(!seen || memcmp(source,a,32) || memcmp(owner,b,32)) {
        memcpy(source,a,32);memcpy(owner,b,32);
        seen=true;retry=0;delay=60;
    }
    if(esp_timer_get_time()<retry)return;
    retry=INT64_MAX;
    char config[CONFIG_BYTES]={0};
    if(read_service(config)!=ENABLED || updates!=ENABLED || muse_avatar_mode()!=MUSE_AVATAR_PERSONAL) {
        retry=esp_timer_get_time()+15000000;
        state="waiting";
        return;
    }
    const unsigned all=(1u<<MUSE_AVATAR_CLIPS)-1;
    unsigned cached=force?0:muse_avatar_motion_cached_coverage(source,owner);
    if(cached==all) {state="current";return;}
    state="metadata";
    avatar_clip_refs_t *refs=alloc(sizeof(*refs));
    unsigned mask=refs && identity(refs)?available(refs):0;
    heap_caps_free(refs);
    // Revisit a partial catalogue in case the service is still rendering.
    if(mask!=all)retry=esp_timer_get_time()+900000000LL;
    if(mask && (cached&mask)==mask) {state="current";return;}
    received=0;installed=0;http=0;
    // Keep already converted poses for this exact outfit during catalogue gaps.
    bool ok=mask && sync_pack(config+65,mask|cached,cached);
    memset(config,0,sizeof(config));
    if(generation!=atomic_load(&changes))return;
    if(ok) {state="installed";force=false;delay=60;retry=esp_timer_get_time()+900000000LL;}
    else {
        bool partial=(cached&1u)!=0;
        state=stop(0)?"paused":partial?"partial":"retry";
        retry=esp_timer_get_time()+(int64_t)(partial?900:delay)*1000000;
        delay=delay<900?delay*2:1800;
    }
}
