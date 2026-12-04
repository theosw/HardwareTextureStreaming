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
        ID3D11Device* /*device*/,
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

    // 2. Request close-up demand -> eager promotion queues Mip 0 & Mip 1 immediately without waiting for EndSceneScanPass!
    manager.RecordDemand(tiledTex.Get(), 2048.0f, 5000.0f, false);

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
    // Complete Pass 1 so the next pass starts with a fresh demand accumulator.
    manager.EndSceneScanPass();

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

    // After GPU-fenced frames, evicted tiles return to the pool.
    REQUIRE(manager.GetTelemetry().pool.liveTiles == tilesAtStart);

    // 4. Destroy texture -> verify DestroySentinel reclaims 100% of tiles after GPU-fenced frames!
    srv.Reset();
    tiledTex.Reset();
    // D3D11 defers final destruction (and private-data release) until queued work referencing it is flushed.
    context->ClearState();
    context->Flush();
    for (int i = 0; i < 60; ++i) {
        manager.TickRenderThread(0.016);
        context->Flush();
        const auto cur = manager.GetTelemetry();
        if (cur.trackedTextures == 0 && cur.pool.pendingFreeTiles == 0) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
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

TEST_CASE("Deferred GPU init pre-reserves tile budget and suppresses worker I/O when probe-only or paused", "[d3d11][gpu][safety]")
{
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

    struct CountingReader final : public stt::IDDSFileReader
    {
        std::atomic<int> headerCalls{ 0 };
        std::atomic<int> mipCalls{ 0 };

        std::optional<stt::DDSHeaderInfo> ReadHeader(std::string_view, std::string*) override
        {
            headerCalls.fetch_add(1, std::memory_order_relaxed);
            return std::nullopt;
        }
        bool ReadMips(std::string_view, const stt::DDSHeaderInfo&, std::uint32_t, std::uint32_t,
            std::vector<stt::ReadMipPayload>&, std::string*) override
        {
            mipCalls.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    };

    constexpr std::uint32_t kDim = 1024;
    constexpr std::uint32_t kMips = 11;
    std::vector<std::vector<std::uint8_t>> mipBuffers(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> subresources(kMips);
    for (std::uint32_t m = 0; m < kMips; ++m) {
        const auto ml = stt::ComputeMipLayout(DXGI_FORMAT_R8G8B8A8_UNORM, kDim, kDim, m, 0);
        mipBuffers[m].resize(static_cast<std::size_t>(ml.byteSize));
        FillSolidRGBA(mipBuffers[m], 255, 0, 0, 255);
        subresources[m].pSysMem = mipBuffers[m].data();
        subresources[m].SysMemPitch = ml.rowPitch;
        subresources[m].SysMemSlicePitch = ml.slicePitch;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = kDim;
    texDesc.Height = kDim;
    texDesc.MipLevels = kMips;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    // Part A: CompatibilityProbeOnly + SetDeferAllGpuInits(true) with a 16 MiB (256-tile) budget.
    // One 1024x1024 RGBA8 full chain uses ~85 tiles -> 3 textures fit (255 tiles), 4th MUST cleanly fall back!
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 16;
        cfg.chunkSizeMB = 16;
        cfg.compatibilityProbeOnly = true;

        auto reader = std::make_shared<CountingReader>();
        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(true);

        std::vector<ComPtr<ID3D11Texture2D>> created;
        bool rejectedOverBudget = false;

        // Create textures from a background thread (matching Skyrim's asset loader threads).
        std::thread loader([&] {
            for (int i = 0; i < 4; ++i) {
                ComPtr<ID3D11Texture2D> t;
                if (manager.TryCreateTiledTexture(&DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &t)) {
                    created.push_back(std::move(t));
                } else {
                    rejectedOverBudget = true;
                }
            }
        });
        loader.join();

        REQUIRE(created.size() >= 2);
        REQUIRE(created.size() <= 3);
        REQUIRE(rejectedOverBudget);
        REQUIRE(manager.GetTelemetry().pendingInitCount == created.size());

        // Bind a path and tick: probeOnly must NEVER dispatch reader calls.
        manager.BindTexturePath(created[0].Get(), "textures\\architecture\\post.dds");
        manager.TickRenderThread(0.016);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        REQUIRE(manager.GetTelemetry().pendingInitCount == 0);
        REQUIRE(reader->headerCalls.load() == 0);
        REQUIRE(reader->mipCalls.load() == 0);

        created.clear();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 5; ++i) {
            manager.TickRenderThread(0.016);
        }
        REQUIRE(manager.GetTelemetry().pool.liveTiles == 0);
        manager.Shutdown();
    }

    // Part B: SetIoPaused(true) suppresses reader calls until unpaused.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 32;
        cfg.chunkSizeMB = 16;
        cfg.compatibilityProbeOnly = false;
        cfg.workerThreads = 1;

        auto reader = std::make_shared<CountingReader>();
        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(true);
        manager.SetIoPaused(true);

        ComPtr<ID3D11Texture2D> t;
        REQUIRE(manager.TryCreateTiledTexture(&DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &t));
        manager.BindTexturePath(t.Get(), "textures\\architecture\\post.dds");
        manager.TickRenderThread(0.016);
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        REQUIRE(reader->headerCalls.load() == 0);

        // Once unpaused (settled gameplay), header verification dispatches.
        manager.SetIoPaused(false);
        manager.TickRenderThread(0.016);
        for (int i = 0; i < 20 && reader->headerCalls.load() == 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(reader->headerCalls.load() == 1);

        t.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 5; ++i) {
            manager.TickRenderThread(0.016);
        }
        manager.Shutdown();
    }

    // Part C: Texture released BEFORE deferred DrainPendingInits runs must stay safely alive via
    // PendingInit::textureRef during GPU init and then cleanly reclaim all tiles without crashing;
    // and SetAllowExistingTextureOps(false) pauses existing-texture ops during loading transitions.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 32;
        cfg.chunkSizeMB = 16;
        cfg.compatibilityProbeOnly = false;
        cfg.workerThreads = 1;

        auto reader = std::make_shared<CountingReader>();
        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(true);
        manager.SetAllowExistingTextureOps(false);

        {
            ComPtr<ID3D11Texture2D> ephemeral;
            REQUIRE(manager.TryCreateTiledTexture(&DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &ephemeral));
            // Drop caller's reference BEFORE TickRenderThread runs DrainPendingInits!
        }

        // First tick drains PendingInit safely (strong textureRef held) and then releases it.
        manager.TickRenderThread(0.016);
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 60; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            const auto cur = manager.GetTelemetry();
            if (cur.trackedTextures == 0 && cur.pool.pendingFreeTiles == 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const auto s = manager.GetTelemetry();
        REQUIRE(s.trackedTextures == 0);
        REQUIRE(s.pool.liveTiles == 0);
        REQUIRE(s.pool.pendingFreeTiles == 0);
        REQUIRE(reader->headerCalls.load() == 0);
        manager.Shutdown();
    }
}

TEST_CASE("D3D11.2 TiledTextureManager real-GPU tile pool compaction preserves pixels and shrinks VRAM", "[d3d11][gpu]")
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
    if (FAILED(hr) || !device || !context) {
        SKIP("No hardware D3D11 device available");
    }

    ComPtr<ID3D11Device2> dev2;
    D3D11_FEATURE_DATA_D3D11_OPTIONS1 opts1{};
    if (FAILED(device.As(&dev2)) ||
        FAILED(dev2->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS1, &opts1, sizeof(opts1))) ||
        opts1.TiledResourcesTier == D3D11_TILED_RESOURCES_NOT_SUPPORTED) {
        SKIP("Hardware adapter does not support D3D11.2 Tiled Resources");
    }

    // Shader that samples both Mip 0 (standard mip) and Mip 7 (packed mip tail) of a 1024x1024 texture.
    constexpr const char* kDualMipSampleHLSL = R"(
