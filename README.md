# Resort Map View Tweaks

**Version 1.4.1 - Ski-E-O Resort Map View Tweaks mod**

Resort Map View Tweaks (called Resort Map Bowl Tweaks before v1.4.0) changes how bowls and trail names are shown in the game's Resort Map view. It replaces bowls' outline-based map strokes with calculated downhill centrelines and provides options for line and name-label presentation, including drawing trail names along their trails. It does not modify the resort's world geometry, save data, or trail definitions.

<img width="2560" height="480" alt="image" src="https://github.com/user-attachments/assets/a67850c6-9e96-4511-9047-e8affb8cd3fc" />

Screenshot showing various configurations: `Dashed | Inverted`, `Hidden | Default`, and `Solid | Box`

## Features

- Calculate a downhill centreline from each bowl's three-dimensional boundary geometry. The line follows the midpoints of elevation-slice intersections; results are approximate for complex or strongly concave bowls.
- Show bowl centrelines as dashed lines, solid lines, or hide their map strokes.
- Style bowl name labels with dark/light outlines or a bordered rectangular plate.
- Identify bowl-label widgets using native map geometry indexes and live widget associations, without relying on displayed names. Exact bowl-name matching is available as an alternate mode.
- By default, leave label placement and visibility decisions to the game's Resort Map renderer. A bowl without a displayed game label will not gain a new label.
- Optionally draw all trail names along their trails, as on a printed piste map.
- Five controls for style appearance under Settings -> Interface, available from the title screen and during a loaded game.

## Installation

For **easy** installation, please, install through Z's Mod Manager.

For **manual** installation, download the latest released mod download package and extract into Ski-E-O's 'mods' directory. The installed layout is:

```text
skieogame/mods/ResortMapBowlTweaks/
├── mod.ini
├── dlls/
│   └── main.dll
├── Scripts/
│   └── main.lua
├── README.md
└── LICENSE.md
```

Enable Resort Map View Tweaks (folder `ResortMapBowlTweaks`) through your UE4SS mod loader or mod manager i.e., Z's Mod Manager as appropriate for your installation.

The mod creates `ResortMapViewTweaks.ini` on first native load if missing, and creates log files when diagnostic logging is enabled. These generated files are not part of the installation archive.

### Upgrading from Resort Map Bowl Tweaks

The mod was renamed in version 1.4.0, but its folder is still called `ResortMapBowlTweaks` so that Z's Mod Manager can update it. Do not rename the folder. Your settings are copied from `ResortMapBowlTweaks.ini` to `ResortMapViewTweaks.ini` the first time the new version runs.

If you installed version 1.4.0 in a folder called `ResortMapViewTweaks`, remove that folder: only one copy of the mod may be enabled.

## Using the in-game settings

Open Settings -> Interface and look immediately below Trail Rating Style for the Resort Map controls:

| Control | Values | Default |
| --- | --- | --- |
| Bowl line style | Dashed, Solid, Hidden | Dashed |
| Dash length | 3–30 | 7 |
| Dash spacing | 4–60 | 15 |
| Bowl name label style | Default, Inverted, Box | Default |
| Trail name position | Default, Along trail | Default |

The dash controls are disabled when the line style is Solid or Hidden. The mod's controls behave like the game's own settings: changing one enables Apply, and pressing Apply saves all five options to the INI, dims the Apply button and shows the game's applied confirmation. Pressing Back with unapplied changes shows the game's "unapplied settings" prompt; Apply & Exit saves the mod's options too, and Discard reverts them. To see new map styling, open or rebuild Resort Map after applying.

The game draws closed trails as dashed lines, including trails closed for the season or outside opening hours. Closed bowls follow this: with Solid or Dashed selected they use the game's closed-trail dashes, and your chosen line style returns when the bowl opens. Hidden still hides them.

The game's Reset button does not currently reset the five mod settings; change them using the controls and press Apply.

Trail name position applies to every trail, not only bowls. Along trail rotates each name onto a straight part of its trail and leaves a gap in the line for it. With Hidden bowl lines, bowl names still follow the hidden centreline and keep their coloured difficulty dot. Names that do not fit on their trail keep the game's normal label, and lift and place names are not changed.

## Requirements and compatibility

**Build compatibility requirements**
- Ski-E-O on Windows (64-bit), with the game executable named 'skieogame.exe'.
- A compatible **RE-UE4SS** native C++ mod environment, including **MinHook**, for compiling this source.
- A configured CMake project exposing the 'BowlMapDiagnostic' target (or an equivalent project configured to build this source).

