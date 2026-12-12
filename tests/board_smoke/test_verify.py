"""Synthetic parser fixtures only. These tests never count as hardware runs."""
import contextlib
import io
import unittest

from verify import APPS, EXPECTED, PAGES, verify


def fixture():
    lines = [
        "Aether01 UI ready: 23 apps",
        "imu=1 baro=1 rtc=1",
        "radio_budget: scan completion success=1 BT_started=1 BT_done=1 WiFi_generation_advanced=1",
        "radio_budget: cleanup success=1",
        f"ui_selftest: BEGIN rounds=2 routes={len(APPS)} subpages={len(PAGES)} exit=queued",
        "barometer: ZTS8031 protocol at 0x76, ID=0x11",
        "ui_selftest: SENSOR barometer id=0x11 extended=1 pressure_pa=100000",
        "ui_selftest: CHECK IMU shared pose/level zero=PASS",
    ]
    for i in (1, 2):
        for kind, name in EXPECTED:
            if i == 2 and kind == "route":
                lines.append(f"ui_selftest: CHECK route={name} back=drawer scroll_before=6 scroll_after=6")
            lines.append(f"ui_selftest: PASS round={i} {kind}={name} lcd_regions=1 cleanup=idle")
        lines.append(f"I ({i}) ui_selftest: ROUND {i} heap_internal_ok=1 heap_psram_ok=1 internal_free=32 psram_free=64")
    for i in (1, 2, 3):
        lines.append(f"ui_selftest: CHECK standby-idle pass={i} asleep=1 wake=1 paused_ui_ms=0 result=PASS")
    lines.append(f"ui_selftest: SUMMARY result=PASS rounds=2 routes={2*len(APPS)} subpages={2*len(PAGES)} "
                 f"actions_failed=0 dropped_regions=0 dma_timeouts=0 drawer_back_passed={len(APPS)} drawer_home_clicked=1")
    return "\n".join(lines)


class VerifyLog(unittest.TestCase):
    def test_fixture(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertTrue(verify(fixture(), 2))
            self.assertFalse(verify(fixture().split("ui_selftest: SUMMARY")[0], 2, True))

    def test_reject_corruption_even_with_success_summary(self):
        for before, after in [
            ("Aether01 UI ready:", "Aether01 UI ready:\nAether01 UI ready:"),
            ("route=music", "route=reader"), ("PASS round=1", "lost"),
            ("heap_psram_ok=1", "heap_psram_ok=0"), ("standby-idle pass=3", "standby-idle pass=2"),
            ("cleanup=idle", "cleanup=busy"), ("lcd_regions=1", "lcd_regions=0"),
            ("extended=1", "extended=0"), ("scroll_after=6", "scroll_after=0"),
            ("dma_timeouts=0", "dma_timeouts=1"), ("scan completion success=1", "scan completion success=0"),
            ("SUMMARY", "TRUNCATED"), ("drawer_home_clicked=1", "drawer_home_clicked=0"),
        ]:
            with self.subTest(before=before), contextlib.redirect_stdout(io.StringIO()):
                with self.assertRaises(ValueError):
                    verify(fixture().replace(before, after, 1), 2)


if __name__ == "__main__":
    unittest.main()
