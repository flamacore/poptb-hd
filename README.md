# Populous: The Beginning HD

**A modern renderer for _Populous: The Beginning_ (Bullfrog, 1998): sunlight and shadows, a smooth tessellated world, a new ocean,
sharp painted ground, ray tracing and DLSS, at any resolution. One drop-in `ddraw.dll`.**

<p align="center">
  <img src="docs/media/hero.webp" alt="Flying from the shaman's island over the new sea to a neighbouring island" width="820">
</p>

<p align="center">
  <b><a href="https://github.com/flamacore/poptb-hd/releases/latest">⬇ Download the latest release</a></b>
</p>

The game still runs its own 1998 engine: the tribes, the spells, the AI, the round little planet. This `ddraw.dll` catches every
triangle the game draws and draws the world again on OpenGL 4.6: the landscape becomes a smooth surface through the game's own
height map, the sea becomes a living ocean, the ground is painted sharp at any zoom, and the whole world gets a sun, shadows and
modern light. None of it is new art. Everything is computed from what the game already has, so every level keeps its own look.

- ☀️ **Sunlight and shadows:** a 4096 shadow map of the landscape, buildings and trees, people casting shadows, ambient occlusion,
  point lights from fire and spells, light shafts, haze and bloom.
- 🏔️ **A smooth landscape:** the game drew every map cell as two flat triangles. Now it is a tessellated surface through every point
  of the height map, so heights stay exact for gameplay, and every spell that shapes the land reshapes it live.
- 🌊 **A new sea:** a GPU FFT ocean with long swells, stochastic tiling so nothing repeats, foam, a swash on the shore, refraction,
  caustics and sun glints, and shores that bend naturally instead of following the map's squares. It takes each level's own
  sea colour: blue, green, gold, purple or red.
- 🎨 **Sharp ground:** the game painted each landscape cell into a tiny 32×32 texture. Its painter now runs for every screen pixel,
  with the level's own tables, plus coded ground materials: rock on slopes, sand with ripples, worn paths, snow and growth.
- 🗿 **Smooth models:** buildings, trees, stone heads and totems are rounded by tessellation, and sharp edges stay sharp.
- 🛖 **Sharp models and people:** buildings, objects and people are redrawn at 4x from your own game files as they load: full colours, no dither
  dots, crisp edges, fine grain, and leaves on the trees. It is all code: no AI and no replacement art.
- 🪨 **Surface relief:** automatic normal mapping from the game's own textures, so the sun picks out sand, grass, rock and walls.
- 💡 **Ray tracing (optional, DXR 1.1):** traced sun shadows over the whole view, ambient occlusion, bounced sunlight and water
  that reflects the shore.
- 🟩 **NVIDIA DLSS (optional):** DLAA, and the unofficial DLSS 5 neural rendering model. You bring NVIDIA's DLLs yourself.
- 🎥 **A freer camera:** zoom out with the mouse wheel to about three times the game's distance, and turn and tilt with a middle drag.
- 🖥️ **A modern display:** any resolution, borderless fullscreen, sharp interface scaling, up to your monitor's refresh rate (the game
  capped it at 40), TAA, sharpening and depth of field.
- 🎚️ **Live settings (Ctrl+O)**, and **Ctrl+Shift+O** turns it all off and on for a quick comparison.

### Before & after

<p align="center">
  <img src="docs/media/before-after.webp" width="820" alt="The same moment with the HD switch off and on">
  <br><sub>Live in game, the HD switch (Ctrl+Shift+O) off and on.</sub>
</p>

| Spells reshape the smooth landscape live | Every level keeps its own colours |
|:---:|:---:|
| <img src="docs/media/volcano.webp" width="400" alt="A volcano rising out of the lava level's landscape"> | <img src="docs/media/lakes.webp" width="400" alt="Turning around a green island with blue lakes"> |
| **Zoom out far past the game's limit** | **The new sea takes the level's own water colour** |
| <img src="docs/media/zoom.webp" width="400" alt="Zooming out over a village to the horizon"> | <img src="docs/media/sea.webp" width="400" alt="Sun glints on the lava level's golden sea"> |

### Natural shores

The game's map draws every coast as a staircase of squares. With the new sea on, the shoreline bends into headlands and coves, with
the beach, the shallows and the foam following it.

<p align="center">
  <img src="docs/media/shores.webp" width="820" alt="Circling an island whose shoreline curves into small headlands and coves">
</p>