The mod searches the running executable's code sections for five unique native-function signatures and checks twelve machine-instruction layout invariants before installing hooks. It also checks selected native record data at runtime. These precautions reduce dependence on fixed function addresses, but they do not guarantee compatibility with a future game update. The mod can deliberately decline to install hooks if code signatures or layout evidence differ. The Unreal Engine widget layouts used for label styling are read from the game's reflection data at startup, and label styling turns itself off (leaving the map lines working) if they do not match what it expects. The game's own native map structures still require a compatible build.

**Tested game build:** CL9963 (v1.1.0 supported CL8239)

## Build from source

This is a source-only archive. It does not contain the game executable, the RE-UE4SS SDK, the complete CMake project, or a prebuilt mod DLL.

1. Copy 'src/dllmain.cpp' into 'BowlMapDiagnostic/dllmain.cpp' in a configured RE-UE4SS C++ mod project.
2. From the project root, build with the project's normal Windows toolchain. For the project layout used during development:

   ```powershell
   cmake --build build --config Game__Shipping__Win64 --target BowlMapDiagnostic -- /p:VcpkgEnabled=false
   ```

3. Install the resulting mod DLL as 'mods/ResortMapBowlTweaks/dlls/main.dll' under the Ski-E-O game directory.
4. Install 'config/ResortMapViewTweaks.ini' at 'mods/ResortMapBowlTweaks/ResortMapViewTweaks.ini'.
5. Restart the game to load the DLL and configuration.

The exact output name and build directory can vary with your CMake setup; rename the compiled DLL to 'main.dll' if necessary.

## Configuration

Edit 'ResortMapViewTweaks.ini' and restart the game. The shipped defaults are **'lines = dashed'** and **'trail_name_text = default'**.

| Option | Values | Default | Effect |
| --- | --- | --- | --- |
| `lines` | `dashed`, `solid`, `hidden` | `dashed` | Bowl-centreline stroke mode. |
| `dash_length` | 3–30 | `7` | Ink-segment length in dashed mode. Decimals are allowed here; Settings shows the nearest whole number. |
| `gap_length` | 4–60 | `15` | Gap length in dashed mode. Decimals are allowed here; Settings shows the nearest whole number. |
| `trail_name_text` | `default`, `inverted`, `box` | `default` | Bowl name-label style. |
| `trail_name_position` | `default`, `along trail` | `default` | Position of all trail names. |
| `light_color` | `#RRGGBB` | `#EFE7D4` | Light label colour. |
| `dark_color` | `#RRGGBB` | `#26262B` | Dark label colour. |
| `id_label_style` | `true`, `false` | `true` | Native index/widget matching when true; exact name matching when false. |
| `debug` | `true`, `false` | `false` | Enable diagnostic logging. |

The text styles are:

- **default:** dark letters with a light glyph outline.
- **inverted:** light letters with a dark glyph outline.
- **box:** dark letters on a light rectangular plate, edged in dark colour.

Colours are sRGB hex values. In 'hidden' line mode, bowl strokes are suppressed after the game has used their geometry to place the labels.

## Troubleshooting

To inspect a compatibility or styling problem, set 'debug = true', restart the game, and open the Resort Map. The log is written to:

'mods/ResortMapBowlTweaks/logs/ResortMapViewTweaks.log'

## Known issues

- The inserted spinners are styled by the game's own spinner-style routine (blue on the title screen, gold in-game). If a future game update changes that routine, the mod falls back to copying styles and the spinners may appear gold on the title screen. This is cosmetic.
- After using the game's Settings -> Apply, opening Resort Map can sometimes require a second click. This has been reproduced with the mod disabled and is a vanilla Ski-E-O issue; ResortMapViewTweaks does not modify the map button to work around it.
- The Settings UI reads the inserted spinners twice a second while Settings is open, rather than reacting to each change instantly. Back and Apply read them again first, so no change is missed.
- The game's Reset button resets only the vanilla settings on the current tab, not the mod's options.

## Distribution

This source archive includes only the mod implementation, configuration template, and documentation. It contains no game binaries, SDK files, or third-party libraries.

## License

Resort Map View Tweaks is released under the Zero-Clause BSD Licence (0BSD).

You are free to use, modify, redistribute, incorporate or otherwise reuse this project's original code for any purpose, including commercial purposes, without seeking permission or providing attribution.

This software is provided as is, without warranty of any kind. The author provides no guarantee of compatibility with future Ski-E-O versions and undertakes no obligation to maintain, update or support the project.

See the LICENSE file for the full licence terms.
