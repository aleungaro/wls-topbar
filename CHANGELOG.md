# Changelog

Notable highlights for each release of **wls-topbar** (formerly `scrolltb`).

## v0.14.0 (2026-12-29)
- **Wave 1 — Reliability, Power & Build Hygiene:**
  - Hardened `status_file` watching & security: capped `poll_status_inotify()` to 64 reads per wakeup (marking `reread = true` on cap), added `O_NOCTTY`, `st.st_uid == geteuid()`, and `EINTR` read retry in `stb_read_status_file()`, expanded `~/` and `$XDG_RUNTIME_DIR` in `status_file`, switched default helper path to `0700` `${XDG_RUNTIME_DIR:-/tmp/wls-topbar-$(id -u)}/wls-topbar/status.txt`, fixed `wls-status-media.sh` `playerctl` PID tracking & cleanup on `EXIT`, and fixed `wls-status-bt.sh` to iterate `$hci/rfkill*/state`.
  - Replaced fixed-interval `timerfd` with a one-shot wall-clock-aligned `timerfd` re-armed after every tick to `min(time_to_wall_boundary, effective_poll_interval)` (dropping to 60 s when all periodic probes are disabled), eliminating clock drift on non-divisor `cpu_interval` values (e.g. `7`, `45`, `59`) and NTP slew.
  - Added systemd burst tolerance (`StartLimitIntervalSec=30`, `StartLimitBurst=15` in `[Unit]`), clean exit code `0` when interrupted by `SIGINT`/`SIGTERM` during initial Wayland connect retries, NULL guards on Wayland registry/seat/pointer bindings, and a single-instance `flock` lock (`$XDG_RUNTIME_DIR/wls-topbar-${WAYLAND_DISPLAY}.lock`, bypassed when `-o`/`--output` is explicitly passed).
  - Hardened battery & async subprocess probes: verified readable `capacity` before selecting a `Battery` (skipping empty `BAT0` bays), recognized USB-C PD chargers (`strncmp(type, "USB", 3) == 0`), re-armed 100 ms reap deadlines with `STB_LOG_WARN` if `waitpid(WNOHANG)` returns `0` after `SIGKILL`, and added `!isfinite(v)` guards in `parse_wpctl_output()` and `parse_wpctl_mic_output()`.
  - Upgraded standalone `ext-workspace-v1` & foreign-toplevel handling: tracked 2D `(coord_x, coord_y)` sorting with numeric-name tie-breaker (supporting vertical-strip compositors like `niri`) and raised `STB_WL_MAX_TOPLEVELS` from `64` to `256` with a one-time saturation warning.
  - Separated `ALL_CFLAGS`/`ALL_LDFLAGS` (`-Wl,--as-needed`) in `Makefile` so command-line `CFLAGS`/`LDFLAGS` overrides work cleanly, installed `extra/status-helpers/*` into `$(DESTDIR)$(PREFIX)/share/wls-topbar/status-helpers/`, ran `test_wls_topbar` under ASan+UBSan in `make soak` and CI, and tightened `systemd-analyze verify` in CI.
- **Wave 2 & 3 — Theme Cohesion, UX Polish & Cross-Suite Features:**
  - Enabled out-of-the-box `wls-theme` support: auto-loads optional `$XDG_CONFIG_HOME/wls/theme.conf` / `~/.config/wls/theme.conf` before user config colors (with `theme = none` to opt out), unified theme parser (case-insensitive keys, warn-and-ignore unknown suite tokens), derived default `hover_color` from `bg_color` luminance (`#00000018` light / `#FFFFFF18` dark), adapted semantic badges (`PiP`, `Max`, `urgent`, `charging`, `muted`, CPU tiers, scratchpad) for light-background readability, added `~/` expansion for `font`/`font_bold`, and raised HiDPI font size cap from `64` to `128`.
  - Restricted column-pan scrolling to empty bar background so scrolling over Clock/CPU/RAM/Net/Battery/Status never misfires column jumps; made `show_output` pill clickable (`focus-output next`); parsed `"scratchpad_count"` from `wls-wm` IPC and rendered a clickable `SP N` badge (`toggle-scratchpad`); paused 60 s IPC reconnect polling once standalone Wayland protocols are active (unless `-s`/`WLS_WM_SOCKET` is explicit); printed `--help` to `stdout` and added `-V` version alias.
  - Updated `extra/wls-topbar.1`, `README.md`, `extra/PKGBUILD`, `extra/.SRCINFO`, and expanded `tests/test_wls_topbar.c` covering all Wave 1–3 features while preserving the strict `<= 2` non-core `DT_NEEDED` ceiling.

