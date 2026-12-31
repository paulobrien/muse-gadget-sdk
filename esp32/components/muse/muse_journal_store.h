// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "muse_personal.h"
#include "muse_journal.h"
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif
#if CONFIG_MUSE_SQUARE_BT_VOICE
void journal_directory_forget(void);
#endif

enum { J_PACKET = 25, J_HZ = 50, J_SECTOR_FRAMES = 160, J_SECTORS = 464,
       J_MAX = J_SECTOR_FRAMES * J_SECTORS, J_PART = 40 * J_HZ,
       J_CUTS = (J_MAX - 1) / J_PART, J_SHIFT = 75 };
typedef struct {
    uint32_t frames, sent;
    journal_choice_t choices[J_SLOTS];
    unsigned slot, ordinal, count, capacity;
    bool uncertain, recovered, whole;
    char session[37], name[9], instructions[NOTE_TEXT_MAX+1];
    int8_t cuts[J_CUTS];
    uint8_t packets[J_SECTOR_FRAMES][J_PACKET];
} journal_store_t;

/* Keep the original on-flash layout. A pending whole note cannot be
 * mistaken for the first WAV on a retry or a downgrade. Confirmed notes
 * still mark all legacy parts sent, so a rollback cannot send a suffix. */
#define J_WHOLE UINT32_MAX

typedef enum { STORE_CHECK, STORE_BEGIN, STORE_APPEND, STORE_SEAL, STORE_READ,
               STORE_SUBMIT, STORE_ACK, STORE_ERASE, STORE_PROBE } journal_op_t;
/* The voice task is the only caller. Each operation waits for the internal
 * flash task. Errors are user-facing constants, NULL means success. */
const char *journal_store(journal_store_t *note, journal_op_t op, unsigned index);
void journal_store_close(void);
