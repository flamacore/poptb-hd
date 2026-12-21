# Third-party notices

| Component | Where | Licence |
|---|---|---|
| [Dear ImGui](https://github.com/ocornut/imgui) (Omar Cornut): the settings menu | `vendor/include/imgui` | MIT ([LICENSE.txt](vendor/include/imgui/LICENSE.txt)) |
| [GLEW](https://github.com/nigels-com/glew): OpenGL loading | `vendor/include/GL`, `vendor/lib/glew32s.lib` | Modified BSD, Mesa 3-D (MIT) and Khronos (MIT) ([LICENSE.txt](vendor/include/GL/LICENSE.txt)) |
| [stb_image, stb_image_write](https://github.com/nothings/stb) (Sean Barrett): PNG dumps | `vendor/include/stb` | MIT or public domain ([LICENSE.txt](vendor/include/stb/LICENSE.txt)) |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) (NGX): `poprt.exe` links `nvsdk_ngx_s.lib` | not included; set `DLSS_SDK` to build | [NVIDIA RTX SDKs licence](https://github.com/NVIDIA/DLSS/blob/main/LICENSE.txt) |

NVIDIA's runtime DLLs (`nvngx_dlss.dll`, `nvngx_dlssnr.dll`) are not part of this repository or its releases.

Techniques the code follows, credited in the source where they are used: the FFT ocean (Tessendorf, *Simulating Ocean Water*, 2001) with a
JONSWAP spectrum, stochastic tiling (Heitz & Neyret, *High-Performance By-Example Noise using a Histogram-Preserving Blending Operator*,
2018), Phong tessellation (Boubekeur & Alexa, 2008), single-pass bokeh depth of field (Dennis Gustafsson) and contrast-adaptive sharpening.