## v0.13.0 (2026-12-27)
- **Netlink, IPC, Wayland & Async Probe Resilience:**
  - Added trailing-edge `AF_NETLINK` rescan (`net_dirty`) with a `<= 100 ms` bounded `poll()` debounce window that returns cleanly to `timeout = -1` (0 idle wakeups) once flushed.
  - Added `socket_is_live()` (`SO_PEERCRED` verified) and `lstat()` ownership checks to socket discovery so stale `.sock` files never shadow a live compositor socket; capped `stb_ipc_poll_read()` to 64 lines per tick with `stb_ipc_has_pending()` draining; triggered immediate redraw + reconnect backoff on `stb_ipc_send_action()` disconnect; bounded `poll()` for active IPC backoff and 2 s `wpctl`/`brightnessctl` deadlines.
  - Cleared `has_volume = false` when `wpctl` fails or returns empty; added `ENOENT`/exit-127 backoff for `brightnessctl`; supported multi-USB-C `Mains` AC adapters and late-appearing batteries; handled `status_file` `IN_IGNORED`/missing-directory recovery; added blocking child reaping in `stb_sysinfo_destroy()` and `F_DUPFD_CLOEXEC` stdio FD collision guards in `posix_spawn`.
  - Stored `wl_output` protocol versions and called `wl_output_release()` (v3+) and `wl_seat_release()` (v5+); handled `wl_seat` removal in `on_global_remove()`; guarded `bar->configured` before drawing and waited for compositor `configure` on `SIGHUP` height resize; added 5×100 ms startup `wl_display_connect()` retry; fixed `signalfd()` fallback unblocking + top-of-loop signal flags; fixed `rt_tfd` wall-clock minute re-alignment using `tv_nsec` subtraction; added fatal Wayland/poll error diagnostics.
- **Multi-Monitor Bar, Narrow Layout, Shared Theme & Companion Helpers:**
  - Parsed `wls-wm` `get-state` `outputs[]`, `output`, `scale`, and `locked` fields, rendering per-output active workspaces, scale, and focused-output accents across multi-monitor setups (with seamless single-output fallback) and optional `show_output = true` indicator.
  - Added two-pass priority right-zone layout so `PiP`/`Float`/`Max` mode badges and `status_file` text are never starved on narrow bars; added standalone `ext-workspace-v1` mouse-wheel workspace scrolling and suppressed dead `BRAND`/`TITLE` click hitboxes when `wls-wm` IPC is inactive.
  - Added `theme = <path>` shared `wls` suite theme include (depth 1, `~/` expansion, `#RRGGBB` preserving `0xE8` bg alpha + `#RRGGBBAA`, explicit post-`theme` key override, atomic rollback), unified dark default palette (`#14171EE8`, `#DCE3F0FF`, `#7FC8FFFF`, `#7A8599FF`, `#2C3444FF`), unified booleans (`true|false|on|off|yes|no|1|0`), validated `strtol()` with `file:line` & overlong-line/`ferror()` diagnostics, `--check-config`, and zero-dep `WLS_TOPBAR_LOG` (`error|warn|info|debug`).
  - Added zero-DBus POSIX `extra/status-helpers/` (`wls-status-media.sh`, `wls-status-dnd.sh`, `wls-status-bt.sh`) using same-dir `mktemp` + control-char sanitization (plus control-char stripping in `stb_read_status_file()`).
