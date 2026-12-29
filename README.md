# wls-topbar — Wayland Simple Topbar

**Wayland Simple Topbar**: a minimal, macOS-inspired Wayland top bar written in **C11** (**v0.14.0**) — part of the **Wayland Simple (`wls`)** suite alongside [wls-wm](https://github.com/aleungaro/wls-wm) (Wayland Simple Window Manager) and [wls-term](https://github.com/aleungaro/wls-term) (Wayland Simple Terminal), and compatible with any `wlr-layer-shell` compositor (`niri`, `sway`, `hyprland`).

[Benchmarks](BENCHMARKS.md) · [Changelog](CHANGELOG.md) · [Man Page](extra/wls-topbar.1) · [License](LICENSE)

## Key Features

- **Strict 2-library runtime ceiling** — links only `wayland-client` and `freetype2` (+ `libc`/`libm`). Zero GTK, Cairo, Pango, Fontconfig, GLib, or DBus (~115 KB stripped binary, <5 MB RSS).
- **macOS Top Bar Aesthetic** — calm 30 px dark translucent strip with a 1 px hairline border, corner-only analytical SDF anti-aliased hover capsules, dirty-strip partial rendering & minimal horizontal `wl_surface_damage_buffer` rects for hover, clock ticks, and right-zone telemetry updates, and FreeType glyph caching at native fractional HiDPI scale (`wp_fractional_scale_v1` + `wp_viewporter`).
- **Live `wls-wm` IPC + Standard Wayland Fallback** — subscribes to `$WLS_WM_SOCKET` (with `$SCROLLWM_SOCKET` fallback; event-driven NDJSON stream, 0% idle polling) for the bold active app name, ellipsized window title, clickable workspace pills with strip column dots, per-output multi-monitor workspace/scale/focus state (`outputs`), urgent notification indicator, `PiP`/`Float`/`Max` mode badges, clickable scratchpad badge (`SP N`), optional clickable `show_output` indicator, and an optional clickable `kb_layout` pill (`show_kb_layout`). On other compositors (or with `--standalone` / `ipc = false`), automatically uses `ext-workspace-v1` (with 2D `(coord_x, coord_y)` sorting) and `wlr-foreign-toplevel-management-v1` and pauses IPC reconnect polling.
- **Native Linux & MacBook Event-Driven Probes** — reads a 4-bar CPU micro-meter (`cpu_interval`), RAM, event-driven `AF_NETLINK` (`RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR`) network state (zero periodic `/sys/class/net` scanning), MacBook/Linux sysfs battery (empty-bay safe, USB-C PD + Mains AC state, ETA, and Watts via `battery_detailed`), and `/sys/class/backlight/*` brightness (`show_brightness`, auto-hidden on desktops) directly from `/proc` and `/sys` with zero background shell forks. One-shot wall-clock-aligned `timerfd` eliminates drift across arbitrary `cpu_interval` values and backs off to 60 s when periodic probes are disabled. Volume & microphone mute (`wpctl`, with `ENOENT` backoff) and backlight (`brightnessctl`) run asynchronously on demand.
- **Out-of-the-Box Shared Theme, Signals, `status_file`, Hooks & Multi-Output** — auto-loads `~/.config/wls/theme.conf` when present (luminance-derived `hover_color` + high-contrast light-mode semantic badges), single-instance `flock` guard per `$WAYLAND_DISPLAY`, `SIGUSR1` instant volume/sysinfo refresh, `SIGHUP` live config hot-reload, optional `inotify`-watched single-line `status_file` pill (with `~/` and `$XDG_RUNTIME_DIR` expansion + UID check), optional `on_click_*` shell hooks, and per-output targeting via `-o`/`--output <name>` or `output = <name>`.

## Dependencies

**Build tools:** `gcc`, `make`, `pkgconf`, `wayland-scanner`  
**Runtime libraries (2-lib ceiling):** `wayland` (`wayland-client`), `freetype2`  
**Optional CLI helpers:** `wireplumber` (`wpctl` for volume controls), `brightnessctl` (for backlight scroll controls)

Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland freetype2
```

## Install

### Arch Linux (`extra/PKGBUILD`)

```bash
cd extra
makepkg -si
```

### From Source (`make install` / `make uninstall`)

```bash
make test                         # Build and run config, IPC JSON, and sysinfo unit tests
make soak                         # Run ASan + UBSan soak & stress tests (config, renderer, IPC, sysinfo)
make bench                        # Run -O2 renderer, IPC JSON, damage-rect & sysinfo benchmarks (see BENCHMARKS.md)
make                              # Build ./build/wls-topbar
sudo make PREFIX=/usr/local install
```

This installs:
- `$(PREFIX)/bin/wls-topbar`
- `$(PREFIX)/share/man/man1/wls-topbar.1` (view with `man wls-topbar`)
- `$(PREFIX)/lib/systemd/user/wls-topbar.service`
- `$(PREFIX)/share/wls-topbar/config.conf` (example config)
- `$(PREFIX)/share/wls-topbar/status-helpers/` (zero-DBus media/DND/Bluetooth helper scripts)
- `$(PREFIX)/share/licenses/wls-topbar/LICENSE`

To uninstall or clean build artifacts:
```bash
sudo make PREFIX=/usr/local uninstall
make clean
```

## How to Run

### 1. Automatically with `wls-wm` (Recommended)
Add `wls-topbar` to your `wls-wm` config:
```ini
exec = wls-topbar
```
Because `wls-wm` exports `$WAYLAND_DISPLAY` and `$WLS_WM_SOCKET`, `wls-topbar` connects automatically and reserves the top strut.

### 2. Standalone (e.g. inside `niri` or manually)
```bash
wls-topbar                     # Uses ~/.config/wls-topbar/config.conf (auto-created on first run)
wls-topbar -c ./config.conf    # Explicit config file
wls-topbar -s /path/to.sock    # Explicit wls-wm IPC socket
wls-topbar -o DP-1             # Target a specific Wayland output (--output <name>)
wls-topbar --standalone        # Use ext-workspace-v1 & foreign-toplevel without wls-wm IPC
wls-topbar --check-config      # Validate config file and exit 0/1 without connecting to Wayland
```

See `man wls-topbar` (or [`extra/wls-topbar.1`](extra/wls-topbar.1)) for full CLI, configuration, and signal documentation.

## Interactions

| Zone | Action |
|---|---|
| Brand mark (top-left) | Left-click: toggle Scale Overview · Right-click: show hotkey overlay |
| Active App Name | Left-click: center column · Middle-click: close focused window |
| Workspace Pills | Left-click: focus workspace · Scroll: switch workspace up / down |
| Empty Bar Background | Scroll: focus left / right column (never misfires over widgets) |
| Center Clock | Left-click: toggle seconds display preserving `clock_format` (or `on_click_clock`) |
| Scratchpad Badge (`SP N`) | Left-click: toggle scratchpad via `wls-wm` IPC |
| Output Indicator (`show_output`) | Left-click: focus next output via `wls-wm` IPC |
| Keyboard Layout (`kb_layout`) | Left-click: switch layout via `wls-wm` IPC (or `on_click_kb_layout`) |
| Status File (`status_file`) | Left-click: run `on_click_status` if configured |
| CPU (4-bar micro-meter) | Left-click: toggle numeric `%` readout (or `on_click_cpu`) |
| RAM / Network | Left-click: run `on_click_ram` / `on_click_wifi` if configured |
| Battery (AC / ETA / W) | Left-click: toggle compact `%` vs detailed ETA + Watts (or `on_click_battery`) |
| Brightness (`/sys/class/backlight/*`) | Scroll: ±5% via `brightnessctl` · Left-click: refresh (and run `on_click_brightness` if set); auto-hidden on desktops |
| Volume & Mic | Scroll: ±5% via `wpctl` · Left / Middle-click: toggle mute (`on_click_volume` overrides left-click); muted `Mic Off` badge clicks to unmute |

## Signals

```bash
pkill -USR1 wls-topbar  # Instant volume & sysinfo refresh (e.g. from volume/brightness keybinds)
pkill -HUP wls-topbar   # Hot-reload config.conf live (keeps previous config on error)
```

## Configuration

Lookup order:
1. `-c <path>` / `--config <path>`
2. `$WLS_TOPBAR_CONFIG` (fallback: `$SCROLLTB_CONFIG`)
3. `$XDG_CONFIG_HOME/wls-topbar/config.conf` (defaults to `~/.config/wls-topbar/config.conf`, auto-created on first run)

Key options in [`config.conf`](config.conf):
- **Appearance & layout:** `height`, `font`, `font_bold` (supports `~/`), `font_size`, `theme` (`~/.config/wls/theme.conf` auto-loaded if present; `theme = none` disables; explicit colors override; luminance-derived `hover_color`), colors, `clock_format`, `clock_seconds`, `output` (`auto` renders on all outputs; overridden by `-o`/`--output <name>`)
- **Gadgets & badges:** `show_title`, `show_workspaces`, `show_cpu`, `cpu_interval` (seconds, default `5`), `show_ram`, `show_net`, `show_volume`, `show_mic` (default `true`, auto-hidden unless muted), `show_brightness`, `show_battery`, `battery_detailed` (default `true`), `show_kb_layout` (default `false`), `show_output` (default `false`, clickable), `status_file` (optional `inotify`-watched single-line pill supporting `~/` and `$XDG_RUNTIME_DIR`; helper scripts installed to `$(PREFIX)/share/wls-topbar/status-helpers/`)
- **Observability:** `WLS_TOPBAR_LOG=error|warn|info|debug`, `--check-config`
- **Optional left-click shell hooks:** `on_click_wifi`, `on_click_cpu`, `on_click_ram`, `on_click_battery`, `on_click_clock`, `on_click_volume`, `on_click_brightness`, `on_click_kb_layout`, `on_click_status` (when empty, built-in click behavior applies)

## License

MIT — see [LICENSE](LICENSE).
