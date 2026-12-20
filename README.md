<p align="center"><img src="site/img/title.png" alt="U9 Revival" width="420"></p>

<p align="center"><b>Ultima IX: Ascension, preserved and gently restored.</b><br>
A modern renderer, widescreen and a steady 60 fps for the Steam and GOG releases, with the game left
exactly as it was made.</p>

<p align="center">
<a href="https://github.com/Fabiano-Gelain/U9Revival/releases"><b>Download beta 0.8.3</b></a> ·
<a href="https://fabiano-gelain.github.io/U9Revival/">Website and screenshots</a> ·
<a href="https://github.com/Fabiano-Gelain/U9Revival/issues">Report a problem</a>
</p>

![The Avatar on a beach at sunset beside a ship at the pier](site/img/hero.jpg)

## Preserve first, improve with care

Ultima IX has a world worth seeing again, but on a modern PC it runs through a Glide wrapper at 4:3,
stutters, and carries bugs it shipped with in 1999. U9 Revival is a drop-in layer that fixes that
without turning it into a different game.

- **Nothing on disk changes.** U9 Revival is a replacement `glide2x.dll` and a launcher. No game file is
  modified or distributed; patches are applied in memory. Remove the files and the original game is
  back. Saved games work in both directions.
- **The game's look, not a new one.** The original textures stay crisp, the art direction and the baked
  lighting stay. Effects add what the 1999 hardware could not draw (light that bounces, water you can
  see into, shadows under characters), and every one of them can be switched off.
- **The engine's world, untouched.** The engine still decides which world cells exist and when they
  load. U9 Revival only keeps recently seen cells a little longer and spreads unloads over several
  frames. Changes that would alter the fundamental cell streaming were left out on purpose, so the
  world behaves as it always has.

**Why the draw distance stops at 8000.** That is the game's own maximum. Beyond it the engine streams
and simulates a world it was never built for: at 20000, characters outside the loaded world crashed the
game. U9 Revival goes as far as the engine was designed to go, with full detail and no popping.

Every replacement of an engine routine is exact: it was checked against the original code, result for
result, before it shipped. Every engine patch first verifies the original bytes of the 1.19 `u9.exe`
and switches itself off on any other build.

## What it looks like now

| | |
|---|---|
| ![A moongate glowing at dusk on a riverbank](site/img/moongate.jpg) | ![The Avatar swimming in a clear town pond](site/img/swim.jpg) |
| ![The spellbook open over the live castle hall](site/img/spellbook.jpg) | ![A riverside house at sunset](site/img/time-sunset.jpg) |

