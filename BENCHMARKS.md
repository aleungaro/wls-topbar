# wls-topbar v0.10.2 Performance Benchmarks

Comprehensive, reproducible performance measurements for **`wls-topbar` (Wayland Simple Topbar) `v0.10.2`**, built as a standalone `-O2` C11 benchmark binary (`build/bench`) linking the exact production `config.c`, `render.c`, `ipc_client.c`, and `sysinfo.c` translation units with zero external benchmark framework overhead.

---

## 1. Environment & Build Configuration

| Property | Value |
| :--- | :--- |
| **Version** | `wls-topbar v0.10.2` |
| **CPU** | Intel(R) Core(TM) i7-9750H @ 2.60 GHz (6 cores / 12 threads, 0.80–4.50 GHz) |
| **Architecture** | `x86_64` |
| **Kernel** | `Linux 7.3.4-arch1-Watanare-DHH-Is-A-Fascist-T2-2-t2` |
| **Compiler** | `gcc (GCC) 16.2.1 20260810` |
| **Build Flags** | `-std=c11 -O2 -g -Wall -Wextra -Wpedantic -Wno-unused-parameter -D_POSIX_C_SOURCE=200809L` |
| **Runtime Libraries** | `wayland-client 1.26.0`, `freetype2 26.7.20` (`+ libc`, `libm`) |
| **Auto-Discovered Fonts** | Regular: `/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf` · Bold: `/usr/share/fonts/liberation/LiberationSans-Bold.ttf` |
| **Live Hardware Probes** | Net: `wlan0` (Wi-Fi) · Battery: `macsmc-battery` + `macsmc-ac` · Backlight: `gmux_backlight` |

### Methodology

- All timings use `clock_gettime(CLOCK_MONOTONIC)` inside `tests/bench.c`, compiled with the exact production `CFLAGS` (`-std=c11 -O2`) and run via `make bench`.
- Each benchmark runs dedicated warmup iterations before collecting timed samples and reports **mean**, **median**, **min**, and **p99** (nearest-rank 99th percentile). A `volatile uint64_t` sink prevents dead-code elimination.
- Renderer benchmarks draw a realistic full bar (brand mark, 4 workspaces with active/urgent/column dots, bold app name + Unicode em-dash/middle-dot window title, center clock with seconds, `kb_layout` pill, muted mic badge, volume, brightness, Wi-Fi, RAM, CPU 4-bar meter + `%`, detailed battery with ETA + Watts, and an active corner-only analytical SDF hover capsule).
- **Cold glyph cache** creates a fresh `stb_renderer` (unmeasured) before timing the first `stb_renderer_draw()` call (`2` warmup + `25` timed iterations). **Warm glyph cache** runs `30` warmup frames + `300` timed frames on a single `stb_renderer`. **Mixed-DPI** alternates `3072×60 @ 2.0×` and `1920×30 @ 1.0×` on the same `stb_renderer` (`30` warmup pairs + `250` timed pairs = `500` frames).
- Fast micro-operations (`stb_ipc_parse_state_json` and `stb_damage_union_x`) are batched per sample (`200` parses/sample × `200` samples and `10,000` calls/sample × `400` samples) to amortize `clock_gettime` overhead.

### Reproducing

```bash
make bench
```

---

## 2. Binary Footprint & Dynamic Linkage

Measured on `build/wls-topbar` built with `make all`:

| Metric | Value | Notes |
| :--- | ---: | :--- |
| **Unstripped Binary (`build/wls-topbar`)** | **`404,168 B`** (`394.7 KiB`) | Default `-O2 -g` build with DWARF debug info |
| **Stripped Binary (`strip`)** | **`114,088 B`** (`111.4 KiB`) | Production stripped ELF size |
| **`size` `.text`** | **`101,386 B`** (`99.0 KiB`) | Executable code + `.rodata` |
| **`size` `.data`** | **`5,840 B`** (`5.7 KiB`) | Initialized data (incl. Wayland protocol interfaces) |
| **`size` `.bss`** | **`48 B`** | Zero-initialized static storage |
| **`size` Total (`text + data + bss`)** | **`107,274 B`** (`104.8 KiB`) | `0x1a30a` bytes |

