# Building

Visual Studio 2022.
- `build.bat` builds `build\ddraw.dll` (32-bit).
- `poprt\build.bat` builds the 64-bit helper. It needs the NVIDIA DLSS SDK in `DLSS_SDK` and uses dxc from the Windows SDK.

Development harness: `POPHD_TEST=<frames>` runs the game in a hidden window with scripted input (`POPHD_KEYS`, `POPHD_MOUSE`), dumps frames and the G-buffer (`POPHD_DUMP`; `POPHD_NOLAYERS=1` saves the finished pictures only, much faster), and exits. `POPHD_SPIN` turns the camera. `POPHD_HOLD=from:to:DIK` holds a key on the game's DirectInput keyboard (`POPHD_KEYS` codes 0x1xx send Ctrl+key and 0x3xx Ctrl+Shift+key to the window; 0x4nn turns the mouse wheel by nn notches, signed: 0x4f8 is 8 out), `POPHD_OUT=WxH` sizes the hidden window, and `POPHD_POKE=frame:address:bits` sets game options (e.g. `1000:0x895da7:0x80`, the detailed 32×32 landscape). `POPHD_SET=key=value,...` overrides ini keys for one run without saving them. `POPHD_DRAG=from:to:dx:dy` holds the middle button over those frames, the mouse moving by dx,dy a frame. `tools/mvcheck.py` checks the motion vectors against two dumped frames.

`package.bat` puts the release files in `dist\` and zips them (run both builds first). It never packs an NVIDIA DLL.
