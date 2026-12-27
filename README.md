# IziTemp

A tiny tray app that shows your CPU and GPU temperatures and power on the
**ID-COOLING SPACE LCD** screen, over your own picture or video. It replaces
SPACE LCD Software.

<img width="600" alt="Layout 1 and layout 2 on the cooler" src="https://github.com/user-attachments/assets/36c4881f-acd5-4377-b9f4-b2b0a996c36d" />

<img width="380" alt="IziTemp settings window" src="https://github.com/user-attachments/assets/5d541d2e-1be4-4007-91aa-0cfb609570f8" />

- Your own picture, GIF or video as the background
- Temperatures, or temperatures + watts, with optional hardware names and arcs
- Brightness, rotation, screen on/off from the tray
- Optional pump speed, read through the free [PawnIO](https://pawnio.eu) driver
- Cooler switches off on exit and shutdown, and starts cleanly at login
- Plain C, about 200 KB, no installer, no driver of its own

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
sh build.sh
```

## License

MIT, see [LICENSE](LICENSE).

The pump speed uses PawnIO's signed `LpcIO` module, built into the exe unmodified
(LGPL-2.1, see [LpcIO-LICENSE.txt](LpcIO-LICENSE.txt); source at
[PawnIO.Modules](https://github.com/namazso/PawnIO.Modules)).
