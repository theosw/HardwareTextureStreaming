#include "core/Config.h"
#include "core/DDSParser.h"
#include "core/DDSReader.h"
#include "core/TiledTextureManager.h"

#include <catch2/catch_test_macros.hpp>

#include <d3d11_2.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

namespace
{
    using Microsoft::WRL::ComPtr;

    HRESULT STDMETHODCALLTYPE DirectCreateTexture2D(
        ID3D11Device* dev,
        const D3D11_TEXTURE2D_DESC* desc,
        const D3D11_SUBRESOURCE_DATA* init,
        ID3D11Texture2D** out)
    {
        return dev->CreateTexture2D(desc, init, out);
    }

    constexpr const char* kSampleShaderHLSL = R"(
Texture2D<float4> gTex : register(t0);
SamplerState gSamp : register(s0);
RWStructuredBuffer<uint4> gOut : register(u0);

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 c = gTex.SampleLevel(gSamp, float2(0.5, 0.5), 0.0);
    gOut[0] = uint4(round(c * 255.0));
}
)";

    std::array<std::uint32_t, 4> SampleTextureOnGpu(
        ID3D11Device* device,
        ID3D11DeviceContext* ctx,
        ID3D11ComputeShader* cs,
        ID3D11SamplerState* sampler,
        ID3D11ShaderResourceView* srv,
        ID3D11UnorderedAccessView* uav,
        ID3D11Buffer* gpuBuf,
        ID3D11Buffer* stagingBuf)
    {
        ctx->CSSetShader(cs, nullptr, 0);
        ctx->CSSetSamplers(0, 1, &sampler);
        ctx->CSSetShaderResources(0, 1, &srv);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch(1, 1, 1);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetShaderResources(0, 1, &nullSrv);
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

        ctx->CopyResource(stagingBuf, gpuBuf);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        REQUIRE(SUCCEEDED(ctx->Map(stagingBuf, 0, D3D11_MAP_READ, 0, &mapped)));
        std::array<std::uint32_t, 4> rgba{};
        std::memcpy(rgba.data(), mapped.pData, sizeof(rgba));
        ctx->Unmap(stagingBuf, 0);
        return rgba;
    }

    void FillSolidRGBA(std::vector<std::uint8_t>& buf, std::uint8_t r, std::uint8_t g, std::uint8_t b, std::uint8_t a)
    {
        for (std::size_t i = 0; i + 3 < buf.size(); i += 4) {
            buf[i + 0] = r;
            buf[i + 1] = g;
            buf[i + 2] = b;
            buf[i + 3] = a;
        }
    }
}

