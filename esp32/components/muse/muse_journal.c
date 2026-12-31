// SPDX-License-Identifier: Apache-2.0
/* Manual, persistent voice notes. Only the voice task owns the codec,
 * storage and sender. No upload from boot, reconnect, Stop or playback. */
#include "muse_journal.h"
#include "muse_journal_wire.h"
#include "muse_journal_ogg.h"
#include <stdlib.h>
#include "muse_chat_priv.h"
#include "muse_audio.h"
#include "muse_motion.h"
#include "muse_link.h"
#include "muse_mic_ring.h"
#include "muse_passcode.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wifi.h"
#include "../muse_gadget_ble/mg_opus.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include "freertos/FreeRTOS.h"
#include <stdatomic.h>

_Static_assert(MUSE_AUDIO_CHUNK == 320 && MUSE_AUDIO_RATE == 16000 && J_PACKET == 25, "10 kb/s mono");
_Static_assert(J_PART * 640 + 44 <= 2 * 1024 * 1024, "WAV too large");
typedef struct {
    journal_store_t note;
    union { mg_opus_enc_t enc; mg_opus_dec_t dec; } codec;
    int16_t samples[320];
    uint8_t quiet[(J_MAX+7)/8];
    uint8_t page[J_OGG_PAGE], group[J_HZ * J_PACKET];
    uint8_t raw[6144];
    char body[8192+8];
    size_t used;
} work_t;

static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static journal_view_t view;
static atomic_int job;
static atomic_uint meter, saves;
unsigned muse_journal_level(void) { return atomic_load(&meter); }
unsigned muse_journal_saves(void) { return atomic_load(&saves); }
static atomic_bool stop, forgotten;

void muse_journal_view(journal_view_t *v)
{
    portENTER_CRITICAL(&lock);
    *v = view;
    portEXIT_CRITICAL(&lock);
}

static void publish(journal_view_t *v)
{
    portENTER_CRITICAL(&lock);
    view = *v;
    portEXIT_CRITICAL(&lock);
}

bool muse_journal_valid(void) { return !atomic_load(&forgotten); }
bool muse_journal_pending(void) { return atomic_load(&job) != 0; }
void muse_journal_leave(void) { atomic_store(&stop, true); }
void muse_journal_forget(void)
{
#if CONFIG_MUSE_SQUARE_BT_VOICE
    journal_directory_forget();
#endif
    atomic_store(&forgotten, true);
    muse_journal_leave();
}

static bool request_note(journal_action_t a, int index)
{
    if (a == J_STOP) { muse_journal_leave(); return true; }
    if (muse_journal_pending() || muse_passcode_locked() || muse_voice_in_call() ||
        muse_state_mode(NULL) != MUSE_MODE_IDLE || muse_state_asleep()) return false;
    journal_view_t v;
    muse_journal_view(&v);
    if (index >= 0) {
        if (!v.ready || (unsigned)index >= v.count) return false;
        v.slot = v.choices[index].slot;
    }
    v.action = a;
    v.position = 0;
    v.message = "Checking storage";
    publish(&v);
    atomic_store(&stop, false);
    atomic_store(&job, a);
    muse_state_nudge();
    return true;
}

bool muse_journal_request(journal_action_t a)
{
    return request_note(a, -1);
}

bool muse_journal_select(unsigned index)
{
    /* Only inspect the chosen note. Playback, deletion and sending require
     * separate taps after the voice task validates the selected slot. */
    return index < J_SLOTS && request_note(J_CHECK, (int)index);
}

static bool active(void)
{
    muse_journal_feed();
    return !atomic_load(&stop) && muse_journal_valid() && !muse_passcode_locked() &&
           !muse_state_asleep() && muse_state_mode(NULL) != MUSE_MODE_OFF;
}

