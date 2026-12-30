/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Built only with CONFIG_MUSE_WAKEWORD_ENABLE (components/muse/CMakeLists.txt);
 * the header has the no-op stubs for builds without it. */
#include "muse_wakeword_glue.h"

#include "sdkconfig.h"

#if CONFIG_MUSE_WAKEWORD_ENABLE

#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#include "muse_audio.h"
#include "muse_input.h"
#include "muse_mem.h"
#include "muse_settings.h"
#include "muse_state.h"
#include "muse_voice.h"
#include "muse_wakeword.h"
#include "ww_runner.h"
#include "muse_wake_policy.h"
#if CONFIG_MUSE_LONG_NOTES
#include "muse_journal.h"
#include "muse_motion.h"
#include "muse_passcode.h"
#include "muse_ui.h"
#endif

static const char *TAG = "muse_wake";

#define TAP_CHUNKS 25                                  /* 500 ms of scheduling slack */
#define ITEM_BYTES (sizeof(muse_ww_chunk_t))           /* a numbered chunk */
_Static_assert(MUSE_AUDIO_CHUNK == MUSE_WW_CHUNK_FRAMES, "the tap carries whole muse_audio chunks");
_Static_assert(MUSE_WAKEWORD_BACKLOG_CHUNKS >= TAP_CHUNKS + 2,
               "the recorder's backlog must cover a full tap plus the chunks read before it starts");
_Static_assert((MUSE_WAKEWORD_BACKLOG_CHUNKS & (MUSE_WAKEWORD_BACKLOG_CHUNKS - 1)) == 0,
               "a power of two keeps the history's slots continuous across the number wrap");
#define PRE_FRAMES (MUSE_AUDIO_RATE)                   /* 1 s of upload pre-roll */
#define WAKE_TASK_STACK 8192
#define WAKE_TASK_PRIO 5                               /* below muse_voice (6) */

static QueueHandle_t s_queue;
static ww_runner_t *s_runner;
static muse_wakeword_core_t s_core;
/* voice_task -> wake task. A stream buffer is FreeRTOS's single-writer,
 * single-reader primitive: the writer owns the head and the reader the
 * tail, so neither needs a lock. Only whole chunks are ever written. */
static StreamBufferHandle_t s_tap;
static volatile uint32_t s_tap_drops;   /* frames; voice_task only writes */
/* voice_task only: its numbered copy of the last 32 chunks it tapped,
 * for the recorder's backlog (muse_wakeword_take_backlog). */
static muse_ww_history_t s_hist;
static muse_ww_chunk_t *s_hist_slots;
/* Set by the wake task before it posts a hands-free press: the number of
 * the first chunk after the seed, which the recorder appends from. */
static atomic_uint s_seed_end;
static atomic_bool s_backlog_owed;
static uint32_t s_last_seq;    /* wake task only: the chunk being ticked */
static bool s_have_seq;        /* wake task only: s_last_seq is set */
static muse_ww_ring_t s_pre;    /* wake task only: upload pre-roll */
static int16_t *s_snap;         /* PRE_FRAMES, for muse_voice_seed_preroll */
static bool s_started;
/* Cross-task control surface: other tasks only publish the desired
 * flags below (and the PTT edge flags). The wake task is the single
 * reader of the tap and the single writer of the pre-roll ring, the
 * session core, and the runner, applying flag transitions at its loop
 * boundary in apply_requests(). That keeps the runner single-threaded
 * (see ww_runner.h). Writers: s_mode and s_disables any task;
 * s_playback, s_ptt_turn and s_pending_* muse_voice; s_applied_* and the
 * rest the wake task. */
#if MUSE_PHRASE_DEMO
#include <stdio.h>
#include "muse_phrase.h"
static atomic_bool s_demo, s_film;
// Only the wake task owns these deadlines. No filming state goes to NVS.
static int64_t s_film_until, s_resume_at, s_next_poke;
#define FILM_DURATION_US (15LL * 60 * 1000000)
#define FILM_SETTLE_US 1500000
static atomic_int s_command, s_result, s_examples, s_best, s_limit;
enum { DEMO_OFF, DEMO_TAKE, DEMO_READY, DEMO_TEST, DEMO_PASS, DEMO_LIVE,
       DEMO_HIT, DEMO_QUIET, DEMO_LENGTH, DEMO_MISS, DEMO_BLOCKED };
enum { TAKE=1, PRACTICE, ARM, CLEAR, CANCEL, FILM };
static ph_matcher *s_ph; // wake task owns the arena and all matching
static int64_t s_expiry;
static atomic_bool s_passed;
static bool s_in_call;
#endif
static atomic_uint s_mode;      /* desired listening opt-in */
/* Disable generation: bumped by every disable. A press carries the value
 * from when its wake was heard, and muse_voice drops the turn once it
 * moves (muse_wakeword_turn_wanted): audio already streamed has left, but
 * nothing more leaves once listening is off, and the note isn't committed
 * or kept. */
