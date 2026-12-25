# Changelog

## v1.0.2

### Fixed
- **Zoomed picture that goes over the edges of the screen**: in the borderless window (the default), without DXVK, when
  the display scale of Windows is above 100% (often 125% or 150% on a laptop).

## v1.0.1

### Fixed
- **No fps limit with Widescreen Fix**: with its SMAA option on and without DXVK, `FpsCap` had no effect, the developer
  menu showed 0 fps and `FastControls` did nothing. Other mods that add screen effects could cause the same.
- **Camera views skipped with mods that add their own camera key**: with `CameraEveryFrame=1`, one press of a key or a
  mouse button could count several times, so some views never showed. One press counts once again.

## v1.0.0

The compatibility release, and the biggest round of fixes so far.

Renewed120 now starts with any ASI loader and follows the raised limits of limit adjusters, so it works with many more
mods and big mod packs: for example Project Eagle (GTA Stars & Stripes), where it did nothing at all before. New games
load much faster, and the mouse and the keyboard answer sooner.

Long random trips over the map, on foot and in all kinds of vehicles, from 60 fps to no limit at all, brought out many of
the bugs fixed below. Those that come from the original game are marked.

**If Renewed120 had no effect in your game and never wrote a `Renewed120.log`, try this version.**

### Compatibility

#### ASI loaders
- **Silent's ASI Loader** (the `vorbisFile.dll` that comes with many mods and packs) is now supported. Before, the mod was
  loaded but never started: no smooth picture, no log, no error. Only Ultimate ASI Loader could start it.
- **Any other ASI loader** works the same way: the mod now starts by itself at the very beginning of the game.
- Nothing changes with Ultimate ASI Loader.

#### Limit adjusters
- **fastman92 Limit Adjuster and others**: the mod now follows the size of the game's own lists of people, vehicles and
  objects, whatever it is. Before, everything beyond 512 people, 512 vehicles and 1024 objects stayed at 30 frames per
  second, and stuttered next to the rest.
- Tried with room for 3800 people, 1000 vehicles and 70000 objects: all smooth.
- **Helicopters** beyond the 256th vehicle place are handled too.
- **Lights and shadows**: with more than 32 lights or 48 shadows at once (big fires, explosions, gunfights), a raised limit
  made those of the game's simulation flicker. They now stay lit on every frame.
- **Glow of the lamps**: its fade in and out stays smooth when a limit adjuster makes that list longer.
- Nothing to set up, and no extra memory used without a limit adjuster.

#### Framerate Vigilante
- **Turned off by itself when it is there**, alone or built into another mod (`PECore.asi` of Project Eagle). It corrects
  the game's physics for high frame rates; with Renewed120 the physics stay at 30 steps per second and do not need it.
- Only its changes are undone: a mod that contains it keeps all its other functions.
- The new setting `DisableFramerateVigilante=0` keeps it on.

### Faster loading
- **A new game loads about four times faster**: 1.5 seconds instead of 6.7 on the test PC, and 7 instead of 29 in Project
  Eagle. It is now quicker than without the mod (3.5 and 16 seconds). The game waited for the monitor each time the
  progress bar moved, once per file, and in a borderless window that wait was twice as long. Not with `VSync=1`.
- **"Not responding" during long loadings**: Windows no longer takes the game for a frozen one.

### Faster controls
Thanks to **Flatroon1**, whose feedback on 0.9 led to these fixes.
- **Mouse**: with an fps limit (the default), each frame waited after reading the mouse. It now waits before: the delay
  goes from 8 to 4 ms at 120 fps, and from 16 to 4 ms at 60 fps. `FastControls=0` brings the old way back.
- **Keyboard**: keys were always taken into account one step of the game late. The average delay goes from 54 to 20 ms.
- **Very short key presses and mouse clicks** were often lost. They all count now, even when you press very fast
  (tested at 12 times a second, from 60 fps to no limit).
- **Changing weapon with the mouse wheel**: fast notches were lost (5 quick notches changed the weapon once). Each one
  counts now, at once, and the weapon stops when the wheel stops, even with a free-spinning wheel.

### Smoother details
Small things that still moved 30 times per second, many of them from **Flatroon1**'s list. They now move on every frame.
- **Arrows above people and vehicles** (missions, gang members, targets): they moved in jerks above someone who walks or
  drives, by half a metre at a time above a fast car. They follow them exactly now, and fade at the game's speed.
