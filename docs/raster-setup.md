# The GPU's raster setup: all 8 render backends (Mesa patch 0036)

**Status (2026-12-24): the picture is right in one game; the gain is not measured.** Vigilante 8 Arcade ran with it
on a PS4 Pro (as a base PS4, Boost Mode on), about 90 s, Hoover Dam: picture fine, no GPU error in the logs. The run
with the old setup, which the gain needs, hasn't been made. If a port's picture is wrong, try the off switch first.

## What was wrong

The kit describes the PS4's GPU (Liverpool) to RADV as a Bonaire. `ac_get_raster_config()`
(`src/amd/common/ac_gpu_info.c`) therefore wrote Bonaire's `PA_SC_RASTER_CONFIG`, made for 2 render backends per
shader engine. The PS4 has 4 per engine, 8 in all.

| Value | Used by | PKR_MAP | Reaches |
|---|---|---|---|
| `0x16000012` | Bonaire; the kit until patch 0035 | 0: every tile of an engine goes to its first packer | 4 of 8 |
| `0x2a00161a` | the PS4 Linux drivers (fail0verflow's, and the Mesa forks after it); the kit from patch 0036 | 2: both packers | 8 of 8 |

"Reaches" follows from the register's definition; it isn't a measurement. `raster_config_1` is 0 in both. Nothing
later in RADV changes the value: `ac_ps4_info.h` reports 8 render backends, all enabled, so the path for chips with
disabled backends isn't taken.

## The off switch

`RADV_PS4_RASTER=0` in the environment, set before the Vulkan device is created, brings the old value back. Give a
port a setting for it, so that a wrong picture can be checked without a new build.

## What to expect

- Only work limited by the render backends can get faster: large or overlapping fills, blending, MSAA, high internal
  resolutions. A port limited by its CPU keeps its frame rate; look at the GPU's time per frame instead.
- The patch changes the shader cache's identity, so a port compiles its shaders again once after its next build.

## The A/B test

Vigilante 8 Arcade v00.12 has the switch (quick menu, DIAGNOSTICS, "All GPU pixel units", next start) and writes the
GPU's milliseconds per frame to its log every 10 s, from `ac_ps4_get_gpu_busy()`:

    [frames] 60.0 fps over the last 10 s (... frames so far); GPU <ms> ms a frame (<n> % busy), render backends: all 8

Compare the same still scene in two runs, one with each setting. The first run after an update also compiles shaders:
leave out its first minute.

| Port, scene | 4 render backends | 8 render backends |
|---|---|---|
| Vigilante 8 Arcade v00.12, the same paused scene | not measured yet | not measured yet |

The first run (Hoover Dam, all 8, the exact scene not noted) gave 8.3-9.9 ms a frame at 56-60 fps, 50-59 % busy.