static atomic_uint s_disables;
static uint32_t s_arm_gen;           /* wake task only: s_disables when the wake was heard */
/* Wake task only: s_disables as apply_requests() last found listening, read before s_mode, so a disable that lands
 * after it (while the chunk is read and inferred) moves the generation past it. */
static uint32_t s_listen_gen;
#if CONFIG_MUSE_WAKEWORD_STARTS_CALL && CONFIG_MUSE_LONG_NOTES
static atomic_bool s_call_action;

bool muse_wakeword_calls(void)
{
    return atomic_load(&s_call_action);
}

void muse_wakeword_set_calls(bool on)
{
    if (atomic_exchange(&s_call_action, on) != on) {
        atomic_fetch_add(&s_disables, 1);
        muse_settings_set_wake_calls(on);
        muse_state_nudge();
    }
}
#endif
static volatile bool s_playback;     /* desired: own-voice playback active */
static volatile bool s_ptt_turn;     /* desired: physical PTT turn recording */
static atomic_bool s_pending_down, s_pending_up;   /* physical, from muse_voice */
static volatile bool s_applied_enabled;   /* wake task applies; taps/status read */
static bool s_applied_playback;           /* wake task only */
static bool s_applied_ptt_turn;           /* wake task only */
static muse_wakeword_stats_t s_stats_snap;   /* wake task writes, status reads */
static int s_state_snap;
static volatile bool s_runner_ok = true;   /* wake task writes: the runner can detect */
static uint32_t s_capture_chunks;                    /* wake task only, for the log */
static size_t s_seeded_frames;
static bool s_up_owed;   /* wake task only: a synthetic release the full queue refused */
static int64_t s_armed_us;   /* wake task only: when the waiting wake was heard */
static volatile bool s_turn_end_req;   /* muse_voice ended the hands-free turn itself */

const char *muse_wakeword_runner_kind(void)
{
    return "executorch";
}

bool muse_wakeword_enabled(void)
{
#if MUSE_PHRASE_DEMO
    if (atomic_load(&s_demo)) return true;
#endif
    return s_started && atomic_load(&s_mode) != MUSE_WAKE_OFF;
}

/* Policy must also gate queued detections and in-flight synthetic presses.
 * The saved opt-in alone is not permission to open the microphone. */
static bool permitted(void)
{
    unsigned mode = atomic_load(&s_mode);
#if CONFIG_MUSE_LONG_NOTES
#if MUSE_PHRASE_DEMO
    if (atomic_load(&s_demo)) {
        if (atomic_load(&s_film)) {
            mode = MUSE_WAKE_SCREEN;
        } else {
            if (!muse_state_power().usb || muse_state_on_battery()) return false;
            mode = MUSE_WAKE_USB;
        }
    }
#endif
    if (!mode) return false;
    bool asleep = muse_state_asleep();
    bool usb = asleep && muse_state_power().usb && !muse_state_on_battery();
    return muse_wake_allowed(mode, asleep, usb, muse_ui_face_active(),
                             muse_passcode_locked(), !muse_settings_speaker_on() ||
                             muse_settings_volume() == 0, muse_motion_quiet(),
                             muse_journal_pending());
#else
    return mode != MUSE_WAKE_OFF;
#endif
}

bool muse_wakeword_turn_wanted(uint32_t disables)
{
    return s_started && permitted() && atomic_load(&s_disables) == disables;
}

bool muse_wakeword_listening(void)
{
    /* A runner whose model failed to load or run hears nothing:
     * not listening until a reset reloads it. */
    /* Off as soon as a disable is requested (s_mode), not only once the
     * wake task applies it: the wake task applies it before the next chunk,
     * so nothing more is heard, and wakeword.disable's reply and the
     * indicator must not say listening. On only once applied. */
    return s_started && permitted() && s_applied_enabled && s_runner_ok && !s_applied_playback &&
           !s_applied_ptt_turn && !muse_voice_resting();
}

void muse_wakeword_set_ptt_turn(bool active)
{
    if (!s_started) {
        return;
    }
    s_ptt_turn = active;   /* applied by the wake task */
}

void muse_wakeword_on_audio(const int16_t *pcm, size_t frames)
{
    if (!s_started || !s_applied_enabled || !permitted()) {
        return;   /* one branch while off: keep the tap cheap */
    }
    if (frames != MUSE_AUDIO_CHUNK) {
        s_tap_drops += frames;   /* the voice loops only ever pass whole chunks */
        return;
    }
    /* Numbered and kept for the recorder first, so a chunk the full tap
     * drops still reaches a hands-free note. */
    const muse_ww_chunk_t *item = muse_ww_history_push(&s_hist, pcm);
    /* Whole items or nothing: a send into too little space would be
     * partial, so check first. Space only grows between the check and the
     * send (this is the only writer). On overload the newest chunk drops. */
    if (xStreamBufferSpacesAvailable(s_tap) >= ITEM_BYTES) {
        xStreamBufferSend(s_tap, item, ITEM_BYTES, 0);
    } else {
        s_tap_drops += frames;
    }
}