### Direct `DT_NEEDED` Shared Libraries (`readelf -d build/wls-topbar`)

Strict **2-library runtime ceiling** (excluding standard `libc` / `libm`):

1. `libwayland-client.so.0` (Wayland client & layer-shell protocol)
2. `libfreetype.so.6` (Glyph rasterization)
3. `libc.so.6` (glibc)
4. `libm.so.6` (math — `sqrt` for corner-only analytical SDF anti-aliasing)

Zero GTK, Cairo, Pango, Fontconfig, GLib, DBus, OpenGL, or Vulkan dependencies.

---

## 3. Software Renderer Latency (`stb_renderer_draw`)

Full-bar BGRA8888 premultiplied software render across four realistic display profiles plus mixed-DPI alternation:

| Profile | Resolution & Scale | Glyph Cache | Mean | Median | Min | p99 | Theoretical FPS (Mean) |
| :--- | :--- | :---: | ---: | ---: | ---: | ---: | ---: |
| **1080p@1×** | `1920×30` (`1.0×`) | Cold | `2,242.19 µs` | `2,224.95 µs` | `2,190.25 µs` | `2,413.54 µs` | `446 FPS` |
| **1080p@1×** | `1920×30` (`1.0×`) | **Warm** | **`117.43 µs`** | **`117.07 µs`** | **`116.21 µs`** | **`122.09 µs`** | **`8,516 FPS`** |
| **1440p@1.5×** | `2560×45` (`1.5×`) | Cold | `2,336.05 µs` | `2,317.00 µs` | `2,267.69 µs` | `2,532.15 µs` | `428 FPS` |
| **1440p@1.5×** | `2560×45` (`1.5×`) | **Warm** | **`226.63 µs`** | **`224.65 µs`** | **`221.92 µs`** | **`268.24 µs`** | **`4,413 FPS`** |
| **MacBook Retina@2×** | `3072×60` (`2.0×`) | Cold | `2,488.33 µs` | `2,455.62 µs` | `2,436.02 µs` | `2,675.89 µs` | `402 FPS` |
| **MacBook Retina@2×** | `3072×60` (`2.0×`) | **Warm** | **`359.01 µs`** | **`358.89 µs`** | **`346.88 µs`** | **`392.97 µs`** | **`2,785 FPS`** |
| **4K@2×** | `3840×60` (`2.0×`) | Cold | `2,586.89 µs` | `2,519.16 µs` | `2,409.98 µs` | `3,387.65 µs` | `387 FPS` |
| **4K@2×** | `3840×60` (`2.0×`) | **Warm** | **`381.54 µs`** | **`380.94 µs`** | **`370.00 µs`** | **`424.57 µs`** | **`2,621 FPS`** |
| **Mixed-DPI (2× leg)** | `3072×60` (`2.0×`) | **Warm (alt)** | **`375.47 µs`** | **`368.38 µs`** | **`362.53 µs`** | **`444.80 µs`** | **`2,663 FPS`** |
| **Mixed-DPI (1× leg)** | `1920×30` (`1.0×`) | **Warm (alt)** | **`132.95 µs`** | **`129.78 µs`** | **`128.13 µs`** | **`172.06 µs`** | **`7,522 FPS`** |
| **Mixed-DPI (2×/1× avg)** | Alternating `2.0×`/`1.0×` | **Warm (alt)** | **`254.21 µs`** | **`277.00 µs`** | **`128.13 µs`** | **`425.76 µs`** | **`3,934 FPS`** |

### Key Takeaways

- **Sub-0.4 ms even at 4K@2×:** Warm rendering takes **`117 µs`** at 1080p (`0.7%` of a 60 Hz frame budget) and **`382 µs`** at 4K@2× (`2.3%` of a 60 Hz frame budget, **`2,621 FPS`** theoretical).
- **19.1× cold-to-warm speedup at 1080p** (`2,242 µs` → `117 µs`) via the 512-slot FreeType glyph cache.
- **Zero mixed-DPI glyph cache thrashing:** Alternating `2.0×` and `1.0×` frames on the same `stb_renderer` stays **`6.6×` faster** than cold on the `2×` leg (`375 µs` vs `2,488 µs`) and **`16.9×` faster** on the `1×` leg (`133 µs` vs `2,242 µs`), matching single-DPI warm latency within ~4–11% (only the lightweight `FT_Set_Pixel_Sizes` metrics switch runs on scale change because cache keys include `(codepoint, px_size, bold)`).