- **Trees and grass** in the wind, and the grass that fades in the distance.
- **Radar**: its zoom when you speed up or slow down.
- **Bullet trails** that fade.
- **Car wheels at high speed** no longer spin in jerks or backwards.
- **Screen**: fades to black and back.
- **Sky**: shooting star, trails and lights of the planes far away.
- **Lights**: street lamps and signs that fade in or out, and the glow of a motorcycle's headlight when it leans.
- **Weather**: rain lines and heat haze.
- **Jetpack** nozzles, and the view through a scope while CJ moves.
- **Casino signs** that change picture no longer slide from one to the other, and scrolling signs loop without a jump.

### Fixed

#### Crashes and memory
- **Crash with big mod packs**, after a few seconds or minutes of play: the mod could give a person a shadow that the game
  had already taken back, and the game crashed when that person was removed. It only happened in games that use a lot of
  memory.
- **Exploding cars**: the parts that fly off could make the game ask for more than 600 MB of memory at once, for a shadow
  that does not exist (bug of the original game, with the visual effects on medium or higher).
- **Searchlights**: with more than four police helicopters lighting the ground at once, the game wrote past the end of its
  list (bug of the original game).

#### Vehicles
- **Boats** were often drawn 2 to 4 metres away from their real place: CJ stood on the nose of the boat instead of at the
  wheel. A boat left without a driver could even slide away on the screen, up to 80 metres.
- **Loose bonnets**: when the wind tore one off, several flew away (4 at 120 fps, more without a limit). Broken doors,
  bonnets and boots also swing like in the original game again.
- **Vehicles that follow a scripted path** (OG Loc in Cut Throat Business, many other missions): in some turns they jumped
  back and moved in jerks for a moment.
- **Planes and the Vortex on sand**: their wheels and air cushion no longer move more often than the game does.

#### People and weapons
- **People who come into view** (when you look around or turn fast) could be missing or drawn far away for a few frames.
- **Minigun**: its barrel turned 2.6 times too fast at 120 fps.
- **Group commands**: holding the button to send the group away often did nothing (bug of the original game).

#### Camera
- **Camera cuts**, in cutscenes and scripted views: the picture slid from one shot to the next for a moment.
- **Zooms with WidescreenFix**, in the cinematic camera, cutscenes and scripted views: they still moved 30 times a second.
- **Aiming while walking**: the camera trailed slightly behind CJ between 60 and 240 fps.
- **Aiming next to a wall**: at 240 fps and more, the camera could stay close to CJ after the wall. It moves back out as
  in the original game now.
- **Speed blur**: in the views that switch it off, it could come back between two steps of the game.

#### Replays, menus and sound
- **Replays (F1), dance and lowrider contests** play at the full frame rate: the game limited them to 30 fps by itself,
  whatever its settings.
- **The word "REPLAY"** blinked faster and faster with the frame rate. It blinks at the game's speed.
- **Menus**: sliders moved with the keys or the pad, the statistics that scroll, messages that fade and the bar of the
  user track scan are at their normal speed. Above 1000 fps, a key held on a slider moved it only once.
- **Sound when the camera turns fast**: the pitch of nearby sounds could change, the game's own protection no longer
  worked at high fps.

#### World
- **Faint flicker of the whole picture, the sky and the shadows**, at some hours and in some weathers, best seen at night: a
  rounding error of the original game.
- **Mission markers and arrows**: one shown alone could fade faster and faster with the frame rate.
- **Water cannons** (fire truck, SWAT tank): the far end of the jet moved in jerks and went back and forth where it hit
  something, and the splash there almost disappeared at very high frame rates.
- **Leaving a building**: the grass around is there at once.
- **Scenery** ahead is asked for as the camera moves, on every frame, as in the original game: before, only once per step.

### Added
- **Clear message on a wrong game version**: Renewed120 needs GTA San Andreas 1.0 US. On another version it now says so
  when the game starts, and the game goes on without it. Before, this was only written in the log.
- **`Renewed120.log`** tells when raised limits or Framerate Vigilante were found: useful when you report a problem.

## v0.9

A big fix release: effects, camera and menus that still ran at the wrong speed at high frame rates, the game's speed
below 60 fps, and startup problems with other mods.

Thanks to **Flatroon1**, who published a community version of 0.83 with a long list of problems. Each one was checked in
the game's code; those that were real here are fixed below, with separate code.

