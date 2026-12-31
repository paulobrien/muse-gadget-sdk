// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { J_SLOTS = 8 };
/* Compact catalogue in display order. Slot numbers can have holes. */
typedef struct {
    uint16_t seconds;
    uint8_t slot;
} journal_choice_t;

typedef enum { J_CHECK = 1, J_RECORD, J_PLAY, J_SEND, J_DELETE, J_STOP, J_NEXT } journal_action_t;
typedef struct {
    journal_action_t action;
    unsigned frames, position, sent, parts;
    journal_choice_t choices[J_SLOTS];
    unsigned encode_us, slot, ordinal, count, capacity;
    bool ready, uncertain, recovered;
    const char *message;
} journal_view_t;

bool muse_journal_request(journal_action_t action);
bool muse_journal_select(unsigned index);
void muse_journal_leave(void);
void muse_journal_view(journal_view_t *view);
void muse_journal_forget(void);
bool muse_journal_valid(void);
unsigned muse_journal_level(void);
unsigned muse_journal_saves(void);
bool muse_journal_pending(void);
void muse_journal_feed(void);
void muse_journal_run(void);

/* Voice task to the existing session task, one sequential upload at a time. */
bool muse_journal_chunk(const char *data, size_t n, const char *start_session, bool last);
bool muse_journal_ack(void);
void muse_journal_abort(void);

#ifdef __cplusplus
}
#endif