void muse_wakeword_note_ptt(bool down)
{
    if (down) {
        atomic_store(&s_pending_down, true);
    } else {
        atomic_store(&s_pending_up, true);
    }
}

bool muse_wakeword_take_backlog(const int16_t *chunks[], size_t max, size_t *count)
{
    *count = 0;
    if (!s_started || !atomic_exchange(&s_backlog_owed, false)) {
        return true;   /* nothing owed: the seed stands alone */
    }
    bool complete;
    *count = muse_ww_history_since(&s_hist, atomic_load(&s_seed_end), chunks, max, &complete);
    if (!complete) {
        ESP_LOGW(TAG, "hands-free note dropped: audio after its seed was lost to overload");
    }
    return complete;
}

void muse_wakeword_turn_ended(void)
{
    if (!s_started) {
        return;
    }
    s_turn_end_req = true;   /* applied by the wake task */
}

void muse_wakeword_set_playback(bool on)
{
    if (!s_started) {
        return;
    }
    s_playback = on;   /* applied by the wake task */
}

static void set_mode(unsigned mode)
{
    bool on = mode != MUSE_WAKE_OFF;
    if (!s_started) {
        /* Init failed, so nothing listens. Saving "on" would start
         * listening at a later boot nobody asked for; "off" still saves. */
        if (!on) {
            muse_settings_set_wakeword_on(false);
        }
        return;
    }
#if MUSE_PHRASE_DEMO
    if (atomic_load(&s_demo)) atomic_store(&s_command, CLEAR);
#endif
    muse_settings_set_wakeword_mode(mode);
    /* Publish only. The wake task applies the transition, so a
     * redundant enable cannot reset a live session out from under
     * muse_voice (which would orphan the synthetic hold). */
    atomic_store(&s_mode, mode);
    if (!on) {
        atomic_fetch_add(&s_disables, 1);
    }
    /* A voice task resting asleep on battery re-checks now rather than at
     * its 60 s backstop: listening keeps the codecs on. */
    muse_state_nudge();
}

void muse_wakeword_set_enabled(bool on)
{
    set_mode(on ? MUSE_WAKE_SCREEN : MUSE_WAKE_OFF);
}

#if CONFIG_MUSE_LONG_NOTES
unsigned muse_wakeword_mode(void)
{
    return s_started ? atomic_load(&s_mode) : MUSE_WAKE_OFF;
}

void muse_wakeword_cycle(void)
{
    set_mode(muse_wake_next(muse_wakeword_mode()));
}
#endif

static bool post_ptt(muse_ptt_t type)
{
    /* The current input epoch, like a real edge: muse_voice cancels a press
     * whose epoch is stale, so a zero here would end every hands-free turn
     * once any real edge had been dropped. */
    muse_input_event_t ev = { .type = type, .synthetic = true, .epoch = muse_input_call_epoch(),
                              .at_us = esp_timer_get_time(), .disables = s_arm_gen };
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) {
        ESP_LOGW(TAG, "input queue full, synthetic %s %s", type == MUSE_PTT_DOWN ? "down" : "up",
                 type == MUSE_PTT_DOWN ? "dropped" : "retried next chunk");
        return false;
    }
    return true;
}