Texture2D<float4> gTex : register(t0);
SamplerState gSamp : register(s0);
RWStructuredBuffer<uint4> gOut : register(u0);

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    float4 c0 = gTex.SampleLevel(gSamp, float2(0.5, 0.5), 0.0);
    float4 c7 = gTex.SampleLevel(gSamp, float2(0.5, 0.5), 7.0);
    gOut[0] = uint4(round(c0 * 255.0));
    gOut[1] = uint4(round(c7 * 255.0));
}
)";

    ComPtr<ID3DBlob> csBlob, errBlob;
    REQUIRE(SUCCEEDED(D3DCompile(
        kDualMipSampleHLSL, std::strlen(kDualMipSampleHLSL), nullptr, nullptr, nullptr,
        "main", "cs_5_0", 0, 0, &csBlob, &errBlob)));
    ComPtr<ID3D11ComputeShader> cs;
    REQUIRE(SUCCEEDED(device->CreateComputeShader(csBlob->GetBufferPointer(), csBlob->GetBufferSize(), nullptr, &cs)));

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
    ComPtr<ID3D11SamplerState> sampler;
    REQUIRE(SUCCEEDED(device->CreateSamplerState(&sampDesc, &sampler)));

    D3D11_BUFFER_DESC outDesc{};
    outDesc.ByteWidth = sizeof(std::uint32_t) * 8;
    outDesc.Usage = D3D11_USAGE_DEFAULT;
    outDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    outDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    outDesc.StructureByteStride = sizeof(std::uint32_t) * 4;
    ComPtr<ID3D11Buffer> gpuBuf;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&outDesc, nullptr, &gpuBuf)));

    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
    uavDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.NumElements = 2;
    ComPtr<ID3D11UnorderedAccessView> uav;
    REQUIRE(SUCCEEDED(device->CreateUnorderedAccessView(gpuBuf.Get(), &uavDesc, &uav)));

    D3D11_BUFFER_DESC stageDesc = outDesc;
    stageDesc.Usage = D3D11_USAGE_STAGING;
    stageDesc.BindFlags = 0;
    stageDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Buffer> stagingBuf;
    REQUIRE(SUCCEEDED(device->CreateBuffer(&stageDesc, nullptr, &stagingBuf)));

    // Build a 1024x1024 RGBA8 mip chain with distinct colors on Mip 0 vs Mip 7 (packed tail).
    constexpr std::uint32_t kDim = 1024;
    constexpr std::uint32_t kMips = 11;
    std::vector<std::vector<std::uint8_t>> mipBuffers(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> subresources(kMips);
    for (std::uint32_t m = 0; m < kMips; ++m) {
        const auto ml = stt::ComputeMipLayout(DXGI_FORMAT_R8G8B8A8_UNORM, kDim, kDim, m, 0);
        mipBuffers[m].resize(static_cast<std::size_t>(ml.byteSize));
        if (m == 0) {
            FillSolidRGBA(mipBuffers[m], 20, 230, 40, 255); // Bright green on standard Mip 0
        } else if (m >= 7) {
            FillSolidRGBA(mipBuffers[m], 30, 210, 240, 255); // Bright cyan on packed tail
        } else {
            FillSolidRGBA(mipBuffers[m], 200, 100, 50, 255);
        }
        subresources[m].pSysMem = mipBuffers[m].data();
        subresources[m].SysMemPitch = ml.rowPitch;
        subresources[m].SysMemSlicePitch = ml.slicePitch;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = kDim;
    texDesc.Height = kDim;
    texDesc.MipLevels = kMips;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    // Part A: Compaction relocates tail texture (both standard mips and packed tail) and shrinks pool!
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 128;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.compatibilityProbeOnly = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, nullptr));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);

        // Allocate 12 textures (~64 MiB -> 5 chunks = 80 MiB pool).
        std::vector<ComPtr<ID3D11Texture2D>> textures;
        textures.reserve(12);
        for (int i = 0; i < 12; ++i) {
            ComPtr<ID3D11Texture2D> t;
            REQUIRE(manager.TryCreateTiledTexture(&DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &t));
            textures.push_back(std::move(t));
        }

        const auto beforeStats = manager.GetTelemetry();
        REQUIRE(beforeStats.pool.chunkCount >= 4);
        const std::uint32_t peakPoolTiles = beforeStats.pool.allocatedPoolTiles;

        // Keep ONLY the very last texture (pinned at the tail of the pool) and destroy the first 11!
        ComPtr<ID3D11Texture2D> survivor = std::move(textures.back());
        textures.clear();

        // Advance ticks (flushing so GPU D3D11_QUERY_EVENT fences retire) so destroyed tiles reclaim,
        // compactor relocates survivor, and TrimIdleChunks shrinks the pool!
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const auto afterStats = manager.GetTelemetry();
        REQUIRE(afterStats.trackedTextures == 1);
        REQUIRE(afterStats.totalCompactedTiles > 0);
        REQUIRE(afterStats.pool.allocatedPoolTiles < peakPoolTiles);

        // Verify bit-exact GPU sampling on BOTH relocated standard Mip 0 AND relocated packed tail Mip 7!
        ComPtr<ID3D11ShaderResourceView> srv;
        REQUIRE(SUCCEEDED(device->CreateShaderResourceView(survivor.Get(), nullptr, &srv)));
        context->CSSetShader(cs.Get(), nullptr, 0);
        ID3D11SamplerState* sArr[] = { sampler.Get() };
        ID3D11ShaderResourceView* srvArr[] = { srv.Get() };
        ID3D11UnorderedAccessView* uavArr[] = { uav.Get() };
        context->CSSetSamplers(0, 1, sArr);
        context->CSSetShaderResources(0, 1, srvArr);
        context->CSSetUnorderedAccessViews(0, 1, uavArr, nullptr);
        context->Dispatch(1, 1, 1);

        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11UnorderedAccessView* nullUav = nullptr;
        context->CSSetShaderResources(0, 1, &nullSrv);
        context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

        context->CopyResource(stagingBuf.Get(), gpuBuf.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        REQUIRE(SUCCEEDED(context->Map(stagingBuf.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
        std::array<std::uint32_t, 8> sampled{};
        std::memcpy(sampled.data(), mapped.pData, sizeof(sampled));
        context->Unmap(stagingBuf.Get(), 0);

        // Mip 0 (relocated via CopyTiles)
        REQUIRE(sampled[0] == 20);
        REQUIRE(sampled[1] == 230);
        REQUIRE(sampled[2] == 40);
        REQUIRE(sampled[3] == 255);
        // Mip 7 (packed tail relocated via CopySubresourceRegion)
        REQUIRE(sampled[4] == 30);
        REQUIRE(sampled[5] == 210);
        REQUIRE(sampled[6] == 240);
        REQUIRE(sampled[7] == 255);

        srv.Reset();
        survivor.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 5; ++i) {
            manager.TickRenderThread(0.016);
        }
        manager.Shutdown();
    }

    // Part B: Zero-I/O load-captured DDS header fast path starts at alwaysResidentMip immediately.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 32;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.compatibilityProbeOnly = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, nullptr));
        manager.SetDeferAllGpuInits(false);

        const auto hdrBytes = stt::BuildDX10DDSHeader(kDim, kDim, kMips, DXGI_FORMAT_R8G8B8A8_UNORM);
        const auto parsedHdr = stt::ParseDDSHeader(hdrBytes);
        REQUIRE(parsedHdr.has_value());

        ComPtr<ID3D11Texture2D> loadCapturedTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D,
            device.Get(),
            &texDesc,
            subresources.data(),
            &loadCapturedTex,
            "textures\\architecture\\whiterun\\wrstone01.dds",
            &*parsedHdr));

        // 1024 -> Mip 0=1024, Mip 1=512, Mip 2=256 (alwaysResidentMip == 2): top mips skipped on load!
        REQUIRE(manager.GetTextureMappedTopMip(loadCapturedTex.Get()) == 2u);
        const auto st = manager.GetTelemetry();
        REQUIRE(st.totalLoadCaptured == 1);
        REQUIRE(st.verifiedDdsTextures == 1);
        REQUIRE(st.residentMipBytes < st.fullMipChainBytes / 4);

        loadCapturedTex.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 60; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            const auto cur = manager.GetTelemetry();
            if (cur.trackedTextures == 0 && cur.pool.pendingFreeTiles == 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part C: Regression coverage for H1 (no eviction while readInFlight), H3 (BindTexturePath mismatch rebinds),
    // M2 (failing ReadMips caps retries), and ApplyRuntimeConfig / SetStreamingEnabled on a FL 11_0 device (Tier 1).
    {
        ComPtr<ID3D11Device> dev110;
        ComPtr<ID3D11DeviceContext> ctx110;
        const D3D_FEATURE_LEVEL fl110[] = { D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL outFl = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fl110, 1,
                D3D11_SDK_VERSION, &dev110, &outFl, &ctx110)) && dev110 && ctx110) {
            struct FailingReadMipsReader final : public stt::IDDSFileReader
            {
                stt::DDSHeaderInfo validHdr{};
                std::atomic<int> readMipsCalls{ 0 };
                std::atomic<int> readHeaderCalls{ 0 };

                std::optional<stt::DDSHeaderInfo> ReadHeader(std::string_view, std::string*) override
                {
                    readHeaderCalls.fetch_add(1, std::memory_order_relaxed);
                    return validHdr;
                }
                bool ReadMips(std::string_view, const stt::DDSHeaderInfo&, std::uint32_t, std::uint32_t,
                    std::vector<stt::ReadMipPayload>&, std::string* err) override
                {
                    readMipsCalls.fetch_add(1, std::memory_order_relaxed);
                    if (err) *err = "simulated read failure";
                    return false;
                }
            };

            const auto hdrBytes = stt::BuildDX10DDSHeader(kDim, kDim, kMips, DXGI_FORMAT_R8G8B8A8_UNORM);
            const auto parsedHdr = stt::ParseDDSHeader(hdrBytes);
            REQUIRE(parsedHdr.has_value());

            auto reader = std::make_shared<FailingReadMipsReader>();
            reader->validHdr = *parsedHdr;

            stt::Config cfg{};
            cfg.poolBudgetMB = 32;
            cfg.chunkSizeMB = 16;
            cfg.minStreamDimension = 512;
            cfg.minResidentDimension = 256;
            cfg.enableCompaction = false;
            cfg.workerThreads = 1;

            stt::TiledTextureManager manager;
            REQUIRE(manager.Initialize(dev110.Get(), ctx110.Get(), cfg, reader));
            manager.SetDeferAllGpuInits(false);
            manager.SetAllowExistingTextureOps(true);

            // H3: Start with wrong load-captured path, then BindTexturePath with authoritative path -> must rebind & re-verify!
            ComPtr<ID3D11Texture2D> tex;
            REQUIRE(manager.TryCreateTiledTexture(
                &DirectCreateTexture2D, dev110.Get(), &texDesc, subresources.data(), &tex,
                "textures\\wrong_capture.dds", &*parsedHdr));
            REQUIRE(manager.GetTextureMappedTopMip(tex.Get()) == 2u);

            manager.BindTexturePath(tex.Get(), "textures\\authoritative_real.dds");
            // Wait for re-verification of the authoritative path.
            for (int i = 0; i < 20 && reader->readHeaderCalls.load() == 0; ++i) {
                manager.TickRenderThread(0.016);
                ctx110->Flush();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            REQUIRE(reader->readHeaderCalls.load() == 1);

            // ApplyRuntimeConfig live toggle + SetStreamingEnabled(false) -> demands promotion,
            // and M2 must cap failing ReadMips retries at <= 3 instead of looping every frame!
            cfg.enableCompaction = true;
            cfg.lodBias = -0.5f;
            manager.ApplyRuntimeConfig(cfg);
            manager.SetStreamingEnabled(false);

            for (int i = 0; i < 400; ++i) {
                manager.TickRenderThread(0.016);
                ctx110->Flush();
                if (i < 10) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
            }
            REQUIRE(reader->readMipsCalls.load() >= 1);
            REQUIRE(reader->readMipsCalls.load() <= 3);
            // After 3 ReadMips failures, ddsVerifyFailed must be true and ddsVerified must be cleared
            // so the texture can never be evicted further down to a permanently stranded coarse state.
            const auto failedDiag = manager.GetTextureDiagInfo(tex.Get());
            REQUIRE(failedDiag.has_value());
            REQUIRE(failedDiag->ddsVerifyFailed);
            REQUIRE_FALSE(failedDiag->ddsVerified);

            // Rebinding a coarse texture to an excluded path (e.g. sky/interface) must still verify
            // and reset pathGeneration/failure state rather than stranding it coarse forever.
            manager.SetStreamingEnabled(true);
            manager.BindTexturePath(tex.Get(), "textures\\sky\\skystars_excluded.dds");
            const auto reboundDiag = manager.GetTextureDiagInfo(tex.Get());
            REQUIRE(reboundDiag.has_value());
            REQUIRE(reboundDiag->excluded);
            REQUIRE_FALSE(reboundDiag->ddsVerified);
            REQUIRE_FALSE(reboundDiag->ddsVerifyFailed);

            // Verify SetIoPaused(true) halts worker execution until unpaused.
            const int prevHeaderCalls = reader->readHeaderCalls.load();
            manager.SetIoPaused(true);
            for (int i = 0; i < 10; ++i) {
                manager.TickRenderThread(0.016);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
            REQUIRE(reader->readHeaderCalls.load() == prevHeaderCalls);

            // Unpause I/O -> rebound excluded coarse texture must now re-verify!
            manager.SetIoPaused(false);
            for (int i = 0; i < 30 && reader->readHeaderCalls.load() == prevHeaderCalls; ++i) {
                manager.TickRenderThread(0.016);
                ctx110->Flush();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            REQUIRE(reader->readHeaderCalls.load() == prevHeaderCalls + 1);

            tex.Reset();
            ctx110->ClearState();
            ctx110->Flush();
            for (int i = 0; i < 60; ++i) {
                manager.TickRenderThread(0.016);
                ctx110->Flush();
                const auto cur = manager.GetTelemetry();
                if (cur.trackedTextures == 0 && cur.pool.pendingFreeTiles == 0) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            REQUIRE(manager.GetTelemetry().trackedTextures == 0);
            REQUIRE(manager.GetTelemetry().pool.liveTiles == 0);
            REQUIRE(manager.GetTelemetry().pool.pendingFreeTiles == 0);
            manager.Shutdown();
        }
    }
}

TEST_CASE("D3D11.2 TiledTextureManager VRAM-reserve hysteresis and 3D preview instant snap", "[d3d11][gpu]")
{
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL requested[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };

    if (FAILED(D3D11CreateDevice(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, requested, 2,
            D3D11_SDK_VERSION, &device, &fl, &context)) || !device || !context) {
        SKIP("No hardware D3D11 device available");
    }

    ComPtr<ID3D11Device2> dev2;
    D3D11_FEATURE_DATA_D3D11_OPTIONS1 opts1{};
    if (FAILED(device.As(&dev2)) ||
        FAILED(dev2->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS1, &opts1, sizeof(opts1))) ||
        opts1.TiledResourcesTier == D3D11_TILED_RESOURCES_NOT_SUPPORTED) {
        SKIP("Hardware adapter does not support D3D11.2 Tiled Resources");
    }

    constexpr std::uint32_t kDim = 1024;
    constexpr std::uint32_t kMips = 11;
    std::vector<std::vector<std::uint8_t>> mipBuffers(kMips);
    std::vector<D3D11_SUBRESOURCE_DATA> subresources(kMips);
    for (std::uint32_t m = 0; m < kMips; ++m) {
        const auto ml = stt::ComputeMipLayout(DXGI_FORMAT_R8G8B8A8_UNORM, kDim, kDim, m, 0);
        mipBuffers[m].resize(static_cast<std::size_t>(ml.byteSize), static_cast<std::uint8_t>(200 - m * 10));
        subresources[m].pSysMem = mipBuffers[m].data();
        subresources[m].SysMemPitch = ml.rowPitch;
        subresources[m].SysMemSlicePitch = ml.slicePitch;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = kDim;
    texDesc.Height = kDim;
    texDesc.MipLevels = kMips;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.Usage = D3D11_USAGE_IMMUTABLE;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    const auto hdrBytes = stt::BuildDX10DDSHeader(kDim, kDim, kMips, DXGI_FORMAT_R8G8B8A8_UNORM);
    const auto parsedHdr = stt::ParseDDSHeader(hdrBytes);
    REQUIRE(parsedHdr.has_value());

    struct MemDdsReader final : public stt::IDDSFileReader
    {
        stt::DDSHeaderInfo hdr{};
        const std::vector<std::vector<std::uint8_t>>* mips = nullptr;

        std::optional<stt::DDSHeaderInfo> ReadHeader(std::string_view, std::string*) override
        {
            return hdr;
        }
        bool ReadMips(
            std::string_view,
            const stt::DDSHeaderInfo&,
            std::uint32_t firstMip,
            std::uint32_t lastMip,
            std::vector<stt::ReadMipPayload>& outPayloads,
            std::string*) override
        {
            outPayloads.clear();
            for (std::uint32_t m = firstMip; m <= lastMip && m < mips->size(); ++m) {
                const auto ml = stt::ComputeMipLayout(DXGI_FORMAT_R8G8B8A8_UNORM, kDim, kDim, m, 0);
                stt::ReadMipPayload p{};
                p.mipIndex = m;
                p.rowPitch = ml.rowPitch;
                p.slicePitch = ml.slicePitch;
                p.bytes = (*mips)[m];
                outPayloads.push_back(std::move(p));
            }
            return !outPayloads.empty();
        }
    };

    auto reader = std::make_shared<MemDdsReader>();
    reader->hdr = *parsedHdr;
    reader->mips = &mipBuffers;

    // Part A: VRAM-reserve gate hysteresis (abundant -> tight -> hysteresis band -> abundant refill).
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.evictDelaySeconds = 0.25;
        cfg.fadeDurationMs = 0.0f;
        cfg.vramReserveMB = 1024;
        cfg.vramRefillGapMB = 1024;
        cfg.enableCompaction = false;
        cfg.workerThreads = 1;

        std::atomic<std::uint64_t> fakeFreeMB{ 4096 };
        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);
        manager.SetVramQueryCallback([&]() {
            stt::VramSnapshot s{};
            s.budgetBytes = 16384ull * 1024ull * 1024ull;
            s.freeBytes = fakeFreeMB.load() * 1024ull * 1024ull;
            s.usageBytes = s.budgetBytes - s.freeBytes;
            s.valid = true;
            return s;
        });

        // 1. Abundant VRAM (4096 MiB free >= 2048 MiB): reserve gate must be DISENGAGED.
        REQUIRE_FALSE(manager.IsVramReserveEngaged());
        ComPtr<ID3D11Texture2D> texIdle;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &texIdle,
            "textures\\architecture\\reserve_idle.dds", &*parsedHdr));
        // Load-time mip skipping stays off when VRAM is abundant and pool has headroom -> Mip 0!
        REQUIRE(manager.GetTextureMappedTopMip(texIdle.Get()) == 0u);

        // Unseen pass + elapsed time must NOT evict while VRAM-reserve is disengaged.
        manager.EndSceneScanPass();
        for (int i = 0; i < 6; ++i) {
            manager.TickRenderThread(0.2);
        }
        REQUIRE(manager.GetTextureMappedTopMip(texIdle.Get()) == 0u);

        // 2. Drop free VRAM below reserve (512 MiB < 1024 MiB) -> ENGAGED, evicts unseen texture!
        fakeFreeMB.store(512);
        for (int i = 0; i < 6; ++i) {
            manager.TickRenderThread(0.2);
        }
        REQUIRE(manager.IsVramReserveEngaged());
        manager.EndSceneScanPass();
        for (int i = 0; i < 6; ++i) {
            manager.TickRenderThread(0.2);
        }
        REQUIRE(manager.GetTextureMappedTopMip(texIdle.Get()) == 2u);

        // New load-captured texture created while ENGAGED starts coarse at alwaysResidentMip (2).
        ComPtr<ID3D11Texture2D> texTight;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &texTight,
            "textures\\architecture\\reserve_tight.dds", &*parsedHdr));
        REQUIRE(manager.GetTextureMappedTopMip(texTight.Get()) == 2u);

        // 3. Hysteresis band (1500 MiB is above 1024 reserve but below 2048 refill threshold) -> stays ENGAGED!
        fakeFreeMB.store(1500);
        for (int i = 0; i < 6; ++i) {
            manager.TickRenderThread(0.2);
        }
        REQUIRE(manager.IsVramReserveEngaged());

        // 4. Abundant VRAM again (2500 MiB >= 2048 MiB): stays ENGAGED during 10s hold cooldown (anti-oscillation!),
        //    then DISENGAGES once hold time elapses!
        fakeFreeMB.store(2500);
        for (int i = 0; i < 6; ++i) {
            manager.TickRenderThread(0.2);
        }
        REQUIRE(manager.IsVramReserveEngaged());
        for (int i = 0; i < 55; ++i) {
            manager.TickRenderThread(0.2);
        }
        REQUIRE_FALSE(manager.IsVramReserveEngaged());

        // Distant texture (128px demand) is NOT blindly promoted to Mip 0 (prevents 3840 MiB pool overflow),
        // while a moderately close texture (700px demand) gets the -0.5 LOD bias boost and promotes to Mip 0!
        manager.RecordDemand(texIdle.Get(), 128.0f, 1.0f, false);
        manager.EndSceneScanPass();
        for (int i = 0; i < 10; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE(manager.GetTextureMappedTopMip(texIdle.Get()) == 2u);

        manager.RecordDemand(texIdle.Get(), 700.0f, 10.0f, false);
        manager.EndSceneScanPass();
        for (int i = 0; i < 30 && manager.GetTextureMappedTopMip(texIdle.Get()) != 0u; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(manager.GetTextureMappedTopMip(texIdle.Get()) == 0u);

        texIdle.Reset();
        texTight.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part B: 3D preview forceInitialFullRes bypasses load-cap AND pinnedFullRes snaps MinLOD immediately.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.fadeDurationMs = 500.0f; // Long fade to prove pinned 3D preview snaps instantly
        cfg.vramReserveMB = 0;
        cfg.enableCompaction = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);

        // 1. Newly loaded 3D preview texture (forceInitialFullRes = true) starts at Mip 0 immediately.
        ComPtr<ID3D11Texture2D> previewLoaded;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &previewLoaded,
            "textures\\weapons\\ebonysword.dds", &*parsedHdr, /*forceInitialFullRes=*/true));
        REQUIRE(manager.GetTextureMappedTopMip(previewLoaded.Get()) == 0u);
        REQUIRE(manager.GetTextureCurrentMinLod(previewLoaded.Get()) == 0.0f);

        // 2. Previously coarse texture pinned by a 3D preview promotes and snaps MinLOD to 0.0 immediately!
        ComPtr<ID3D11Texture2D> previewPromoted;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &previewPromoted,
            "textures\\armor\\daedric_cuirass.dds", &*parsedHdr, /*forceInitialFullRes=*/false));
        REQUIRE(manager.GetTextureMappedTopMip(previewPromoted.Get()) == 2u);

        manager.RecordDemand(previewPromoted.Get(), 16384.0f, 1e7f, /*pinnedFullRes=*/true);
        manager.EndSceneScanPass();
        REQUIRE(manager.GetTelemetry().pinnedPreviewTextures == 1u);

        for (int i = 0; i < 30 && manager.GetTextureMappedTopMip(previewPromoted.Get()) != 0u; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(manager.GetTextureMappedTopMip(previewPromoted.Get()) == 0u);
        // Must have snapped straight to 0.0f on upload despite 500ms fadeDurationMs!
        REQUIRE(manager.GetTextureCurrentMinLod(previewPromoted.Get()) == 0.0f);

        previewLoaded.Reset();
        previewPromoted.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part C: LoadingMenu pinned-only promotion mode promotes MistMenu 3D loadscreen model textures
    // even while SetAllowExistingTextureOps(false) and SetIoPaused(true), without touching world textures.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.fadeDurationMs = 500.0f;
        cfg.vramReserveMB = 0;
        cfg.enableCompaction = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(false);
        manager.SetIoPaused(true);
        manager.SetAllowPinnedPromotionsOnly(true);

        ComPtr<ID3D11Texture2D> loadScreenTex;
        ComPtr<ID3D11Texture2D> worldTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &loadScreenTex,
            "textures\\actors\\dragon\\alduin.dds", &*parsedHdr, /*forceInitialFullRes=*/false));
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &worldTex,
            "textures\\architecture\\whiterun\\wrstone01.dds", &*parsedHdr, /*forceInitialFullRes=*/false));
        REQUIRE(manager.GetTextureMappedTopMip(loadScreenTex.Get()) == 2u);
        REQUIRE(manager.GetTextureMappedTopMip(worldTex.Get()) == 2u);

        // Non-pinned world demand must remain paused during LoadingMenu.
        manager.RecordDemand(worldTex.Get(), 4096.0f, 500.0f, /*pinnedFullRes=*/false);

        // Simulate ScanLoadScreenModel pinning loadScreenTex on each loading-screen frame.
        for (int i = 0; i < 40 && manager.GetTextureMappedTopMip(loadScreenTex.Get()) != 0u; ++i) {
            manager.RecordDemand(loadScreenTex.Get(), 16384.0f, 1e7f, /*pinnedFullRes=*/true);
            manager.TickRenderThread(0.016);
            context->Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(manager.GetTextureMappedTopMip(loadScreenTex.Get()) == 0u);
        REQUIRE(manager.GetTextureCurrentMinLod(loadScreenTex.Get()) == 0.0f);
        REQUIRE(manager.GetTextureMappedTopMip(worldTex.Get()) == 2u);

        loadScreenTex.Reset();
        worldTex.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part D: Regression coverage for P0/P1 review fixes:
    // 1. Truncated mip chain with no packed tail (2048x2048, 2 mips) keeps coarsest standard mip resident.
    // 2. Rejected FrameCommitLockFn cleanly aborts deferred creation with zero leaks.
    // 3. Pinned-only LoadingMenu snaps MinLOD to 0 even when mip 0 is already mapped mid-fade.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.fadeDurationMs = 500.0f;
        cfg.vramReserveMB = 0;
        cfg.enableCompaction = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, reader));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);

        // 1. Truncated 2-mip chain (1024x1024 + 512x512, both standard mips, NumPackedMips == 0).
        D3D11_TEXTURE2D_DESC truncDesc = texDesc;
        truncDesc.MipLevels = 2;
        const auto truncHdrBytes = stt::BuildDX10DDSHeader(kDim, kDim, 2, DXGI_FORMAT_R8G8B8A8_UNORM);
        const auto truncHdr = stt::ParseDDSHeader(truncHdrBytes);
        REQUIRE(truncHdr.has_value());

        ComPtr<ID3D11Texture2D> truncTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &truncDesc, subresources.data(), &truncTex,
            "textures\\architecture\\truncated_2mip.dds", &*truncHdr, /*forceInitialFullRes=*/false));
        // Must cap alwaysResidentMip at 1 (coarsest standard mip), NEVER 2 (out of bounds / 0 tiles mapped)!
        REQUIRE(manager.GetTextureMappedTopMip(truncTex.Get()) == 1u);
        REQUIRE(manager.GetTextureCurrentMinLod(truncTex.Get()) == 1.0f);
        REQUIRE(manager.GetTelemetry().residentMipBytes > 0u);

        // 2. Deferred creation with a rejecting FrameCommitLockFn must cleanly fail and leak 0 tracked entries.
        manager.SetDeferAllGpuInits(true);
        const std::uint32_t trackedBefore = manager.GetTelemetry().trackedTextures;
        auto rejectCommit = [](bool (*)(void*), void*) -> bool { return false; };
        ComPtr<ID3D11Texture2D> rejectedTex;
        REQUIRE_FALSE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &rejectedTex,
            "textures\\architecture\\rejected.dds", &*parsedHdr, /*forceInitialFullRes=*/false, rejectCommit));
        REQUIRE(rejectedTex == nullptr);
        REQUIRE(manager.GetTelemetry().trackedTextures == trackedBefore);

        // 3. Mid-fade texture with mip 0 already mapped snaps straight to MinLOD 0.0 in pinned-only LoadingMenu mode.
        manager.SetDeferAllGpuInits(false);
        ComPtr<ID3D11Texture2D> midFadeTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &midFadeTex,
            "textures\\actors\\dragon\\paarthurnax.dds", &*parsedHdr, /*forceInitialFullRes=*/true));
        REQUIRE(manager.GetTextureMappedTopMip(midFadeTex.Get()) == 0u);
        manager.TriggerFadeTestSweep();
        REQUIRE(manager.GetTextureCurrentMinLod(midFadeTex.Get()).value_or(0.0f) > 0.0f);

        manager.SetAllowExistingTextureOps(false);
        manager.SetIoPaused(true);
        manager.SetAllowPinnedPromotionsOnly(true);
        manager.RecordDemand(midFadeTex.Get(), 16384.0f, 1e7f, /*pinnedFullRes=*/true);
        manager.TickRenderThread(0.016);
        context->Flush();
        REQUIRE(manager.GetTextureCurrentMinLod(midFadeTex.Get()) == 0.0f);

        truncTex.Reset();
        midFadeTex.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part E: Barrier-controlled worker test proves stale-read cancellation skips disk ReadMips
    // for a queued request whose demand expired before a worker pops it, while 2 workers promote
    // two other textures concurrently and return completedReadQueueBytes to 0.
    {
        struct BarrierReader final : public stt::IDDSFileReader
        {
            stt::DDSHeaderInfo hdr{};
            std::vector<std::vector<std::uint8_t>> mips;
            std::mutex mtx;
            std::condition_variable cv;
            bool blockReads = true;
            int activeBlockedReads = 0;
            std::atomic<int> readMipsCalls{ 0 };
            std::atomic<int> stalePathReads{ 0 };

            std::optional<stt::DDSHeaderInfo> ReadHeader(std::string_view, std::string*) override
            {
                return hdr;
            }
            bool ReadMips(
                std::string_view path,
                const stt::DDSHeaderInfo& h,
                std::uint32_t firstMip,
                std::uint32_t lastMip,
                std::vector<stt::ReadMipPayload>& out,
                std::string*) override
            {
                if (path.find("stale_walked_past") != std::string_view::npos) {
                    stalePathReads.fetch_add(1, std::memory_order_relaxed);
                }
                {
                    std::unique_lock lk(mtx);
                    if (blockReads) {
                        ++activeBlockedReads;
                        cv.notify_all();
                        cv.wait(lk, [&] { return !blockReads; });
                    }
                }
                readMipsCalls.fetch_add(1, std::memory_order_relaxed);
                out.clear();
                for (std::uint32_t m = firstMip; m <= lastMip; ++m) {
                    stt::ReadMipPayload p{};
                    p.mipIndex = m;
                    p.rowPitch = h.mips[m].rowPitch;
                    p.slicePitch = h.mips[m].slicePitch;
                    p.bytes = mips[m];
                    out.push_back(std::move(p));
                }
                return true;
            }
        };

        auto barrierReader = std::make_shared<BarrierReader>();
        barrierReader->hdr = *parsedHdr;
        barrierReader->mips = mipBuffers;

        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.fadeDurationMs = 0.0f;
        cfg.vramReserveMB = 0;
        cfg.enableCompaction = false;
        cfg.workerThreads = 2;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, barrierReader));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);

        ComPtr<ID3D11Texture2D> texA, texB, staleTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &texA,
            "textures\\architecture\\worker_a.dds", &*parsedHdr, /*forceInitialFullRes=*/false));
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &texB,
            "textures\\architecture\\worker_b.dds", &*parsedHdr, /*forceInitialFullRes=*/false));
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &staleTex,
            "textures\\architecture\\stale_walked_past.dds", &*parsedHdr, /*forceInitialFullRes=*/false));

        // 1. Occupy BOTH worker threads with texA and texB (blocked at the barrier inside ReadMips).
        manager.RecordDemand(texA.Get(), 4096.0f, 500.0f);
        manager.RecordDemand(texB.Get(), 4096.0f, 500.0f);
        manager.TickRenderThread(0.016);
        {
            std::unique_lock lk(barrierReader->mtx);
            REQUIRE(barrierReader->cv.wait_for(lk, std::chrono::seconds(2), [&] {
                return barrierReader->activeBlockedReads == 2;
            }));
        }

        // 2. While both workers are occupied, queue staleTex onto m_readQueue, then expire its demand!
        manager.RecordDemand(staleTex.Get(), 4096.0f, 500.0f);
        manager.TickRenderThread(0.016); // Dispatches staleTex into m_readQueue!
        REQUIRE(manager.GetTelemetry().inFlightReads == 3u);

        // Run two scene passes where only texA and texB are seen -> staleTex's targetMip returns to 2!
        manager.EndSceneScanPass();
        manager.RecordDemand(texA.Get(), 4096.0f, 500.0f);
        manager.RecordDemand(texB.Get(), 4096.0f, 500.0f);
        manager.EndSceneScanPass();

        // 3. Release both workers; they finish texA & texB and MUST cancel staleTex BEFORE ReadMips!
        {
            std::scoped_lock lk(barrierReader->mtx);
            barrierReader->blockReads = false;
        }
        barrierReader->cv.notify_all();

        for (int i = 0; i < 60 &&
             (manager.GetTextureMappedTopMip(texA.Get()) != 0u ||
              manager.GetTextureMappedTopMip(texB.Get()) != 0u ||
              manager.GetTelemetry().inFlightReads != 0u); ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(manager.GetTextureMappedTopMip(texA.Get()) == 0u);
        REQUIRE(manager.GetTextureMappedTopMip(texB.Get()) == 0u);
        REQUIRE(manager.GetTextureMappedTopMip(staleTex.Get()) == 2u);
        REQUIRE(barrierReader->stalePathReads.load() == 0);
        REQUIRE(barrierReader->readMipsCalls.load() == 2);
        REQUIRE(manager.GetTelemetry().totalCancelledStaleReads >= 1u);
        REQUIRE(manager.GetTelemetry().completedReadQueueBytes == 0u);

        staleTex.Reset();
        texA.Reset();
        texB.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part F: Real-GPU concurrency test simulating Hitch Hunter's IdleGeometrySubmit Flush()
    // racing with background CreateTexture2D(D3D11_RESOURCE_MISC_TILED).
    // Verifies vtable slot 111 (ID3D11DeviceContext::Flush) serialization eliminates cross-thread
    // driver hangs while preserving deferred GPU tile initialization.
    {
        struct FlushLockState
        {
            std::recursive_timed_mutex mtx;
            ID3D11DeviceContext* targetCtx = nullptr;
            void (STDMETHODCALLTYPE* origFlush)(ID3D11DeviceContext*) = nullptr;
            std::atomic<std::uint64_t> serializedFlushes{ 0 };
        };
        static FlushLockState* g_testFlushState = nullptr;
        static thread_local bool t_testHoldsLock = false;

        auto hookedFlush = [](ID3D11DeviceContext* ctx) -> void {
            auto* st = g_testFlushState;
            if (!st || !st->origFlush) {
                return;
            }
            if (!t_testHoldsLock && ctx == st->targetCtx) {
                std::unique_lock<std::recursive_timed_mutex> lk(st->mtx, std::defer_lock);
                if (lk.try_lock_for(std::chrono::milliseconds(250))) {
                    t_testHoldsLock = true;
                    st->serializedFlushes.fetch_add(1, std::memory_order_relaxed);
                    st->origFlush(ctx);
                    t_testHoldsLock = false;
                    return;
                }
            }
            st->origFlush(ctx);
        };
        void (STDMETHODCALLTYPE* hookPtr)(ID3D11DeviceContext*) = hookedFlush;

        FlushLockState state{};
        state.targetCtx = context.Get();
        g_testFlushState = &state;

        auto** ctxVtable = *reinterpret_cast<void***>(context.Get());
        DWORD oldProt = 0;
        REQUIRE(::VirtualProtect(&ctxVtable[111], sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt) != 0);
        state.origFlush = reinterpret_cast<void (STDMETHODCALLTYPE*)(ID3D11DeviceContext*)>(ctxVtable[111]);
        ::InterlockedExchangePointer(&ctxVtable[111], reinterpret_cast<void*>(hookPtr));
        ::VirtualProtect(&ctxVtable[111], sizeof(void*), oldProt, &oldProt);

        struct VtableRestoreGuard
        {
            void** slot;
            void* orig;
            ~VtableRestoreGuard()
            {
                DWORD p = 0;
                if (::VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &p)) {
                    ::InterlockedExchangePointer(slot, orig);
                    ::VirtualProtect(slot, sizeof(void*), p, &p);
                }
                g_testFlushState = nullptr;
            }
        } restoreGuard{ &ctxVtable[111], reinterpret_cast<void*>(state.origFlush) };

        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.enableCompaction = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, nullptr));
        manager.SetDeferAllGpuInits(true);
        manager.SetAllowExistingTextureOps(false);

        auto lockedCreate = [](ID3D11Device* dev, const D3D11_TEXTURE2D_DESC* d,
                               const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) -> HRESULT {
            std::unique_lock<std::recursive_timed_mutex> lk(g_testFlushState->mtx, std::defer_lock);
            if (!lk.try_lock_for(std::chrono::milliseconds(200))) {
                return E_PENDING;
            }
            return dev->CreateTexture2D(d, init, out);
        };
        auto lockedCommit = [](bool (*fn)(void*), void* ctx) -> bool {
            std::unique_lock<std::recursive_timed_mutex> lk(g_testFlushState->mtx, std::defer_lock);
            if (!lk.try_lock_for(std::chrono::milliseconds(200))) {
                return false;
            }
            return fn(ctx);
        };

        std::atomic<bool> loaderDone{ false };
        std::vector<ComPtr<ID3D11Texture2D>> createdTextures;
        constexpr int kTextureCreates = 64;
        createdTextures.reserve(kTextureCreates);

        // Loader thread creates tiled textures concurrently while render thread hammers Flush() + TickRenderThread.
        std::thread loader([&] {
            for (int i = 0; i < kTextureCreates; ++i) {
                ComPtr<ID3D11Texture2D> tex;
                const std::string path = std::format("textures\\clutter\\flush_race_{}.dds", i);
                if (manager.TryCreateTiledTexture(
                        lockedCreate, device.Get(), &texDesc, subresources.data(), &tex,
                        path, &*parsedHdr, /*forceInitialFullRes=*/false, lockedCommit)) {
                    createdTextures.push_back(std::move(tex));
                }
            }
            loaderDone.store(true, std::memory_order_release);
        });

        while (!loaderDone.load(std::memory_order_acquire)) {
            // Simulate out-of-frame Hitch Hunter IdleGeometrySubmit Flush() call!
            context->Flush();
            {
                std::scoped_lock lk(state.mtx);
                t_testHoldsLock = true;
                manager.TickRenderThread(0.016);
                t_testHoldsLock = false;
            }
        }
        loader.join();

        // Drain any remaining deferred inits.
        for (int i = 0; i < 8; ++i) {
            std::scoped_lock lk(state.mtx);
            t_testHoldsLock = true;
            manager.TickRenderThread(0.016);
            t_testHoldsLock = false;
            context->Flush();
        }

        REQUIRE(createdTextures.size() == kTextureCreates);
        REQUIRE(state.serializedFlushes.load() > 0u);
        REQUIRE(manager.GetTelemetry().pendingInitCount == 0u);
        REQUIRE(manager.GetTelemetry().trackedTextures == kTextureCreates);

        createdTextures.clear();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part G: Batched scene-scanner handoff (SubmitDemandBatch) binds late paths, rebinds
    // mismatched load-captured paths once per texture lifetime, and propagates demand + pins.
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 64;
        cfg.chunkSizeMB = 16;
        cfg.minStreamDimension = 512;
        cfg.minResidentDimension = 256;
        cfg.enableCompaction = false;
        cfg.workerThreads = 1;

        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, nullptr));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);

        // Texture 1: missed load-capture (empty path initially).
        ComPtr<ID3D11Texture2D> lateTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &lateTex));
        // Texture 2: load-captured with wrong path (fingerprint collision) -> must rebind on first batch.
        ComPtr<ID3D11Texture2D> mismatchTex;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &texDesc, subresources.data(), &mismatchTex,
            "textures\\wrong_collision.dds", &*parsedHdr));

        int untrackedDummy = 0;
        stt::FlatDemandBatch batch;
        batch.Add(&untrackedDummy, "textures\\ignored.dds", 4096.0f, 100.0f, false);
        batch.Add(lateTex.Get(), "DATA\\Textures/Architecture/LateWall.DDS", 2048.0f, 500.0f, false);
        batch.Add(mismatchTex.Get(), "Textures\\Architecture\\TrueWall.dds", 4096.0f, 900.0f, true);

        manager.SubmitDemandBatch(batch.Items());

        const auto lateDiag = manager.GetTextureDiagInfo(lateTex.Get());
        REQUIRE(lateDiag.has_value());
        REQUIRE(lateDiag->ddsPath == "textures\\architecture\\latewall.dds");
        REQUIRE(lateDiag->seenThisPass);
        REQUIRE(lateDiag->passMaxRequiredPx == 2048.0f);

        const auto misDiag = manager.GetTextureDiagInfo(mismatchTex.Get());
        REQUIRE(misDiag.has_value());
        REQUIRE(misDiag->ddsPath == "textures\\architecture\\truewall.dds");
        REQUIRE_FALSE(misDiag->ddsVerified); // Rebind forced re-verification
        REQUIRE(misDiag->targetMip == 0u);   // Pinned full-res lowered targetMip immediately

        // Subsequent batch passes keep the bound path intact without re-normalizing.
        stt::ScanPassSummary summary{};
        manager.EndSceneScanPass(&summary, 0.25);
        REQUIRE(summary.seenTextures == 2u);

        lateTex.Reset();
        mismatchTex.Reset();
        context->ClearState();
        context->Flush();
        for (int i = 0; i < 40; ++i) {
            manager.TickRenderThread(0.016);
            context->Flush();
            if (manager.GetTelemetry().trackedTextures == 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        manager.Shutdown();
    }

    // Part H: Complex Grass compatibility (tested on BOTH Tier 2 and Tier 1 FL 11_0).
    // Verifies that TryCreateTiledTexture declines Complex Grass textures (both 2:1 tall atlases and
    // \grass\ / TESGrass folder paths) so they stay non-tiled (MinLOD = 0) and CS RunGrass.hlsl's
    // `Tex.Load(int3(0, height - 1, 0))` returns exact Mip-0 normal-map data (whereas SetResourceMinLOD > 0
    // on a tiled resource causes D3D11 hardware to zero out .Load(..., 0)).
    {
        constexpr const char* kComplexGrassCS = R"(
Texture2D<float4> gTex : register(t0);
SamplerState gSamp : register(s0);
RWStructuredBuffer<uint4> gOut : register(u0);

[numthreads(1, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    uint w = 0, h = 0;
    gTex.GetDimensions(w, h);
    float4 cornerMip0 = gTex.Load(int3(0, int(h) - 1, 0));
    float4 topSample  = gTex.SampleLevel(gSamp, float2(0.5, 0.25), 0.0);
    gOut[0] = uint4(round(cornerMip0 * 255.0));
    gOut[1] = uint4(round(topSample * 255.0));
}
)";

        ComPtr<ID3DBlob> grassCsBlob, grassErrBlob;
        REQUIRE(SUCCEEDED(D3DCompile(
            kComplexGrassCS,
            std::strlen(kComplexGrassCS),
            nullptr,
            nullptr,
            nullptr,
            "main",
            "cs_5_0",
            0,
            0,
            &grassCsBlob,
            &grassErrBlob)));

        constexpr std::uint32_t kGrassW = 512;
        constexpr std::uint32_t kGrassH = 1024;
        constexpr std::uint32_t kGrassMips = 11;

        std::vector<std::vector<std::uint8_t>> gMipBytes(kGrassMips);
        std::vector<D3D11_SUBRESOURCE_DATA> gSubs(kGrassMips);
        for (std::uint32_t m = 0; m < kGrassMips; ++m) {
            const auto ml = stt::ComputeMipLayout(DXGI_FORMAT_R8G8B8A8_UNORM, kGrassW, kGrassH, m, 0);
            gMipBytes[m].resize(static_cast<std::size_t>(ml.byteSize));
            if (m == 0) {
                const std::size_t halfBytes = static_cast<std::size_t>(ml.rowPitch) * (ml.height / 2u);
                for (std::size_t i = 0; i + 3 < halfBytes; i += 4) {
                    gMipBytes[m][i + 0] = 20;
                    gMipBytes[m][i + 1] = 220;
                    gMipBytes[m][i + 2] = 40;
                    gMipBytes[m][i + 3] = 255;
                }
                for (std::size_t i = halfBytes; i + 3 < gMipBytes[m].size(); i += 4) {
                    gMipBytes[m][i + 0] = 128;
                    gMipBytes[m][i + 1] = 128;
                    gMipBytes[m][i + 2] = 255;
                    gMipBytes[m][i + 3] = 255;
                }
            } else {
                FillSolidRGBA(gMipBytes[m], 30, 60, 210, 255);
            }
            gSubs[m].pSysMem = gMipBytes[m].data();
            gSubs[m].SysMemPitch = ml.rowPitch;
            gSubs[m].SysMemSlicePitch = ml.slicePitch;
        }

        const auto gHdrBytes = stt::BuildDX10DDSHeader(kGrassW, kGrassH, kGrassMips, DXGI_FORMAT_R8G8B8A8_UNORM);
        const auto gParsedHdr = stt::ParseDDSHeader(gHdrBytes);
        REQUIRE(gParsedHdr.has_value());

        auto runComplexGrassCheck = [&](ID3D11Device* testDev, ID3D11DeviceContext* testCtx) {
            ComPtr<ID3D11ComputeShader> gCs;
            REQUIRE(SUCCEEDED(testDev->CreateComputeShader(
                grassCsBlob->GetBufferPointer(), grassCsBlob->GetBufferSize(), nullptr, &gCs)));

            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            ComPtr<ID3D11SamplerState> gSamp;
            REQUIRE(SUCCEEDED(testDev->CreateSamplerState(&sd, &gSamp)));

            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = sizeof(std::uint32_t) * 8;
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
            bd.StructureByteStride = sizeof(std::uint32_t) * 4;
            ComPtr<ID3D11Buffer> gGpuBuf;
            REQUIRE(SUCCEEDED(testDev->CreateBuffer(&bd, nullptr, &gGpuBuf)));

            D3D11_BUFFER_DESC stgDesc{};
            stgDesc.ByteWidth = bd.ByteWidth;
            stgDesc.Usage = D3D11_USAGE_STAGING;
            stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Buffer> gStgBuf;
            REQUIRE(SUCCEEDED(testDev->CreateBuffer(&stgDesc, nullptr, &gStgBuf)));

            D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
            uavd.Format = DXGI_FORMAT_UNKNOWN;
            uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            uavd.Buffer.NumElements = 2;
            ComPtr<ID3D11UnorderedAccessView> gUav;
            REQUIRE(SUCCEEDED(testDev->CreateUnorderedAccessView(gGpuBuf.Get(), &uavd, &gUav)));

            auto dispatchAndRead = [&](ID3D11ShaderResourceView* gSrv) -> std::array<std::uint32_t, 8> {
                ID3D11SamplerState* sArr[] = { gSamp.Get() };
                ID3D11ShaderResourceView* srvArr[] = { gSrv };
                ID3D11UnorderedAccessView* uavArr[] = { gUav.Get() };
                testCtx->CSSetShader(gCs.Get(), nullptr, 0);
                testCtx->CSSetSamplers(0, 1, sArr);
                testCtx->CSSetShaderResources(0, 1, srvArr);
                testCtx->CSSetUnorderedAccessViews(0, 1, uavArr, nullptr);
                testCtx->Dispatch(1, 1, 1);

                ID3D11ShaderResourceView* nullSrv = nullptr;
                ID3D11UnorderedAccessView* nullUav = nullptr;
                testCtx->CSSetShaderResources(0, 1, &nullSrv);
                testCtx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

                testCtx->CopyResource(gStgBuf.Get(), gGpuBuf.Get());
                D3D11_MAPPED_SUBRESOURCE mapped{};
                REQUIRE(SUCCEEDED(testCtx->Map(gStgBuf.Get(), 0, D3D11_MAP_READ, 0, &mapped)));
                std::array<std::uint32_t, 8> out{};
                std::memcpy(out.data(), mapped.pData, sizeof(out));
                testCtx->Unmap(gStgBuf.Get(), 0);
                return out;
            };

            stt::Config cfg{};
            cfg.poolBudgetMB = 32;
            cfg.chunkSizeMB = 16;
            cfg.minStreamDimension = 512;
            cfg.minResidentDimension = 256;
            cfg.enableCompaction = false;
            cfg.workerThreads = 1;

            stt::TiledTextureManager manager;
            REQUIRE(manager.Initialize(testDev, testCtx, cfg, nullptr));
            manager.SetDeferAllGpuInits(false);
            manager.SetAllowExistingTextureOps(true);

            D3D11_TEXTURE2D_DESC gDesc{};
            gDesc.Width = kGrassW;
            gDesc.Height = kGrassH;
            gDesc.MipLevels = kGrassMips;
            gDesc.ArraySize = 1;
            gDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            gDesc.SampleDesc.Count = 1;
            gDesc.Usage = D3D11_USAGE_IMMUTABLE;
            gDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

            // 1. 2:1 tall Complex Grass atlas in custom folder is declined by TryCreateTiledTexture
            //    so Skyrim creates a standard non-tiled texture (MinLOD = 0) and .Load(..., 0) succeeds.
            ComPtr<ID3D11Texture2D> declinedTex;
            REQUIRE_FALSE(manager.TryCreateTiledTexture(
                &DirectCreateTexture2D, testDev, &gDesc, gSubs.data(), &declinedTex,
                "textures\\folkvangr\\fg_clover.dds", &*gParsedHdr));
            REQUIRE(declinedTex == nullptr);

            // 2. Square texture under \grass\ is also declined.
            REQUIRE_FALSE(manager.TryCreateTiledTexture(
                &DirectCreateTexture2D, testDev, &texDesc, subresources.data(), &declinedTex,
                "textures\\landscape\\grass\\v_clover.dds", &*parsedHdr));
            REQUIRE(declinedTex == nullptr);

            // 3. Fallback non-tiled creation preserves exact Mip-0 corner .Load(int3(0, h - 1, 0)) & diffuse.
            ComPtr<ID3D11Texture2D> grassTex;
            REQUIRE(SUCCEEDED(testDev->CreateTexture2D(&gDesc, gSubs.data(), &grassTex)));
            ComPtr<ID3D11ShaderResourceView> gSrv;
            REQUIRE(SUCCEEDED(testDev->CreateShaderResourceView(grassTex.Get(), nullptr, &gSrv)));

            const auto gpuRead = dispatchAndRead(gSrv.Get());
            REQUIRE(gpuRead[0] == 128);
            REQUIRE(gpuRead[1] == 128);
            REQUIRE(gpuRead[2] == 255);
            REQUIRE(gpuRead[3] == 255);
            REQUIRE(gpuRead[4] == 20);
            REQUIRE(gpuRead[5] == 220);
            REQUIRE(gpuRead[6] == 40);

            gSrv.Reset();
            grassTex.Reset();
            testCtx->ClearState();
            testCtx->Flush();
            manager.Shutdown();
        };

        // Test on Tier 2 device (FL 11_1)
        runComplexGrassCheck(device.Get(), context.Get());

        // Also test on Tier 1 device (FL 11_0, Skyrim SE's exact feature level!)
        ComPtr<ID3D11Device> dev110;
        ComPtr<ID3D11DeviceContext> ctx110;
        const D3D_FEATURE_LEVEL fl110[] = { D3D_FEATURE_LEVEL_11_0 };
        D3D_FEATURE_LEVEL outFl = D3D_FEATURE_LEVEL_11_0;
        if (SUCCEEDED(D3D11CreateDevice(
                nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fl110, 1,
                D3D11_SDK_VERSION, &dev110, &outFl, &ctx110)) && dev110 && ctx110) {
            runComplexGrassCheck(dev110.Get(), ctx110.Get());
        }
    }

    // -----------------------------------------------------------------------
    // Part I: Regression checks for 0.1.9 hardening
    //   1. TriggerFadeTestSweep never clamps MinLOD below mappedTopMip after live
    //      MinResidentDimension increase (would otherwise expose unmapped mips).
    //   2. On a saturated pool, a lower-priority promotion never evicts a still-demanded
    //      higher-priority texture and backs off instead of re-reading every frame.
    // -----------------------------------------------------------------------
    {
        stt::Config cfg{};
        cfg.poolBudgetMB = 16; // Tight 16 MiB pool (256 tiles)
        cfg.chunkSizeMB = 16;
        cfg.minResidentDimension = 256;
        cfg.fadeDurationMs = 200.0f;
        cfg.evictDelaySeconds = 10.0f;
        cfg.workerThreads = 1;
        cfg.enableCompaction = false;

        // 2048x2048 R8G8B8A8_UNORM: Mip 0 alone is 16 MiB (256 tiles), Mip 1 is 4 MiB (64 tiles),
        // Mip 2 is 1 MiB (16 tiles), Mip 3 (256x256) is 4 tiles.
        constexpr UINT kBigW = 2048;
        constexpr UINT kBigH = 2048;
        constexpr UINT kBigMips = 12;
        const auto bigHdrBytes = stt::BuildDX10DDSHeader(kBigW, kBigH, kBigMips, DXGI_FORMAT_R8G8B8A8_UNORM);
        const auto bigParsed = stt::ParseDDSHeader(bigHdrBytes);
        REQUIRE(bigParsed.has_value());

        std::vector<std::vector<std::uint8_t>> bigMipBufs(kBigMips);
        std::vector<D3D11_SUBRESOURCE_DATA> bigSubs(kBigMips);
        for (UINT m = 0; m < kBigMips; ++m) {
            const auto& ml = bigParsed->mips[m];
            bigMipBufs[m].assign(static_cast<std::size_t>(ml.byteSize), static_cast<std::uint8_t>(0x30 + m));
            bigSubs[m].pSysMem = bigMipBufs[m].data();
            bigSubs[m].SysMemPitch = ml.rowPitch;
            bigSubs[m].SysMemSlicePitch = ml.slicePitch;
        }

        class CountingMemoryReader final : public stt::IDDSFileReader
        {
        public:
            CountingMemoryReader(stt::DDSHeaderInfo hdr, std::vector<std::vector<std::uint8_t>> mips)
                : m_hdr(std::move(hdr)), m_mips(std::move(mips))
            {}
            std::optional<stt::DDSHeaderInfo> ReadHeader(std::string_view, std::string*) override
            {
                return m_hdr;
            }
            bool ReadMips(
                std::string_view path,
                const stt::DDSHeaderInfo& hdr,
                std::uint32_t firstMip,
                std::uint32_t lastMip,
                std::vector<stt::ReadMipPayload>& outPayloads,
                std::string*) override
            {
                if (path.find("lowprio") != std::string_view::npos) {
                    lowPrioReads.fetch_add(1, std::memory_order_relaxed);
                }
                outPayloads.clear();
                for (std::uint32_t m = firstMip; m <= lastMip && m < m_mips.size(); ++m) {
                    stt::ReadMipPayload p{};
                    p.mipIndex = m;
                    p.rowPitch = hdr.mips[m].rowPitch;
                    p.slicePitch = hdr.mips[m].slicePitch;
                    p.bytes = m_mips[m];
                    outPayloads.push_back(std::move(p));
                }
                return true;
            }
            std::atomic<std::uint32_t> lowPrioReads{ 0 };
        private:
            stt::DDSHeaderInfo m_hdr;
            std::vector<std::vector<std::uint8_t>> m_mips;
        };

        auto countingReader = std::make_shared<CountingMemoryReader>(*bigParsed, bigMipBufs);
        stt::TiledTextureManager manager;
        REQUIRE(manager.Initialize(device.Get(), context.Get(), cfg, countingReader));
        manager.SetDeferAllGpuInits(false);
        manager.SetAllowExistingTextureOps(true);
        manager.SetIoPaused(false);

        D3D11_TEXTURE2D_DESC bigDesc{};
        bigDesc.Width = kBigW;
        bigDesc.Height = kBigH;
        bigDesc.MipLevels = kBigMips;
        bigDesc.ArraySize = 1;
        bigDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        bigDesc.SampleDesc.Count = 1;
        bigDesc.Usage = D3D11_USAGE_IMMUTABLE;
        bigDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        // 1. Fade-test sweep clamp check: start texA load-capped at 256px (mip 3),
        //    raise MinResidentDimension to 1024px (alwaysResidentMip = 1) live, then trigger Fade Test.
        ComPtr<ID3D11Texture2D> texA;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &bigDesc, bigSubs.data(), &texA,
            "textures\\architecture\\highprio.dds", &*bigParsed));
        const auto mappedBefore = manager.GetTextureMappedTopMip(texA.Get());
        REQUIRE(mappedBefore.has_value());
        REQUIRE(*mappedBefore == 3u);

        stt::Config raisedCfg = cfg;
        raisedCfg.minResidentDimension = 1024;
        manager.ApplyRuntimeConfig(raisedCfg);
        manager.TriggerFadeTestSweep();
        const auto lodAfterFadeTest = manager.GetTextureCurrentMinLod(texA.Get());
        REQUIRE(lodAfterFadeTest.has_value());
        REQUIRE(*lodAfterFadeTest >= static_cast<float>(*mappedBefore)); // Never expose unmapped mips 1..2!

        // Restore MinResidentDimension = 256 for tight-pool priority test.
        manager.ApplyRuntimeConfig(cfg);

        // 2. Priority victim filter + saturated-pool backoff:
        //    Create texB (low priority), promote texA (high priority) to Mip 1 (uses ~64+16+4+tail = ~86 tiles),
        //    then create 2 more high-priority textures promoted to Mip 1 to saturate the 256-tile pool,
        //    and verify texB (lower priority) neither evicts texA nor spams ReadMips every frame.
        ComPtr<ID3D11Texture2D> texA2;
        ComPtr<ID3D11Texture2D> texA3;
        ComPtr<ID3D11Texture2D> texB;
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &bigDesc, bigSubs.data(), &texA2,
            "textures\\architecture\\highprio2.dds", &*bigParsed));
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &bigDesc, bigSubs.data(), &texA3,
            "textures\\architecture\\highprio3.dds", &*bigParsed));
        REQUIRE(manager.TryCreateTiledTexture(
            &DirectCreateTexture2D, device.Get(), &bigDesc, bigSubs.data(), &texB,
            "textures\\architecture\\lowprio.dds", &*bigParsed));

        // Drive high-priority demand: texA & texA2 to Mip 1 (2 * 85 = 170 tiles) and texA3 to Mip 2 (21 tiles).
        // Together with texB's 5-tile floor = 196 tiles used out of 256, leaving 60 free tiles.
        for (int frame = 0; frame < 60; ++frame) {
            manager.RecordDemand(texA.Get(), 1100.0f, 5000.0f);
            manager.RecordDemand(texA2.Get(), 1100.0f, 5000.0f);
            manager.RecordDemand(texA3.Get(), 550.0f, 5000.0f);
            manager.EndSceneScanPass();
            manager.TickRenderThread(1.0 / 60.0);
            if (*manager.GetTextureMappedTopMip(texA.Get()) <= 1u &&
                *manager.GetTextureMappedTopMip(texA2.Get()) <= 1u &&
                *manager.GetTextureMappedTopMip(texA3.Get()) <= 2u) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(*manager.GetTextureMappedTopMip(texA.Get()) <= 1u);
        REQUIRE(*manager.GetTextureMappedTopMip(texA2.Get()) <= 1u);
        REQUIRE(*manager.GetTextureMappedTopMip(texA3.Get()) <= 2u);

        // Now texB asks for Mip 1 (Mip 2 = 16 tiles fits -> 44 tiles left; Mip 1 = 64 tiles cannot fit!)
        // with LOWER priority (500 vs 5000) on the saturated 256-tile pool.
        // Run 25 frames: texA/A2/A3 must NOT be evicted, and texB must back off (<= 2 reads, not 25!).
        for (int frame = 0; frame < 25; ++frame) {
            manager.RecordDemand(texA.Get(), 1100.0f, 5000.0f);
            manager.RecordDemand(texA2.Get(), 1100.0f, 5000.0f);
            manager.RecordDemand(texA3.Get(), 550.0f, 5000.0f);
            manager.RecordDemand(texB.Get(), 1100.0f, 500.0f);
            manager.EndSceneScanPass();
            manager.TickRenderThread(1.0 / 60.0);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        REQUIRE(*manager.GetTextureMappedTopMip(texA.Get()) <= 1u);
        REQUIRE(*manager.GetTextureMappedTopMip(texA2.Get()) <= 1u);
        REQUIRE(*manager.GetTextureMappedTopMip(texA3.Get()) <= 2u);
        REQUIRE(*manager.GetTextureMappedTopMip(texB.Get()) == 2u);
        REQUIRE(countingReader->lowPrioReads.load(std::memory_order_relaxed) <= 2u);

        texB.Reset();
        texA3.Reset();
        texA2.Reset();
        texA.Reset();
        manager.Shutdown();
    }
}
