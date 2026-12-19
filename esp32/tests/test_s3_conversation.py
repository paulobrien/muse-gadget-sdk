"""Exercise Wi-Fi call timing and the Worker/firmware animation boundary offline."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]
MUSE=ROOT/'components/muse'


class S3Conversation(unittest.TestCase):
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
