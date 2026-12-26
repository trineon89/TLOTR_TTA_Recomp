# Changelog

All notable changes for players. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and versions follow [Semantic Versioning](https://semver.org/).

## [Unreleased]

### Added
- Texture packs: PNG or DDS files in the `texture_pack` folder beside `video.ini` are drawn instead of the game's textures. `PS2X_TEXTURE_DUMP=1` writes the textures a game shows, under the names a pack uses.
- The German disc (PAL, SLES-52803) is recognised. It is not playable yet, and the launcher says so when you select it. The USA disc works as before.
- The German game runs at its own 50 frames a second, with the picture at its full PAL height (512 lines). Set the frame rate to the monitor's to have frames drawn between them.
- The pause menu's PC Options offer a render scale of 300% and 400%.
- FSR 1 upscaling (AMD FidelityFX Super Resolution; it works on any graphics card). A render scale under 100% is now drawn to the window with FSR 1, which keeps edges sharper than the bilinear filter used until now. Lower the render scale to 75%, 67%, 59% or 50% to gain speed. At 100% and above FSR 1 sharpens the 3D. PC Options > Video > Upscaling turns it off, and F2 also sets its sharpness.

### Changed
- A first start shows the game in 16:9 widescreen on the whole monitor (borderless), with the 3D drawn at 200% of the monitor's resolution and sharpened with FSR 1. If it runs slowly, lower Render Scale in PC Options > Video. F11 or Alt+Enter goes to a window, and the pause menu's PC Options or F2 turn widescreen off. Settings you have already saved stay as they are.

### Fixed
- Turning widescreen on or off reshapes a window that had the old picture's shape. The 16:9 picture used to sit between black bars in the 4:3 window, at three quarters of its resolution. Leaving full screen from PC Options also gives a window of the picture's shape.
- The texture upscaling setting (2x or 4x) now changes the picture. The port did not mark the disc's textures as ones the engine may scale, so it had no effect.

## [0.1.13] - 2026-12-22

### Fixed
- **Wrong textures on parts of many maps** (#60): the straight seam across the sky over Rohan's village, and stretches of ground, walls and rocks drawn with a neighbour's texture (Rohan's village showed rubble where its grass goes on). 219 of the game's 2,225 mesh files were affected. The meshes are converted again when the game is next built.
- Textures on scenery that stands still no longer jump as you move or turn the camera (#57).
- Fires and other particle effects (#59): flames, torches and smoke no longer lose some of their particles for a moment, and with a frame rate above the game's, a flame no longer flashes high above its fire for a single picture.
- Widescreen: characters' shadows no longer end at the old 4:3 edges (#58).
- With a frame rate above the game's, shadows close to the camera should no longer break into dark strips for single pictures (#58).

## [0.1.12] - 2026-12-16

### Changed
- A little less work for the game each frame in battles (RecompLauncher report 210373): the texture lookups for each group of textures the game sends, and the check of the on-screen text when the game sends it again, no longer compare text names or copy the text out first. About 1.5% more frames per second where the game is the limit (the Helm's Deep battle); the picture is unchanged.
- The settings window's (F2) Profiler tab also shows the port's draw threads ("draw 0" and on), for reports on slow scenes.

## [0.1.11] - 2026-12-14

### Changed
- Built on BozoEngine 0.7.63 (was 0.7.0), which brings:
  - **Smoother play at high render scales** (RecompLauncher report 206126): a frame-sized copy is no longer remade several times a frame. In a 4K window at render scale 2, every game frame now reaches the screen; before, up to one in six was lost, with hitches of a third of a second.
  - **HDR desktops on Windows**: the picture goes through a DXGI swap chain, so full screen and borderless work with Windows' HDR turned on.
  - Full screen keeps the monitor's own mode when the window size asked is not one it lists.
  - Steadier frame pacing at the monitor's refresh rate, an **Unlimited** frame rate choice and a **VSync** setting in the settings window's (F2) Video tab.
  - Switch controllers recognised, with their buttons named as Nintendo prints them.

### Fixed
- After an update, the game could still be the previous version's: TTA Launcher's Play started the game built before the
  update until you pressed Rebuild now, and RecompLauncher did not build it again at all, so the update's fixes
  were missing. Play now builds the game again first (only what changed), and RecompLauncher rebuilds it after each
  update.

## [0.1.10] - 2026-12-05

### Added
- **PC Options in the game's pause menu** (#41): a ninth box on the Menu page, below Co-op, opens a page drawn like the game's Options, with these lists:
  - **Cheats**: Infinite HP, Infinite AP and One-hit Kills (On / Off), Experience (x1 to x10), and **Reset Stats**: left and right choose a character, X gives back the points they spent on Strength, Constitution, Dexterity, Speed and Spirit, to spend again in Stats.
  - **Video**: Widescreen, Display (window, borderless or full screen), Render Scale, Anti-aliasing, Texture Smoothing and Frame Rate. They apply at once and are saved, as the settings window's (F2) Apply and save.
  - **Special Thanks**: the players who test the port and report what they find, as in the settings window's (F2) Special thanks tab.
  - **Quit Game**: closes the game after a second press of X.

  Left and right change a choice, X opens a list or acts, circle goes back. The cheats are the F2 window's, which shows the same choices. The three groups of the Menu page's boxes sit a little closer to leave the new one room. `TTA_NO_PC_OPTIONS=1` leaves the menu as the game has it.
- The stat points reset is in the game's own Stats screen too (#41): press **Square** there and the character shown gets back the points spent on Strength, Constitution, Dexterity, Speed and Spirit, ready to spend again on the same screen. The screen's help line says so ("Press Square to reset them.") while there are no points to spend. Points added but not yet confirmed are dropped with the rest. The F2 window's reset now also works with the Stats screen open, which then shows the points back.

## [0.1.9] - 2026-12-05

### Added
- A cheat to reset characters' stat points, for trying new builds (#41): the settings window's (F2) **Cheats** tab lists the party with the points each has spent on Strength, Constitution, Dexterity, Speed and Spirit. **Reset the ticked** or **Reset everyone** gives those points back to spend again in the Stats menu; levels, skills and equipment stay as they are. Use it outside battle, with the Stats screen closed. Scripted runs: `TTA_CHEATS=reset=all` or `reset=<id>[+<id>...]`.

### Fixed
- The black bars of the cutscenes cover the screen's top and bottom rows again, without a line of the scene above the top bar (#44). The game draws them from the screen's edge, and the port moved them half a pixel in.
- The light that spells and deaths cast from a character comes from that character again (#42, #43). A Ringwraith's death no longer throws red wedges across the screen, Eaoden's Drain Health and other Spirit Powers rise around him instead of showing cut off at the top half of the screen, and the Nazgul's Scream shines from the Nazgul. The game draws those rays from the body part that casts them, and the port placed them at the camera.
- The throne room of Minas Tirith has its marble floor again instead of a flat grey one (#45). The game lays a sheen over that floor, taken from a blurred copy of the screen; the port could not use that copy there and drew the sheen as plain grey on top of the marble. The sheen is left out for now, so the floor shows as marble without it.
- The sky keeps its clouds' detail (#46). 0.1.8's fix for distant shimmer (#24) drew far textures down to their smallest copies, and the sky, the farthest thing drawn, came out as a blur. Far textures now go three copies down, as the game's own ground does, which still stops the shimmer.

## [0.1.8] - 2026-12-03

### Added
- **A Linux download**, `TLOTR_TTA_Recomp-<version>-linux.tar.gz`: the same launcher for Linux (`tta-launcher`), the code, and the SDL3 and Dear ImGui sources. It builds the game with your system's compiler, Python and FFmpeg; **Prepare the game** names the packages to install for your distribution when one is missing, and the Update button installs the next Linux release. The cards are in `~/.local/share/TheBozos/The Third Age/cards`, the settings in `~/.local/share/tlotr-tta-recomp`.
- RecompLauncher can install and run the Linux download too (`recomplauncher.json`: `kit/python3`, the system's, for the setup step; `game/tta` to play).

### Fixed
- The Equip and Stats screens show the chosen character again. The menu's backdrop, drawn before the character, covered them, and the left half of those screens stayed empty.
- Distant scenery no longer shimmers as the camera moves in Rohan and the other places whose ground the game loads without smaller copies of its textures (#24). 0.1.7 used the game's own smaller copies, which only some places have; the rest now get copies made by the graphics card, chosen by distance as the console chooses the game's. Leaves and grass keep their full image. With "Texture smoothing" on, nothing changes.

## [0.1.7] - 2026-12-02

### Added
- RecompLauncher support: releases carry a `recomplauncher.json`. RecompLauncher checks the disc against the USA dump, prepares the game with the release's own build, starts it, shows the video settings (display mode, widescreen, frame rate, render scale, anti-aliasing, texture smoothing, skippable logos) on the game's page and backs up the memory cards. A game set up there keeps its cards, settings and logs in its `recompdata` folder.
- Preparing again without a disc image uses the one the earlier preparation kept in the game folder, so an update can be built after the original image was deleted.

### Changed
- BozoEngine now comes from its releases instead of a git submodule. `cmake/bozo_engine.json` pins a release by version and SHA-256 (0.7.0), and configuring fetches it into `BozoEngine/` (`cmake/bozo_engine_fetch.cmake`, the scheme TMB_Recomp and SoulCaliburIII_Recomp use). A player's release still carries the engine's source in `source\BozoEngine` and builds offline; `release.ini` now records `engine_version`. To work on the engine and TTA together, point `BOZO_ENGINE_DIR` (or `tools/tta_build.py --engine`) at a BozoEngine checkout.

### Fixed
- The women of Helm's Deep have their upper bodies again (#29). Each region reuses the same model numbers, and when two regions' models also had the same size, the game drew the first one converted: the villagers wore a lower body from the East Emnet Gullies. Models are now told apart by their contents, which affects 23 character pieces and weapons and 228 pieces of scenery across the game. The same fix gives the East Emnet Gullies' Uruk-hai their swords back (#26): their sword had the size of a Western Moria model and was drawn as that one.
- Rohan's sky is Rohan's again, without the seam between its panels at Snowbourne (#28). Each region also reuses texture numbers for its own pictures, and the scenery took the first one converted: Rohan drew Eregion's sky (and other regions' versions of some ground, grass and armour). Textures now come from the sets the game has loaded, as on the console. The trolls outside Moria wore the mossy skin of Moria's scenery and now have their own brown hide.
- Distant ground no longer swims and sparkles as the camera moves (#24). The game sets each piece of scenery's texture filtering when it loads it: smaller copies of the texture for the distance, blended. The port drew the full-size image at every distance; it now uses those smaller copies as the console does, with "Texture smoothing" off (the default). The PC smoothing settings keep their own filtering.
- The mist swirling in the Scenes menu's palantir moves smoothly again, without bright lines flashing across the ball (#25). Effects animated from a sheet of pictures (the palantir's mist among them) showed each row's pictures out of order, so the animation jumped back once a row; they now play in the game's order.
- With a frame rate above 60, the ring under the active character in battle stays under their feet (#27): the frames drawn between the game's could pair it with another character's ring and draw it between the two.

## [0.1.6] - 2026-11-30

### Fixed
- A release unzipped by hand (instead of the launcher's Update button) prepares again: west of UTC, in the hours after a release, its files were dated in the future and the build stopped with "manifest 'build.ninja' still dirty after 100 tries". Unzipped over a game built earlier, the changed files are now compiled again instead of being skipped silently. The first Prepare after updating to this version builds the game again in full, once.

## [0.1.5] - 2026-11-30

### Added
- ReShade (6.8.0, installed beside the game as `opengl32.dll`) now applies its effects to the 3D scene only: colour grades, depth of field or ambient occlusion no longer cover the HUD, the menus or the F2 / F3 panels. `BOZO_RESHADE_AT_PRESENT=1` gives ReShade's usual pass over everything back.

### Changed
- A render scale above 1x now smooths edges as it should: each pixel on screen is the average of the rendered pixels under it. At 3x the picture used to come out as at 1x.

## [0.1.4] - 2026-11-27

### Fixed
- The gold ring that spins in the Perfect Mode bar when it is full is no longer hidden by the ground, the enemies' weapons or the rest of the scene in front of the camera (#18).
- The Evil Mode map shows its chapter lights (blue for the chapter chosen, red for the others), and the One Ring's inscription turns on the pause menu's emblem (#17).
- The book of Moria lies on its lectern and opens in the "Secrets of Moria" cutscene; it used to stand upright as a closed block. Other skinned props without a root bone move as they should too (#16).

## [0.1.3] - 2026-11-25

### Fixed
- A battle's opening animation (the Eye of Sauron in Moria, the swirl of leaves in the forest) covers the battle's menus and bars, which show through only as it fades, as on the console (#14).
- In widescreen, the ring that shows when the Perfect Mode bar is full is drawn on the bar again instead of beside it (#13; it came with 0.1.1's fix for #10).

## [0.1.2] - 2026-11-24

### Fixed
- The game feels smooth at 60 frames a second on a 60 Hz monitor: a picture no longer stays twice now and then while the next is skipped, and the controls answer a few frames sooner.
- The first movie after the title screen no longer loses about a second of its sound as it starts (the sound of a load came out all at once and overflowed).

## [0.1.1] - 2026-11-24

### Added
- Cheats: a "Win this battle" button.
- A Special thanks tab in the settings window (F2), for the players who test the port and report what they find.

### Fixed
- The soft glow around highlighted and buffed characters in some battles is drawn.
- The palantir that shows in the top-left corner when an encounter is near is no longer hidden behind trees (#3).
- Crowded scenes with many shadows, such as the start of the battle on Helm's Deep's wall, run about 9% faster, and their shadows cost less again since.
- Characters fading in at the start of a battle no longer show the inside of their heads (the face drawn over the back of the head, as if turned around) (#4).
- The forest ground no longer flickers at the camera's feet on slopes (a second ground layer showed through for single frames as the camera moved) (#5).
- A character's sword no longer throws a long dark strip of shadow for single frames.
- The palantir that warns of a coming encounter fades in again instead of showing at full strength at once (#6); other glows fade by the game's strength too.
- Light rays and lens flares from a light hidden behind walls no longer flash on while the camera turns (#7).
- The lake at the end of Eregion has its water surface again (#8).
- Spells that darken the screen (Aura of the Valar, the Nazgul's Scream, Rage of Saruman and others) no longer cover their own caster and light: the screen no longer turns almost solid blue during Aura of the Valar, and the spells' glows shine as on the console (#9).
- In widescreen, objects at the sides of the picture (such as a save point in Moria) no longer vanish until they reach the middle (#10).
- Cutscenes with depth of field (such as the one after the Watcher in the Water) are no longer blurred all over: only the background is soft, as on the console.
- An in-game save made after loading a save state (F7) is written to the memory card again; it used to be lost when the game closed.
- Save states made with 0.1.0 keep loading with the updated engine (two engine changes had made them refused).

## [0.1.0] - 2026-11-23

The first release: The Lord of the Rings: The Third Age (USA, SLUS-21027) as a native Windows game on BozoEngine, built on your PC from your own disc by the launcher.

### Added
- The TTA Launcher, the same as TMB's and Dark Cloud's: it checks your disc image, prepares the game from it (about half an hour, once; it can be stopped and resumed), then plays it. Display settings, updates, and a Maintenance tab for the saves and logs. English and French.
- The whole game natively: no PS2 emulation at any level. The movies, the menus and HUD, the 3D (terrain, characters, effects, water, glows, shadows) and EA's sound driver, compiled from the disc.
- PC options: any window size or full screen, render scale, widescreen (16:9), anti-aliasing (MSAA up to 8x), texture upscaling and smoothing, frames between the game's on high-refresh monitors, and pausing in the background.
- Save states (F5 / F7, ten slots with pictures), screenshots (F12), fast forward (hold the key left of 1, or a gamepad's touchpad), skippable boot logos and a volume setting.
- Keyboard, mouse and gamepads, all rebindable, with rumble; the settings window can be driven from a gamepad.
- Cheats (F2, Cheats): infinite HP and AP, one-hit kills, an experience multiplier, and any item added to the bag.
- Debug tools (F2, Debug): warp to any region, start any battle.

### Known limits
- Windows only for now; Linux and macOS are planned.
- A full playthrough from the intro to the end has not been made yet. Every region loads and its battles play, and the last battle and the ending were reached through the debug tools.
- A few effects still differ from the console: the coloured glow around highlighted characters is missing.
