# scrolltb

A minimal, macOS-inspired Wayland top bar written in **C11** as the sister project to [scrollwm](../scrollwm) — built for crisp typography on 4K/ultrawide displays with near-zero resource overhead.

## Highlights (v0.1)

- **2 runtime libraries only** — `libwayland-client` and `libfreetype` (+ libc/libm). Zero GTK, Cairo, Pango, Fontconfig, GLib, or DBus.
- **macOS Top Bar aesthetic** — calm 30 px translucent dark menu bar with 1 px hairline border, analytical anti-aliased hover capsules, crisp FreeType glyph caching at native fractional HiDPI scale (`wp_fractional_scale_v1` + `wp_viewporter`), bold active app name + ellipsized title on the left, centered date/clock, and clean status readouts on the right.
- **Native `scrollwm` IPC integration** — connects to `$SCROLLWM_SOCKET` (`subscribe` NDJSON stream, 0% idle polling) for live active app/title, clickable workspace pills with horizontal strip column dots, and Scale Overview / Hotkeys triggers. Also works standalone on any `wlr-layer-shell` compositor (`niri`, `sway`, `hyprland`).
- **Event-driven native Linux probes** — reads CPU, RAM, network, and battery directly from `/proc` and `/sys` with zero background shell forks; interactive scroll-wheel & click controls on volume (`wpctl`), workspaces, and clock.

## Interactions

| Zone | Action |
|---|---|
| Brand mark (top-left) | Left-click: toggle Scale Overview · Right-click: show hotkey overlay |
| Active App Name | Left-click: center column · Middle-click: close focused window |
| Workspace Pills | Left-click: jump to workspace · Scroll: switch workspace up/down |
| Bar Background | Scroll: focus left / right column |
| Center Clock | Left-click: toggle seconds display |
| Volume | Scroll: ±5% volume · Left/Middle-click: toggle mute |

## Build & Run

```bash
make test
make
./build/scrolltb                     # Auto-connects to $SCROLLWM_SOCKET & ~/.config/scrolltb/config.conf
./build/scrolltb -c ./config.conf    # Explicit config file
```

To auto-launch with `scrollwm`, run `./build/scrolltb` inside a `scrollwm` session (or add a keybind/startup command).
