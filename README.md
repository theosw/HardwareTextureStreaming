# SkyrimTiledTextures

D3D11.2 **Tiled Resource** (`D3D11_RESOURCE_MISC_TILED` + `SetResourceMinLOD`) mipmap streaming plugin for Skyrim Special Edition (1.5.97) and Anniversary Edition (1.6.x).

## How it works

1. **Permanent `ID3D11Texture2D` & `ID3D11ShaderResourceView` handles**: Candidate high-resolution textures (`>= 1024px`, BC1-BC7 / RGBA8, mipmapped) are created as D3D11.2 tiled resources with `D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_RESOURCE_CLAMP`. Pointers inside `BSGraphics::Texture` are never swapped, preventing stale SRVs in Community Shaders, ENB, or ReShade.
2. **Fixed-budget 64 KB Tile Pool**: Physical GPU memory lives in a single `D3D11_RESOURCE_MISC_TILE_POOL` buffer that grows in 64 MiB steps with `ResizeTilePool` up to a strict budget (D3D11 maps a tiled resource to one pool at a time, so mappings from a second pool or a null-pool unmap would wipe a texture's other mips) (auto-sized from dedicated VRAM via `D3DKMTQueryStatistics` or configured in INI). Freed tiles wait behind a 3-frame GPU fence before reuse, and `SetPrivateDataInterface` sentinels reclaim tiles automatically when Skyrim unloads a texture.
3. **Smooth `SetResourceMinLOD` fade**: Newly uploaded top mips are blended in by interpolating the floating-point `SetResourceMinLOD` clamp over `FadeDurationMs` (default 150 ms) instead of hard single-frame popping.
4. **Unreal-style UV texel-density demand**: A time-sliced scene graph walker computes per-mesh world-to-UV texel density (`sqrt(worldArea / uvArea)`, 75th percentile across sampled triangles) from `BSGraphics::TriShape::rawVertexData` (falling back to bounding sphere diameter when CPU vertices are absent), projects required screen-space texels using camera FOV and viewport height, and prioritizes textures near the view center.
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