/* One core tick and everything its actions mean for the device. */
static void tick(const muse_wakeword_input_t *in)
{
    /* A release the full queue refused goes first: without it the turn
     * it ends would record to its 15 s cap. */
    if (s_up_owed && post_ptt(MUSE_PTT_UP)) {
        s_up_owed = false;
    }
    muse_ww_state_t before = muse_wakeword_core_state(&s_core);
    uint32_t act = muse_wakeword_core_tick(&s_core, in);
    muse_ww_state_t now = muse_wakeword_core_state(&s_core);
    if (now == MUSE_WW_CAPTURING || now == MUSE_WW_CAPTURING_PTT) {
        s_capture_chunks++;
    }
    if (before == MUSE_WW_IDLE && now == MUSE_WW_ARMED) {
#if CONFIG_MUSE_WAKEWORD_STARTS_CALL
#if CONFIG_MUSE_LONG_NOTES
        if (muse_wakeword_calls()
#if MUSE_PHRASE_DEMO
            || atomic_load(&s_demo)
#endif
        )
#endif
        {
            /* Muse speaks its replies in a call only: a voice note's reply is a caption in silence. So a wake asks for a
             * hands-free call, and nothing is captured here. The ask carries the disable generation listening was on in
             * for this chunk: muse_voice drops the call wherever it waits, or hangs it up, once listening is turned off
             * since. Nothing falls back to a note: a locked gadget opens its keypad ("Unlock to call") and starts
             * neither, and a disable already in asks for nothing. */
            muse_wakeword_core_abort(&s_core);
            if (!muse_wakeword_turn_wanted(s_listen_gen)) {
                ESP_LOGI(TAG, "wake heard as listening was turned off: no call");
            } else if (muse_input_call_wake(s_listen_gen)) {
                ESP_LOGI(TAG, "wake heard (runner=%s), asking for a hands-free call", muse_wakeword_runner_kind());
            } else {
                ESP_LOGI(TAG, "wake heard (runner=%s), no call (locked, or the input queue is full)",
                         muse_wakeword_runner_kind());
            }
            return;
        }
#endif
        ESP_LOGI(TAG, "wake heard (runner=%s), listening for speech", muse_wakeword_runner_kind());
        s_armed_us = esp_timer_get_time();
        s_arm_gen = atomic_load(&s_disables);
        muse_state_poke();
        muse_state_set_asleep(false);   /* like a talk press: the prompt must be seen */
        muse_state_set_caption("HEY MUSE HEARD - SPEAK NOW");
    }
    if (act & MUSE_WW_ACTION_POST_PTT_DOWN) {
        /* The seed is the pre-roll through this chunk (at most 1 s). The
         * voice task may already have tapped later chunks that this task
         * hasn't reached (up to TAP_CHUNKS under load): the recorder takes
         * those from its own numbered copy, from s_seed_end on, so the note
         * runs on without a gap or a repeat. Endpointing still trails live
         * audio by that backlog. */
        s_seeded_frames = muse_ww_ring_snapshot(&s_pre, s_snap, PRE_FRAMES);
        muse_voice_seed_preroll(s_snap, s_seeded_frames);
        atomic_store(&s_seed_end, s_last_seq + 1);
        atomic_store(&s_backlog_owed, true);
        s_capture_chunks = 0;
        /* Show the capture state here, before posting: record() sets the
         * same state when it accepts the turn, and replaces it with the
         * reason when it cannot (for example, Muse is not set up yet). */
        muse_state_set_mode(MUSE_MODE_LISTENING);
        muse_state_set_caption("LISTENING...");
        /* Never a press ahead of an owed release. A press the queue
         * refused opens no turn: drop the session and its seed, so no
         * stray release or stale pre-roll follows it. */
        if (!s_up_owed && post_ptt(MUSE_PTT_DOWN)) {
            ESP_LOGI(TAG, "speech started, pre-roll %.2fs", (double)s_seeded_frames / MUSE_AUDIO_RATE);
        } else {
            muse_wakeword_core_abort(&s_core);
            muse_voice_seed_preroll(NULL, 0);
            atomic_store(&s_backlog_owed, false);
            /* And take back the capture state shown above: no turn will
             * replace it, and auto-sleep waits for IDLE. */
            if (muse_state_mode(NULL) == MUSE_MODE_LISTENING) {
                muse_state_set_mode(MUSE_MODE_IDLE);
                muse_state_set_caption("%s", "");
            }
        }
    }
    /* A press noted since this tick's input was read (the voice side
     * consumed it during inference) has taken the turn over: the finger's
     * release ends it, so no synthetic release goes. The next tick sees
     * the press with the core already idle. */
    bool taken_over = atomic_load(&s_pending_down);
    if ((act & MUSE_WW_ACTION_POST_PTT_UP) && !taken_over && !post_ptt(MUSE_PTT_UP)) {
        s_up_owed = true;
    }
    if (act & MUSE_WW_ACTION_CONVERTED_TO_PTT) {
        ESP_LOGI(TAG, "the talk button took over");
    }
    if (act & MUSE_WW_ACTION_SUBMITTED) {
        ESP_LOGI(TAG, "wake: captured %.1fs, preroll %.1fs",
                 s_capture_chunks * (double)MUSE_AUDIO_CHUNK / MUSE_AUDIO_RATE,
                 (double)s_seeded_frames / MUSE_AUDIO_RATE);
    }
    if (act & MUSE_WW_ACTION_CANCELLED) {
        if (before == MUSE_WW_ARMED) {
            muse_state_set_caption("%s", "");   /* ours to clear; no churn beyond that */
            ESP_LOGI(TAG, "wake ignored (no speech followed)");
        } else {
            ESP_LOGI(TAG, "hands-free note dropped (listening turned off)");
        }
    }
}

/* Wake task only: turn the published desire flags into transitions
 * on the pre-roll ring, core, and runner. Outside init this is the one place
 * those objects are mutated, so no other task can race them. */