### Fixed

#### Game speed
- **Below 60 fps the game ran too fast or too slow**: up to 17% too fast between 33 and 55 fps, up to 27% too slow
  between 21 and 30 fps. Each step now lasts the time that really passed, and at 30 fps or less every drawn frame is a
  step, like in the original game.

#### Camera and aiming
- **Sniper scope and photo camera**: zooming with the mouse wheel was slow. It zooms like in the original game again.
- **Lock-on aiming with a controller**: the triangles around the target turned too fast (6 times at 180 fps), and the
  camera shook slightly while walking around the target.
- **Camera behind vehicles**: without a frame cap (over 1000 fps) it followed the car late in turns.
- **Idle view and return behind the player**: the delays were a little off at high frame rates.

#### Effects
- **Rain** fell and faded too fast (4 times at 120 fps).
- **Models that just loaded** appeared too suddenly (4 times too fast at 120 fps): they fade in over half a second again.
- **Heat haze** stopped rising and shimmered too fast.
- **Water cannons** (fire truck, SWAT tank) made more spray at higher frame rates.
- **Lens flares** and a few flickering lights flickered too fast.
- **Animated textures** (casino signs, waterfalls) moved too fast: 3.5 times at 180 fps.
- **Rain grain, high clouds, the flash of a photo and removed objects fading out** ran once per drawn frame, 6 times too
  fast at 180 fps.
- **Escalators**: the steps moved backwards for a moment twice a second.
- **Jetpack nozzles** and the **end of the planes' wingtip trails** still moved at 30 fps.
- **Things turning very fast** (a car rolling over, thrown objects) did not turn evenly.
- **Bandito and Hotknife**: the suspension arms jumped at random, even with the car standing still, and had the wrong shape
  while driving.
- **Cars and people** could shake slightly in rare cases.

#### HUD and menus
- **New mission timers and counters** stopped flashing too soon, and **odd job messages** slid in and out too fast (6 times
  at 180 fps).
- **Runway light on the radar** moved too fast at the edge of the radar.
- **Zone and vehicle names, help boxes and messages** stayed on screen too long (15% at 144 fps).
- **Pause menu map**: moving and zooming with the keys or the stick now has the same speed at any frame rate.
- **Menu sliders** (brightness, volumes...) ran to the end at once when held with the mouse.
- **Intro pictures** faded too fast (3 times on a 180 Hz screen).

#### World
- **People near a low helicopter** were alerted on every drawn frame instead of once per step, which filled a small list
  shared with gunshots and explosions.
- **Models** were still loaded between two steps while the game was paused.

#### Startup, window and settings
- **Stuck at about 71 fps without SilentPatch**, whatever `FpsCap` said: the game waits 14 ms on each frame. That wait is
  removed (`NoFrameLimiter=1`, the default).
- **Borderless window and refresh rate fix not applied** on some systems, the game starting in exclusive fullscreen.
- **Another mod's early Direct3D device** could be taken for the game's: wrong window made visible, frame cap on the
  wrong device.
- **Borderless window** was restyled while minimized.
- **`WaterFix=0`** made the sky, the screen effects and the HUD texts run too fast, and the fog patches at the wrong
  speed.
- **Developer menu**: the logic rate could be turned on there although it had failed at startup, and saving then wrote
  `LogicHz=0`.

### Added
- **`SteadyStreetLamps`** (off by default): stops the broken street lamps from flickering, mostly in Las Venturas. The
  original game does it too, at any frame rate.
- **`EffectTiming`** (on by default): rain, heat haze, model fade-in, water cannon spray, lock-on triangles, lens flares,
  wingtip trails and the other effects counted per drawn frame at the game's speed. Set it to 0 if another mod already changes them.
- The version number is in the log and in the file's properties, for easier bug reports.

### Changed
- **Clearer `Renewed120.ini`**: main settings first, simple explanations, the rest grouped by problem. The names of the
  settings are the same: an older ini still works.

## v0.83

Fixes from a review of the whole mod, toward a stable version.

### Fixed
- **Wheels shaking and sinking on sand** (cars, bikes, trucks), mostly seen with SilentPatch, whose higher frame
  rate means more frames between two steps: the game pushes the wheels into the sand by a fixed amount each time a
  vehicle is prepared for drawing, so the frames between two steps showed them one push deeper than the step's own
  frame. They now show the step's state.
