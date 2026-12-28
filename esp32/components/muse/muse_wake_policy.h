#pragma once
#include <stdbool.h>

/* Stored in ww_on. An older opt-in (1) never enables screen-off listening. */
typedef enum {
    MUSE_WAKE_OFF = 0,
    MUSE_WAKE_SCREEN = 1,
    MUSE_WAKE_USB = 2,
} muse_wake_mode_t;

static inline unsigned muse_wake_next(unsigned mode)
{
    return mode < MUSE_WAKE_USB ? mode + 1 : MUSE_WAKE_OFF;
}

static inline const char *muse_wake_label(unsigned mode)
{
    return mode == MUSE_WAKE_USB ? "Screen or USB" :
           mode == MUSE_WAKE_SCREEN ? "Screen on" : "Off";
}

static inline bool muse_wake_allowed(unsigned mode, bool asleep, bool usb, bool home,
                                     bool locked, bool muted, bool quiet, bool journal)
{
    if (!home || locked || muted || quiet || journal) return false;
    return mode == MUSE_WAKE_SCREEN ? !asleep :
           mode == MUSE_WAKE_USB && (!asleep || usb);
}