static const char *capture(work_t *w, journal_view_t *v)
{
    journal_store_t *j = &w->note;
    if (!mg_opus_enc_init(&w->codec.enc)) return "Codec unavailable";
    const char *err = journal_store(j, STORE_BEGIN, 0);
    if (err) return err;
    v->message = "Recording";
    publish(v);
    muse_mic_ring_set(true);
    while (j->frames < j->capacity && active()) {
        if (muse_audio_read(w->samples, 320) != ESP_OK ||
            mg_opus_encode_note(&w->codec.enc, w->samples, j->packets[j->frames % J_SECTOR_FRAMES]) != J_PACKET) {
            err = "Mic or codec stopped";
            break;
        }
        unsigned energy = 0;
        for (unsigned i = 0; i < 320; ++i) {
            int sample = w->samples[i];
            energy += (unsigned)(sample < 0 ? -sample : sample);
        }
        atomic_store(&meter, energy / (320u * 9u));
        if (energy <= 320u * 200u) w->quiet[j->frames/8] |= 1u << (j->frames%8);
        ++j->frames;
        if (j->frames % J_SECTOR_FRAMES == 0) {
            err = journal_store(j, STORE_APPEND, J_SECTOR_FRAMES);
            if (err) break;
        }
        if (j->frames % 10 == 0) {
            v->position = j->frames;
            publish(v);
        }
    }
    muse_mic_ring_set(false);
    atomic_store(&meter, 0);
    if (!j->frames) return journal_store(j, STORE_ERASE, 0) ? "Check storage" : "No audio";
    unsigned tail = j->frames % J_SECTOR_FRAMES;
    if (tail) {
        const char *e = journal_store(j, STORE_APPEND, tail);
        if (e) return e;
    } else if (err) return err;
    journal_choose_cuts(j, w->quiet);
    const char *e = journal_store(j, STORE_SEAL, 0);
    if (e) return e;
    if (err) return err;
    atomic_fetch_add(&saves, 1);
    return j->frames == j->capacity ? "Full. Saved on device" : "Saved on device";
}

/* Keep Base64 triples intact between chunks. Only the last body chunk
 * can complete valid JSON and therefore post the user message. */
static bool flush_audio(work_t *w, bool last)
{
    size_t n = muse_hatch_base64(w->raw, w->used, w->body);
    w->used = 0;
    if (last) {
        memcpy(w->body + n, MUSE_HATCH_NOTE_TAIL, sizeof(MUSE_HATCH_NOTE_TAIL)-1);
        n += sizeof(MUSE_HATCH_NOTE_TAIL)-1;
    }
    return muse_journal_chunk(w->body, n, NULL, last);
}

static bool push_bytes(work_t *w, const uint8_t *src, size_t left)
{
    while (left) {
        size_t take = sizeof(w->raw) - w->used;
        if (take > left) take = left;
        memcpy(w->raw + w->used, src, take);
        src += take;
        w->used += take;
        left -= take;
        if (w->used == sizeof(w->raw) && !flush_audio(w, false)) return false;
    }
    return true;
}

/* Stream the original 20 ms packets one page at a time. Never finish the
 * JSON until the outbox records that a lost reply could mean delivery. */
static const char *send_ogg(work_t *w, journal_view_t *v)
{
    journal_store_t *j = &w->note;
    if (!muse_hatch_ready()) return "Connect Wi-Fi, then send";
    if (!active()) return "Stopped. Note kept";
    v->message = "Sending";
    publish(v);
    size_t n = journal_head_with_text(w->body, sizeof(w->body), muse_chat_node_id(),
                            j->session, j->name, 1, 1, true, j->instructions);
    if (!n || !muse_journal_chunk(w->body, n, j->session, false)) return "Cannot reach Muse";

    uint32_t serial = (uint32_t)strtoul(j->name, NULL, 16);
    unsigned pos = 0;
    for (unsigned seq = 0; pos < j->frames; ++seq) {
        if (!active()) return "Stopped. Note kept";
        if (seq >= 2) {
            for (unsigned i = 0; i < J_HZ && pos < j->frames; ++i, ++pos) {
                if (!(pos % J_SECTOR_FRAMES)) {
                    const char *err = journal_store(j, STORE_READ, pos / J_SECTOR_FRAMES);
                    if (err) return err;
                }
                memcpy(w->group + i*J_PACKET, j->packets[pos % J_SECTOR_FRAMES], J_PACKET);
            }
        }
        size_t size = journal_ogg_page(w->page, serial, seq, j->frames, w->group);
        if (!size) return "Bad audio";
        if (!push_bytes(w, w->page, size)) return "Transfer stopped";
        v->position = pos;
        publish(v);
    }
    if (!active()) return "Stopped. Note kept";
    const char *err = journal_store(j, STORE_SUBMIT, J_WHOLE);
    if (err) return err;
    if (!active() || !flush_audio(w, true) || !muse_journal_ack() ||
        journal_store(j, STORE_ACK, J_WHOLE)) return "Check Muse before retry";
    return "Sent. See Muse for text";
}

