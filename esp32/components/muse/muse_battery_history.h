// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* One point every five minutes, plus both sides of a USB transition.
 * Relative time excludes downtime. BREAK separates boots, including when
 * the wall clock has not synchronised yet. No extra timers or bus traffic. */
enum {
    BH_CAP = 300, BH_PERIOD = 300,
    BH_USB = 1, BH_CHARGING = 2, BH_DONE = 4, BH_BREAK = 8,
};
typedef struct {
    uint32_t sec;
    uint16_t mv;   /* 0 when unavailable */
    int8_t pct;    /* -1 when unavailable */
    uint8_t flags;
} bh_point_t;

typedef struct {
    uint32_t count;
    bh_point_t points[BH_CAP];
} bh_curve_t;

typedef struct {
    bh_curve_t curve;
    bh_point_t previous;
    uint32_t origin, saved, transition, revision;
    bool started, transitioned, pending, failed;
} bh_log_t;

static inline bool bh_valid(const bh_curve_t *c, size_t size)
{
    if (size < sizeof(c->count) || !c->count || c->count > BH_CAP ||
        size != sizeof(c->count) + c->count * sizeof(bh_point_t)) return false;
    for (unsigned i = 0; i < c->count; i++) {
        const bh_point_t *p = &c->points[i];
        if (p->pct < -1 || p->pct > 100 || p->mv > 8191 || p->flags > 15 ||
            (i && p->sec < c->points[i-1].sec)) return false;
    }
    return true;
}

static inline void bh_append(bh_log_t *log, bh_point_t p)
{
    bh_curve_t *c = &log->curve;
    if (c->count == BH_CAP) {
        memmove(c->points, c->points + 1, (BH_CAP - 1) * sizeof(p));
        c->count--;
    }
    c->points[c->count++] = p;
    log->revision++;
}

/* Returns true when a flash checkpoint is due. Bound the write rate even
 * if the cable bounces. The ordinary power meter has its own checkpoints. */
static inline bool bh_sample(bh_log_t *log, uint32_t now, int mv, int pct,
                             bool usb, bool charging, bool done)
{
    bh_curve_t *c = &log->curve;
    const bh_point_t *last = c->count ? &c->points[c->count - 1] : NULL;
    if (!log->started && last) log->origin = last->sec;
    bh_point_t p = {
        .sec = log->origin + now,
        .mv = mv > 0 && mv <= 8191 ? mv : 0,
        .pct = pct >= 0 && pct <= 100 ? pct : -1,
        .flags = (usb ? BH_USB : 0) | (charging ? BH_CHARGING : 0) | (done ? BH_DONE : 0),
    };
    bool plug = log->started && ((p.flags ^ log->previous.flags) & BH_USB);
    bool full = log->started && done && !(log->previous.flags & BH_DONE);
    if (plug && last && log->previous.sec > last->sec) bh_append(log, log->previous);
    if (!log->started || !last || plug || full || p.sec - last->sec >= BH_PERIOD) {
        if (!log->started) p.flags |= BH_BREAK;
        bh_append(log, p);
    }
    log->started = true;
    log->previous = p;
    /* A scheduled checkpoint just before reconnect must not suppress
     * the last on-battery sample. Debounce actual transitions separately
     * and commit a deferred transition even if USB is now idle. */
    log->pending |= plug || full;
    if (log->pending && (!log->transitioned || now - log->transition >= 60)) {
        log->transitioned = true;
        log->pending = false;
        log->transition = log->saved = now;
        return true;
    }
    if (now - log->saved >= 3600 && (!usb || charging)) {
        log->saved = now;
        return true;
    }
    return false;
}
