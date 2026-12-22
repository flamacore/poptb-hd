# How it works

`ddraw.dll` stands in for DirectDraw. The game creates its Direct3D device through it, and every triangle, texture and state change it sends arrives here. Each draw is sorted into a kind (landscape cell, sea, model, person, sprite, sky, interface) from its texture and vertices, and the 3D world is drawn again on OpenGL 4.6 into a G-buffer: colour, depth, normals and the kind of surface. Lighting, shadows and post effects run on that, and the interface is drawn on top, untouched. A few game functions are hooked by address (`D3DPopTB.exe` 1.01 only) for what the draws alone cannot give: the height map, the camera, the landscape painter's tables, and the limits the wheel zoom has to lift.

`poprt.exe` is a 64-bit helper, because DLSS and DirectX Raytracing are 64-bit only. It shares the frame's textures and triangles with the game through shared memory and shared GPU images, traces rays against the frame's own geometry, runs DLSS, and hands the picture back. It starts when ray tracing or DLSS is on and quits with the game.

## Display
- Borderless fullscreen at the monitor's native resolution, or a window of any size. No mode switch, and alt-tab is instant.
- No resolution limit: the game's 1600-pixel cap on video modes is lifted.
- Proper interface scaling. Gameplay runs at monitor ÷ UI scale (auto: 720 game lines), so the interface keeps its proportions on 1080p, 1440p, 4K and ultrawide.
- 3D at full window resolution (or a supersampled multiple) with exact sub-pixel projection. The game rounded every vertex to its integer grid, which made geometry wobble.
- The 2D interface is scaled sharply. 4:3 menus are pillarboxed.
- The Windows cursor drives the game's cursor 1:1. The cursor is clipped to the picture in fullscreen, and the mouse works after alt-tab.
- Frame rate up to the monitor's refresh rate (the game capped it at 40), with optional vsync.
- Mouse wheel zoom, well past the game's own limits: from half the game's camera distance out to about three times it. The game draws as much of the world as the view shows. It builds every visible cell instead of its fixed patch, tones its distance darkening to the new distance, and keeps the planet's curvature in proportion. Far cells beyond its 512 detailed landscape textures get a whole-map texture instead of turning black, and are drawn as ground like the rest (the game's far sea cells in it give way to the new sea). Big batches are drawn as they fill instead of being cut, each with its own texture bound first (the game binds it only when it draws the batch, so the far sea once came out in coast cells or interface art). The zoom stops by itself before the game's renderer runs out of room.
- Middle-button drag turns the camera (sideways) and tilts it (up and down), from almost level with the sea to nearly straight down. Turning uses the game's own camera angle, so scrolling, the minimap and the arrow keys stay in step. Tilting is new: the view is turned around the point the camera looks at, and the game draws as far as the tilted view reaches. The cursor stays put while you drag. Shift + middle drag is the game's own middle-button pan.
- DPI aware.

## Lighting (any OpenGL 4.6 GPU)
- Sunlight with a 4096 shadow map of the landscape, buildings and trees. People cast shadows as cards turned to the sun.
- Screen-space ambient occlusion, plus point lights from fire, spells and glowing effects.
- Volumetric light shafts, distance haze, bloom, tone mapping and colour grading.
- TAA with reprojection through the game's own camera (rotation, panning and the planet's curvature), then CAS sharpening.
- The game's own image stays the base: the sun shapes it rather than replacing its art direction. Up to 1, Sunlight sets how much the sun shapes it. Above 1, sunlit surfaces get brighter, up to twice as bright at 3.