static void apply_requests(void)
{
    s_listen_gen = atomic_load(&s_disables);
    bool on = permitted();
    if (on != s_applied_enabled) {
        if (on) {
            /* Re-enabled while a disable is still closing a capture:
             * let the core post its up/submit first, then reset. */
            if (muse_wakeword_core_state(&s_core) != MUSE_WW_IDLE) {
                muse_wakeword_input_t in = { 0 };
                tick(&in);
            }
            xStreamBufferReset(s_tap);   /* no task blocks on it here: we are its reader */
            s_have_seq = false;          /* the chunks skipped while off weren't lost */
            muse_ww_ring_clear(&s_pre);
            muse_wakeword_core_reset(&s_core);   /* an owed release still goes */
            atomic_store(&s_pending_down, false);
            atomic_store(&s_pending_up, false);
            ww_runner_reset(s_runner);
        } else {
            muse_ww_ring_clear(&s_pre);
            atomic_fetch_add(&s_disables, 1);   /* invalidate a queued synthetic press */
            if (muse_wakeword_core_state(&s_core) == MUSE_WW_ARMED)
                muse_state_set_caption("%s", "");
            /* The core closes an open capture on its next ticks with
             * enabled=false; the task keeps ticking until it is idle. */
        }
        s_applied_enabled = on;
        ww_runner_set_listening(s_runner, on);
        ESP_LOGI(TAG, "listening %s (runner=%s)", on ? "on" : "off", muse_wakeword_runner_kind());
    }
    if (s_turn_end_req) {
        s_turn_end_req = false;
        /* The turn is over on the voice side: close a capture still open
         * here (its release would be stray now) and forget an owed one.
         * An arming is a new session, not this turn's. */
        s_up_owed = false;
        muse_ww_state_t st = muse_wakeword_core_state(&s_core);
        if (st == MUSE_WW_CAPTURING || st == MUSE_WW_CAPTURING_PTT) {
            muse_wakeword_core_abort(&s_core);
            ESP_LOGI(TAG, "hands-free turn ended by the recorder");
        }
    }
    if (s_playback != s_applied_playback) {
        s_applied_playback = s_playback;
        ww_runner_set_suppressed(s_runner, s_applied_playback || s_applied_ptt_turn);
        muse_ww_ring_clear(&s_pre);   /* Muse's own output is never pre-roll */
        if (!s_applied_playback) {
            ww_runner_reset(s_runner);   /* no stale model state across turns */
        }
    }
    if (s_ptt_turn != s_applied_ptt_turn) {
        bool turned_off = s_applied_ptt_turn && !s_ptt_turn;
        s_applied_ptt_turn = s_ptt_turn;
        ww_runner_set_suppressed(s_runner, s_applied_playback || s_applied_ptt_turn);
        if (turned_off) {
            muse_ww_ring_clear(&s_pre);
            ww_runner_reset(s_runner);
        }
    }
}

static void snapshot_status(void)
{
    s_stats_snap = muse_wakeword_core_stats(&s_core);
    s_state_snap = (int)muse_wakeword_core_state(&s_core);
    bool ok = ww_runner_ok(s_runner);
    if (ok != s_runner_ok) {
        if (ok) {
            ESP_LOGI(TAG, "runner recovered");
        } else {
            ESP_LOGW(TAG, "runner stopped: not listening until it reloads");
        }
        s_runner_ok = ok;
    }
}

#if MUSE_PHRASE_DEMO
bool muse_phrase_trained(void)
{
    return atomic_load(&s_passed);
}

bool muse_phrase_filming(void)
{
    return atomic_load(&s_film);
}

void muse_phrase_set_filming(bool on)
{
    if (!on || (muse_phrase_trained() && !atomic_load(&s_mode))) {
        atomic_store(&s_command,on ? FILM : CANCEL);
    }
}

bool muse_phrase_console(const char *line)
{
    if (strncmp(line,"molly.",6)) return false;
    const char *cmd=line+6;
    int op = !strcmp(cmd,"take") ? TAKE : !strcmp(cmd,"test") ? PRACTICE :
             !strcmp(cmd,"arm") ? ARM : !strcmp(cmd,"clear") ? CLEAR :
             !strcmp(cmd,"cancel") ? CANCEL : !strcmp(cmd,"film") ? FILM : 0;
    if (op && s_started) atomic_store(&s_command,op);
    printf("@molly {\"state\":%d,\"count\":%d,\"best\":%d,\"cut\":%d,\"busy\":%d,\"film\":%d,\"trained\":%d}\n",
           s_started ? atomic_load(&s_result) : DEMO_BLOCKED, atomic_load(&s_examples),
           atomic_load(&s_best),atomic_load(&s_limit),atomic_load(&s_command),atomic_load(&s_film) ? 1 : 0,
           muse_phrase_trained() ? 1 : 0);
    return true;
}

static void demo_end(int result)
{
    atomic_store(&s_demo,false);
    atomic_store(&s_film,false);
    if (s_ph) ph_reset(s_ph);
    atomic_store(&s_result,result);
    s_expiry=esp_timer_get_time()+(muse_phrase_trained() ? 1800000000LL : 600000000LL);
    muse_state_nudge();
}

