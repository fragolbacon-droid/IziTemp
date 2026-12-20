# IziTemp

A tiny tray app that shows your **CPU and GPU temperatures** (and power) on the **ID-COOLING SPACE LCD** AIO pump screen, on top of your own picture or video. It replaces SPACE LCD Software.

- Starts in seconds at login, no window, lives in the tray
- Your own picture, GIF or video as the background, uploaded in two clicks
- Two layouts: temperatures, or temperatures + power (watts)
- Optional hardware names (e.g. `9950X3D` / `RTX 5090`) and thin temperature arcs on the edge
- Text colour picked automatically for bright or dark videos
- Brightness, screen off/on (double-click the tray icon), rotation in 90° steps
- Cooler switches off on Exit and when Windows shuts down, and starts again cleanly at login (no leftover frame from last time)
- Written in plain C, about 150 KB, no installer, no runtime

> Not affiliated with ID-COOLING. "SPACE" and "ID-COOLING" are their trademarks; they are named here only to say which hardware this works with.

## Tested on

- ID-COOLING SPACE LCD (USB `1D6B:0121`, firmware `chs_5inch.dev1_rom1.89`)
- Gigabyte X870I AORUS PRO ICE, AMD Ryzen 9 9950X3D, NVIDIA RTX 5090, Windows 11

Other motherboards and graphics cards are untested. Feedback welcome.

## How the readings work

| Reading | Source | Notes |
|---|---|---|
| CPU temperature | Gigabyte firmware sensor through WMI (`GSA1_ACPIMethod`, read-only) | Needs administrator rights. Tested on Gigabyte only. |
| GPU temperature, power, name | NVIDIA NVML (comes with the driver) | NVIDIA cards |
| CPU power | Windows' own `Energy Meter` counter (`RAPL_Package0_PKG`) | No driver needed |
| CPU name | Windows registry | |

No kernel driver is installed or used.

## Install

1. Close SPACE LCD Software and disable its startup task (`TempMonitor_…` in Task Scheduler).
2. Put `IziTemp.exe` in a folder of its own, for example `C:\IziTemp`, and run it. It asks for administrator rights once (needed for the CPU sensor).
3. Right-click the tray icon → **Settings…** → **Start at login**. This creates a scheduled task that starts IziTemp at login with administrator rights, without a prompt each time.

### Uploading pictures and videos

Uploads are converted to the format the screen plays (480 × 480 H.264 MP4) by Windows itself: pictures and GIFs through its image decoder (WIC), videos and the encoding through Media Foundation. Nothing else to install. Anything Windows can open works: PNG, JPG, BMP, GIF, WebP and HEIC (with their free Microsoft Store extensions where needed), MP4, MOV, WMV, AVI.

Still pictures become a 5-second loop; short animations are repeated to at least 5 seconds; videos are cut at 60 seconds. Animated WebP is not supported by Windows — use the GIF or MP4 version.

## Settings

Everything is in the settings window (tray icon → **Settings…**) and saved in `izitemp.ini` next to the exe. A log of what IziTemp does is written to `izitemp.log` in the same folder.

About the refresh sliders: when a reading changes, IziTemp redraws the whole overlay on the screen (small updates leave holes in changing digits). By default that happens at most every 2 s for temperatures and every 5 s for power. Faster is possible; it is probably harmless, but it is unknown whether the cooler stores these redraws on its small memory card, which could wear it over time.

## SmartScreen

The exe is not code-signed, so Windows SmartScreen may warn the first time you run a downloaded copy (**More info → Run anyway**). You can also build it yourself from the source.

## Build

With [w64devkit](https://github.com/skeeto/w64devkit):

```
windres izitemp.rc -O coff -o izitemp.res.o
gcc -O2 -s -mwindows -o IziTemp.exe izitemp.c izitemp.res.o -lole32 -loleaut32 -lwbemuuid -lgdi32 -ladvapi32 -lshell32 -lcomdlg32 -lpdh -lcomctl32 -lmfplat -lmfreadwrite -lm
```

## The screen's protocol (short version)

The cooler is a USB serial device (CDC-ACM, 115200 8N1, DTR+RTS on). Every message starts with a 250-byte header: command byte, `EF 69`, big-endian length, then command-specific values from byte 10. Payloads follow in 250-byte blocks of 249 data bytes plus one `00`.

| Command | Meaning |
|---|---|
| `01` | Hello; the screen answers with its firmware name |
| `79`, `96` | Stop the player (`96` answers `media_stop`) |
| `7B` | Brightness (value at byte 10) |
| `7D` | Config, 5 values from byte 10; byte 13 = flip 180° |
| `82` | Sent before switching to video mode |
| `86` + one 250-byte block of `2C`, then `7B` | Sent before every full picture |
| `C8` | Full still picture, 480 × 480 × B,G,R,A |
| `6F` | Create a file on the screen's card: path from byte 10, then the size (4 bytes, little-endian); data follows in blocks |
| `6E` | File size query (path from byte 10) |
| `65` | List a folder |
| `78` | Play a video file (byte 7 = 1, path from byte 10) |
| `CA` | Full overlay picture drawn over the video (B,G,R,A) |
| `D0` | Mask of that overlay: which pixels to show (runs of 3-byte offset + 2-byte count) |
| `CC` | Update: pixel runs (3-byte offset, 2-byte count, B,G,R each), then the mask runs; mask length in header bytes 14–17 |
| `CF` | Status poll, answered with `needReSend:x\|renderCnt:y` |

## License

MIT — see `LICENSE`.
