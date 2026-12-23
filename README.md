# Renewed120

ASI plugin for **GTA San Andreas 1.0 US** (work in progress, part of the GTA SA Renewed project).

GTA SA ties its whole simulation to the frame rate: above 30 fps physics, animations and many effects start to misbehave.
Renewed120 separates the two. The world is simulated at a fixed rate (30 Hz by default) exactly like the original
game, and every frame drawn in between shows a smooth blend of the last two simulated states. The result is a high
frame rate (as high as your monitor) without breaking the game.

<img width="1671" height="941" alt="rendering" src="https://github.com/user-attachments/assets/5f4dd97c-2169-4fee-81cc-472cbd4d44fc" />

## Features

**Display**
- uses the monitor's refresh rate instead of the fixed 60 Hz (`RefreshRateFix`, `ForceHz`)
- borderless windowed fullscreen, no mode switch or black flash (`WindowMode`)
- starts at the resolution of your desktop; a resolution picked in the game's menu is kept (`DesktopResolution`)
- the game's own 30 fps frame limiter and its 14 ms wait per frame (~71 fps at most) are turned off (`NoFrameLimiter`)
- precise frame cap: automatic (monitor refresh rate), a fixed value or no cap (`FpsCap`)
- loading screens no longer wait for the monitor: a new game starts several times faster

**Controls**
- keyboard, mouse buttons and wheel followed on every frame: no late or lost press
- with a frame cap, each frame starts as late as possible, so that it shows your latest move (`FastControls`)

**Simulation / rendering split**
- game logic at a fixed rate (`LogicHz`, 20 to 30, 30 by default), each step simulating exactly the same time (`FixedStep`)
- interpolation between two simulation steps (`Interpolate`) of:
  - the camera, in game and in cutscenes (camera cuts are detected and not blended)
  - vehicles and their parts: wheels, doors, suspension, bike handlebars and forks (`VehicleParts`)
  - peds and their skeleton animations, with smooth real-time shadows (`PedSkeleton`)
  - objects and cutscene characters with the props they hold (`CutsceneSkeleton`)

**Fixes for the game systems that expected one drawn frame per simulation step**
- water drawn and animated on every frame, no blinking sea (`WaterFix`)
- vehicle and ped physics untouched by the extra drawn frames: no rear axle wobble, no icy sand (`VehicleGuard`)
- blood pools and other fixed shadows kept between steps (`StaticShadowFix`)
- particles (smoke, sparks...) and broken object pieces animated on every frame (`SmoothFx`)
- headlight patches of AI cars on the ground recomputed every frame (`SmoothCarLights`)
- car shadows follow the cars on every frame: simple shadows at low visual FX (`SmoothCarShadows`), shadow volumes of cars, bikes and BMX at medium and above (`CarStencilEachFrame`)
- sea waves and the spin of weapons/pickups on the ground follow the drawn frames (`SmoothClock`)
- moving fog drifts at the game's speed whatever the frame rate (`SmoothFog`)
- also smooth on every frame: camera zoom, mirrors, the sky, birds, helicopter searchlights, broken glass, fire truck water jets, props held by peds
- sparks, wheel dust and debris come out as a steady stream that follows the car, not as one burst per simulation step; spark streaks no longer stretch when the camera turns (`SmoothSparks`)
- rain, heat haze, the fade-in of loaded models, water cannon spray, lens flares, plane trails, clouds, mission timer flashes and the lock-on triangles run at the game's speed whatever the frame rate (`EffectTiming`)
- the sun and the shadows it casts move smoothly as the time of day passes (`SmoothSun`)
- map models and LODs loaded from disk as fast as in the original game (`StreamEveryFrame`)

**Extras**
- the broken street lamps, mostly in Las Venturas, can stay lit instead of flickering like in the original game
  (`SteadyStreetLamps`, off by default)

**Performance**
- sounds updated once per simulation step like the original game, on the frame after the step, instead of on every drawn frame: 1-2 ms saved per frame in dense traffic (`AudioAtLogicRate`)

**Developer tools**
- in-game developer menu, off by default (`DevMenu=1`), on **F9** or another key (`DevMenuKey`): toggle every feature
  live and save the settings to the ini
- log file (`Log`) and optional telemetry CSV with FPS, frame times, the time of each step of the frame and the time spent in the mod (`Telemetry`, off by default)

Every option is explained in [Renewed120.ini](Renewed120.ini). Changes per version: [CHANGELOG.md](CHANGELOG.md).

## Requirements

- GTA San Andreas **1.0 US** exe (the memory addresses are for that version only: with another exe, such as the
  Steam one, the mod says so when the game starts and does nothing)
- any ASI loader: [Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader), Silent's ASI Loader...
- works alongside SilentPatch, DXVK (d3d9) and limit adjusters such as fastman92's (raised limits are followed
  automatically)
- turns off Framerate Vigilante when it finds it: it is not needed with this mod (`DisableFramerateVigilante`)

## Install

Download the zip from the [releases](https://github.com/rxmii6z/Renewed120/releases) and extract `Renewed120.asi` and
`Renewed120.ini` next to `gta_sa.exe`.

## Troubleshooting

- **No frame cap, "0 fps" in the developer menu, the window not borderless**: if a 16-bit video mode was ever picked
  in the game's menu, Windows may add the compatibility fix `DWM8And16BitMitigation` to `gta_sa.exe`. It does not show
  in the exe's Properties > Compatibility tab, but it takes over Direct3D's device creation. The mod still hooks the
  frame cap afterwards (the log says `Present hooked afterwards`), but the borderless window and refresh rate are not
  applied. To remove it, run in PowerShell (the second command as administrator), with the path of your `gta_sa.exe`:

  ```powershell
  Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers' -Name 'C:\Games\GTA San Andreas\gta_sa.exe'
  Remove-ItemProperty -Path 'HKLM:\Software\Microsoft\Windows NT\CurrentVersion\AppCompatFlags\Layers' -Name 'C:\Games\GTA San Andreas\gta_sa.exe'
  ```

  Then keep to 32-bit video modes in the game's menu.

## Video

Short video presenting the project: https://www.youtube.com/watch?v=uPssjMR5gXg

## Build

```
cmake -S . -B build -G "Visual Studio 17 2022" -A Win32
cmake --build build --config Release
```

The plugin is written to `build/Release/Renewed120.asi`.

No game files are included in this repository.

## License

GPL-3.0. You can reuse and modify this code, but derived work must stay open source under the same license. See [LICENSE](LICENSE).
