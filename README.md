# Hardware Texture Streaming

D3D11.2 hardware texture streaming SKSE plugin for **Skyrim Special Edition (1.5.97)** and **Anniversary Edition (1.6.x)**.

Keeps distant and off-screen textures at low resolution and smoothly streams full-res mip levels in as you get closer — typically saving **4–8 GiB of VRAM** in heavy 2K/4K modlists.

## Features
- **Hardware D3D11.2 Tiled Resources** — Textures keep the same GPU handle and SRV for their entire lifetime; mip levels are mapped and unmapped in place with zero texture swapping (safe with ENB, Community Shaders, ReShade, and frame generation).
- **Smooth MinLOD Fading** — Streams high-res mips in smoothly over 90 ms instead of harsh pop-in.
- **Zero-Setup Auto Budget** — Automatically sizes the tile pool to 35% of dedicated VRAM, with an optional **VRAM-Reserve mode** that stays idle until free VRAM runs low.
- **In-Game Menu (Optional)** — Live settings and VRAM telemetry via **SKSE Menu Framework** (no hard dependency; also works with INI + hotkeys).
- **Crisp Previews & Load Screens** — Keeps 3D menu item previews and dedicated load-screen packs at full resolution.

## Installation
Install through MO2 or Vortex so `HardwareTextureStreaming.dll` and `HardwareTextureStreaming.ini` land in `Data/SKSE/Plugins/`.

- **Required:** SKSE64, Address Library for SKSE Plugins, DirectX 11.2 Tiled Resources GPU (NVIDIA Maxwell+, AMD GCN+, Intel Gen9+).
- **Optional:** SKSE Menu Framework (for in-game UI).

## In-Game Hotkeys
By default `RequireCtrlShift = true` in `HardwareTextureStreaming.ini`:
- **`Ctrl + Shift + F8`** — Show live VRAM savings toast + log crosshair target diagnostics.
- **`Ctrl + Shift + F10`** — Toggle streaming ON / PAUSED (Full-Res) for A/B comparison.
- **`Ctrl + Shift + Page Up`** — Trigger a smooth MinLOD fade sweep.
- **`Ctrl + Shift + Page Down`** — Hot-reload `HardwareTextureStreaming.ini` live.

## Building
Requires Visual Studio 2022, CMake 3.21+, and vcpkg (`spdlog`, `simpleini`, `directxmath`, `catch2`), plus checkouts of:
- [alandtse/CommonLibSSE-NG](https://github.com/alandtse/CommonLibSSE-NG) (`STT_COMMONLIBSSE_NG_DIR`)
- [Nukem9/Detours](https://github.com/Nukem9/Detours) (`STT_DETOURS_DIR`)

```powershell
cmake --preset default
cmake --build --preset release
ctest --test-dir out/build/default -C Release --output-on-failure
```

## Credits
- **CommonLibSSE-NG** (alandtse) & **SKSE64**
- **Nukem9/Detours** (with Zydis)
- **spdlog**, **SimpleIni**, **DirectXMath**, **Catch2**
- **SKSE Menu Framework** (optional runtime integration)

## License
`GPL-3.0-or-later` with the CommonLibSSE-NG Modding Exception — see [LICENSE](LICENSE) and [EXCEPTIONS.md](EXCEPTIONS.md).