TEST_CASE("D3D11.2 TiledTextureManager end-to-end GPU streaming, smooth MinLOD fade, eviction, and leak-free destruction", "[d3d11][gpu]")
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL requested[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        0,
        requested,
        2,
        D3D11_SDK_VERSION,
        &device,
        &fl,
        &context);
    if (FAILED(hr) || !device) {
        // Fallback to WARP software rasterizer if running headless without a hardware GPU.
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            0,
            requested,
            2,
            D3D11_SDK_VERSION,
            &device,
            &fl,
            &context);
    }
    REQUIRE(SUCCEEDED(hr));
    REQUIRE(device != nullptr);

    D3D11_FEATURE_DATA_D3D11_OPTIONS1 opts1{};
    REQUIRE(SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS1, &opts1, sizeof(opts1))));
    if (opts1.TiledResourcesTier == D3D11_TILED_RESOURCES_NOT_SUPPORTED) {
        WARN("Skipping GPU tiled test: adapter does not support D3D11.2 Tiled Resources");
        return;
    }

    // Build a real 1024x1024 RGBA8 11-mip DDS on disk with distinct color per mip:
    // Mip 0 (1024): Red   (255, 0, 0, 255)
    // Mip 1 (512):  Green (0, 255, 0, 255)
    // Mip 2 (256):  Blue  (0, 0, 255, 255)  <- alwaysResidentMip
    // Mip 3+ (<=128): White
    const auto tempDir = std::filesystem::temp_directory_path() / "stt_d3d11_gpu_test";
    std::filesystem::create_directories(tempDir / "textures");
    const std::string relPath = "textures\\test_post_1k.dds";
    const auto fullPath = tempDir / relPath;

    constexpr std::uint32_t kDim = 1024;
    constexpr std::uint32_t kMips = 11;
    const auto hdrBytes = stt::BuildDX10DDSHeader(kDim, kDim, kMips, DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto parsed = stt::ParseDDSHeader(hdrBytes);
    REQUIRE(parsed.has_value());

    std::vector<std::vector<std::uint8_t>> mipBuffers(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> subresources(kMips);
    {
        std::ofstream out(fullPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(hdrBytes.data()), static_cast<std::streamsize>(hdrBytes.size()));
        for (std::uint32_t m = 0; m < kMips; ++m) {
            mipBuffers[m].resize(static_cast<std::size_t>(parsed->mips[m].byteSize));
            if (m == 0) FillSolidRGBA(mipBuffers[m], 255, 0, 0, 255);
            else if (m == 1) FillSolidRGBA(mipBuffers[m], 0, 255, 0, 255);
            else if (m == 2) FillSolidRGBA(mipBuffers[m], 0, 0, 255, 255);
            else FillSolidRGBA(mipBuffers[m], 255, 255, 255, 255);

            out.write(reinterpret_cast<const char*>(mipBuffers[m].data()), static_cast<std::streamsize>(mipBuffers[m].size()));
            subresources[m].pSysMem = mipBuffers[m].data();
            subresources[m].SysMemPitch = parsed->mips[m].rowPitch;
            subresources[m].SysMemSlicePitch = parsed->mips[m].slicePitch;
        }
    }

    // Compile GPU sampling compute shader & helper buffers.
    ComPtr<ID3DBlob> csBlob, errBlob;
    REQUIRE(SUCCEEDED(D3DCompile(
        kSampleShaderHLSL, std::strlen(kSampleShaderHLSL), nullptr, nullptr, nullptr,
        "main", "cs_5_0", 0, 0, &csBlob, &errBlob)));
    ComPtr<ID3D11ComputeShader> cs;
    REQUIRE(SUCCEEDED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &cs)));

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = sampDesc.AddressV = sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    REQUIRE(SUCCEEDED(device->CreateSamplerState(&sampDesc, &sampler)));

    D3D11_BUFFER_DESC outBufDesc{};
    outBufDesc.ByteWidth = 16;
    outBufDesc.Usage = D3D11_USAGE_DEFAULT;
    outBufDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    outBufDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    outBufDesc.StructureByteStride = 16;
    ComPtr<ID3D11Buffer> gpuBuf;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&outBufDesc, nullptr, &gpuBuf)));

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.NumElements = 1;
    ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(device->CreateUnorderedAccessView(gpuBuf.Get(), &uavDesc, &uav)));

    D3D11_BUFFER_DESC stageDesc{};
    stageDesc.ByteWidth = 16;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> stagingBuf;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&stageDesc, nullptr, &stagingBuf)));

    // Initialize TiledTextureManager.
    stt::Config cfg{};
    cfg.poolBudgetMB = 64;
    cfg.chunkSizeMB = 16;
    cfg.minStreamDimension = 1024;
    cfg.minResidentDimension = 256; // Mip 2 = 256x256
    cfg.fadeDurationMs = 100.0f;
    cfg.evictDelaySeconds = 0.5;
    cfg.workerThreads = 1;

    stt::TiledTextureManager manager;
    auto reader = std::make_shared<stt::DiskDDSFileReader>(tempDir);
    REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));

    // 1. Create texture through TryCreateTiledTexture with known DDS path -> starts at Mip 2 (Blue)!
    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = kDim;
    texDesc.Height = kDim;
    texDesc.MipLevels = kMips;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    ComPtr<ID3D11Texture2D> tiledTex;
    REQUIRE(manager.TryCreateTiledTexture(&DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &tiledTex, relPath));
    REQUIRE(tiledTex != nullptr);
    REQUIRE(manager.GetTextureMappedTopMip(tiledTex.Get()) == 2u);

    ComPtr<ID3D11ShaderResourceView> srv;
    REQUIRE(SUCCEEDED(device->CreateShaderResourceView(tiledTex.Get(), nullptr, &srv)));

    const auto initialPixel = SampleTextureOnGpu(
        device.Get(), context.Get(), cs.Get(), sampler.Get(), srv.Get(), uav.Get(), gpuBuf.Get(), stagingBuf.Get());
    // Must sample Mip 2 = pure Blue (0, 0, 255, 255), proving MinLOD clamp & packed/tail mapping work!
    REQUIRE(initialPixel[0] == 0);
    REQUIRE(initialPixel[1] == 0);
    REQUIRE(initialPixel[2] == 255);
    REQUIRE(initialPixel[3] == 255);

    const auto tilesAtStart = manager.GetTelemetry().pool.liveTiles;
    REQUIRE(tilesAtStart > 0);
    REQUIRE(tilesAtStart < 10); // Full 1024x1024 RGBA8 Mip0+Mip1 would be 80+ extra tiles!

    // 2. Request close-up demand -> async worker reads Mip 0 & Mip 1, maps tiles, uploads, and smoothly fades MinLOD!
    manager.RecordDemand(tiledTex.Get(), 2048.0f, 5000.0f, false);
    manager.EndSceneScanPass();

    bool promoted = false;
    bool observedMidFade = false;
    for (int i = 0; i < 60; ++i) {
        manager.TickRenderThread(0.016);
        const auto topMip = manager.GetTextureMappedTopMip(tiledTex.Get());
        const auto curLod = manager.GetTextureCurrentMinLod(tiledTex.Get());
        if (topMip && *topMip == 0) {
            promoted = true;
            if (curLod && *curLod > 0.2f && *curLod < 1.9f) {
                observedMidFade = true;
            }
            if (curLod && *curLod == 0.0f) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(promoted);
    REQUIRE(observedMidFade);
    REQUIRE(manager.GetTextureCurrentMinLod(tiledTex.Get()) == 0.0f);

    const auto promotedPixel = SampleTextureOnGpu(
        device.Get(), context.Get(), cs.Get(), sampler.Get(), srv.Get(), uav.Get(), gpuBuf.Get(), stagingBuf.Get());
    // Must now sample Mip 0 = pure Red (255, 0, 0, 255)!
    REQUIRE(promotedPixel[0] == 255);
    REQUIRE(promotedPixel[1] == 0);
    REQUIRE(promotedPixel[2] == 0);
    REQUIRE(promotedPixel[3] == 255);

    const auto tilesAtFullRes = manager.GetTelemetry().pool.liveTiles;
    REQUIRE(tilesAtFullRes > tilesAtStart + 60);

    // 3. Walk far away -> wait past evictDelaySeconds -> verify Mip 0 & Mip 1 evict cleanly back to Blue!
    manager.RecordDemand(tiledTex.Get(), 64.0f, 5.0f, false);
    manager.EndSceneScanPass();
    for (int i = 0; i < 15; ++i) {
        manager.TickRenderThread(0.1);
    }
    REQUIRE(manager.GetTextureMappedTopMip(tiledTex.Get()) == 2u);
    REQUIRE(manager.GetTextureCurrentMinLod(tiledTex.Get()) == 2.0f);

    const auto evictedPixel = SampleTextureOnGpu(
        device.Get(), context.Get(), cs.Get(), sampler.Get(), srv.Get(), uav.Get(), gpuBuf.Get(), stagingBuf.Get());
    REQUIRE(evictedPixel[0] == 0);
    REQUIRE(evictedPixel[1] == 0);
    REQUIRE(evictedPixel[2] == 255);
    REQUIRE(evictedPixel[3] == 255);

    // After 3 fence frames, evicted tiles return to the pool.
    REQUIRE(manager.GetTelemetry().pool.liveTiles == tilesAtStart);

    // 4. Destroy texture -> verify DestroySentinel reclaims 100% of tiles after fence frames!
    srv.Reset();
    tiledTex.Reset();
    // D3D11 defers final destruction (and private-data release) until queued work referencing it is flushed.
    context->ClearState();
    context->Flush();
    for (int i = 0; i < 6; ++i) {
        manager.TickRenderThread(0.016);
    }
    const auto finalStats = manager.GetTelemetry();
    REQUIRE(finalStats.trackedTextures == 0);
    REQUIRE(finalStats.pool.liveTiles == 0);
    REQUIRE(finalStats.pool.pendingFreeTiles == 0);

    manager.Shutdown();
    std::filesystem::remove_all(tempDir);
}

TEST_CASE("TilePool growth keeps existing tile mappings (single D3D11 tile pool)", "[d3d11][gpu][tilepool]")
{
    // Regression: D3D11 maps a tiled resource to one tile pool at a time. Mapping a texture's
    // mips from two different pool buffers, or unmapping with a null pool, silently clears
    // every other mapping on that texture. TilePool must therefore grow one pool in place.
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    const D3D_FEATURE_LEVEL requested[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, requested, 2,
        D3D11_SDK_VERSION, &device, nullptr, &context);
    if (FAILED(hr)) {
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, requested, 2,
            D3D11_SDK_VERSION, &device, nullptr, &context);
    }
    REQUIRE(SUCCEEDED(hr));
    D3D11_FEATURE_DATA_D3D11_OPTIONS1 opts1{};
    REQUIRE(SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS1, &opts1, sizeof(opts1))));
    if (opts1.TiledResourcesTier == D3D11_TILED_RESOURCES_NOT_SUPPORTED) {
        WARN("Skipping GPU tiled test: adapter does not support D3D11.2 Tiled Resources");
        return;
    }
    ComPtr<ID3D11Device2> device2;
    ComPtr<ID3D11DeviceContext2> context2;
    REQUIRE(SUCCEEDED(device.As(&device2)));
    REQUIRE(SUCCEEDED(context.As(&context2)));

    constexpr std::uint32_t kDim = 1024;
    constexpr std::uint32_t kMips = 11;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = kDim;
    desc.Height = kDim;
    desc.MipLevels = kMips;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_TILED | D3D11_RESOURCE_MISC_RESOURCE_CLAMP;
    ComPtr<ID3D11Texture2D> tex;
    REQUIRE(SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &tex)));

    UINT subresourceCount = kMips;
    std::vector<D3D11_SUBRESOURCE_TILING> tilings(kMips);
    D3D11_PACKED_MIP_DESC packed{};
    D3D11_TILE_SHAPE shape{};
    UINT totalTiles = 0;
    device2->GetResourceTiling(tex.Get(), &totalTiles, &packed, &shape, &subresourceCount, 0, tilings.data());
    REQUIRE(packed.NumStandardMips > 2);

    stt::TilePool pool;
    pool.Initialize(device.Get(), context2.Get(), 64, 16); // 256-tile growth steps

    const auto mapMip = [&](std::uint32_t mip, const stt::TileAllocation& alloc) {
        const std::uint32_t widthInTiles = tilings[mip].WidthInTiles;
        std::uint32_t offset = 0;
        for (const auto& span : alloc.spans) {
            D3D11_TILED_RESOURCE_COORDINATE coord{ offset % widthInTiles, offset / widthInTiles, 0, mip };
            D3D11_TILE_REGION_SIZE region{};
            region.NumTiles = span.tileCount;
            UINT flag = 0;
            UINT start = span.startTile;
            UINT count = span.tileCount;
            REQUIRE(SUCCEEDED(context2->UpdateTileMappings(
                tex.Get(), 1, &coord, &region, pool.GetPoolBuffer(), 1, &flag, &start, &count, 0)));
            offset += span.tileCount;
        }
    };
    const auto upload = [&](std::uint32_t mip, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        const std::uint32_t dim = kDim >> mip;
        std::vector<std::uint8_t> px(static_cast<std::size_t>(dim) * dim * 4u);
        FillSolidRGBA(px, r, g, b, 255);
        context->UpdateSubresource(tex.Get(), mip, nullptr, px.data(), dim * 4u, dim * dim * 4u);
    };

    // Mip 2 lives in the first growth step...
    const std::uint32_t mip2Tiles = tilings[2].WidthInTiles * tilings[2].HeightInTiles;
    auto mip2 = pool.Allocate(mip2Tiles);
    REQUIRE(mip2.has_value());
    mapMip(2, *mip2);
    upload(2, 0, 0, 255);

    // ...fill the rest of that step so mip 0 forces the pool to grow.
    auto filler = pool.Allocate(256u - mip2Tiles);
    REQUIRE(filler.has_value());
    REQUIRE(pool.GetStats().chunkCount == 1);

    const std::uint32_t mip0Tiles = tilings[0].WidthInTiles * tilings[0].HeightInTiles;
    auto mip0 = pool.Allocate(mip0Tiles);
    REQUIRE(mip0.has_value());
    REQUIRE(pool.GetStats().chunkCount == 2);
    mapMip(0, *mip0);
    upload(0, 255, 0, 0);

    ComPtr<ID3DBlob> csBlob;
    REQUIRE(SUCCEEDED(D3DCompile(kSampleShaderHLSL, std::strlen(kSampleShaderHLSL), nullptr, nullptr, nullptr,
        "main", "cs_5_0", 0, 0, &csBlob, nullptr)));
    ComPtr<ID3D11ComputeShader> cs;
    REQUIRE(SUCCEEDED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &cs)));
    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampDesc.AddressU = sampDesc.AddressV = sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    REQUIRE(SUCCEEDED(device->CreateSamplerState(&sampDesc, &sampler)));
    D3D11_BUFFER_DESC outDesc{};
    outDesc.ByteWidth = 16;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    outDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    outDesc.StructureByteStride = 16;
    ComPtr<ID3D11Buffer> gpuBuf;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&outDesc, nullptr, &gpuBuf)));
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.NumElements = 1;
    ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(device->CreateUnorderedAccessView(gpuBuf.Get(), &uavDesc, &uav)));
    D3D11_BUFFER_DESC stageDesc{};
    stageDesc.ByteWidth = 16;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> staging;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&stageDesc, nullptr, &staging)));
    ComPtr<ID3D11ShaderResourceView> srv;
    REQUIRE(SUCCEEDED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv)));

    // Mip 0 (mapped from the grown region) samples red.
    context2->SetResourceMinLOD(tex.Get(), 0.0f);
    const auto atMip0 = SampleTextureOnGpu(device.Get(), context.Get(), cs.Get(), sampler.Get(), srv.Get(), uav.Get(), gpuBuf.Get(), staging.Get());
    REQUIRE(atMip0[0] == 255);
    REQUIRE(atMip0[2] == 0);

    // Mip 2 (mapped before the pool grew) must still sample blue.
    context2->SetResourceMinLOD(tex.Get(), 2.0f);
    const auto atMip2 = SampleTextureOnGpu(device.Get(), context.Get(), cs.Get(), sampler.Get(), srv.Get(), uav.Get(), gpuBuf.Get(), staging.Get());
    REQUIRE(atMip2[0] == 0);
    REQUIRE(atMip2[2] == 255);

    // Unmapping mip 0 through the same pool must leave mip 2 intact.
    {
        D3D11_TILED_RESOURCE_COORDINATE coord{ 0, 0, 0, 0 };
        D3D11_TILE_REGION_SIZE region{};
        region.NumTiles = mip0Tiles;
        UINT flag = D3D11_TILE_RANGE_NULL;
        UINT count = mip0Tiles;
        REQUIRE(SUCCEEDED(context2->UpdateTileMappings(
            tex.Get(), 1, &coord, &region, pool.GetPoolBuffer(), 1, &flag, nullptr, &count, 0)));
    }
    const auto afterUnmap = SampleTextureOnGpu(device.Get(), context.Get(), cs.Get(), sampler.Get(), srv.Get(), uav.Get(), gpuBuf.Get(), staging.Get());
    REQUIRE(afterUnmap[0] == 0);
    REQUIRE(afterUnmap[2] == 255);
}
