"""Exercise Wi-Fi call timing and the Worker/firmware animation boundary offline."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]
MUSE=ROOT/'components/muse'


class S3Conversation(unittest.TestCase):
    def test_face_controls_clear_button_hints(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'controls.c'
            # Check the final placement, including the runtime adjustment for key hints.
            ui = (MUSE / 'muse_ui.c').read_text()
            def block(start, end):
                pos = ui.index(start)
                return ui[pos:ui.index(end, pos)]
            geometry = (block('#define SPEAKER_PX ', '#define SPEAKER_HOLD_MS') +
                        block('#define RIM_CLEAR ', '/* Leave a gap') +
                        block('static bool speaker_clear(int x, int y)\n{', 'static void orient_controls(void)\n{'))
            placement = block('        if (muse_board->round && panel_turn == 1)', '        lv_obj_align(s_speaker, LV_ALIGN_CENTER, x, y);')
            src.write_text(r"""
#include "muse_face_controls.h"
#include <assert.h>
#include <stddef.h>
#define COMPACT_BADGES 0
#define CONFIG_MUSE_ENHANCED_UI 1
typedef struct { int x1, y1, x2, y2; } lv_area_t, lv_obj_t;
static const int s_w = 466, s_h = 466, s_ring_in = 223;
static const struct { bool round; } board = {true}, *muse_board = &board;
static lv_obj_t hint = {233+153-14,233-129-14,233+153+13,233-129+13};
static lv_obj_t *s_mic_icon = &hint, *s_aux_icon;
static lv_area_t tile_coords(lv_obj_t *hint) { return *hint; }
""" + geometry + r"""
int main(void) {
    muse_control_pos_t p = muse_speaker_position(368, 448, false, 174, 31, true);
    assert(p.x == -124 && p.y == -182);
    p = muse_speaker_position(368, 448, false, 174, 36, false);
    assert(p.x == -140 && p.y == -180);
    p = muse_speaker_position(466, 466, true, 223, 36, false);
    assert(p.x == -119 && p.y == -139);
    p = muse_speaker_position(466, 466, true, 223, 36, true);
    const int r = (SPEAKER_PX + SPEAKER_GROW_PX) / 2, panel_turn = 0;
    int x = p.x, y = p.y;
""" + placement + r"""
    assert(controls_clear(x, y));
    p = (muse_control_pos_t){x, y};
    assert(p.x < -36 && p.y < 0);
    assert(2 * (-p.x - 36 - 4) >= 6 * 16);  // pairing suffix
    assert(p.x*p.x + p.y*p.y <= (223-36-4)*(223-36-4));
    // Both variants put a 26 or 28 px hint at (153,-129).
    int dx = 153 + p.x, dy = -129 - p.y;
    assert(dx*dx + dy*dy >= (32+14+6)*(32+14+6));
}
""")
            exe = Path(tmp) / 'controls'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', '-I', str(MUSE),
                            str(src), '-lm', '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_edge_fade_keeps_channels_separate(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'fade.c'
            src.write_text(r"""
#include "muse_avatar_fade.h"
#include <assert.h>
int main(void) {
    // The second row from the bottom used to turn red into blue (0x0018).
    assert(muse_avatar_fade_rgb565(0xf800, 5) == 0);
    for (unsigned p = 0; p <= UINT16_MAX; ++p) {
        for (unsigned a = 0; a <= 256; ++a) {
            uint16_t v = muse_avatar_fade_rgb565(p, a);
            const unsigned channels[] = {0xf800, 0x07e0, 0x001f};
            for (unsigned i = 0; i < 3; ++i) {
                unsigned mask = channels[i];
                assert((v & mask) == ((((p & mask) * a) / 256) & mask));
            }
        }
    }
}
""")
            exe = Path(tmp) / 'fade'
            subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            '-I', str(MUSE), str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_metrics_and_all_pack_subsets(self):
        with tempfile.TemporaryDirectory() as tmp:
            src=Path(tmp)/'metrics.c'
            src.write_text(r"""
#include "muse_s3_timings.h"
#include "muse_avatar_pack.h"
#include <assert.h>
#include <string.h>
static void put(uint8_t *p,uint32_t v) { memcpy(p,&v,4); }
int main(void) {
    muse_call_stats_t s={.rx_ms=-1,.play_ms=-1};
    stats_packet(&s,100);
    assert(s.rx_ms==-1);
    s.stop=10000;
    stats_packet(&s,110000);
    stats_write(&s,130000,true,false,true,true);
    assert(s.play_ms==-1);
    stats_write(&s,150000,true,true,true,true);
    stats_packet(&s,190000);
    assert(s.rx_ms==100 && s.play_ms==140 && s.max_gap_ms==80);
    stats_write(&s,210000,false,false,true,true);
    stats_write(&s,230000,false,false,true,true);
    stats_write(&s,250000,true,true,false,true);
    stats_write(&s,270000,false,false,true,false);
    assert(s.write_errors==1 && s.empty_runs==1);
    for(unsigned mask=0;mask<64;mask++) {
        uint8_t data[256]="MAVPK01",source[32]={0};
        unsigned pos=64,n=0;
        put(data+12,192+192*65536);
        put(data+20,mask);
        for(unsigned k=0;k<6;k++) if(mask&(1u<<k)) {
            n++;
            put(data+pos,k+((k==1||k==5)?0:65536)); put(data+pos+4,1);
            put(data+pos+8,14); put(data+pos+16,6);
            unsigned char nal[]={0,0,0,1,9,0xf0};
            memcpy(data+pos+24,nal,6);
            put(data+pos+20,muse_avatar_pack_crc(data+pos+24,6));
            put(data+pos+12,muse_avatar_pack_crc(data+pos+16,14));
            pos+=30;
        }
        put(data+8,pos);put(data+16,16+n*65536);
        put(data+24,muse_avatar_pack_crc(data+64,pos-64));
        put(data+60,muse_avatar_pack_crc(data,60));
        muse_avatar_pack_t pack={0};
        assert(muse_avatar_pack_parse(data,pos,source,&pack)==(mask!=0));
        assert(pack.coverage==mask);
        data[pos-1]^=1;
        assert(!muse_avatar_pack_parse(data,pos,source,&pack));
    }
}
""")
            exe=Path(tmp)/'check'
            subprocess.run(['cc','-std=c11','-Wall','-Wextra','-Werror','-I',str(MUSE),str(src),
                            str(MUSE/'muse_avatar_pack.c'),'-o',str(exe)],check=True)
            subprocess.run([str(exe)],check=True)