## The world (any OpenGL 4.6 GPU)
- A smooth, tessellated landscape. The game drew every map cell as two flat triangles, so hills were faceted. The landscape is now a smooth surface fitted through the game's own height map. It passes through every map point, so heights stay exact for gameplay. Tessellation is finer where the ground is closer to the camera. Shaping the land with spells reshapes it live. People, buildings, trees and effects stand on the new surface, and the shadow map and ray tracer use it too.
- Sharp ground. The game painted every landscape cell into a small 32×32 texture, which was stretched over the screen: blurry up close, with a seam at every cell edge. The ground is now painted for every screen pixel the way the game paints its cells. It uses the game's own recipe and the level's own tables: light and height from the cell's corners, the level's detail texture, the height-and-light colour table, and footprints where people walk. So it looks the same as before from afar and stays sharp at any zoom. The palette's dithering is taken out of the colour table, and an optional finer copy of the level's detail texture adds grain (Ground fine detail).
- Coded ground materials, generated in the shader with no art shipped (Ground materials). What kind of ground a spot is comes from where it is and what the game paints there, so it works with every level's colours. Steep ground becomes rock with plates and cracks. The shore, and ground coloured like the level's beach, becomes sand with grain, pebbles and ripples that follow a wandering wind; it gets wet, darker and glossy where it meets the water. Footprints wear paths. Bright grey ground becomes snow with drifts. The rest gets blades of growth. Each kind has its own small shapes and its own light and dark. Those shapes and the level's detail texture make the ground's normals, so bumps catch the sun and wet sand and snow shine. The finest shapes fade out before they would shimmer in the distance. The game paints its lowest land in the sea's colours to fake shallows; with the new sea, the part above the water is painted as beach instead (no more blue blotches on the sand).
- A new sea. Long Gerstner swells tile across the round world, and the waves calm down in the shallows. The wind sea on top is a GPU FFT ocean (Tessendorf): three cascades from 450 down to 28 units, built every frame from a JONSWAP spectrum. Each cascade is tiled stochastically (Heitz & Neyret): every cell shows the waves shifted and turned at random, blended without losing contrast, so no pattern repeats. Drifting gusts make patches of calmer and rougher water. The sea bed deepens away from the coast, and you see it through the water with refraction, absorption and moving caustics. It has foam on folding crests, a swash at the shore, and bands rolling in over the shallows. It reflects the sky by Fresnel, or the shore through traced reflections, and shows sun glints and light through the crests. The game's map makes the coast a staircase on the grid, so near the water the land's surface and colours are taken from up to a cell to the side, in bends of four, one and half a cell: headlands and coves instead of straight runs and square corners. A bend can lift ground out of the water in a cell the game has as sea, so the sea cells beside the coast get their ground drawn too. Wave troughs stay above the bed. Inland nothing moves. An offline prototype of the bends (same shape, another random pattern) was tried on the maps of the game's 42 levels: 3 of about 193,000 dry map points ended up under water. A wave can lift a cell into view that the game leaves out as off the screen, so the neighbours of the visible sea cells are drawn too.
- The sea takes its colour from each level's own sea texture, so blue, green, purple and red seas all keep their look. It absorbs light along that colour as the water deepens.
- The new sea needs the smooth landscape, because its shore and sea bed are part of that surface. With the smooth landscape off, the game's own sea is drawn.
- Smooth models. Buildings, trees, stone heads, totems and rocks are rounded by Phong tessellation. Every frame, the faces that share a point are joined across gentle edges into smoothing groups, and each group gets one normal per point. Sharp edges, such as walls, roof rims and fence posts, stay sharp. Edges stay sealed with no cracks, and silhouettes round off as well as the shading. The shadow map and ray tracer see the same rounded shapes.
- Sharp models. The game shows its 32×32 building and object textures with 4 bits a colour channel and palette dithering. As each one is uploaded, compute shaders redraw it at 4x from the player's own game files: the palette's full colours, dithering averaged away (lone dots, such as berries, stay), upscaling along the edges, two rounds of smoothing along the paint and sharpening across it, then grain and strokes. Trees, bushes and ivy get small coded leaves. It runs once per texture, with no measurable cost per frame. No art is shipped and no AI is involved.
- Sharp people. The same passes, set for small figures. The game draws a person as several quads cut from shared texture pages: the body, dressed as the blue tribe, then the other tribes' clothes over it, then what they carry. These are joined into one picture first; sharpened one by one, blue would show around red, yellow and green clothes. The pictures are kept in an atlas by their content, so each step of a walk is sharpened once, whoever takes it. Shadows and ray tracing still use the game's own pictures.
- Surface relief (automatic normal mapping), as in d2-hd. The brightness of each texture serves as a height, since the game's textures were painted with their bumps lit. Its slope tilts the surface normal, so sunlight and shadows pick out the grain of sand, grass, rock and walls. It works on the landscape and on models, each with its own strength, and fades with distance.

