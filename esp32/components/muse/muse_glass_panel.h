// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "muse_glass.h"
void muse_edge_init(int w,int h,int radius);
bool muse_edge_mode(glass_mode_t mode,unsigned level,uint32_t primary,uint32_t secondary);
void muse_edge_status(void);
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
void muse_edge_slide(bool active);
void muse_edge_slide_drain(void);
#endif