static void demo_poll(void)
{
    int op=atomic_exchange(&s_command,0);
    if (!s_ph && !op) return;
    int64_t now=esp_timer_get_time();
    bool active=atomic_load(&s_demo);
    int result=atomic_load(&s_result);
    bool usb=muse_state_power().usb && !muse_state_on_battery();
    bool film=atomic_load(&s_film);
    // Only a rehearsed profile can leave USB. It can be armed again locally
    // for 30 minutes after use. Disarming never persists an ordinary wake opt-in.
    if (op==CLEAR || (s_ph && ((!usb && !muse_phrase_trained()) || (!active && now>=s_expiry)))) {
        if (active) atomic_fetch_add(&s_disables,1);
        if (s_ph) { memset(s_ph,0,sizeof(*s_ph)); free(s_ph); s_ph=NULL; }
        s_passed=false;
        atomic_store(&s_examples,0);
        atomic_store(&s_best,0);
        atomic_store(&s_limit,0);
        demo_end(DEMO_OFF);
        return;
    }
    if (film) {
        if (op==CANCEL || now>=s_film_until || muse_state_asleep() || muse_passcode_locked() ||
            !muse_settings_speaker_on() || muse_settings_volume()==0 || muse_motion_quiet() ||
            muse_journal_pending() || atomic_load(&s_mode)) {
            demo_end(DEMO_READY);
            return;
        }
        // Menus pause the microphone via permitted(). Never stitch a match
        // across leaving Home or use this mode to hold a Settings page awake.
        if (!muse_ui_face_active()) {
            if (now>=s_resume_at) ph_reset(s_ph);
            s_resume_at=now+FILM_SETTLE_US;
            return;
        }
        // Keep the display and the normal listening indicator visible on battery.
        if (now>=s_next_poke) {
            muse_state_poke();
            s_next_poke=now+2000000;
        }
        bool in_call=muse_voice_in_call();
        if (result==DEMO_HIT) {
            // Allow time for the queued call to start. A failed connection
            // must not leave the matcher permanently waiting for a hangup.
            if (in_call) s_in_call=true;
            if (in_call || (!s_in_call && now<s_expiry)) return;
            s_in_call=false;
            ph_reset(s_ph);
            s_resume_at=now+FILM_SETTLE_US;
            atomic_store(&s_result,DEMO_LIVE);
        }
        if (in_call || s_playback || s_ptt_turn) {
            if (now>=s_resume_at) ph_reset(s_ph);
            s_resume_at=now+FILM_SETTLE_US;
        }
        return;
    }
    if (active) {
        if (!usb || op==CANCEL) {
            demo_end(DEMO_READY);
        } else if (result==DEMO_HIT) {
            if (muse_voice_in_call()) s_in_call=true;
            else if (s_in_call || now>=s_expiry) demo_end(DEMO_READY);
        } else if (!permitted() || s_playback || s_ptt_turn || muse_voice_in_call()) {
            demo_end(DEMO_BLOCKED);
        } else if (now>=s_expiry) {
            demo_end(DEMO_MISS);
        }
        return;
    }
    if (!op || op==CANCEL) return;
    if ((!usb && op!=FILM) || atomic_load(&s_mode) || muse_voice_in_call() ||
        (s_playback && op!=FILM) || s_ptt_turn ||
        s_applied_enabled || (op!=TAKE && (!s_ph || s_ph->count!=PH_N)) ||
        ((op==ARM || op==FILM) && !s_passed) || (op==TAKE && s_ph && s_ph->count==PH_N)) {
        atomic_store(&s_result,DEMO_BLOCKED);
        return;
    }
    if (!s_ph) {
        s_ph=heap_caps_malloc(sizeof(*s_ph),MUSE_BIG_CAPS);
        if (!s_ph) { atomic_store(&s_result,DEMO_BLOCKED); return; }
        ph_init(s_ph);
    }
    ph_reset(s_ph);
    atomic_store(&s_best,1000);
    s_in_call=false;
    if (op==FILM) {
        s_film_until=now+FILM_DURATION_US;
        s_resume_at=now;
        s_next_poke=now+2000000;
        atomic_store(&s_film,true);
    }
    s_expiry=now+(op==ARM ? 90000000LL : op==TAKE ? 5000000LL : 12000000LL);
    atomic_store(&s_result,op==TAKE ? DEMO_TAKE : op==PRACTICE ? DEMO_TEST : DEMO_LIVE);
    atomic_store(&s_demo,true);
    if (op!=FILM && !permitted()) { demo_end(DEMO_BLOCKED); return; }
    muse_state_poke();
    muse_state_nudge();
}

static bool demo_audio(const int16_t *pcm)
{
    int result=atomic_load(&s_result);
    if (result==DEMO_HIT || !s_ph || atomic_load(&s_command) || !permitted()) return false;
    if (atomic_load(&s_film)) {
        int64_t now=esp_timer_get_time();
        if (now<s_resume_at || now>=s_film_until || muse_voice_in_call() || s_playback || s_ptt_turn) return false;
    }
    ph_frame f=ph_extract(s_ph,pcm);
    if (result==DEMO_TAKE) {
        s_ph->take[s_ph->pos++]=f;
        if (s_ph->pos==PH_TAKE) {
            int rc=ph_enrol(s_ph);
            atomic_store(&s_examples,s_ph->count);
            atomic_store(&s_limit,(int)(s_ph->cutoff*1000));
            demo_end(rc==-1 ? DEMO_QUIET : rc==-2 ? DEMO_LENGTH : DEMO_READY);
        }
    } else if (result==DEMO_TEST || result==DEMO_LIVE) {
        float score=ph_step(s_ph,f,-1);
        if (score*1000<atomic_load(&s_best)) atomic_store(&s_best,(int)(score*1000));
        if (score<s_ph->cutoff) {
            if (result==DEMO_TEST) {
                s_passed=true;
                demo_end(DEMO_PASS);
            } else {
                atomic_store(&s_result,DEMO_HIT);
                s_expiry=esp_timer_get_time()+8000000;
                return true;
            }
        }
    }
    return false;
}
#endif

