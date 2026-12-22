# Checking ultrawide framing

The US port's 21:9 mode uses a 64:27 camera. A 3440 × 1440 screen shows about 3413 pixels of gameplay width. The original 4:3 area is 1920 pixels wide. Leave the aspect ratio under the camera's control so the movie player can use its own proportions.

[Play-Abyss.cmd](../Play-Abyss.cmd) selects the wide camera and native movie player for one session. It captures stdout and stderr in a dated log under the game's `logs` folder. For the regular launcher, use `logs/last_run.log`. Logs may contain local file paths.

## Movie check

From the repository root, with NumPy installed and FFmpeg on PATH, run

```
python tools/check_movie_rows.py "path/to/disc.iso"
```

The tool reads the movie archive in place, checks frame counts against Sofdec headers when available and compares the removed rows with the size-specific table in [sofdec.cpp](../src/fmv/sofdec.cpp). It flags bright pixels in the bars for manual inspection. It does not change the disc or the movie player.

The US disc check against the 0.6.1 table covered 50,973 frames in 30 clips. Widths below include pixel aspect correction and assume a 1440-pixel screen height.

| Movie | Removed rows, top / bottom | Display width |
| --- | --- | ---: |
| AS_001, AS_003–005 | 55 / 54 | 2537 |
| AS_002, AS_008 | 55 / 56 | 2552 |
| AS_006 | 49 / 49 | 2458 |
| AS_007 | 53 / 56 | 2537 |
| S_101–109 | 45 / 29 | 2300 |
| AS_009, EP02_005B, EP02_005D, FE_000–009 | 0 / 0 | 1920 |

The player keeps the full ending frame for the game's credit overlay. The other 12 full-frame clips reach the top and bottom. Even the widest movie would lose about 26% of its visible height if zoomed to cover a 3440 × 1440 screen.

## Comparing captures

1. In the native Vulkan renderer, set `PS2X_SCREENSHOT_DIR` and `PS2X_SCREENSHOT_FIELDS` (comma-separated field numbers) for a test run. Keep the window visible. For a reference run use `toa.exe` with `PS2X_WIDESCREEN=off`, `PS2X_ASPECT=4:3` and `TOA_MOVIE_VIEW=0`.
2. Use a different capture directory for [Play-Abyss.cmd](../Play-Abyss.cmd). Keep the same scale, texture pack and inputs. Compare matching scenes because timing can vary.
3. Open [compare_framing.html](../tools/compare_framing.html) locally. Select a raw PNG from each run. Choose **Movie** for native movie captures or **Gameplay or menu** for the other frames. The preview applies display proportions to raw captures. Desktop screenshots already have that correction.
4. Check the title choices, enter the first room, open the camp menu with Triangle and close it with Circle. Compare the character portrait, status diagrams and button prompts against the guides. Check for changes in vertical framing and for scenery beyond walls.

The 0.6.0 reference runs showed matching camp labels and button positions within one pixel after scaling. Horizontal lines behind the prompts appeared in both views. A thin vertical spoke disappeared in the wide status chart. Disabling sprite coverage restored it but introduced visible tile seams on the title screen. Keep the renderer default. Version 0.6.1 also fixes a separate issue with menu elements briefly appearing at their original position during transitions.