- **Packaging, CI/Release Parity & Expanded Tests:**
  - Fixed `extra/wls-topbar.service` (`@PREFIX@` substitution in `Makefile`, `ExecReload`, `ConditionEnvironment=WAYLAND_DISPLAY`, `KillMode=process`, removed `ProtectSystem=strict` and aligned `# LockPersonality=yes` for user units).
  - Updated CI & release workflows with `-Werror`, `gcc -fanalyzer`, `systemd-analyze verify`, `shellcheck` on status helpers, `DT_NEEDED <= 2` + 4-file version parity checks, stripped tarball binaries, and `.SRCINFO` generation.
  - Expanded `tests/test_wls_topbar.c` to 11 suites with PID-scoped/`mkdtemp` temp paths covering `wl_wm.c`, `theme = ...`, multi-output IPC/render, fragmented/oversized IPC, real async `wpctl`, `net_dirty` debounce, and config error diagnostics while preserving the strict `<= 2` non-core `DT_NEEDED` ceiling.

## v0.12.1 (2026-12-26)
- **Security, Protocol & Performance Hardening:**
  - Restored the `STB_DIRTY_RIGHT` dirty-strip fast path across main-loop redraws, `SIGUSR1`, `SIGCHLD`, and `timerfd` ticks; tracked per-SHM-slot `clock_x`/`clock_w` with tight union bounds so `STB_DIRTY_CLOCK` clears never overlap adjacent widgets or leave ghost pixels across triple-buffered slots.
  - Tracked and destroyed `ext_workspace_group_handle_v1` proxies cleanly and cleared workspace/toplevel arrays on `finished`/teardown in `src/wl_wm.c`.
  - Bounded `stb_sysinfo_poll_netlink()` to 128 packets per poll with a 100 ms `read_net()` debounce, and synchronized `AF_NETLINK` + IPC socket state on `SIGHUP` config reload (`stb_sysinfo_sync_netlink()`).
  - Fixed `SIGCHLD` short-circuit reaping of `brightnessctl`, added `POLLOUT` handling when `wl_display_flush()` returns `EAGAIN`, guarded singleton Wayland globals against multi-seat overwrites, destroyed `app.wl_wm` on early display-connect failure, eliminated `stb_display_snap` padding UB via `memset`/`memcpy`, validated `\uXXXX` hex digits in `parse_json_str()`, handled `EINTR` in `stb_ipc_poll_read()`, and propagated `stb_config_load_file()` failures from `stb_config_load_auto()`.

## v0.12.0 (2026-12-26)
- **Tier 3 Strategic Multi-Compositor, Netlink & Dirty-Strip Rendering:**
  - Added standalone Wayland protocol fallback (`src/wl_wm.c`) supporting `ext-workspace-v1` (clickable workspace pills with active/urgent state) and `wlr-foreign-toplevel-management-v1` (focused app name, title, and maximized state) when `wls-wm` IPC is unavailable or disabled via `--standalone` / `ipc = false`.
  - Replaced periodic `/sys/class/net` polling with an event-driven Linux `AF_NETLINK` (`NETLINK_ROUTE`, `RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR`) socket in `src/sysinfo.c` multiplexed directly into the main `poll()` loop (zero new dependencies, automatic fallback if netlink is unavailable).
  - Added dirty-strip zone rendering (`stb_renderer_draw_zones()`) with per-SHM-slot `has_valid_frame` / `missed_dirty` tracking so clock-only ticks and right-zone telemetry ticks clear, repaint, and damage only the affected horizontal strip instead of redrawing the entire bar.
  - Preserved the strict 2-library runtime ceiling (`wayland-client`, `freetype2`) and added unit & ASan+UBSan soak coverage for `ipc = false`, `AF_NETLINK`, and dirty-strip zone rendering.

## v0.11.0 (2026-12-26)
- **Tier 2 Wayland UX, Clock Alignment & Test Expansion:**
  - Added `wp_cursor_shape_v1` client support (0 extra runtime libraries) so hovering clickable pills shows a pointer hand cursor and empty bar areas restore the default arrow cursor.
  - Aligned `timerfd` initial expiration to minute boundaries when `clock_seconds = false`, recomputed `hover_idx` after hitbox-shifting redraws, and added sliding 8-pill workspace windowing around the active workspace when `ws_len > 8`.
  - Deduplicated `stb_monotonic_ms()` across `src/sysinfo.c` and `src/main.c`.
  - Added `socketpair` IPC streaming/disconnect tests and FIFO/symlink security tests in `tests/test_wls_topbar.c`.

