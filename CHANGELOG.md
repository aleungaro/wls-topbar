# Changelog

Notable highlights for each release of **wls-topbar** (formerly `scrolltb`).

## v0.5.1 (2026-12-14)
- **MacBook Display Backlight Selection:** `scan_backlight()` now prefers the main display backlight (highest `max_brightness`, deprioritizing auxiliary devices such as `appletb_backlight` on MacBook Touch Bar) and passes `-d <device>` to `brightnessctl` on scroll.

## v0.5.0 (2026-12-14)
- **Rebranded to `wls-topbar`:** Clean rename across binary, layer-shell namespace, `~/.config/wls-topbar/config.conf`, `$WLS_TOPBAR_CONFIG` (with `$SCROLLTB_CONFIG` fallback), and `wls-wm` IPC (`$WLS_WM_SOCKET` with `$SCROLLWM_SOCKET` fallback).
- **Packaging & Release Readiness:** Added MIT `LICENSE`, `CHANGELOG.md`, `wls-topbar(1)` man page, `Makefile` `install`/`uninstall` targets (`PREFIX`/`DESTDIR`), Arch Linux `extra/PKGBUILD` + `.SRCINFO`, and GitHub Actions CI.

## v0.4.0
- **Native Backlight Gadget:** Added `/sys/class/backlight/*` brightness probe (`show_brightness`, auto-hidden on desktops) with asynchronous ±5% scroll adjustment via `brightnessctl` and optional `on_click_brightness` hook.
- **Per-Output Targeting:** Added `-o`/`--output <name>` CLI flag and `output = <name>` config option to pin the bar to a specific Wayland output.

## v0.3.0
- **Live Config Hot-Reload:** Added `SIGHUP` handler to reload `config.conf` live while preserving the previous configuration on parse errors.
- **Window Mode & Keyboard Badges:** Added `Max` mode badge alongside `PiP`/`Float` and optional `kb_layout` indicator pill (`show_kb_layout`).
- **Click Hooks:** Added configurable `on_click_*` shell hooks for Wi-Fi, CPU, RAM, battery, clock, and volume widgets.

## v0.2.1
- **Probe Gating & Efficiency:** Skipped disabled sysinfo probes, stretched periodic `wpctl` polling to 60 s with instant `SIGUSR1` refresh, added bounds clamps, and introduced renderer fast-paths.

## v0.2
- **CPU Micro-Meter:** Added 4-bar CPU utilization micro-meter (`cpu_interval`, default 5 s) with click-to-toggle numeric `%` readout.
- **Full Battery Telemetry:** Added native Linux/MacBook sysfs battery status including AC state, time-remaining ETA, and power draw in Watts (`battery_detailed`).

## v0.1.1
- **Audit Hardening:** Switched `wpctl` invocations to asynchronous non-blocking execution, added pointer scroll axis accumulation/throttling, frame-callback gating, dirty-snapshot diffing, and IPC parser hardening.

## v0.1
- **Initial Release:** Minimal macOS-inspired Wayland top bar in C11 with FreeType glyph caching, `wlr-layer-shell`, fractional HiDPI scaling (`wp_fractional_scale_v1` + `wp_viewporter`), and a strict 2-library runtime ceiling (`wayland-client` + `freetype2`).