| The map's own shoreline | Natural shores |
|:---:|:---:|
| <img src="docs/media/shores-wide-before.webp" width="400" alt="Two islands with straight coasts and square corners"> | <img src="docs/media/shores-wide-after.webp" width="400" alt="The same islands with curved, irregular coasts"> |
| <img src="docs/media/shores-close-before.webp" width="400" alt="A strait between two coasts that run in straight lines"> | <img src="docs/media/shores-close-after.webp" width="400" alt="The same strait with small capes and bays"> |

<p align="center"><sub>The same view a second apart, with only the shoreline switched. It is only drawn this way: the game still plays on its own map.</sub></p>

---

## Effects one by one

Every effect can be switched on its own. Each pair below is the same frame with one effect off and on and everything else unchanged,
rendered at 2560×1440 on the first level by the hidden test harness. The subtler effects are shown as close-up crops.

| Effect | Off | On |
|---|:---:|:---:|
| **Smooth landscape**<br><sub>A tessellated surface through the height map instead of two flat triangles a cell. The new sea and sharp ground sit on it, so the off side shows the game's own sea and ground.</sub> | <img src="docs/media/fx-landscape-off.webp" width="360"> | <img src="docs/media/fx-landscape-on.webp" width="360"> |
| **Sharp landscape**<br><sub>The game's cell painter run for every pixel, instead of a 32×32 texture a cell stretched over the screen.</sub> | <img src="docs/media/fx-ground-off.webp" width="360"> | <img src="docs/media/fx-ground-on.webp" width="360"> |
| **Ground materials**<br><sub>Coded sand grain, ripples, rock plates and growth, with their own bumps and gloss.</sub> | <img src="docs/media/fx-materials-off.webp" width="360"> | <img src="docs/media/fx-materials-on.webp" width="360"> |
| **Smooth models**<br><sub>Rounded by tessellation; creases stay sharp.</sub> | <img src="docs/media/fx-models-off.webp" width="360"> | <img src="docs/media/fx-models-on.webp" width="360"> |
| **Sharp models**<br><sub>Building and object textures redrawn at 4x from the game's own: full colours, no dither dots, crisp edges, leaves.</sub> | <img src="docs/media/fx-sharp-off.webp" width="360"> | <img src="docs/media/fx-sharp-on.webp" width="360"> |
| **Sharp people**<br><sub>The same for people, in every tribe's colours: clean outlines, clear hair, muscles and clothes.</sub> | <img src="docs/media/fx-people-off.webp" width="360"> | <img src="docs/media/fx-people-on.webp" width="360"> |
| **Surface relief**<br><sub>Bumps from the textures' own shading, on the landscape and the models.</sub> | <img src="docs/media/fx-relief-off.webp" width="360"> | <img src="docs/media/fx-relief-on.webp" width="360"> |
| **Sun shadows**<br><sub>Shadow map, or traced with ray tracing on.</sub> | <img src="docs/media/fx-shadows-off.webp" width="360"> | <img src="docs/media/fx-shadows-on.webp" width="360"> |
| **Ambient occlusion**<br><sub>Contact shading where things meet the ground.</sub> | <img src="docs/media/fx-ao-off.webp" width="360"> | <img src="docs/media/fx-ao-on.webp" width="360"> |
| **Ray tracing**<br><sub>Traced sun shadows and ambient occlusion, sunlight bounced off the ground, and the shore reflected in the sea.</sub> | <img src="docs/media/fx-rt-off.webp" width="360"> | <img src="docs/media/fx-rt-on.webp" width="360"> |

<p align="center">
  <img src="docs/media/settings-menu.webp" width="620" alt="The settings menu over the game">
  <br><sub>The settings menu (Ctrl+O).</sub>
</p>

<p align="center">
  <img src="docs/media/live-tuning.webp" width="820" alt="Turning the sun around with the menu open">
  <br><sub>The game keeps running while you tune: here the sun goes once around the island.</sub>
</p>

---

## Requirements