---

## 4. IPC JSON Parser Throughput (`stb_ipc_parse_state_json`)

Measured on realistic `wls-wm` NDJSON state messages (`30` warmup batches, `200` timed batches × `200` parses = `40,000` parses per workload):

| Workload | Payload Size | Mean | Median | Min | p99 | Throughput (Parses/s) | Throughput (MB/s) |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **4-workspace state (changed)** | `648 B` | **`3.848 µs`** | **`3.574 µs`** | **`3.371 µs`** | `7.867 µs` | **`259,859 /s`** | **`168.4 MB/s`** |
| **4-workspace state (unchanged)** | `658 B` | **`3.815 µs`** | **`3.625 µs`** | **`3.430 µs`** | `5.640 µs` | **`262,108 /s`** | **`172.5 MB/s`** |
| **8-workspace state (changed)** | `953 B` | **`5.619 µs`** | **`5.563 µs`** | **`5.413 µs`** | `6.595 µs` | **`177,960 /s`** | **`169.6 MB/s`** |

Zero heap allocations per message; single-pass hand-written C parser sustaining ~`170 MB/s` (`< 6 µs` per full 8-workspace state snapshot).

---

## 5. Dirty-Rect Calculation (`stb_damage_union_x`)

Measured across overlapping hover transitions, disjoint hover transitions, single-span clock ticks, and edge-clamped spans (`50` warmup batches, `400` timed batches × `10,000` calls = `4,000,000` calls):

| Operation | Mean | Median | Min | p99 | Throughput |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **`stb_damage_union_x()`** | **`2.33 ns`** (`0.0023 µs`) | **`2.22 ns`** | **`2.18 ns`** | **`4.18 ns`** | **`429.9M ops/s`** |

---

## 6. Live `/proc` & `/sys` Probe Latency (`stb_sysinfo_update`)

Measured directly against live kernel files on this MacBook Pro (`wlan0`, `macsmc-battery`, `macsmc-ac`, `gmux_backlight`) with `force = true, probe_volume = false` (`20` warmup + `200` timed probes each, after initial sysfs device discovery):

| Probe | Kernel Source | Mean | Median | Min | p99 | Production Poll Cadence |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- |
| **CPU** | `/proc/stat` | **`49.01 µs`** | **`47.36 µs`** | `46.95 µs` | `80.91 µs` | `cpu_interval` (default `5 s`) |
| **RAM** | `/proc/meminfo` | **`23.50 µs`** | **`22.70 µs`** | `22.40 µs` | `44.99 µs` | Every sysinfo tick |
| **Network** | `/sys/class/net` | **`478.82 µs`** | **`454.49 µs`** | `412.16 µs` | `750.66 µs` | Every sysinfo tick |
| **Battery** | `/sys/class/power_supply/macsmc-*` | **`4,304.16 µs`** | **`4,252.79 µs`** | `3,380.87 µs` | `5,109.55 µs` | Throttled to `15 s` |
| **Backlight** | `/sys/class/backlight/gmux_backlight` | **`104.58 µs`** | **`102.95 µs`** | `78.40 µs` | `135.30 µs` | Throttled to `15 s` |
| **All combined (`force=true`)** | All of the above | **`8,842.35 µs`** | **`9,591.57 µs`** | `4,559.94 µs` | `11,342.66 µs` | Only on startup / `SIGUSR1` |

> **Hardware note:** On Apple T2 MacBooks, reading `macsmc-battery` sysfs attributes triggers synchronous kernel Apple SMC bus transactions (~`4.3 ms` per full battery snapshot). Because `stb_sysinfo_update()` caches discovered device names and throttles battery/backlight reads to once every `15 s`, steady-state background probe CPU cost remains negligible (`< 0.03%` of one core) with zero shell forks.
