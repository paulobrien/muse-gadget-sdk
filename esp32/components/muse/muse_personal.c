// SPDX-License-Identifier: Apache-2.0
/* Only the wired console writes preferences. Never return their contents. */
#include "muse_personal.h"
#include "muse_journal.h"
#include "muse_journal_wire.h"
#include "muse_link.h"
#include "muse_passcode.h"
#include "muse_voice.h"
#include "muse_wakeword_glue.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if MUSE_PERSONAL_WAKE
#include "muse_phrase.h"
#endif

#define SPACE "voicejournal"
#define PH_KEY "phrase1"

bool muse_personal_read(uint8_t *data, size_t *bytes)
{
    nvs_handle_t h;
    esp_err_t e=nvs_open(SPACE,NVS_READONLY,&h);
    if (e == ESP_OK) {
        e=nvs_get_blob(h,PH_KEY,data,bytes);
        nvs_close(h);
    }
    if (e == ESP_ERR_NVS_NOT_FOUND) { *bytes=0; return true; }
    return e == ESP_OK && *bytes > 0;
}

static bool save(const char *key, const void *data, size_t len)
{
    nvs_handle_t h;
    if (nvs_open(SPACE,NVS_READWRITE,&h) != ESP_OK) return false;
    esp_err_t e=len ? nvs_set_blob(h,key,data,len) : nvs_erase_key(h,key);
    if (!len && e == ESP_ERR_NVS_NOT_FOUND) e=ESP_OK;
    bool ok=e == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

static size_t unhex(const char *p, uint8_t *out, size_t max)
{
    const char *digits="0123456789abcdef";
    size_t n=strlen(p);
    if ((n&1) || n/2 > max) return 0;
    for (size_t i=0; i<n; i+=2) {
        const char *a=strchr(digits,p[i]), *b=strchr(digits,p[i+1]);
        if (!a || !b) return 0;
        out[i/2]=(a-digits)*16+(b-digits);
    }
    return n/2;
}

#if MUSE_PERSONAL_WAKE
/* Single writer, bounded staging. A partial transaction never touches NVS. */
static uint8_t *stage;
static size_t used;
static int64_t expiry;

static void discard(void)
{
    if (stage) { mbedtls_platform_zeroize(stage,PH_BYTES); free(stage); }
    stage=NULL;
    used=0;
}

static const char *upload(const char *cmd)
{
    int64_t now=esp_timer_get_time();
    if (now >= expiry) discard();
    if (muse_wakeword_mode()) { discard(); return "listening"; }
    if (!strcmp(cmd,"default")) {
        discard();
        return save(PH_KEY,NULL,0) ? "saved" : "storage";
    }
    if (!strcmp(cmd,"begin")) {
        discard();
        stage=heap_caps_malloc(PH_BYTES,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        expiry=now+30000000;
        return stage ? "ready" : "storage";
    }
    if (!stage) return "restart";
    if (!strncmp(cmd,"part=",5)) {
        char *end;
        unsigned long off=strtoul(cmd+5,&end,10);
        if (end>cmd+5 && *end==',' && off==used) {
            size_t n=unhex(end+1,stage+used,PH_BYTES-used);
            if (n) { used+=n; return "received"; }
        }
    }
    const char *result="invalid";
    if (!strncmp(cmd,"commit=",7) && strlen(cmd+7)==8 && ph_valid(stage,used)) {
        uint32_t hash=2166136261u;
        for (size_t i=0;i<used;++i) hash=(hash^stage[i])*16777619u;
        uint8_t tag[4];
        if (unhex(cmd+7,tag,4)==4 && hash==strtoul(cmd+7,NULL,16)) {
            ph_matcher *test=heap_caps_malloc(sizeof(*test),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
            if (!test) result="storage";
            else {
                if (ph_import(test,stage,used))
                    result=save(PH_KEY,stage,used) ? "saved" : "storage";
                mbedtls_platform_zeroize(test,sizeof(*test));
                free(test);
            }
        }
    }
    discard();
    return result;
}
#endif

static const char *personal(const char *cmd)
{
    if (!muse_link_token_stored() || muse_passcode_locked() || !muse_journal_valid() ||
        muse_voice_in_call() || muse_journal_pending()) return "busy";
    if (!strncmp(cmd,"notes=",6)) {
        const char *hex=cmd+6;
        uint8_t text[NOTE_TEXT_MAX];
        size_t n=unhex(hex,text,sizeof(text));
        if (*hex && (!n || !journal_text_valid(text,n))) return "invalid";
        bool ok=save("instructions",text,n);
        mbedtls_platform_zeroize(text,sizeof(text));
        return ok ? "saved" : "storage";
    }
#if MUSE_PERSONAL_WAKE
    return upload(cmd);
#else
    return "unsupported";
#endif
}

bool muse_personal_console(const char *line)
{
    if (strncmp(line,"personal.",9)) return false;
    const char *result="busy";
    if (!strcmp(line+9,"check")) result="supported";
    else if (muse_link_setup_gate_take(500)) {
        result=personal(line+9);
        muse_link_setup_gate_give();
    }
    printf("@personal {\"state\":\"%s\"}\n",result);
    return true;
}