static const char *deliver(work_t *w, journal_view_t *v, bool send)
{
    journal_store_t *j = &w->note;
    if (send && v->sent >= v->parts) return "Already sent";
    if (send && j->whole) return send_ogg(w, v);
    if (!mg_opus_dec_init(&w->codec.dec)) return "Codec unavailable";
    /* Only a partially submitted legacy note reaches the WAV sender. */
    if (send && !muse_hatch_ready()) return "Connect Wi-Fi, then send";
    if (!send && !muse_settings_speaker_on()) return "Enable speaker first";
    if (!send && muse_motion_quiet()) return "Playback muted by quiet mode";
    unsigned part = send ? j->sent : 0;
    unsigned parts = journal_parts(j->frames);
    unsigned from = journal_cut(j, part);
    /* Decode from the start of the preceding sector for decoder warmup
     * when manually resuming. No old frames are sent again. */
    unsigned i = from > J_SECTOR_FRAMES ? (from/J_SECTOR_FRAMES - 1)*J_SECTOR_FRAMES : 0;
    v->position = from;
    v->message = send ? "Sending" : "Playing";
    publish(v);
    for (; part < parts; ++part) {
        unsigned end = journal_cut(j, part + 1);
        if (send) {
            if (!active()) return "Stopped. Note kept";
            size_t len = journal_head_with_text(w->body, sizeof(w->body), muse_chat_node_id(),
                                      j->session, j->name, part+1, parts, false, j->instructions);
            if (!len || !muse_journal_chunk(w->body, len, j->session, false)) return "Cannot reach Muse";
            journal_wav(w->raw, end - from);
            w->used = 44;
        }
        for (; i < end; ++i) {
            // A quiet transition cancels playback. Lifting the gadget must
            // never reveal the rest of a note without a fresh Play request.
            if (!send && muse_motion_quiet()) return "Playback stopped by quiet mode";
            if (!active()) return "Stopped. Note kept";
            if (!(i % J_SECTOR_FRAMES)) {
                const char *err = journal_store(j, STORE_READ, i/J_SECTOR_FRAMES);
                if (err) return err;
            }
            if (mg_opus_decode(&w->codec.dec, j->packets[i % J_SECTOR_FRAMES], J_PACKET,
                               w->samples, 320) != 320) return "Bad audio";
            if (i < from) continue;
            if (send) {
                if (!push_bytes(w, (const uint8_t *)w->samples, sizeof(w->samples))) return "Transfer stopped";
            } else if (muse_audio_write(w->samples, 320) != ESP_OK) return "Playback stopped";
            if (!(i % 10)) {
                v->position = i;
                publish(v);
            }
        }
        if (send) {
            if (!active()) return "Stopped. Note kept";
            /* Save doubt before the final bytes, including across a reset. */
            const char *err = journal_store(j, STORE_SUBMIT, part+1);
            if (err) return err;
            if (!active() || !flush_audio(w, true) || !muse_journal_ack()) return "Check Muse before retry";
            if (journal_store(j, STORE_ACK, part+1)) return "Check Muse before retry";
            v->sent = part+1;
            publish(v);
        }
        from = end;
    }
    return send ? "Sent. See Muse for text" : "Saved on device";
}

