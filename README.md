<p align="center"><img src="rendering.png" width="820" alt="Renewed120: the physics run at 30 Hz, the picture at 120 fps and more"></p>

<p align="center">
  <b>GTA San Andreas at 120 fps and more, with the physics of the original game.</b><br>
  <a href="https://github.com/rxmii6z/Renewed120/releases/latest">Download</a> &middot;
  <a href="https://www.nexusmods.com/gtasanandreas/mods/3203">Nexus Mods</a> &middot;
  <a href="https://www.youtube.com/watch?v=uPssjMR5gXg">Video</a> &middot;
  <a href="CHANGELOG.md">Changelog</a> &middot;
  <a href="https://github.com/rxmii6z/Renewed120/issues">Report a bug</a>
</p>

GTA San Andreas was made for 30 fps. Above that, driving, swimming, animations and many effects start to go wrong.

Renewed120 keeps the game running at its own 30 steps per second, and draws smooth pictures in between: as many as your
monitor can show. The game stays the same, only the picture changes.

![The same drive at 30 and at 120 fps](docs/30-vs-120.webp)

*The same drive at 30 and at 120 fps, shown at half speed.*

## What you get

- **A smooth picture**: camera, cars, people, cutscenes, shadows, water, weather, particles, radar...
- **The original physics**: cars, bikes, swimming and jumps behave as at 30 fps, whatever your frame rate.
- **Fast controls**: the mouse, the keyboard and the camera answer on every frame.
- **Faster loading**: the loading screens no longer wait for the monitor.
- **Borderless window**: instant Alt+Tab, at the resolution and refresh rate of your monitor.
- **Works with other mods**: any ASI loader, SilentPatch, DXVK, limit adjusters, big mod packs.

The goal is to stay as close as possible to the original game: the mod does not change how it plays.

## Install

1. You need GTA San Andreas **1.0 US** and an ASI loader, such as
   [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader) or Silent's ASI Loader.
2. Download the zip from the [releases](https://github.com/rxmii6z/Renewed120/releases/latest).
3. Extract `Renewed120.asi` and `Renewed120.ini` next to `gta_sa.exe`, or in the `scripts` folder.

That's all: the default settings are good for everyone. With another version of the game (Steam for example), the mod says
so at startup and does nothing.

## Settings

Everything is explained in [Renewed120.ini](Renewed120.ini). The ones you may want to change:

| Setting | Default | What it does |
|---|---|---|
| `FpsCap` | `0` | `0` = same as your monitor, `-1` = no limit, or any number such as `144` |
| `VSync` | `0` | `1` = no screen tearing, but slightly slower controls |
| `WindowMode` | `1` | `1` = borderless window, `0` = real fullscreen |
| `DesktopResolution` | `1` | start at the resolution of your desktop |
| `SteadyStreetLamps` | `0` | `1` = the broken street lamps of Las Venturas stay lit instead of flickering |
| `DevMenu` | `0` | `1` = developer menu on F9 |

## Developer menu

Set `DevMenu=1` in the ini, then press **F9** in the game. It shows the real frame rate and the steps of the game per
second, and turns each part of the mod on or off while you play.

![The developer menu in Las Venturas](docs/dev-menu.jpg)

| Key | Action |
|---|---|
| F9 (`DevMenuKey`) | open or close the menu |
| Page Up / Page Down | choose a line |
| Home / End | change it |

Changes are lost when you close the game, unless you choose **Save to ini**.

It is also the best way to see what the mod does. The original game draws the sea only once per step: turn **Water fix**
off at 144 fps, and the sea is missing from most of the frames.

![The sea with Water fix on, and a frame without the sea when it is off](docs/water-fix.jpg)

Two more tools for bug reports and stutters:
- `Log=1` (on by default) writes `Renewed120.log`
- `Telemetry=1` writes `Renewed120.telemetry.csv`: the time of every frame, step by step

## How it works

<details>
<summary>The technical part</summary>

The game's logic runs at a fixed rate (`LogicHz`, 30 by default) and each step simulates exactly the same time
(`FixedStep`). The frames in between only draw: they show a blend of the last two steps, and everything is put back to
its real place before the next step, so the simulation never sees it.

**Blended between two steps**
- the camera, in game and in cutscenes (camera cuts are detected and not blended)
- vehicles and their parts: wheels, doors, suspension, handlebars and forks (`VehicleParts`)
- people and their skeletons (`PedSkeleton`), cutscene characters and their props (`CutsceneSkeleton`)
- objects, the sun and the shadows it casts (`SmoothSun`)

**Fixed because the game expected one frame per step**
- water drawn on every frame (`WaterFix`), waves and spinning pickups (`SmoothClock`), fog (`SmoothFog`)
- vehicle and ped physics not touched by the extra frames (`VehicleGuard`)
- smoke, fire, debris (`SmoothFx`), sparks, dust and blood (`SmoothSparks`)
- rain, heat haze, lens flares, plane trails, clouds, timers and lock-on triangles at the right speed (`EffectTiming`)
- fixed shadows and blood pools (`StaticShadowFix`), car shadows (`SmoothCarShadows`, `CarStencilEachFrame`), lights
  (`LightsEveryFrame`, `SmoothCarLights`)

**Frame rate and performance**
- the game's 30 fps limiter and its 14 ms wait per frame are removed (`NoFrameLimiter`)
- with a frame cap, each frame starts as late as possible to show your latest move (`FastControls`)
- sounds are updated once per step, as in the original game: 1-2 ms saved per frame in dense traffic (`AudioAtLogicRate`)
- the map is loaded on every frame (`StreamEveryFrame`)

</details>

## Problems?

**The mod does nothing, and there is no `Renewed120.log`**: the ASI loader is missing, or does not read the folder where
you put the mod.

**Something looks wrong**: turn off the setting that matches it, in part 3 of the ini or in the developer menu, then
[open an issue](https://github.com/rxmii6z/Renewed120/issues) with your `Renewed120.log` and the list of your mods.

**The frame cap does not work with Widescreen Fix** (1.0.0): fixed in 1.0.1. With 1.0.0, set `SMAA = 0` in
`GTASA.WidescreenFix.ini`, or use DXVK.

**Framerate Vigilante**: not needed with this mod, which turns it off by itself (`DisableFramerateVigilante`).

<details>
<summary><b>No frame cap, "0 fps" in the developer menu, or the window is not borderless</b></summary>

If a 16-bit video mode was ever picked in the game's menu, Windows may add the compatibility fix
`DWM8And16BitMitigation` to `gta_sa.exe`. It does not show in Properties > Compatibility, but it takes over the creation
of the Direct3D device. The log then says `Present hooked afterwards`.

To remove it, run this in PowerShell (the second line as administrator), with the path of your `gta_sa.exe`:

```powershell
Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers' -Name 'C:\Games\GTA San Andreas\gta_sa.exe'
Remove-ItemProperty -Path 'HKLM:\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers' -Name 'C:\Games\GTA San Andreas\gta_sa.exe'
```

Then keep to 32-bit video modes in the game's menu.

</details>

## Build

```
cmake -S . -B build -G "Visual Studio 17 2022" -A Win32
cmake --build build --config Release
```

The plugin is written to `build/Release/Renewed120.asi`. No game files are included in this repository.

## Thanks

To **Flatroon1**, whose reports on 0.83 and 0.9 led to many of the fixes, and to everyone who sent a bug report.

## License

GPL-3.0: you can reuse and modify this code, but derived work must stay open source under the same license. See
[LICENSE](LICENSE).
