# scrolltb

A minimal, macOS-inspired Wayland top bar written in **C11** — designed as the sister project to [scrollwm](../scrollwm) and compatible with any `wlr-layer-shell` compositor (`niri`, `sway`, `hyprland`).

## Key Features

- **2 runtime libraries only** — `libwayland-client` and `libfreetype` (+ `libc`/`libm`). Zero GTK, Cairo, Pango, Fontconfig, GLib, or DBus (~217 KB binary, <5 MB RSS).
- **macOS Top Bar Aesthetic** — calm 30 px dark translucent strip with a 1 px hairline border, analytical anti-aliased hover capsules, and FreeType glyph caching at native fractional HiDPI scale (`wp_fractional_scale_v1` + `wp_viewporter`).
- **Live `scrollwm` IPC Integration** — subscribes to `$SCROLLWM_SOCKET` (event-driven NDJSON stream, 0% idle polling) for the bold active app name, ellipsized window title, clickable workspace pills with strip column dots, and PiP/Float badges.
- **Event-Driven Native Linux Probes** — reads CPU, RAM, network, and battery directly from `/proc` and `/sys` with zero background shell forks; interactive volume control via `wpctl` on startup and user interaction only.

## Dependencies

**Build tools:** `gcc`, `make`, `pkgconf`, `wayland-scanner`  
**Runtime libraries:** `wayland`, `freetype2` (plus optional `wireplumber` / `wpctl` for volume controls)

Arch Linux:
```bash
sudo pacman -S gcc make pkgconf wayland freetype2
```

## Build & Test

```bash
make test     # Build and run config, IPC JSON, and sysinfo unit tests
make          # Build ./build/scrolltb
make clean    # Remove build artifacts
```

## How to Run

### 1. Automatically with `scrollwm` (Recommended)
`scrollwm`'s configs already launch `scrolltb` at startup:
```ini
exec = /home/ungaro/Projects/scrolltb/build/scrolltb
```
Because `scrollwm` exports `$WAYLAND_DISPLAY` and `$SCROLLWM_SOCKET`, `scrolltb` connects automatically and reserves the top strut.

### 2. Standalone (e.g. inside `niri` or manually)
```bash
./build/scrolltb                     # Uses ~/.config/scrolltb/config.conf (auto-created on first run)
./build/scrolltb -c ./config.conf    # Explicit config file
./build/scrolltb -s /path/to.sock    # Explicit scrollwm IPC socket
```

## Interactions

| Zone | Action |
|---|---|
| Brand mark (top-left) | Left-click: toggle Scale Overview · Right-click: show hotkey overlay |
| Active App Name | Left-click: center column · Middle-click: close focused window |
| Workspace Pills | Left-click: focus workspace · Scroll: switch workspace up / down |
| Bar Background | Scroll: focus left / right column |
| Center Clock | Left-click: toggle seconds display |
| Volume | Scroll: ±5% volume · Left / Middle-click: toggle mute |

## Configuration

Lookup order:
1. `-c <path>` / `--config <path>`
2. `$SCROLLTB_CONFIG`
3. `$XDG_CONFIG_HOME/scrolltb/config.conf` (defaults to `~/.config/scrolltb/config.conf`, auto-created on first run)

See [`config.conf`](config.conf) for all options (`height`, `font`, `font_bold`, `font_size`, colors, `clock_format`, and gadget toggles).