static muse_wakeword_input_t next_input(const int16_t *pcm)
{
    /* One suppression gate for the core: own-voice playback and a
     * physical turn both mean "discard wakes". Runner listening and
     * suppression were applied with the transitions above. */
    muse_wakeword_input_t in = {
        .voiced = muse_wakeword_energy_voiced(pcm, MUSE_AUDIO_CHUNK, MUSE_WAKEWORD_ENERGY_RMS_DEFAULT),
        /* Read and clear at once: a press noted in between must not be lost. */
        .ptt_down = atomic_exchange(&s_pending_down, false),
        .ptt_up = atomic_exchange(&s_pending_up, false),
        .playback = s_applied_playback || s_applied_ptt_turn,
        .enabled = s_applied_enabled,
    };
#if MUSE_PHRASE_DEMO
    if (atomic_load(&s_demo)) {
        in.event = !in.playback && !in.ptt_down && !in.ptt_up && demo_audio(pcm)
                   ? WW_EVENT_WAKE : WW_EVENT_NONE;
        return in;
    }
#endif
    in.event = ww_runner_feed(s_runner, pcm, MUSE_AUDIO_CHUNK);
    return in;
}

static void wake_task(void *arg)
{
    (void)arg;
    static muse_ww_chunk_t item;
    for (;;) {
#if MUSE_PHRASE_DEMO
        demo_poll();
#endif
        apply_requests();
        /* A waiting wake ends on the clock too, whether or not audio came
         * meanwhile (a stalled tap, a reply playing): end it and its pre-roll. */
        if (muse_wakeword_core_state(&s_core) == MUSE_WW_ARMED &&
            esp_timer_get_time() - s_armed_us >= (int64_t)CONFIG_MUSE_WAKEWORD_START_TIMEOUT_MS * 1000 &&
            muse_wakeword_core_gap(&s_core, &s_pre)) {
            muse_state_set_caption("%s", "");
            ESP_LOGI(TAG, "wake ignored (no speech followed)");
        }
        /* The timeout keeps requests applied while the tap is dry. */
        unsigned wait_ms = 10;
#if CONFIG_MUSE_LONG_NOTES
        /* No audio producer while paused. Avoid waking the CPU 100 times
         * per second with listening disabled or asleep on battery. */
        if (!s_applied_enabled && !s_up_owed && muse_wakeword_core_state(&s_core) == MUSE_WW_IDLE)
            wait_ms = 100;
#endif
        if (xStreamBufferReceive(s_tap, &item, ITEM_BYTES, pdMS_TO_TICKS(wait_ms)) != ITEM_BYTES) {
            /* Disabled mid-capture with the tap now dry: one silent
             * tick is what closes the synthetic hold. */
            if (!s_applied_enabled && muse_wakeword_core_state(&s_core) != MUSE_WW_IDLE) {
                muse_wakeword_input_t in = { 0 };
                tick(&in);
            } else if (s_up_owed && post_ptt(MUSE_PTT_UP)) {
                s_up_owed = false;   /* the tap is dry, but the release still goes */
            }
            snapshot_status();
            continue;
        }
        /* Permission can change while blocked on the microphone tap. Never
         * recycle a queued chunk as pre-roll after leaving Voice Notes. */
        if (!permitted() || !s_applied_enabled) continue;
        if (s_have_seq && item.seq != s_last_seq + 1) {
            /* The voice side dropped chunks while the tap was full: no seed
             * may span the gap or come from before it. */
            ESP_LOGW(TAG, "tap gap: audio dropped before chunk %" PRIu32, item.seq);
            if (muse_wakeword_core_gap(&s_core, &s_pre)) {
                muse_state_set_caption("%s", "");   /* the wake's prompt, as when no speech follows */
            }
            ww_runner_reset(s_runner);   /* nor the model's history */
#if MUSE_PHRASE_DEMO
            if (atomic_load(&s_demo) && s_ph) ph_reset(s_ph);
#endif
        }
        s_have_seq = true;
        if (!s_applied_playback && !s_applied_ptt_turn) {
            muse_ww_ring_push(&s_pre, item.pcm, MUSE_AUDIO_CHUNK);
        }
        s_last_seq = item.seq;
        muse_wakeword_input_t in = next_input(item.pcm);
        tick(&in);
        snapshot_status();
    }
}

