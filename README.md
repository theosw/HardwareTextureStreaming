# Hardware Texture Streaming (v0.1.0-beta)

D3D11.2 **Hardware Texture Streaming** (`D3D11_RESOURCE_MISC_TILED` + `SetResourceMinLOD`) SKSE plugin for Skyrim Special Edition (1.5.97) and Anniversary Edition (1.6.x).

Cuts texture VRAM usage in heavy 2K/4K modlists (typically **4–8 GiB saved** in LoreRim) by keeping distant/off-screen textures at 256px and smoothly streaming full-resolution mips in on demand using real screen-space UV texel density.

## Installation

Install like any standard SKSE64 plugin (MO2 / Vortex) so `HardwareTextureStreaming.dll` and `HardwareTextureStreaming.ini` land in `Data/SKSE/Plugins/`.

- **Requirements**: SKSE64 + Address Library for SKSE Plugins (SE 1.5.97 or AE 1.6.x), and a DirectX 11.2 Tiled Resources capable GPU (virtually all NVIDIA Maxwell+, AMD GCN+, and Intel Gen9+ GPUs).
- **Optional in-game UI**: Automatically registers a live settings & VRAM telemetry menu (**Hardware Texture Streaming**) when **SKSE Menu Framework** is installed (zero hard dependency; works cleanly with INI/hotkeys alone too).
- **Zero manual setup required**: `PoolBudgetMB = 0` automatically sizes the tile pool to 35% of dedicated GPU VRAM (clamped `512..3840 MiB`). Optionally enable `VramReserveMB > 0` in the menu or INI to keep streaming idle until free GPU VRAM drops below your reserve.
- **Full-res loading screens & 3D menu previews**: Automatically detects dedicated `TESLoadScreen` mod texture packs and keeps 3D item previews (Inventory, Barter, Container, Crafting, Magic, Book, Lockpicking) at full resolution with instant MinLOD snap.

## In-Game Hotkeys

By default `RequireCtrlShift = true` in `HardwareTextureStreaming.ini` to avoid conflicts with other mods:

- **`Ctrl + Shift + F8`**: Show HUD VRAM/savings toast and write a scene + crosshair-target diagnostic to `Documents/My Games/Skyrim Special Edition/SKSE/HardwareTextureStreaming.log`.
- **`Ctrl + Shift + F10`**: Toggle streaming **ON / PAUSED (Full-Res)** for instant A/B visual and VRAM comparison.
- **`Ctrl + Shift + Page Up`**: Trigger a smooth `SetResourceMinLOD` fade sweep across all tracked textures.
- **`Ctrl + Shift + Page Down`**: Hot-reload `HardwareTextureStreaming.ini` live without restarting Skyrim.

## Beta Status & Troubleshooting

- **Tested**: Skyrim AE 1.6.1170, LoreRim + ENB + TheosRenderPipeline (DLSS-G), RTX 4080 SUPER (5120×1440).
- **Feedback welcome**: Community Shaders, SE 1.5.97, AMD/Intel D3D11.2 drivers, and 8–12 GiB VRAM cards.
- **If an object looks blurry close up**: Aim your crosshair directly at it, press **`Ctrl + Shift + F8`**, and share the `[SceneScanner]` lines from `HardwareTextureStreaming.log`.
- **Compatibility isolation**: Set `CompatibilityProbeOnly = true` in `[Debug]` to test D3D11.2 tiled resources at full resolution with eviction disabled.

## How it works

1. **Permanent `ID3D11Texture2D` & `ID3D11ShaderResourceView` handles**: Candidate high-resolution textures (`>= 1024px`, BC1–BC7 / RGBA8 / legacy 24-bit BGR expanded to 32-bit, mipmapped) are created as D3D11.2 tiled resources with `D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_RESOURCE_CLAMP`. Pointers inside `BSGraphics::Texture` are never swapped, preventing stale SRVs in Community Shaders, ENB, or ReShade.
2. **Fixed-budget 64 KiB Tile Pool**: Physical GPU memory lives in a single `D3D11_RESOURCE_MISC_TILE_POOL` buffer that grows and shrinks gradually in 64 MiB steps with `ResizeTilePool` up to the configured budget (auto-sized from dedicated VRAM via `D3DKMTQueryStatistics` or set in INI). Freed tiles wait behind an 8-frame + `D3D11_QUERY_EVENT` GPU fence before reuse, and `SetPrivateDataInterface` sentinels reclaim tiles automatically when Skyrim unloads a texture.
3. **Smooth `SetResourceMinLOD` fade**: Newly uploaded top mips are blended in by interpolating the floating-point `SetResourceMinLOD` clamp over `FadeDurationMs` (default 90 ms) instead of hard single-frame popping.
4. **Unreal-style UV texel-density demand**: A time-sliced scene graph walker (including sparse `NiTObjectArray` traversal, interior `BSPortalGraph` rooms, instanced grass `BSMultiStreamInstanceTriShape`, and skinned NPC `NiSkinPartition` meshes) computes per-mesh world-to-UV texel density (`sqrt(worldArea / uvArea)`, 85th percentile across sampled triangles) with `BSShaderMaterial::texCoordScale`, projects required screen-space texels using camera FOV and viewport height, and prioritizes textures near the view center.
5. **Swapchain-free frame hook**: Per-frame GPU updates run in `BSGraphics::Renderer::Begin` rather than hooking `IDXGISwapChain::Present`, avoiding conflicts with frame generation (TRP/DLSS-G/XeFG), ENB, Community Shaders, and ReShade.

## Building

Requires Visual Studio 2022, CMake 3.21+, `VCPKG_ROOT`, and `TRP_DEPENDENCY_ROOT` (providing `CommonLibSSE-NG`, `detours`, and `vcpkg_installed`).

```powershell
cmake --preset default
cmake --build --preset release
ctest --test-dir out/build/default -C Release --output-on-failure
```

The staged SKSE plugin package is output to `out/build/default/stage/SKSE/Plugins/`.

## License

SPDX-License-Identifier: `GPL-3.0-or-later`
