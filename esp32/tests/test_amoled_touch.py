# Copyright (c) Meta Platforms, Inc. and affiliates.
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at http://www.apache.org/licenses/LICENSE-2.0
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
"""The Waveshare S3 1.75/1.75C and 1.8 V2's touch taken between display transfers (boards/muse_amoled_touch.h), on
the panel's own read path: esp_lvgl_adapter 0.6.4's interrupt-mode read with the build's fix, muse_lcd_touch_read,
LVGL's read loop, and what reads the samples (the UI's tap and swipe, pairing's order, the BLE touch sink). Each
test runs one case of tests/amoled_touch_harness.c."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))   # its helpers, also when run from esp32/ as tests.<module>
from host_sanitizers import sanitizer_flags
from test_lvgl_adapter_touch_fix import APPLY, FIX, VECTOR, cmake

TESTS = Path(__file__).resolve().parent
MUSE = TESTS.parent / "components" / "muse"
MG = TESTS.parent / "components" / "muse_gadget_ble"
PROTOCOLS = TESTS.parents[1] / "protocols"

# esp_lvgl_adapter 0.6.4's touch context (esp_lv_adapter_input_touch.c, single pointer): what lvgl_touch_read uses,
# with the line the build's fix adds its fields after.
CONTEXT = r'''
#define MAX_TOUCH_POINTS_V9 5
typedef struct {
    esp_lcd_touch_handle_t handle;
    struct { float x, y; } scale;
    struct {
        esp_err_t (*custom_touch_read)(esp_lcd_touch_handle_t, esp_lcd_touch_point_data_t *, uint8_t *, uint8_t,
                                       void *);
        void *user_ctx;
    } cbs;
    bool with_irq;
    SemaphoreHandle_t touch_sem;
    lv_point_t last_point;
    lv_indev_state_t last_state;        /*!< Last touch state */
} esp_lv_adapter_touch_ctx_t;
'''


class AmoledTouch(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or shutil.which(cc[0]) is None:
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        # The harness defines what these would.
        for name in ("esp_err.h", "esp_lcd_touch.h", "esp_lcd_panel_io.h", "esp_lcd_panel_io_interface.h",
                     "esp_timer.h", "lvgl.h", "muse_input.h", "muse_ui.h"):
            (tmp / name).write_text("#pragma once\n")
        (tmp / "apply.cmake").write_text(APPLY)
        (tmp / "adapter.c").write_text(CONTEXT + VECTOR.read_text())
        subprocess.run([cmake(), f"-DFIX={FIX}", f"-DIN={tmp / 'adapter.c'}",
                        f"-DOUT={tmp / 'esp_lv_adapter_touch_read.c'}", "-P", str(tmp / "apply.cmake")],
                       check=True, capture_output=True, text=True, timeout=120)
        cls.exe = tmp / "touch"
        r = subprocess.run([*cc, "-std=c11", "-D_DEFAULT_SOURCE", "-Wall", "-Wextra", "-Werror",
                            *sanitizer_flags("-fno-sanitize-recover=all"),
                            "-I", str(tmp), "-I", str(MUSE), "-I", str(MUSE / "boards"), "-I", str(MG),
                            "-I", str(PROTOCOLS), str(TESTS / "amoled_touch_harness.c"), str(MG / "mg_ui.c"),
                            "-lm", "-o", str(cls.exe)], capture_output=True, text=True, timeout=300)
        if r.returncode:
            cls.tmp.cleanup()
            raise AssertionError(r.stdout + r.stderr)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmp.cleanup()

    def case(self, name: str) -> None:
        r = subprocess.run([str(self.exe), name], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn(f"PASS {name}", r.stdout)

    def test_a_swipe_from_confirm_that_lifts_during_the_refresh_stays_a_swipe(self) -> None:
        self.case("swipe_lifts_during_the_refresh")

    def test_a_swipe_from_confirm_that_lifts_before_the_next_read_stays_a_swipe(self) -> None:
        self.case("swipe_lifts_before_the_next_read")

    def test_a_swipe_from_confirm_that_comes_back_inside_the_slop_stays_a_swipe(self) -> None:
        self.case("swipe_out_and_back")

    def test_a_swipe_up_from_confirm_that_comes_back_inside_the_slop_stays_a_swipe(self) -> None:
        self.case("swipe_up_and_back")

    def test_a_tap_that_wobbles_inside_the_slop_confirms(self) -> None:
        self.case("tap_that_wobbles")

    def test_a_tap_inside_one_refresh_confirms(self) -> None:
        self.case("tap_inside_one_refresh")

    def test_a_fast_drag_starts_where_it_went_down(self) -> None:
        self.case("drag_starts_where_it_went_down")

    def test_a_finger_from_before_the_prompt_is_held_out_for_every_reader(self) -> None:
        self.case("finger_from_before_the_prompt")

    def test_a_late_press_still_held_is_the_same_press_for_every_reader(self) -> None:
        self.case("late_press_still_held")

    def test_a_late_tap_already_lifted_is_gone(self) -> None:
        self.case("late_tap_already_lifted")

    def test_failed_reads_after_the_capture_are_no_lift(self) -> None:
        self.case("failed_reads_are_no_lift")

    def test_a_read_outside_lvgl_is_the_adapters_own(self) -> None:
        self.case("read_outside_lvgl")

    def test_sleep_drops_a_pending_touch(self) -> None:
        self.case("sleep_drops_a_pending_touch")

    def test_a_panel_without_its_interrupt_line_is_left_alone(self) -> None:
        self.case("no_interrupt_line")


if __name__ == "__main__":
    unittest.main()
