# Native launcher verification

Run `python3 tests/home_ui/build_run.py` from the project root after the reader
UI suite has populated its real LVGL and font object cache. The test recompiles
the production `main/ui/app_home.c`, battery badge, weather labels, icon assets
and additional Montserrat heading sizes. Hardware state is mocked.

Checks cover all 23 drawer routes via application entry doubles, four-column
geometry, scrolling and keyboard focus, the 48px icons, and the live RTC date.
The suite compares RGB565 pixels for seven weather classes and the unavailable
fallback. A repeated snapshot must not trigger a redraw. It exercises 100
callback-driven screen replacements and 100 pointer swipes with stable timer
counts, including rejection of a stale Home button during asynchronous deletion.
Captures are exported under `build/host_home_ui/`, including `home-desktop.png`,
`drawer-top.png` and `drawer-bottom.png`. This does not certify application
internals, device refresh rate or radio operation.

Icon originals, built-in generation prompts and hashes are preserved under
`main/assets/icons/`. `tools/generate_icon_assets.py` uses the project's official
LVGL image converter to regenerate the 48px ARGB8888 C resources. Regeneration
needs Pillow, pypng and lz4; firmware builds consume the checked-in C and require
none of those Python packages. The 16 pixel arrays total 147,456 bytes before
linker removal of unused reserved icons.
