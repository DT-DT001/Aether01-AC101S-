"""Audit one combined AC101S radio and UI smoke log without opening the port."""
import argparse
from pathlib import Path
import re
from statistics import median


APPS = """clock weather calendar notes music reader video-picker files games nes-picker recorder
settings motion barometer displacement pc-remote obs-switcher intercom gps usb-camera gallery
calculator theme""".split()
PAGES = """alarm stopwatch countdown spirit-level air-mouse-settings wallpaper-picker wifi bluetooth
nes-keymap usb-transfer status game-2048 game-crates game-snake game-jump game-dice game-fall""".split()
EXPECTED = [("route", n) for n in APPS] + [("subpage", n) for n in PAGES]


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def verify(log, rounds=100, progress=False):
    log = re.sub(r"\x1b\[[\d;]*m", "", log)
    require(rounds >= 2, "drawer navigation requires at least two rounds")
    require(log.count("Aether01 UI ready:") == 1 and log.count("ui_selftest: BEGIN ") == 1,
            "missing start or multiple boots")
    require(not re.search(r"Guru Meditation|abort\(\) was called|Brownout detector|"
                          r"CORRUPT HEAP|watchdog got triggered|\bFAIL\b", log), "failure in log")
    require(f"BEGIN rounds={rounds} routes={len(APPS)} subpages={len(PAGES)} " in log,
            "unexpected build or coverage")
    for marker in ("imu=1 baro=1 rtc=1", "scan completion success=1 BT_started=1 BT_done=1 "
                   "WiFi_generation_advanced=1", "radio_budget: cleanup success=1"):
        require(marker in log, f"missing {marker}")

    seen, heap, stamp = [], [], []
    for line in log.splitlines():
        if "ui_selftest: PASS round=" in line:
            item = re.search(r"PASS round=(\d+) (route|subpage)=([\w-]+) lcd_regions=(\d+) cleanup=idle", line)
            require(item and int(item[1]) == len(heap) + 1 and int(item[4]) > 0, line)
            seen.append((item[2], item[3]))
        elif "ui_selftest: ROUND " in line:
            end = re.search(r"\((\d+)\) ui_selftest: ROUND (\d+) heap_internal_ok=1 heap_psram_ok=1 "
                            r"internal_free=(\d+) psram_free=(\d+)", line)
            require(end and int(end[2]) == len(heap) + 1 and len(heap) < rounds, line)
            require(seen == EXPECTED, f"round {end[2]} missing, reordered or repeated pages: {seen}")
            heap.append((int(end[3]), int(end[4])))
            stamp.append(int(end[1]))
            seen = []

    print(f"Verified rounds {len(heap)}/{rounds}  apps {len(heap)*len(APPS)}  subpages {len(heap)*len(PAGES)}")
    for label, values in zip(("internal", "psram"), zip(*heap)):
        print(f"{label} free bytes  first {values[0]}  min {min(values)}  max {max(values)}  last {values[-1]}")
    if len(stamp) >= 3:
        periods = [y - x for x, y in zip(stamp[1:], stamp[2:])]
        print(f"Round 3 onward (ms)  min {min(periods)}  median {median(periods)}  max {max(periods)}")
    if progress and "SUMMARY result=" not in log:
        print("IN PROGRESS, final checks outstanding")
        return False
    require(len(heap) == rounds and not seen, "incomplete rounds")
    back = re.findall(r"CHECK route=([\w-]+) back=drawer scroll_before=(-?\d+) scroll_after=(-?\d+)", log)
    require([name for name, before, after in back if before == after] == APPS, "drawer restoration")
    require("CHECK IMU shared pose/level zero=PASS" in log, "pose reference not verified")
    for chip, code, extended in (("DPS368", "10", 0), ("ZTS8031", "11", 1)):
        if f"barometer: {chip} protocol" in log:
            require(f"SENSOR barometer id=0x{code} extended={extended} pressure_pa=" in log, "sensor profile")
            break
    else:
        raise ValueError("barometer not identified")
    standby = re.findall(r"CHECK standby-idle pass=(\d+) asleep=1 wake=1 paused_ui_ms=[012] result=PASS", log)
    require(standby == ["1", "2", "3"], "three sleep/wake passes required")
    summary = re.findall(r"ui_selftest: SUMMARY (.+)", log)
    require(len(summary) == 1, "missing or repeated summary")
    fields = dict(re.findall(r"(\w+)=(\w+)", summary[0]))
    for key, expected in dict(result="PASS", rounds=rounds, routes=rounds*len(APPS),
                              subpages=rounds*len(PAGES), actions_failed=0, dropped_regions=0,
                              dma_timeouts=0, drawer_back_passed=len(APPS), drawer_home_clicked=1).items():
        require(fields.get(key) == str(expected), f"unexpected summary field {key}")
    for line in re.findall(r"ui_selftest: (SKIP .+|WEATHER .+|SENSOR RTC .+)", log):
        print(line.rstrip())
    print(summary[0].rstrip())
    return True


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--rounds", type=int, default=100)
    parser.add_argument("--progress", action="store_true", help="show partial status and exit 2 while incomplete")
    args = parser.parse_args()
    try:
        passed = verify(args.log.read_text(encoding="utf-8", errors="replace"), args.rounds, args.progress)
    except ValueError as error:
        parser.exit(1, f"FAIL {error}\n")
    raise SystemExit(0 if passed else 2)