More on the [website](https://fabiano-gelain.github.io/U9Revival/#visuals).

**Lighting and atmosphere**
- Ambient occlusion: Intel XeGTAO by default, NVIDIA HBAO+ or a built-in GTAO.
- Global illumination: one bounce of light, sky light, and light from spells and flames, in screen space.
- Character sun shadows: soft, contact-hardening shadows at the real sun size instead of the round blob
  (the blob stays at night and under water).
- Height fog that hides the edge of the world, sunlit distance haze, light shafts, bloom.

**Water**
- A surface you can see into: the bed through the water with depth absorption and refraction, Fresnel,
  mirror and screen-space reflections, sun glints.
- Waves that react: a wave simulation around the camera with ripples and wakes where characters wade or
  swim, raindrops and rougher water in storms.
- Under water: light absorbed with depth, caustics and light from the rippled surface, the sky window
  seen from below, bubbles, and characters no longer turned black by the engine.

**Image and world**
- Native resolution, borderless fullscreen, Hor+ widescreen (the view widens, the original vertical
  field of view stays).
- Anti-aliasing: MSAA up to 8x, temporal AA with sharpening, supersampling, or a lower 3D resolution
  scaled up with the HUD kept sharp.
- Sharp textures: the crisp pixels of the original art without shimmering in the distance; smooth or
  original filtering if preferred.
- The engine's full draw distance (8000) with full detail (no LOD switches); objects fade in instead of
  popping up.
- Books and the map over the live world instead of a frozen picture, with an even depth-of-field blur; the belt
  stays sharp, so spells can still be dragged onto it.
- Fire, spells and water texture animations at their intended 15 fps instead of 12.5.

## Smoother to play

- **A steady 60 fps** at the maximum draw distance (99 % of frames under 16.8 ms in the test town):
  geometry, water and textures live on the GPU and slow engine routines are replaced by exact faster
  versions.
- **Fewer hitches:** world cells unload over several frames, and cells seen in the last 20 seconds are
  kept, so dialog camera cuts no longer reload the same area (long frames in a church dialog: 17 down
  to 1).
- **Fast start:** a shader cache on disk takes the start to a running world from 18.7 s to 3.7 s after
  the first launch.
- **Precise frame timing** and smooth mouse look.
- **Diagonal movement:** forward and sidestep together, which the original did not allow.
- **Shield parry:** a hit that lands just after you raise the shield is always stopped, and holding it up takes part of the damage (all of it with the kite shield).
- **Damage numbers:** floating numbers for the damage you deal and take.
- **The whole widescreen works:** the cursor, the backpack and other panels across the full width; books
  close from clicks in the side bars.
- **Key remapping:** 24 main commands, an extra key per belt slot and conflict checks, in the launcher;
  the game's own keymaps stay untouched.
- **Interiors in doorways:** the room the Avatar is in stays drawn while the camera sits in the doorway.

## Fixes for the game itself

Long-standing bugs of the 1.19 release, fixed in memory and on by default.

**Community patch 1.19h** by the Forgotten World team, included unchanged and read in place of the
original files only where the installed file is the unmodified 1.19F one (a hand-installed 1.19h or
other data mods are left alone):
- The towns' positive music after shrine cleansings (Minoc/Cove, Valoria, Skara Brae).
- The rune and sigil appear near the top of the shrine instead of floating out of reach.
- Mariah and Jaana in Moonglow and Yew.
- The Moonglow Catacombs can be revisited.
- Dermot keeps his pub and cemetery schedule; Vasagralem appears at the first Yew trial.

The rune/sigil and Mariah/Jaana fixes need a new game.

**Engine fixes**
- NPC placement: characters moved by their daily schedule land on the floor instead of on counters and
  tables.
- Camera shake: the random shake caused by far-away creatures is gone.
- Spell binding: candles left lit on a binding pentagram no longer restart the ritual each time their
  area loads, which opened an invisible incantation prompt that took the keyboard (Castle Britannia).
- Crashes from characters without a world object, when a dropped item settles against an object
  without collision geometry, and the movie crash after long sessions (the
  launcher starts a large-address-aware copy of `u9.exe`; the original is untouched).
- Area music: crossing the gap between two areas with the same tune, or a short fight, no longer
  stops it and starts it again from the beginning; it keeps playing and picks up where it was.
- Characters under water are lit instead of turned black; swamp mud stays opaque at every distance.
- Problem reports: a log, crash minidumps, a lost-device message, and a one-click report zip in the
  launcher.

## The launcher

![The launcher's Effects tab](site/img/launcher-effects.png)

Every option in one place: resolution, supersampling, vertical sync, draw distance, anti-aliasing,
textures and sharpness, every effect on or off, key bindings. Everything else is in the commented
`u9revival.ini`. It sets up the game correctly (Glide selected, the large-address-aware copy) and stays
open so Steam counts play time.

## Install

Requires the Steam or GOG release of Ultima IX (1.19), Windows 10 or 11 and a Direct3D 11 GPU. nGlide,
which ships with both releases, stays installed: U9 Revival keeps it as the way back.

1. Download `U9Revival-0.8.3-beta.zip` from the [releases page](https://github.com/Fabiano-Gelain/U9Revival/releases).
2. Extract the whole zip into the game folder, next to `u9.exe` (Steam:
   `Steam\steamapps\common\Ultima IX`; GOG: the folder you installed to). Nothing in it replaces a game
   file: the renderer and the default settings wait inside the `u9revival` folder.
3. Start `U9Revival.exe`. On its first start it installs the renderer: the game's own `glide2x.dll`
   (nGlide) is kept as `glide2x_nglide.dll` and `u9revival\glide2x.dll` takes its place. The footer
   then says "Installation OK". Pick the options and press Play.
4. Always start the game through the launcher; started directly, `u9.exe` can crash when a movie plays
   after a long session. Steam: Library > Ultima IX > Properties > Launch Options:
   `"C:\Program Files (x86)\Steam\steamapps\common\Ultima IX\U9Revival.exe" %command%` (adjust the path
   to your game folder), so play time is counted.

**Update:** extract the new zip over the old files and start `U9Revival.exe`; it installs the newer
renderer and keeps your settings.

**Uninstall:** delete `glide2x.dll`, `GFSDK_SSAO_D3D11.win32.dll`, `U9Revival.exe`,
`U9Revival_README.md`, `u9revival_boot.dll`, `u9_laa.exe`, `u9revival.ini`, the `licenses` and
`u9revival` folders, and rename `glide2x_nglide.dll` back to `glide2x.dll`. If `glide2x_nglide.dll` was
lost, the game's file check brings nGlide back (Steam: Properties > Installed Files > Verify; GOG
Galaxy: Manage installation > Verify / Repair).

Every setting and the troubleshooting steps are in the release's `U9Revival_README.md`
([dist/README.md](dist/README.md)).

## Beta 0.8.3: known limitations

- **60 fps.** The game simulates at 60 Hz; displaying more frames needs frame interpolation, which is in
  progress.
- **Menus, HUD and movies keep their 4:3 layout** (centered; movies letterboxed). Ultrawide screens are
  untested.
- **Only the Steam/GOG 1.19 `u9.exe`.** Every engine patch checks the original bytes and switches itself
  off on any other build.
- **Scene sun shadows are off.** Only characters cast real shadows; buildings and trees keep the game's
  baked lighting.
- **No controller support yet.**
- A 1-2 hour soak test for memory growth over long sessions is still to come.

## What comes next

- Above 60 fps: frames in between interpolated (camera and moving characters are already interpolated
  and verified identical to the engine frame).
- Smooth flipbook animations: fire, spells and water interpolated between their texture frames.
- Before/after comparisons for every effect and fix.
- A long soak test, leaner memory (fixed-size pools, caps on the GPU caches), automated image tests.
- In the code but off for now: sun shadows for the whole scene, per-pixel point lights.
- Not planned: a larger world view than the engine's, or changes to game content beyond the community
  patch.

## Credits

- **Ultima IX: Ascension:** Origin Systems, 1999.
- **Community patch 1.19h:** the [Forgotten World](http://www.forgottenworld.de) team, shipped unchanged
  with its original readme.
- **XeGTAO:** Intel (Filip Strugar), MIT license; the default ambient occlusion.
- **HBAO+:** NVIDIA GameWorks; the alternative ambient occlusion.
- **Visibility bitmask GI:** after "Screen Space Indirect Lighting with Visibility Bitmask" by
  O. Therrien, Y. Levesque and G. Gilet, with Blender EEVEE's cosine weighting.
- **Contact-hardening shadows:** percentage-closer soft shadows, after R. Fernando (NVIDIA).
- **Bloom:** after J. Jimenez, "Next Generation Post Processing in Call of Duty: Advanced Warfare".
- **Water waves:** spectral waves after J. Tessendorf, "Simulating Ocean Water".
- **MinHook:** Tsuda Kageyu, BSD 2-clause license. **Dear ImGui:** Omar Cornut, MIT license.
- **nGlide:** Zeus Software; shipped with the Steam and GOG releases, not part of this project.

Licenses are in the package's `licenses` folder.

Ultima and Ultima IX: Ascension are trademarks of Electronic Arts. U9 Revival is a fan project, not
affiliated with or endorsed by Electronic Arts. No game files are distributed.

## Build

Requires Visual Studio 2022 (or Build Tools) with the C++ workload. The target is 32-bit (Win32).

```
cmake --preset x86
cmake --build --preset x86-release
powershell -File tools\check.ps1            # build + shader check + static checks
powershell -File tools\deploy.ps1           # install into the game folder
powershell -File tools\deploy.ps1 -Restore  # restore the original DLL
powershell -File tools\package.ps1          # release folder and U9Revival-<version>.zip in build\package
```

Layout: `src/glide2x` is the renderer and the engine patches (`glide2x.dll`), `src/launcher` the
launcher, `src/boot` the boot DLL (community patch redirect), `src/core` logging, settings, hooking and
the version (`version.h`), `site` the website (GitHub Pages), `tools` build and analysis scripts, `docs`
the roadmap and reverse-engineering notes.
