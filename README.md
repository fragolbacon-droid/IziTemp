# IziTemp

A tiny tray app that shows your CPU and GPU temperatures and power on the
**ID-COOLING SPACE LCD** screen, over your own picture or video. It replaces
SPACE LCD Software.

<img width="380" alt="IziTemp settings window" src="https://github.com/user-attachments/assets/e57424ba-6b6d-417e-8f66-7a05b8c27865" />

- Your own picture, GIF or video as the background
- Temperatures, or temperatures + watts, with optional hardware names and arcs
- Brightness, rotation, screen on/off from the tray
- Cooler switches off on exit and shutdown, and starts cleanly at login
- Plain C, about 175 KB, no installer, no driver

Tested on a Gigabyte X870I AORUS PRO ICE, Ryzen 9 9950X3D, RTX 5090, Windows 11.
The CPU temperature comes from the Gigabyte firmware, so other boards are untested.

> Not affiliated with ID-COOLING. "SPACE" and "ID-COOLING" are their trademarks.

## Install

1. Close SPACE LCD Software and disable its startup task.
2. Put `IziTemp.exe` in its own folder, e.g. `C:\IziTemp`, and run it (it asks for administrator rights once).
3. Tray icon → **Settings…** → **Start at login**.

Settings are saved in `izitemp.ini` next to the exe.

## Build

With [w64devkit](https://github.com/skeeto/w64devkit):

```
windres izitemp.rc -O coff -o izitemp.res.o
gcc -O2 -s -mwindows -o IziTemp.exe izitemp.c izitemp.res.o -lole32 -loleaut32 -lwbemuuid -lgdi32 -ladvapi32 -lshell32 -lcomdlg32 -lpdh -lcomctl32 -lmfplat -lmfreadwrite -lm
```

## License

MIT, see [LICENSE](LICENSE).