## v0.10.2 (2026-12-26)
- **Tier 1 Security, Reliability & Integration Hardening:**
  - Replaced flat `strstr` JSON key lookup with a string- and nesting-aware scanner in `src/ipc_client.c`, preventing window titles containing JSON substrings from spoofing bar state.
  - Cleared `ipc->state` on `stb_ipc_disconnect()` and guarded title/mode-badge rendering with `wm->connected` so stale titles/badges disappear on compositor disconnect.
  - Filtered `scope == "Device"` in `scan_power_supply()` so Bluetooth/HID peripheral batteries never shadow laptop batteries, and added 200 ms jitter slack to net/battery/backlight throttles.
  - Added `SIGCHLD`, `SIGINT`, and `SIGTERM` to `signalfd` (eliminating `wpctl`/`brightnessctl` EOF-vs-`waitpid` stalls), re-checked redraws after `wl_display_prepare_read()`, reset `bitmap_cap = 0` in `clear_glyph_cache()`, and added `-v`/`--version` + CLI argument validation.
  - Commented `NoNewPrivileges`/`RestrictSUIDSGID` in `extra/wls-topbar.service` so `on_click_*` hooks using `sudo`/`pkexec` work; switched `Makefile` to `CC ?= gcc` + explicit `-fPIE`/`-pie`; stripped release binary in `release.yml`; synced docs/manpage/`BENCHMARKS.md` and added `DT_NEEDED`/`build/bench`/manpage checks in CI.

## v0.10.1 (2026-12-19)
- **Phase 3 Release Checksum Automation:** Updated `.github/workflows/release.yml` to compute the real tag-tarball SHA-256 checksum and attach an AUR-ready `PKGBUILD` to GitHub Releases.

## v0.10.0 (2026-12-19)
- **Phase 2 Performance Optimizations:**
  - Used `stb_damage_union_x(old_clock, new_clock)` for clock-only ticks in `render_and_commit()` so proportional-font digit width shifts no longer fall back to full-bar Wayland damage.
  - Reused glyph bitmap allocations (`bitmap_cap` + `realloc()`) in `get_glyph()` instead of `free()`/`malloc()` on every cache miss/eviction.
  - Throttled `/sys/class/net` interface scans in `stb_sysinfo_update()` to 5 s intervals (`last_net_ms`).

## v0.9.3 (2026-12-19)
- **Phase 1 Security & Integration Quick Wins:**
  - Hardened `Makefile` to preserve environment `CFLAGS`/`LDFLAGS` with `-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2`, and `-Wl,-z,relro,-z,now`.
  - Hardened `stb_config_load_file()` (`open(O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)` + `fstat` `S_ISREG` + 1 MiB cap) and added `O_NOFOLLOW` to `stb_read_status_file()`.
  - Added systemd unit sandboxing (`NoNewPrivileges`, `RestrictSUIDSGID`, `ProtectSystem=strict`, `LockPersonality`) in `extra/wls-topbar.service`.
  - Updated commented `on_click_*` examples from `foot -e` to `wls-term -e` in `config.conf` and `src/config.c`.

## v0.9.2 (2026-12-19)
- **Integration & Product Readiness Polish:**
  - Renamed internal header `src/scrolltb.h` to `src/wls_topbar.h` and added `WLS_TOPBAR_VERSION`.
  - Updated stale version banners in `config.conf`, `src/config.c`, and test runners.
  - Documented avoiding duplicate launch in `extra/wls-topbar.service` when `wls-wm` runs `exec = wls-topbar`.
  - Added CI version-parity check across `src/wls_topbar.h`, `extra/PKGBUILD`, and `extra/.SRCINFO`.

## v0.9.1 (2026-12-15)
- **Final Audit Hardening & Benchmarks:** Removed `IN_MODIFY` from parent-directory `status_file` inotify mask (preventing idle wakeup storms in shared directories), required `S_ISREG` in `stb_read_status_file()`, pointed example `status_file` to user-private runtime dir, and added `tests/bench.c` (`make bench`) + `BENCHMARKS.md`.

