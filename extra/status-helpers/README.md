# Zero-Dep `status_file` Companion Helpers

`wls-topbar` keeps its strict 2-library runtime ceiling (`wayland-client` + `freetype2`, zero DBus) by watching a single-line plain text file via Linux `inotify(7)`. These tiny POSIX `/bin/sh` scripts feed live media, Do-Not-Disturb, and Bluetooth status into `status_file` using atomic temp-file renames (`mv -f`).

## Quick Setup

1. Enable `status_file` in `~/.config/wls-topbar/config.conf`:

   ```ini
   status_file     = $XDG_RUNTIME_DIR/wls-topbar/status.txt
   # Optional click action (e.g. play/pause or toggle DND):
   on_click_status = playerctl play-pause
   ```

2. Run whichever helper fits your workflow (or launch from `wls-wm` via `exec = ...`):

| Script | Source | Usage |
|---|---|---|
| [`wls-status-media.sh`](wls-status-media.sh) | `playerctl --follow` | Event-driven now-playing stream (`> Artist - Track` / `\|\| ...`), clears when stopped. Supports `--once`. |
| [`wls-status-dnd.sh`](wls-status-dnd.sh) | `makoctl mode` | Writes `DND` when `do-not-disturb` is active; pass `--toggle` from a keybind or `on_click_status`. |
| [`wls-status-bt.sh`](wls-status-bt.sh) | `bluetoothctl` / sysfs | Writes `BT <Device>` (or `BT <N>`), falling back to `/sys/class/bluetooth`. Supports `--once` and `--interval <sec>`. |

## Examples

```sh
# Stream MPRIS media status (default: ${XDG_RUNTIME_DIR:-/tmp/wls-topbar-$(id -u)}/wls-topbar/status.txt)
./wls-status-media.sh &

# Toggle mako Do-Not-Disturb from a keybind or on_click_status
./wls-status-dnd.sh --toggle

# One-shot Bluetooth check to a custom path
./wls-status-bt.sh -o "$XDG_RUNTIME_DIR/wls-topbar/status.txt" --once
```
