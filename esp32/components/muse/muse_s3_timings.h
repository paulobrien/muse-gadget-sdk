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
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Only numeric timing information. Gaps include real pauses between phrases.
typedef struct {
    int64_t began,stop,packet,last_rx;
    int call,turn,setup_ms,rx_ms,play_ms,max_gap_ms,empty_runs,write_errors,drops;
    int pct_in,pct_out,rssi,usb;
    bool ptt,empty;
} muse_call_stats_t;

static inline void stats_packet(muse_call_stats_t *s,int64_t now) {
    if(!s->stop || now<s->stop)return;
    if(!s->packet) {
        s->packet=now;
        s->rx_ms=(int)((now-s->stop)/1000);
    } else {
        int ms=(int)((now-s->last_rx)/1000);
        if(ms>s->max_gap_ms)s->max_gap_ms=ms;
    }
    s->last_rx=now;
}
static inline void stats_write(muse_call_stats_t *s,int64_t now,bool data,bool audible,bool ok,bool playing) {
    if(!ok)s->write_errors++;
    if(s->packet && now>=s->packet && ok && audible && s->play_ms<0)
        s->play_ms=(int)((now-s->stop)/1000);
    bool empty=!data && playing && s->play_ms>=0;
    if(empty && !s->empty)s->empty_runs++;
    s->empty=empty;
}