## v0.9.0 (2026-12-15)
- **Horizontal Dirty-Rect `wl_surface_damage_buffer`:**
  - Tracked previous hover hitbox bounds (`prev_hover_x`, `prev_hover_w`), clock bounding box (`clock_x`, `clock_w`), and per-bar dirty flags on `struct stb_bar` alongside physical pixel hitbox spans (`px0`, `px1`).
  - Hover-only redraws now compute the clamped physical-pixel horizontal union (`stb_damage_union_x()`) of the old and new hover hitboxes and submit `(dmg_x, 0, dmg_w, phys_h)` to `wl_surface_damage_buffer()` instead of full-bar damage.
  - Clock-only ticks (identical non-clock snapshot fields and unchanged clock width) submit minimal horizontal clock damage, always falling back to full-bar damage on first frame, resize, or layout change.
- **Corner-Only Analytical SDF in `fill_rounded_rect()`:**
  - Split `fill_rounded_rect()` into fast `fill_rect()` calls for the central horizontal band and top/bottom interior strips with 1D edge anti-aliasing, executing the `double` SDF + `sqrt()` loop only on the 4 `r × r` corner quadrants.
- **Single Clock Formatting per Render/Snap Cycle:**
  - Formatted the clock string once per render/snap cycle in `main.c` and passed it directly into `stb_renderer_draw()`, avoiding duplicate `localtime_r`/`strftime` calls across multi-output bars.

## v0.8.0 (2026-12-15)
- **Cross-Stack `wls-wm` Synergies:**
  - Made the `kb_layout` pill interactive (`STB_HIT_KB_LAYOUT`) with hover capsule highlight and left-click sending `action switch-kb-layout` over `wls-wm` IPC (or running optional `on_click_kb_layout` if configured).
  - Parsed `"urgent":true|false` (both top-level and per-workspace) from `wls-wm` IPC state and rendered a subtle amber/coral notification dot and workspace pill tint when urgent windows are present.
- **Lightweight `status_file` + `inotify` Slot:**
  - Added optional `status_file` and `on_click_status` config keys (default empty = hidden, zero overhead). Watches the file's parent directory with Linux `inotify` (`IN_NONBLOCK | IN_CLOEXEC`, 0 new libraries), reads the first line (capped to 64 bytes, `\r\n` stripped, UTF-8 safe), and renders a subtle pill before system metrics.
- **Microphone Mute Badge & `wpctl` `ENOENT` Backoff:**
  - Added `show_mic` (default `true`): probes `@DEFAULT_AUDIO_SOURCE@` asynchronously via `wpctl` and shows a compact, clickable `Mic Off` badge only when muted (auto-hidden when unmuted or when no source exists).
  - Tracked `wpctl_missing` when `posix_spawnp("wpctl", ...)` fails with `ENOENT` (or exit status 127) to avoid re-spawning on hover or 60 s ticks on systems without WirePlumber.
- **Light-Theme, Clock & Multi-Compositor Polish:**
  - Derived battery hollow interior color and idle CPU bar, active workspace, `status_file`, and `kb_layout` pill alphas from `bg_color`, `fg_color`, and `hover_color` instead of hardcoded dark/white-alpha values.
  - Preserved custom `clock_format` when toggling `show_seconds` by splicing `:%S` after `%H:%M` / `%I:%M` (or expanding `%R`).
  - Hid the hardcoded `"wls-wm"` app label and skipped `STB_HIT_BRAND`/`STB_HIT_TITLE` hitboxes when not connected to `wls-wm` (e.g. under `niri`, `sway`, or `hyprland`).
  - Released `wl_pointer` cleanly when `WL_SEAT_CAPABILITY_POINTER` drops in `on_seat_caps`.

## v0.7.0 (2026-12-15)
- **Automated ASan + UBSan Soak & Stress Testing (`make soak`):**
  - Added `tests/test_soak.c` and the `make soak` Makefile target compiled with `-fsanitize=address,undefined -fno-omit-frame-pointer` and run with LeakSanitizer + UBSan stacktrace enforcement.
  - Exercises 500× `stb_config_load_file`/`stb_config_free` transactional reload cycles (valid, invalid, `on_click_*` hooks, `output =`, hex colors), 1,000× `stb_renderer_draw()` mixed-DPI (`1.0`/`1.5`/`2.0`/`3.0`) frames with varied UTF-8/Unicode titles, workspace pills, `PiP`/`Float`/`Max`/`kb_layout` badges, CPU tiers, battery states, brightness, and VPN/network labels, 500× `stb_ipc_parse_state_json()` malformed/long/escape/truncation/`kb_layout` stress cycles, and 500× `stb_sysinfo` probe and safety-guard stress cycles with zero leaks or sanitizer errors.