#ifdef ESP_PLATFORM
static const char *probe(work_t *w, journal_view_t *v)
{
    if (!mg_opus_enc_init(&w->codec.enc)) return "Encoder unavailable";
    for (int i = 0; i < 320; i++) w->samples[i] = (i % 40)*350 - 7000;
    int64_t started = esp_timer_get_time();
    for (int i = 0; i < 12; i++) {
        if (mg_opus_encode_note(&w->codec.enc, w->samples, w->note.packets[i]) != J_PACKET)
            return "Encoder check failed";
    }
    v->encode_us = (unsigned)((esp_timer_get_time() - started) / 12);
    const char *err = journal_store(&w->note, STORE_PROBE, 0);
    if (err) return err;
    if (!mg_opus_dec_init(&w->codec.dec) ||
        mg_opus_decode(&w->codec.dec, w->note.packets[0], J_PACKET, w->samples, 320) != 320)
        return "Decoder check failed";
    return NULL;
}
#endif

static const char *inspect_note(work_t *w, journal_view_t *v, unsigned action)
{
    journal_store_t *j = &w->note;
    j->slot = v->slot;
    const char *err = journal_store(j, STORE_CHECK, action);
    v->slot = j->slot;
    v->count = j->count;
    memcpy(v->choices, j->choices, sizeof(v->choices));
    v->ordinal = j->ordinal;
    v->capacity = j->capacity;
#ifdef ESP_PLATFORM
    if (!err && v->action == J_CHECK && !j->frames && !j->recovered) err = probe(w, v);
#endif
    v->ready = !err;
    if (err) return err;
    v->frames = j->frames;
    unsigned parts = journal_parts(j->frames);
    bool complete = parts && j->sent == parts;
    v->parts = (parts && j->whole) || complete ? 1 : parts;
    v->recovered = j->recovered;
    v->sent = complete ? 1 : j->sent;
    v->uncertain = j->uncertain;
    return NULL;
}

void muse_journal_run(void)
{
    journal_action_t a = atomic_load(&job);
    journal_view_t prior;
    muse_journal_view(&prior);
    journal_view_t v = { .action = a, .slot = prior.slot };
    const char *msg = "Pair Muse first";
    work_t *w = NULL;
    if (active() && muse_link_token_stored()) {
        w = heap_caps_calloc(1, sizeof(*w), MALLOC_CAP_8BIT | MALLOC_CAP_SPIRAM);
        msg = w ? inspect_note(w, &v, a) : "Low memory";
        if (!msg && active()) {
            if (a == J_RECORD && !v.frames && !v.recovered) msg = capture(w, &v);
            if (a == J_DELETE && (v.frames || v.recovered)) {
                v.message = "Deleting";
                publish(&v);
                msg = journal_store(&w->note, STORE_ERASE, 0);
            }
            if ((a == J_PLAY || a == J_SEND) && v.frames) {
                msg = deliver(w, &v, a == J_SEND);
                if (a == J_SEND) muse_journal_abort();
                else muse_audio_write_end();
            }
            if (a != J_CHECK && a != J_NEXT && a != J_PLAY && muse_journal_valid()) {
                journal_store_close();
                memset(&w->note, 0, sizeof(w->note));
                const char *e = inspect_note(w, &v, J_CHECK);
                if (e) msg = e;
            }
        }
    }
    journal_store_close();
    if (w) {
        mbedtls_platform_zeroize(w, sizeof(*w));
        free(w);
    }
    if (!muse_journal_valid()) v = (journal_view_t){0};
    v.action = 0;
    v.message = !muse_journal_valid() ? "Restart after setup" : msg ? msg :
                v.uncertain ? "Check Muse before retry" : v.recovered ? "Recovered after stop" :
                !v.frames ? "Ready" : v.sent == v.parts ? "Already sent" : "Saved on device";
    publish(&v);
    atomic_store(&job, 0);
}