esp_err_t muse_wakeword_init(QueueHandle_t queue)
{
    if (s_started) {
        return ESP_OK;
    }
    if (MUSE_AUDIO_RATE != 16000) {   /* runner front-end is 16 kHz only */
        ESP_LOGE(TAG, "audio rate %d is not the runner's 16000", MUSE_AUDIO_RATE);
        return ESP_ERR_NOT_SUPPORTED;
    }
    s_queue = queue;
    s_tap = xStreamBufferCreateWithCaps(TAP_CHUNKS * ITEM_BYTES, ITEM_BYTES, MUSE_BIG_CAPS);
    s_hist_slots = heap_caps_malloc(MUSE_WAKEWORD_BACKLOG_CHUNKS * sizeof(*s_hist_slots), MUSE_BIG_CAPS);
    int16_t *pre_storage = heap_caps_malloc(PRE_FRAMES * sizeof(int16_t), MUSE_BIG_CAPS);
    s_snap = heap_caps_malloc(PRE_FRAMES * sizeof(int16_t), MUSE_BIG_CAPS);
    ww_config_t cfg = {
        .sample_rate_hz = MUSE_AUDIO_RATE,
#if CONFIG_MUSE_WAKEWORD_SENSITIVITY_LOW
        .sensitivity = WW_SENSITIVITY_LOW,
#elif CONFIG_MUSE_WAKEWORD_SENSITIVITY_HIGH
        .sensitivity = WW_SENSITIVITY_HIGH,
#else
        .sensitivity = WW_SENSITIVITY_DEFAULT,
#endif
        .vad = WW_VAD_ENERGY,
    };
    s_runner = (s_tap && s_hist_slots && pre_storage && s_snap) ? ww_runner_create(&cfg) : NULL;
    if (!s_runner) {
        if (s_tap) {
            vStreamBufferDeleteWithCaps(s_tap);
            s_tap = NULL;
        }
        free(s_hist_slots);
        s_hist_slots = NULL;
        free(pre_storage);
        free(s_snap);
        s_snap = NULL;
        ESP_LOGE(TAG, "no memory for wake word");
        return ESP_ERR_NO_MEM;
    }
    muse_ww_ring_init(&s_pre, pre_storage, PRE_FRAMES);
    muse_ww_history_init(&s_hist, s_hist_slots, MUSE_WAKEWORD_BACKLOG_CHUNKS);
    muse_wakeword_config_t core_cfg = {
        .start_timeout_chunks = muse_wakeword_ms_to_chunks(CONFIG_MUSE_WAKEWORD_START_TIMEOUT_MS),
        .end_silence_chunks = muse_wakeword_ms_to_chunks(CONFIG_MUSE_WAKEWORD_END_SILENCE_MS),
        .max_capture_chunks = muse_wakeword_ms_to_chunks(CONFIG_MUSE_WAKEWORD_MAX_CAPTURE_MS),
        .energy_endpointing = true,
    };
    muse_wakeword_core_init(&s_core, &core_cfg);
#if CONFIG_MUSE_LONG_NOTES
    atomic_store(&s_mode, muse_settings_wakeword_mode());
#if CONFIG_MUSE_WAKEWORD_STARTS_CALL
    atomic_store(&s_call_action, muse_settings_wake_calls());
#endif
#else
    atomic_store(&s_mode, muse_settings_wakeword_on() ? MUSE_WAKE_SCREEN : MUSE_WAKE_OFF);
#endif
    s_applied_enabled = permitted();
    ww_runner_set_listening(s_runner, s_applied_enabled);
    if (xTaskCreatePinnedToCoreWithCaps(wake_task, "muse_wake", WAKE_TASK_STACK, NULL,
                                        WAKE_TASK_PRIO, NULL, MUSE_AUDIO_CORE,
                                        MUSE_BIG_CAPS) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the wake task");
        ww_runner_destroy(s_runner);
        s_runner = NULL;
        vStreamBufferDeleteWithCaps(s_tap);
        s_tap = NULL;
        muse_ww_history_init(&s_hist, NULL, 0);
        free(s_hist_slots);
        s_hist_slots = NULL;
        free(pre_storage);
        muse_ww_ring_init(&s_pre, NULL, 0);
        free(s_snap);
        s_snap = NULL;
        return ESP_ERR_NO_MEM;   /* s_started stays false: every hook no-ops */
    }
    s_started = true;
    ESP_LOGI(TAG, "wake word ready: runner=%s, listening %s", muse_wakeword_runner_kind(),
             s_applied_enabled ? "on (saved opt-in)" : "off (Settings > Sound or wake.on turns it on)");
    return ESP_OK;
}

void muse_wakeword_status(muse_wakeword_status_t *out)
{
    if (!out) {
        return;
    }
    /* Diagnostic snapshot refreshed by the wake task; individual
     * fields are word-sized and may tear across one refresh. */
    *out = (muse_wakeword_status_t){
        .enabled = muse_wakeword_enabled(),
        .listening = muse_wakeword_listening(),
        .ready = s_started && s_runner_ok,
        .runner = muse_wakeword_runner_kind(),
        .state = s_state_snap,
        .wakes = s_stats_snap.wakes,
        .cancels = s_stats_snap.cancels,
        .submits = s_stats_snap.submits,
        .conversions = s_stats_snap.conversions,
        .suppressed_wakes = s_stats_snap.suppressed_wakes,
        .dropped_frames = s_tap_drops,
    };
}

#endif