| | |
|---|---|
| **Game** | Your own copy of _Populous: The Beginning_: the **GOG release**, or the **patched 1.03 version from [popre.net](https://www.popre.net/)** (Populous Reincarnated). Both are the same `D3DPopTB.exe` 1.01 inside. The game-memory features check for this build and stay off for any other executable. |
| **GPU** | OpenGL 4.6. Ray tracing needs DirectX Raytracing 1.1 (NVIDIA RTX 20 series or later, AMD RX 6000 or later, Intel Arc). DLSS needs an NVIDIA RTX GPU. Developed on an RTX 4080 SUPER. |
| **OS** | Windows 10 or 11. |

## Installation

1. **Download** `poptb-hd.zip` from the [latest release](https://github.com/flamacore/poptb-hd/releases/latest).
2. **Open your version's game folder**, the one with `D3DPopTB.exe`:

   | Version | Usual folder | Before you copy |
   |---|---|---|
   | **GOG** | `C:\Program Files (x86)\GOG Galaxy\Games\Populous 3` | Rename GOG's own `ddraw.dll` to `ddraw.dll.gog`. |
   | **popre.net** (Populous Reincarnated) | `C:\Program Files (x86)\Bullfrog\Populous` | Nothing to rename. |

3. **Copy** `ddraw.dll`, `poprt.exe` and `poprt_nvngx.dll_forwarder.dll` from the zip into the folder. If Windows asks for administrator
   permission, choose **Continue**. `poprt.exe` and the forwarder are optional: without them you get everything except ray tracing and
   DLSS.
4. **DLSS (optional).** Put NVIDIA's `nvngx_dlss.dll` in the folder, from NVIDIA's
   [DLSS repository](https://github.com/NVIDIA/DLSS) (`lib/Windows_x86_64/rel/`) or a game that ships it. For DLSS 5, also
   `nvngx_dlssnr.dll` from the DLSS 5 tool you use. Neither is included here.
5. **Play.** Press **Ctrl+O** in the game for the settings.
   - **GOG:** start the game as usual.
   - **popre.net:** start _Populous The Beginning_ from the Start menu, choose **Direct3D Hardware** and press **OK**. _Software
     Rendered_ runs too, but the game then draws the picture itself, so there is no HD.

**Uninstall:** delete the three files. On GOG, also rename `ddraw.dll.gog` back to `ddraw.dll`.

### Playing both versions on one PC

Install the port in each folder; each version keeps its own settings. **Saves are shared:** the game saves to the folder its installer
wrote to the registry, and both installers use the same entry. So both versions use the save folder of **whichever you installed last**,
and older saves seem to be gone. They aren't: close the game and copy the files from the old folder's `save` into the new one's. Both
versions read the same saves.

### Where the popre.net version keeps its files

Its folder is under `Program Files`, where Windows doesn't let games write. Windows puts the files the game writes here instead:
`%LOCALAPPDATA%\VirtualStore\Program Files (x86)\Bullfrog\Populous`. That's where to look for your saves (`SAVE`), `poptb-hd.ini` and
`poptb-hd.log`. `poprt.log` is in `%TEMP%`.

## Controls

| Keys | What it does |
|---|---|
| **Mouse wheel** | Zoom, from half the game's camera distance out to about three times it |
| **Middle drag** | Turn the camera (sideways) and tilt it (up and down) |
| **Shift + middle drag** | The game's own middle-button pan |
| **Ctrl+O** | Settings menu (Esc or Ctrl+O closes it) |
| **Ctrl+Shift+O** | HD off and on, to compare with the original picture (not saved) |

## Settings

Everything is in the menu (**Ctrl+O**), on six tabs. Most settings apply at once; the menu marks the few that need a restart.
**Save** writes `poptb-hd.ini` in the game folder ([popre.net version](#where-the-poprenet-version-keeps-its-files): elsewhere).

| Tab | What you can change |
|---|---|
| Display | fullscreen or window size, vsync, frame limit, interface scale and filter, 4:3 menus, anisotropic filtering, how far the wheel zooms out |
| Lighting | sunlight, sun elevation and direction, shadow map size, strength, softness and distance, ambient occlusion, point lights, bloom, light shafts, distance haze, exposure, contrast, saturation, depth of field, smooth sprites |
| World | smooth landscape and its detail, sharp landscape, ground fine detail, ground materials, the new sea (wave height, water clarity, foam), smooth models and their roundness, sharp models, sharp people, landscape and model relief |
| Ray tracing | on/off, traced sun shadows, traced ambient occlusion, bounce light, water reflections, rays per pixel, tracing resolution |
| Anti-aliasing | TAA or DLSS (DLAA), sharpening, DLSS 5 (strength, colour, brightening cap, style, model preset, intensity, structure, tone, resolution) |
| Debug | views of the normals, depth, ambient occlusion, shadows, lights and each ray-traced pass |

Every `poptb-hd.ini` key and its default is listed in [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md#the-ini-file).

**Performance:** ground materials cost about 0.25 ms a frame at 1440p. The heavy parts are ray tracing (lower *Rays per pixel* or the
tracing resolution first), DLSS 5, and the render scale. Zoomed far out, the 1998 engine itself has much more to do.

## Ray tracing and DLSS (optional)

The game is 32-bit and DXR and DLSS are 64-bit only, so a small helper, `poprt.exe`, does that work on the same GPU and hands the
picture back. It starts when ray tracing or DLSS is on and quits with the game. Ray tracing needs no NVIDIA DLLs.

- **Ray tracing** traces the frame's own triangles, with people alpha-tested: sun shadows over the whole view, ambient occlusion,
  one bounce of sunlight, and water reflections of the shore and sky.
- **DLSS (DLAA)** takes TAA's place.
- **DLSS 5 (unofficial)** runs NVIDIA's neural rendering model over the finished picture. NVIDIA doesn't release or support it for
  this use.

`poptb-hd.log` and `poprt.log` in the game folder ([popre.net version](#where-the-poprenet-version-keeps-its-files): elsewhere) say what
was found (GPU, DLSS, ray tracing) and why something is off.

## Known limitations

- **One game build:** the game-memory features (smooth landscape, sharp ground, the camera, the zoom) need `D3DPopTB.exe` 1.01.
  _Undiscovered Worlds_ (`D3DPopTBUW.exe`) is untested.
- **Online play** through the popre.net Matchmaker is untested with the port.
- **The zoom stops by itself** before the game's renderer runs out of room, on busy views a little short of the 3× setting. Very far
  cells are drawn from one whole-map texture, so they are less detailed until the game builds their own.
- **People cast shadows as cards** turned to the sun.
- **With the new sea off** (smooth landscape still on), thin yellow lines can show along coast cells.
- **Raise Land** has been reported not to cast sometimes. If it happens to you, please open an issue with the level and your
  settings.

## 🚩 Bug and crash reports

Open a [GitHub issue](https://github.com/flamacore/poptb-hd/issues) with your GPU, what you were doing, and your settings, and
attach `poptb-hd.log`, `poprt.log` and `poptb-hd.ini` from the game folder
([popre.net version](#where-the-poprenet-version-keeps-its-files): elsewhere). Say which version of the game you have.

## How it works

`ddraw.dll` stands in for DirectDraw, so every triangle, texture and state change the game sends to Direct3D arrives here. Each draw
is sorted by what it is (landscape cell, sea, model, person, sprite, sky, interface), and the 3D world is drawn again into a G-buffer
that lighting, shadows and the post effects work on. The interface is drawn on top as the game made it. A few game functions are
hooked by address for what the draws alone can't give: the height map, the camera, the landscape painter's tables, and the limits the
wheel zoom has to lift.

More detail, every feature and every ini key: [docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md). To build it yourself (Visual Studio 2022,
and the DLSS SDK for the helper): [docs/BUILDING.md](docs/BUILDING.md).

## Credits & legal

- Made by [flamacore](https://github.com/flamacore).
- `poprt.exe` is derived from d2rt, the helper of [d2gl-mxl-hd](https://github.com/flamacore/d2gl-mxl-hd) (MIT). The same treatment,
  for other games: [Median XL HD-2D](https://github.com/flamacore/d2gl-mxl-hd), [Red Alert 2 HD-2D](https://github.com/flamacore/redalert2-recomp-hd),
  [tpw-rtx](https://github.com/flamacore/tpw-rtx).
- [Dear ImGui](https://github.com/ocornut/imgui) (Omar Cornut), [GLEW](https://github.com/nigels-com/glew) and
  [stb](https://github.com/nothings/stb) (Sean Barrett). Techniques by Tessendorf, Heitz & Neyret, Boubekeur & Alexa and Dennis
  Gustafsson are credited in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **NVIDIA DLSS:** `poprt.exe` uses the NVIDIA DLSS / NGX SDK. NVIDIA, DLSS and RTX are trademarks of NVIDIA Corporation; NVIDIA's
  DLLs are not distributed here. The DLSS 5 hookup follows the community integration of the DLSS 5 model, which loads only for callers
  named like `nvngx.dll` (hence the forwarder DLL).

This project is not affiliated with or endorsed by Electronic Arts or Bullfrog Productions. _Populous_ is a trademark of Electronic
Arts. You need your own copy of the game; no game files are distributed here.

The source code is under the [MIT licence](LICENSE). Third-party notices are in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
