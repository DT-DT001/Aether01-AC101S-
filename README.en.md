# Aether01 AC101S firmware

This firmware demo targets the AC101S edition of Aether01, a handheld ESP32-S31 device with 32 or 64 MiB flash, 32 MiB PSRAM, a 480 × 480 AMOLED touchscreen, and TF storage. It uses ESP-IDF 6.1 and LVGL 9.5. It supports QMI8658A/B motion sensors and selects the DPS368 or ZTS8031 pressure compensation routine at startup. Device coverage is still developing and the demo may contain bugs.

[Download firmware](https://github.com/DT-DT001/Aether01-AC101S-/releases/latest) · [中文说明](README.md) · [AC101S hardware](https://github.com/DT-DT001/Aether01-Hardware-AC101S) · [I/O and power map](docs/hardware/io-power-map.md)

## Product animations

<table>
<tr>
<th width="50%">Exterior design · 11 s</th>
<th width="50%">Details and exploded view · 21 s</th>
</tr>
<tr>
<td>

https://github.com/user-attachments/assets/1e6ff978-d480-4f49-959e-68ba20aeaecd

</td>
<td>

https://github.com/user-attachments/assets/527b8997-69ee-4e62-8166-4ab035253243

</td>
</tr>
</table>

## Interface previews

![Aether01 desktop and app drawer](docs/images/01-desktop-drawer.png)

![Everyday apps on Aether01](docs/images/02-daily-apps.png)

![Local AI voice noise suppression in Recorder and file management on the TF card](docs/images/06-recorder-files.png)

![Standard, scientific, and programmer calculator modes](docs/images/07-calculator-modes.png)

![Themes and wallpapers, stopwatch, and countdown](docs/images/08-theme-clock.png)

![Built-in games on Aether01](docs/images/03-built-in-games.png)

<details>
<summary>Motion and connectivity tools</summary>

![Orientation and spirit level in flat and tilted positions](docs/images/04-device-tools.png)

![Air mouse, OBS controls, and USB transfer](docs/images/05-connectivity.png)

</details>

The 480 × 480 screens were rendered from the firmware’s LVGL interface with demo content.

Swipe up from the desktop to open the app drawer. Returning to the drawer restores its scroll position. The drawer's Home button or a two-second hold of the physical user button opens the desktop.

The firmware includes music playback with a live five-band EQ, video, recording, a TXT reader, NES emulation, USB OTG, Wi-Fi, Bluetooth controls, and ESP-NOW push-to-talk. The clock has alarms, a lap stopwatch, and an audible countdown. The calculator has standard, scientific, and programmer modes. Attitude and the two-axis spirit level share the same zero reference. Gallery and Files open baseline JPEG, PNG, uncompressed 24/32-bit BMP, and the first frame of GIFs. Themes offer six colour palettes and store proportionally resized wallpapers in internal flash.

2048 supports swipe controls and directional acceleration gestures. Hold the device steady, then move it briskly along the plane of the screen to shift the tiles. Sokoban and Snake respond to directional touch regions, and Snake also supports tilt. Dice supports one to three dice and optional shake input. Falling Blocks includes a landing preview, quick drop, and pause.

The display dims for the final five seconds before automatic sleep. Touching the screen restores brightness and restarts the timer. Selecting Never disables both automatic dimming and sleep. The power button and screen timeout pause the foreground app while music keeps playing. Press the power button to resume. Air Mouse includes common computer shortcuts and saves drift calibration and sensitivity settings across restarts. OBS scene labels can be renamed.

Music playback supports synchronized LRC lyrics, previews the target time while scrubbing, and remembers playback position. The recorder shows a live waveform and has its own recording list. The offline Pinyin keyboard supports Chinese text entry with word candidates and an optional vocabulary extension. Long-press a file to see its details, copy it, move it, or delete it.

**Check flash capacity before selecting a download.** Both variants have 32 MiB of PSRAM. Choose the `32M` or `64M` files by flash size. Back up the board first. Full images overwrite device data.

The following ESP-IDF 6.1 commands build the **64 MB** version. See the [upgrade guide](docs/development/ac101s-firmware-upgrade.md) for the separate 32 MB build and partition checks.

```sh
idf.py --preview set-target esp32s31
idf.py --preview build
```

The AC101S application image is `build/aether01_ac101s.bin`. Flash arguments are generated in `build/flash_args`.

Original firmware by DarkThunder is licensed under [Apache-2.0](LICENSE). Third-party licences apply to their respective components and assets. [NOTICE](NOTICE) · [Third-party notices](THIRD_PARTY_NOTICES.md)
