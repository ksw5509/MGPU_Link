# Notices and credits

MGPU Link is an unofficial modified version of MGPU Bridge by Marcelo Guibout.
It is not made, endorsed or supported by the author of MGPU Bridge.

- Marcelo Guibout: MGPU Bridge, the original work (`addon/`, see `addon/LICENSE`).
- noname: MGPU Link - the changes to the add-on and the output program `mgpu_host.exe` (`host/`).

Both are under the MIT License (`LICENSE`).

## Third-party components

- **MGPU Bridge** - Copyright (c) 2026 Marcelo Guibout - MIT License.
  https://github.com/maohgad-web/Neural-coprocessor
  The add-on is built from its source code. The components MGPU Bridge itself
  uses (ReShade add-on API headers, Dear ImGui headers, DLSS-NR Cost-Scaler
  shaders, SafetyHook, Zydis, NVIDIA NGX headers) and their licences are listed
  in `addon/THIRD_PARTY.md`.

- **ReShade add-on API headers** - Copyright (C) Patrick Mours - BSD-3-Clause OR MIT.
  `addon/ext/reshade/` holds the headers of crosire/reshade at commit
  `18deaa52de0c425a78b329e9cb3c497281cd00ec`, unmodified. ReShade itself is not
  part of this repository or of the release package; the user installs it.

- **Dear ImGui** (two headers) and **SafetyHook / Zydis** - MIT / Boost Software
  License / MIT. Not in this repository: the add-on's build downloads them at
  pinned versions (see `addon/CMakeLists.txt`).

- **NVIDIA NGX headers** - NVIDIA's. Not in this repository: `get_ngx_headers.bat`
  downloads them from the public repository NVIDIA/DLSS at commit
  `a291cc7d2cc642a51566f3dfd5376f635cd1b284`. They are governed by the licence
  published in that repository.

- **NVIDIA Streamline SDK** - Copyright (c) 2023 NVIDIA CORPORATION - MIT License.
  No Streamline source or header is in this repository. `mgpu_host.exe` and the
  add-on read and write Streamline's public structures (`sl::Preferences`,
  `sl::Constants`, `sl::Resource`, `sl::ResourceTag`) using the layouts and
  identifiers published in the SDK's headers. The release package carries four
  unmodified Streamline files (`sl.interposer.dll`, `sl.common.dll`,
  `sl.dlss_g.dll`, `sl.pcl.dll`) with NVIDIA's licence text beside them.

No NVIDIA DLSS file (`nvngx_dlss.dll`, `nvngx_dlssg.dll`, `nvngx_dlssnr.dll`) and
no Reflex file (`sl.reflex.dll`) is in this repository or in the release
package; the user supplies them from a game that ships them.

## Credits

- **Atomic MGPU Bridge** by davidm71 (a fork of MGPU Bridge, MIT License): the
  idea of handing frame generation a picture without the HUD ("HUD-less") came
  from that project. MGPU Link's implementation is its own; no code was taken
  from it. The GPU 0 staging copy in the add-on (StageCopy) follows his design,
  as noted in MGPU Bridge's source.

- **"RenoDX - Crimson Desert"** (RenoDX project): the output program works with
  that add-on's DLSS 5 hook points, and the add-on recognises Crimson Desert's
  tone mapping shader by the same fingerprint that add-on uses. The shader
  `mgpu_host.exe` binds for it (`mgpu_host_tm.bin`) is its own empty shader,
  made to carry that fingerprint; nothing of the game's or of that add-on is
  included.

- **MFG Unlock** (`renodx-mfgunlock.addon64`): the output program works with it -
  it adds information to the Streamline calls that add-on makes on the output
  side (the HUD for frame generation, no log files). MFG Unlock is not included
  and is not modified.

- **Cyberpunk 2077** and **Star Wars Jedi: Survivor**: MGPU Link recognises points
  in their frames (a shader fingerprint, the order of a frame's steps) to find
  the HUD layer. Nothing of the games is included.

## Trademarks

NVIDIA, GeForce, RTX, DLSS, Reflex and Streamline are trademarks of NVIDIA
Corporation. Crimson Desert is a trademark of Pearl Abyss. Cyberpunk 2077 is a
trademark of CD PROJEKT S.A. Star Wars Jedi: Survivor is a trademark of
Lucasfilm Ltd. and Electronic Arts Inc. Their use here is descriptive only.