- **Pause menu map zooming badly again, and the camera getting old mouse moves, after CheatMenu was opened**:
  closing CheatMenu writes the game's own mouse call back and removed the mod's. The mod now puts it back, and leaves
  the mouse alone while CheatMenu holds it.
- **No frame cap and "0 fps" in the developer menu** when something else takes Direct3D's device creation before
  the mod: Windows does it after a 16-bit video mode was picked once in the game's menu (a hidden compatibility fix,
  see the README's Troubleshooting to remove it). The frame cap now hooks the game's device afterwards.
- **Too much dust and smoke from the wheels** (sand, dirt, grass, water spray, exhaust) at a high frame rate: vehicles
  add them each time they are prepared for drawing, so on every drawn frame (six times the game's amount at 180 fps).
  Like the sparks, only the step's frame adds them now, spread over the next frames.
- **Possible crash after loading a save** or starting a new game: sparks and dust waiting for their frame when the
  game was paused were given afterwards to effect systems the load had destroyed. Everything the mod keeps from the
  last steps is now put back and forgotten when the world is rebuilt.
- **Changes made by other mods undone** (a trainer setting CJ's health, CheatMenu repairing the car...): the physics
  guard put back the vehicles' and peds' values at the end of each frame drawn between two steps, undoing what other
  mods changed while drawing. It now does so as soon as the 3D scene is drawn, before the HUD.
- **Resolution picked in the game's menu lost at the next start** with `DesktopResolution=1`: changing it in the menu
  now writes `DesktopResolution=0`, so that choice is kept.
- **Crash at start with another exe** (Steam, 1.01): the mod now checks for 1.0 US, and otherwise writes it in the log
  and does nothing.
- **Arms of a cyclist shaking again** with more than 16 bikes on screen.
- Exclusive fullscreen on a second monitor: a device reset checked the refresh rates of the first monitor.

### Changed
- `LogicHz` is limited to 20-30: at 15 a step was longer than the game itself allows, above 30 the original game's high
  frame rate bugs came back.
- The developer menu is off by default (`DevMenu=1` to use it), its key can be changed (`DevMenuKey`: F9 is also
  SA-COOP's key) and Enter no longer works in it (it also got CJ in and out of a vehicle): Home/End change a line.
- When another mod also hooks a water, spark or water cannon call, the mod no longer mixes up the call sites.

## v0.82

Two fixes for menus found after v0.81.

### Fixed
- **Shop menus racing down the list** (clothes, Ammu-Nation and the other shops): one press moved the highlight
  several lines, as if the button was held, and the menu sound played two to six times. These menus read the buttons
  on every drawn frame, but the mod only refreshes the controller, keyboard and mouse on simulation steps, so one
  press counted on every frame of its step. It now counts once.
- **Map of the pause menu hardly zooming with the mouse wheel** at a high frame rate: the game only takes a wheel
  notch on a frame where more than 20 ms passed since the last one, so above 30 fps most notches were lost (four in
  five at 240 fps). This is the original game's, shown by the unlocked frame rate. Notches are now kept until the map
  takes them.

## v0.81

Two fixes found after v0.8.

### Fixed
- **Car camera slow to swing back behind the vehicle** with the camera on every frame: after a turn it came round
  about 3.6 times too slowly at 180 fps and had to be helped with the mouse. The game turns the angle the camera wants
  this step into a turn speed by dividing it by the time step, but never by less than 1: right at 30 fps, too small
  when the camera runs on every drawn frame. The camera behind CJ on foot swung back too slowly for the same reason.
- **CJ's arms shaking on a bicycle**: the game bends his arms so his hands hold the handlebar once per simulation
  step. Between steps the arms went back to the animation's pose (up to 10 cm away when riding), 30 times a second.
  The hands are now put on the handlebar on every drawn frame.

## v0.8

The camera on every frame is now on by default, with the fixes found since v0.7.

### Changed
- **Camera on every frame on by default** (`CameraEveryFrame=1`, no longer experimental): the view answers the mouse or
  the stick on the next drawn frame instead of one simulation step late (33 ms). Set `CameraEveryFrame=0` in
  `Renewed120.ini` (or turn it off in the developer menu, F9) to get the blended camera of v0.6 back.

### Fixed
- **Aiming with a pistol, Uzi, Tec-9 or sawn-off**: CJ kept facing one way while the camera turned, and walking while
  aiming went wrong. With these weapons the game turns him itself (the camera only does it for weapons held at the
  shoulder), and the fix for the aiming shake of v0.7 undid that turn on every frame.
- **Climbing**: the camera rose by steps 30 times a second during the climb (it aims at a point that follows the
  climb animation, which only moves on simulation steps).
- **Climbing**: a jerk of the camera when the climb starts and when CJ gets up on top (the camera went away and came
  back).
- Safer while a save is loaded: the camera on every frame no longer reads the player unguarded while he is rebuilt.

## v0.7

VSync, a camera without lag, the last things that still moved 30 times a second, and a pass over the timing of
every drawn frame.

### Added
- **VSync** (`VSync=1`): no tearing. With `FpsCap=0` or `-1` the frame rate follows the monitor. It goes through the
  game's own setting (RenderWare asks Direct3D to wait for the refresh), in borderless and exclusive fullscreen, and
  works with DXVK.
- **Camera on every frame** (`CameraEveryFrame=1`, experimental, off by default): the game's camera runs on every
  drawn frame instead of being shown one simulation step late, so the view answers the mouse or the stick on the next
  frame (no more 33 ms lag).
  - Only for the views you steer: on foot, behind a car, a bike or a boat, and aiming (weapons, sniper, rocket
    launchers, from a car).
  - The cinematic, idle (AFK), first-person, fixed and scripted mission cameras, death / arrest and cutscenes keep
    the blended camera: some of them move a fixed amount each time they run and would shake six times too fast.
  - Mouse movement read on every frame and added up for the simulation, so aiming and driving get all of it once.
  - A button pressed on a simulation step counts once (change of view, look behind...), not once per drawn frame.
  - Fades (walking through a door, entering an interior) keep running while the screen is black.
- **Lights and shadows of the simulation on every frame** (`LightsEveryFrame=1`), see Fixed.
- New developer menu (F9) entry for the camera.

### Changed
- **`Renewed120.ini` rewritten**: grouped in display, simulation, details and developer, one short line per option.
  Same options and defaults as before, plus `VSync`, `CameraEveryFrame` and `LightsEveryFrame`. Replace your old
  file (or copy your values over).
- With VSync, a frame cap at or above the monitor's rate is ignored (two pacers fought each other).

### Fixed
#### Things that still moved 30 times a second
- **Moving 3D markers**: the cone bobbing in front of a door, turning arrows, pulsing rings of mission markers.
- **Ropes**: crane, magnet and helicopter winch.
- **Animated objects**: the basketball in CJ's hands and other props playing an animation.
- **Lights of fires, explosions and gunshots**, and the lights and shadows drawn by mission scripts: they were only
  there on one drawn frame per simulation step (one out of six at 180 fps), so they looked dim and flickered.

#### Frame timing
- **Small shake of the car against the camera** without a frame cap: everything in a frame is now blended for the
  same moment (the time was read again at each step of the frame).
- **Waves, pickups and birds** took one short step then one long step 30 times a second: the frame of the simulation
  step is moved ahead like the others.
- **Uneven steps with a frame cap** when the frame and simulation schedules were close: the simulation step could
  run half a frame early.
- With VSync, each frame is blended for the refresh it is shown on (the frames of a simulation step were blended
  late).

#### Camera on every frame (fixed during this release's testing)
- **Fast left-right shake while aiming**: the aiming camera follows CJ's heading and a bone of his back, which the
  simulation step put back a few degrees and one step ahead. It now always starts from where it left them.
- **CJ moving 30 times a second when running while aiming**: the camera turns him to where he aims, far from the way
  he runs, and the blend took that for another mod moving him (teleport guard).
- The view no longer jumps once when going from the live camera back to the blended one (door, cinematic view): the
  mouse movement was given to the camera twice.

#### Stability and compatibility
- **Developer menu (F9) not opening** when another mod creates its own hidden Direct3D device (controller mods such
  as DualSense support): that window was taken for the game's.
- **Physics guard** (vehicles and peds kept untouched by the extra frames): it told pointers from numbers by their
  value alone, which stops working once the game uses a lot of memory (DXVK, limit adjusters). It now learns which
  fields hold pointers and never puts those back.
- The log says so when a limit adjuster makes a pool larger than what the mod blends.

## v0.6

More things that still moved at 30 fps, and a crash when loading a save.

### Fixed
- **Teleport** (CheatMenu and other mods/scripts that move the player or a car): the car or player is no longer put
  back where it was one frame later.
- **Weapons and pickups on the ground** (health, armour, money...) really spin and glow smoothly now: v0.5 only
  covered a few special pickup models.
- **Crash when loading a save** (mostly at a high or uncapped frame rate), and the player staying where they were
  instead of the saved place: the blend wrote skeletons and positions kept from before the load into the rebuilt
  world. Everything kept for the blend is now forgotten while the menu is open, and a skeleton is only written back
  if it is still the same one.
- Objects made of one piece were looked up as if they had a skeleton, reading random memory.
- **Mirrors and reflective floors** in interiors follow the camera on every frame (the reflection moved at 30 fps).
- **Moving fog** drifts at the game's speed whatever the frame rate: it moved once per drawn frame, so 10 times too
  fast at 300 fps. New ini option `SmoothFog`.
- **Camera zoom** (field of view: idle camera, aiming, vehicle cameras) changes smoothly instead of at 30 fps.
- **HUD flicker once a second** while it should be hidden (idle camera...): the water fix left the frame counter one
  ahead for the rest of the frame, once every 32 ticks.
- **Birds** fly and flap their wings smoothly.
- **Police helicopter searchlights** no longer flicker (one more copy of the light was added on every drawn frame
  between two ticks) and the beam sweeps smoothly.
- **Peds whose head was blown off** fall smoothly: the shrunk head bone made the whole skeleton fall back to the
  30 fps pose.
- **Broken windscreen and window pieces** fall and spin smoothly.
- **Water jets** of fire trucks and SWAT tanks flow smoothly:
  - the jet follows the camera when it turns (it was turned to the camera of the last tick);
  - its end no longer grows, fades and snaps back in steps 30 times a second;
  - the ribbons that give it its volume change direction 30 times a second like in the original game, not on every
    drawn frame (the end looked doubled);
  - parts of the jet no longer blink on a moving truck.
- **Sky gradient** no longer flickers when the camera moves fast (falling under the map...): the sky was placed
  from the camera of the last tick.
- **Money dropped by peds** and the collectables (tags, horseshoes, oysters, snapshots) spin smoothly.
- **Props held by peds** (bottle, cigarette, box...) follow the hand on every frame: they were put on the hand of
  the 30 fps skeleton.

## v0.5

Everything that still moved at 30 fps while the rest of the game runs at your monitor's rate.

### Fixed
- **3D markers** (entrance markers of buildings, red mission rings and arrows) are visible again: they
  disappeared on the frames drawn between simulation steps (issue #1).
- **Sea waves** move smoothly. Before, their height only changed 30 times per second.
- **Weapons and pickups on the ground** (health, armour, money...) spin and glow smoothly.
- **Bike, motorbike and BMX shadows** no longer split into two faint shadows that drift further apart the faster you
  ride. At medium visual FX and above, the shadow was built from the bike's lean of an earlier frame.
- **Car sparks** (crashes, scraping a wall, rims on the road) come out as a steady stream instead of 30 bursts per
  second:
  - the sparks of each simulation step are spaced evenly over the drawn frames;
  - while waiting, a spark stays attached to the car as drawn, so the stream follows the car exactly, even at speed;
  - wheel sparks no longer pile up 6 times on the same spot;
  - sparks no longer jump ahead at the start of each step.
- **Sparks stretched when turning the camera fast**: their motion streak now covers one drawn frame of camera
  movement, instead of everything the camera did since the last simulation step.

### Changed
- Developer menu (F9) reorganised by theme. The test options are gone.
- New ini options:
  - `SmoothClock`: waves and pickups;
  - `SmoothSparks`: spread out sparks and other effects;
  - `CarStencilEachFrame`: car, bike and BMX shadows at medium visual FX and above. It is now separate from
    `SmoothCarShadows`, which only covers low visual FX.

## v0.4
- Sounds updated once per simulation step (on the frame after it), 1-2 ms saved per frame in dense traffic.
- Per-step frame profiler in the telemetry.

## v0.3
- Car shadows follow the cars on every frame (blob and stencil shadows).
- Sun direction and sun shadows move smoothly.

## v0.2
- Cutscene skeletons fixed, desktop resolution at startup, the game's own frame limiter turned off.