- **Defensive Hardening:**
  - Guarded `stb_renderer_draw()` against non-finite (`NaN`/`Inf`) scale values, added NULL argument checks to `stb_config_load_file()`, and tightened `end`-boundary checks in `find_json_key()` and `parse_json_bool()`.

## v0.6.1 (2026-12-15)
- **Security Hardening:**
  - Fixed a potential heap buffer over-read in `get_glyph()` on embedded non-8-bit FreeType bitmaps by adding `FT_LOAD_NO_BITMAP` and validating `pixel_mode == FT_PIXEL_MODE_GRAY`, non-NULL buffer, and `abs(pitch) >= width` before copying rows.
  - Hardened `scan_font_dir()` fallback font discovery to check `d_type == DT_REG` and font extension before `stat()`, use `lstat()` so symlinked directories are never traversed, and cap total scanned entries at 2048.
  - Checked for a free slot in `hook_pids[]` before calling `posix_spawnp()` in `spawn_shell_hook()` so child PIDs are never dropped unreaped.
- **Performance & Power Efficiency:**
  - Eliminated mixed-DPI glyph cache thrashing across multi-output bars by keying the FreeType glyph cache on `(codepoint, px_size, bold)` instead of flushing the cache on every output scale switch.
  - Reduced polling and spawn overhead: `read_net()` now filters ignored/VPN interfaces before calling `access()` on `/sys/class/net/<if>/device`, `scan_backlight()` caches `max_brightness` (`bri_max`), `read_mem()`/`read_net()` are gated on `cpu_interval` even when `show_seconds = true`, and `wpctl` is probed on `STB_HIT_VOLUME` hover/interaction (plus `SIGUSR1` and 60 s fallback) rather than every bar pointer-enter.
  - Skipped destroying and recreating the FreeType renderer on `SIGHUP` when `font_path` and `font_bold_path` are unchanged, and replaced `/ 255u` divisions in `blend_premul()` with exact shift-add arithmetic.

## v0.6.0 (2026-12-14)
- **Output Hotplug Survival & Multi-Output Layer Surfaces:** Refactored per-output bar state into `struct stb_bar` attached to each tracked `wl_output`. `on_layer_closed` now cleanly tears down only the affected bar instead of exiting; multi-output bars spawn automatically across all outputs (or hotplugged outputs matching `-o`/`output = <name>`), pointer events route by focused `wl_surface`, and `SIGHUP` reloads all active bars.
- **Non-Arch Font Discovery Fallback:** Expanded `REG_FONTS` / `BOLD_FONTS` with Debian/Ubuntu, Fedora, and `~/.local/share/fonts` paths plus a bounded (max depth 4) recursive `.ttf`/`.otf` scan under `/usr/share/fonts`.
- **Suspend/Resume Clock & Telemetry Drift:** Switched internal timers to `CLOCK_BOOTTIME` and added a `CLOCK_REALTIME` `timerfd` armed with `TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET` to trigger immediate clock and sysinfo refresh on suspend/resume, NTP, or DST jumps.
- **Physical-NIC Priority & VPN Detection:** `read_net()` now prioritizes physical NICs (`/sys/class/net/<if>/device`) over virtual interfaces (`virbr*`, `podman*`, `cni*`, `zt*`, `veth*`, `docker*`, `br-*`), separately detects active VPN interfaces (`wg*`, `tun*`, `tap*`, `tailscale*`, `ppp*`), and renders a clean VPN suffix (`Wi-Fi · VPN`, `Eth · VPN`, or `VPN`).
- **Systemd User Unit & Restart-on-Failure:** Returns exit code `1` on Wayland disconnect or missing required globals, and ships `extra/wls-topbar.service` installed to `$(PREFIX)/lib/systemd/user/wls-topbar.service`.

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