## Ray tracing and DLSS (poprt.exe, DXR 1.1 GPU / NVIDIA RTX)
- Ray-traced sun shadows over the whole view, ray-traced AO, bounced sunlight (one-bounce GI) and water reflections of the shore and sky. All are traced against the frame's real triangles, and people are alpha-tested.
- DLSS (DLAA) instead of TAA.
- Optional DLSS 5 neural rendering model on the result (unofficial).
- The landscape is traced as 4×4 flat pieces per triangle of the smooth surface that is drawn. Across a hollow these pieces lie up to about 20 units above it, so a ray that starts at a landscape pixel first looks for a piece just above and starts on top of it. Without that, hollows were wrongly pitch black.

## The ini file

Press **Ctrl+O** in game to open the settings menu. **Save** writes `poptb-hd.ini` in the game folder, which you can also edit by hand:

| Section | Key | Default | |
|---|---|---|---|
| Display | fullscreen | 1 | 0 = window of window_width × window_height |
| Display | ui_scale | 0 | interface scale; 0 = auto (720 game lines) |
| Display | game_width / game_height | 0 | force a gameplay resolution instead |
| Display | render_scale | 1 | 3D resolution relative to the window (0.25–4) |
| Display | vsync, frame_limit | 1, 0 | frame_limit 0 = monitor refresh |
| Display | ui_filter, keep_aspect, anisotropy | 1, 1, 16 | |
| Input | mouse_absolute | 1 | Windows cursor drives the game's cursor |
| Input | zoom_out | 3 | How far the mouse wheel pulls the camera back, times the game's distance (1 = no wheel zoom) |
| HD | enabled | 1 | master switch |
| HD | sun, sun_elevation, sun_azimuth | 1, 40, 330 | sun 0 to 3; above 1, brighter sunlight |
| HD | shadows | 2 | 0 off, 1 = 2048, 2 = 4096 shadow map |
| HD | shadow_strength, shadow_softness, shadow_distance | 0.6, 1, 5 | |
| HD | ao, ao_radius, lights, bloom, shafts, haze | | |
| HD | exposure, contrast, saturation, sharpen | | |
| HD | taa, smooth_sprites | 1, 1 | |
| HD | terrain_tessellation, tessellation_detail | 1, 6 | smooth landscape; screen pixels per segment |
| HD | landscape_painting, landscape_detail, ground_materials | 1, 0.5, 1 | sharp ground, painted per pixel (needs terrain_tessellation); its finer detail; coded ground materials (their bumps follow relief) |
| HD | ocean, wave_height, water_clarity, foam | 1, 1, 1, 1 | the new sea (needs terrain_tessellation) |
| HD | smooth_models, model_smoothness | 1, 0.75 | rounded models; how far faces bend (0 to 1) |
| HD | sharp_models | 1 | building and object textures redrawn sharp at 4x |
| HD | sharp_people | 1 | people and other sprites too |
| HD | relief, relief_models | 1, 0.8 | bumps from the textures' brightness on the landscape and models (0 to 3, 0 off) |
| HD | ray_tracing, rt_shadows, rt_ao | 1, 1, 1 | |
| HD | rt_bounce, rt_reflections, rt_ao_radius | 1, 0.6, 500 | |
| HD | rt_rays, rt_scale | 2, 0.5 | rays per pixel and frame; tracing resolution |
| HD | dlss, dlss5 | 1, 0 | |
| HD | dlss5_strength, _colour, _guard, _style, _preset, _intensity, _structure, _tone, _resolution | | DLSS 5 model controls |

`poptb-hd.log` and `poprt.log` in the game folder say what was detected (GPU, DLSS, ray tracing) and why something is off.

## GOG and CD versions

GOG's `D3DPopTB.exe` and the CD version's (the one popre.net's 1.03 installs) are the same build and differ in two bytes. One is the
game's own `FRAMERATEMOUSE` switch, which GOG turned on: without it the mouse pointer is drawn by a thread of its own, straight into the
primary surface. OpenGL belongs to one thread, so the port turns the switch on, and in any other executable a call from a second thread
only changes the surface and shows with the next frame. The other byte marks a code section as executable.

The CD version's launcher, `HW_SW_Select.exe`, loads `ddraw.dll` as well, to look for a 3D card. It gets its answer and nothing else:
no hooks, and no log over the game's. Under `Program Files` Windows redirects what the 32-bit game writes to its VirtualStore folder but
not what the 64-bit `poprt.exe` writes, so `poprt.log` goes to `%TEMP%` there.
