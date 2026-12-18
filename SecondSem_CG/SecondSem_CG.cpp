// DirectX 12: окно, FPS-камера, сцена Sponza (OBJ/MTL).

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>

#include <wrl/client.h>

#include "AtmosphereSystem.h"
#include "ObjLoader.h"
#include "FrustumDebugRenderer.h"
#include "MeshPipelineSystem.h"
#include "ParticleSystem.h"
#include "PostProcessSystem.h"
#include "RayTracingSystem.h"
#include "RenderingSystem.h"
#include "ShadowSystem.h"
#include "TerrainSystem.h"
#include "TemporalAA.h"
#include "TextureUtil.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "ole32.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
constexpr UINT kFrameCount = 2;
constexpr UINT kSceneFrameCbSlots = ShadowSystem::kCascadeCount + 1;
constexpr UINT kGeometryFrameCbSlot = ShadowSystem::kCascadeCount;
constexpr UINT kClientW = 1280;
constexpr UINT kClientH = 720;
constexpr UINT kSrvHeapCount = 512;
constexpr UINT kDeferredSrvBase = 400;
constexpr UINT kShadowSrvBase = 403;
constexpr UINT kParticleSrvBase = 420;
constexpr UINT kPostProcessSrvBase = 408;
constexpr UINT kIblSrvBase = 410;
constexpr UINT kRayTracingOutputSrv = 411;
// ParticleSystem owns 420..435 (four directions * four descriptors).
// Keep the temporal textures in a disjoint descriptor range.
constexpr UINT kTaaCurrentSrv = 440;
constexpr UINT kTaaHistorySrv0 = 441;
constexpr UINT kTaaHistorySrv1 = 442;
constexpr UINT kMotionSrv = 443;
constexpr UINT kDepthSrv = 444;
constexpr UINT kAtmosphereSceneSrv = 445;
constexpr UINT kRayTracingTlasSrv = 446;
constexpr UINT kRayTracingOutputUav = 447;
constexpr UINT kMeshPipelineSrvBase = 448;
// Chromatic aberration was the only post effect. Render lighting straight to
// the swap-chain target to keep terrain silhouettes and colour bands crisp.
constexpr bool kPostProcessEnabled = false;
constexpr UINT kCerberusMaterialSrvBase = 380;
constexpr UINT kWoodMaterialSrvBase = 384;
constexpr UINT kCbAlign = 512;
constexpr UINT kCubeCount = 1000;

struct alignas(256) FrameCB
{
    XMFLOAT4X4 World;
    XMFLOAT4X4 ViewProj;
    XMFLOAT4X4 PrevWorld;
    XMFLOAT4X4 ViewProjNoJitter;
    XMFLOAT4X4 PrevViewProjNoJitter;
    XMFLOAT4 TimeCamPos;
    XMFLOAT4 UvAnimAndPad;
    XMFLOAT4 PrevTimeAndPad;
    float _PadRest[36];
};

static_assert(sizeof(FrameCB) == 512);

struct alignas(256) MatCBGPU
{
    XMFLOAT4 Kd;
    XMFLOAT2 UvScale;
    XMFLOAT2 UvOffset;
    XMFLOAT3 Ks;
    float Ns;
    UINT UseUvAnim;
    UINT HasMetallicTex;
    UINT UseSwayAnim;
    float Metallic;
    float Roughness;
    UINT HasNormalTex;
    float _PadMaterial[2];
    float _PadMat[44];
};

static_assert(sizeof(MatCBGPU) == 256);

HWND g_hwnd = nullptr;
UINT g_width = kClientW;
UINT g_height = kClientH;
bool g_running = true;

ComPtr<ID3D12Device5> g_device;
ComPtr<ID3D12CommandQueue> g_queue;
ComPtr<IDXGIFactory6> g_factory;
ComPtr<IDXGISwapChain3> g_swapChain;

ComPtr<ID3D12DescriptorHeap> g_rtvHeap;
UINT g_rtvDescriptorSize = 0;
ComPtr<ID3D12Resource> g_renderTargets[kFrameCount];

ComPtr<ID3D12DescriptorHeap> g_dsvHeap;
ComPtr<ID3D12Resource> g_depthStencil;

ComPtr<ID3D12CommandAllocator> g_cmdAlloc[kFrameCount];
ComPtr<ID3D12GraphicsCommandList4> g_cmdList;
ComPtr<ID3D12GraphicsCommandList6> g_meshCmdList;

ComPtr<ID3D12Fence> g_fence;
UINT64 g_fenceValue = 0;
HANDLE g_fenceEvent = nullptr;
UINT64 g_frameFenceValues[kFrameCount]{};
bool g_swapSeenPresent[kFrameCount]{};

ComPtr<ID3D12RootSignature> g_rootSignature;
ComPtr<ID3D12PipelineState> g_pipelineGeo;

RenderingSystem g_renderSys;
ShadowSystem g_shadowSys;
ParticleSystem g_particleSys;
PostProcessSystem g_postProcessSys;
TerrainSystem g_terrainSys;
TemporalAA g_temporalAA;
FrustumDebugRenderer g_frustumDebug;
AtmosphereSystem g_atmosphere;
RayTracingSystem g_rayTracing;
MeshPipelineSystem g_meshPipeline;
MeshPipelineSystem g_meshPipelineLod1;
MeshPipelineSystem g_meshPipelineLod2;
UINT g_activeMeshPipelineLod = 0;
D3D12_RAYTRACING_TIER g_rayTracingTier = D3D12_RAYTRACING_TIER_NOT_SUPPORTED;
D3D12_MESH_SHADER_TIER g_meshShaderTier = D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
bool g_colorMeshlets = false;
bool g_singleMeshlet = false;
UINT g_selectedMeshlet = 0;
RayTracedShadowMode g_rayTracedShadowMode = RayTracedShadowMode::Soft;
bool g_rayTracedVisibilityDebug = false;
float g_rtSourceAngularRadius = XMConvertToRadians(1.0f);
UINT g_rtSamplesPerPixel = 4;

ComPtr<ID3D12DescriptorHeap> g_srvHeap;
UINT g_srvDescriptorSize = 0;

bool g_sceneReady = false;
Obj::LoadedMesh g_mesh{};
ComPtr<ID3D12Resource> g_meshVB;
ComPtr<ID3D12Resource> g_meshIB;
D3D12_VERTEX_BUFFER_VIEW g_meshVbv{};
D3D12_INDEX_BUFFER_VIEW g_meshIbv{};

std::vector<uint32_t> g_matSrvPairBase;
std::vector<ComPtr<ID3D12Resource>> g_gpuTextures;
ComPtr<ID3D12Resource> g_whiteTexture;
ComPtr<ID3D12Resource> g_blackTexture;
ComPtr<ID3D12Resource> g_flatNormalTexture;
ComPtr<ID3D12Resource> g_environmentTexture;
ComPtr<ID3D12Resource> g_matCBUpload;
UINT8* g_matCBMapped = nullptr;
UINT g_matCount = 0;

Obj::LoadedMesh g_cerberusMesh{};
ComPtr<ID3D12Resource> g_cerberusVB;
ComPtr<ID3D12Resource> g_cerberusIB;
D3D12_VERTEX_BUFFER_VIEW g_cerberusVbv{};
D3D12_INDEX_BUFFER_VIEW g_cerberusIbv{};
ComPtr<ID3D12Resource> g_cerberusFrameCBUpload;
UINT8* g_cerberusFrameCBMapped = nullptr;
ComPtr<ID3D12Resource> g_cerberusMatCBUpload;
XMFLOAT3 g_cerberusLocalCenter{};
float g_cerberusLocalMinY = 0.0f;

Obj::LoadedMesh g_woodRootMesh{};
ComPtr<ID3D12Resource> g_woodRootVB;
ComPtr<ID3D12Resource> g_woodRootIB;
D3D12_VERTEX_BUFFER_VIEW g_woodRootVbv{};
D3D12_INDEX_BUFFER_VIEW g_woodRootIbv{};
ComPtr<ID3D12Resource> g_woodRootFrameCBUpload;
UINT8* g_woodRootFrameCBMapped = nullptr;
ComPtr<ID3D12Resource> g_woodRootMatCBUpload;
XMFLOAT3 g_woodRootLocalCenter{};
float g_woodRootLocalMinY = 0.0f;

// This model intentionally has no classic vertex/index draw resources: it is
// uploaded and rendered exclusively by MeshPipelineSystem.
Obj::LoadedMesh g_meshPipelineMesh{};
Obj::LoadedMesh g_meshPipelineLod1Mesh{};
Obj::LoadedMesh g_meshPipelineLod2Mesh{};
std::vector<uint32_t> g_meshPipelineMaterialSrvIndices;
XMFLOAT3 g_meshPipelineLocalCenter{};
float g_meshPipelineLocalMinY = 0.0f;

ComPtr<ID3D12Resource> g_frameCBUpload;
UINT8* g_frameCBMapped = nullptr;

ComPtr<ID3D12Resource> g_cubeVB;
ComPtr<ID3D12Resource> g_cubeIB;
D3D12_VERTEX_BUFFER_VIEW g_cubeVbv{};
D3D12_INDEX_BUFFER_VIEW g_cubeIbv{};
ComPtr<ID3D12Resource> g_cubeFrameCBUpload;
UINT8* g_cubeFrameCBMapped = nullptr;
ComPtr<ID3D12Resource> g_cubeMatCBUpload;
UINT8* g_cubeMatCBMapped = nullptr;

UINT g_frameIndex = 0;
float g_appTime = 0.0f;
float g_previousAppTime = 0.0f;
uint32_t g_temporalSample = 0;
XMMATRIX g_currentViewProjNoJitter = XMMatrixIdentity();
XMMATRIX g_previousViewProjNoJitter = XMMatrixIdentity();
XMFLOAT2 g_currentJitterUv{};
XMFLOAT2 g_previousJitterUv{};

XMFLOAT3 g_camPos{0.0f, 1.4f, 4.5f};
float g_camYaw = 0.0f;
float g_camPitch = -0.12f;
bool g_camPrevRmb = false;
float g_smoothedCameraSpeed = 0.0f;
bool g_observerCamera = false;

XMFLOAT3 g_sceneCenter{0.f, 2.f, 0.f};
float g_sceneRadius = 25.f;
float g_particleFloorY = 0.f;

LARGE_INTEGER g_qpcFreq{};
LARGE_INTEGER g_qpcLast{};

void ThrowIfFailed(HRESULT hr)
{
    if (FAILED(hr))
    {
        wchar_t buf[96];
        swprintf_s(buf, L"HRESULT 0x%08X", static_cast<unsigned>(hr));
        MessageBoxW(nullptr, buf, L"SecondSem CG", MB_OK | MB_ICONERROR);
        std::exit(static_cast<int>(hr));
    }
}

std::wstring ExeDirectory()
{
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path);
    const size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        p.resize(slash + 1);
    return p;
}

std::wstring DeferredShaderPath()
{
    return ExeDirectory() + L"Deferred.hlsl";
}

std::wstring ParticleShaderPath()
{
    return ExeDirectory() + L"Particles.hlsl";
}

std::wstring PostProcessShaderPath()
{
    return ExeDirectory() + L"PostProcess.hlsl";
}

std::wstring TerrainShaderPath()
{
    return ExeDirectory() + L"Terrain.hlsl";
}

std::wstring TemporalShaderPath()
{
    return ExeDirectory() + L"TemporalAA.hlsl";
}

std::wstring FrustumDebugShaderPath()
{
    return ExeDirectory() + L"FrustumDebug.hlsl";
}

std::wstring AtmosphereShaderPath()
{
    return ExeDirectory() + L"Atmosphere.hlsl";
}

std::wstring RayTracingShaderPath()
{
    return ExeDirectory() + L"RayTracing.hlsl";
}

std::wstring MeshPipelineShaderPath()
{
    return ExeDirectory() + L"MeshPipeline.hlsl";
}

std::filesystem::path FindHighDirectory()
{
    const std::filesystem::path candidates[] = {
        std::filesystem::path(ExeDirectory()) / L"High",
        std::filesystem::current_path() / L"High",
        std::filesystem::path(ExeDirectory()).parent_path().parent_path().parent_path() / L"High",
    };
    for (const auto& directory : candidates)
        if (std::filesystem::exists(directory / L"New Project Height Output-1025.png") &&
            std::filesystem::exists(directory / L"startup.tmd"))
            return directory;
    return {};
}

void CompileShader(const wchar_t* path, const char* entry, const char* target, ComPtr<ID3DBlob>& out)
{
    ComPtr<ID3DBlob> err;
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
    const HRESULT hr = D3DCompileFromFile(
        path, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, target, flags, 0, &out, &err);
    if (FAILED(hr))
    {
        if (err)
            OutputDebugStringA(static_cast<const char*>(err->GetBufferPointer()));
        ThrowIfFailed(hr);
    }
}

void WaitForGpu()
{
    const UINT64 v = ++g_fenceValue;
    ThrowIfFailed(g_queue->Signal(g_fence.Get(), v));
    if (g_fence->GetCompletedValue() < v)
    {
        ThrowIfFailed(g_fence->SetEventOnCompletion(v, g_fenceEvent));
        WaitForSingleObject(g_fenceEvent, INFINITE);
    }
}

void ExecuteCommandList()
{
    ThrowIfFailed(g_cmdList->Close());
    ID3D12CommandList* lists[] = {g_cmdList.Get()};
    g_queue->ExecuteCommandLists(1, lists);
    WaitForGpu();
}

D3D12_RESOURCE_BARRIER MakeTransition(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return b;
}

void CreateRtv()
{
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        ThrowIfFailed(g_swapChain->GetBuffer(i, IID_PPV_ARGS(&g_renderTargets[i])));
        g_device->CreateRenderTargetView(g_renderTargets[i].Get(), nullptr, h);
        h.ptr += static_cast<SIZE_T>(g_rtvDescriptorSize);
    }
}

void CreateDepth()
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC ds{};
    ds.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    ds.Width = g_width;
    ds.Height = g_height;
    ds.DepthOrArraySize = 1;
    ds.MipLevels = 1;
    ds.Format = DXGI_FORMAT_D32_FLOAT;
    ds.SampleDesc.Count = 1;
    ds.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = DXGI_FORMAT_D32_FLOAT;
    cv.DepthStencil.Depth = 1.0f;
    ThrowIfFailed(g_device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &ds, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
        IID_PPV_ARGS(&g_depthStencil)));
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g_device->CreateDepthStencilView(g_depthStencil.Get(), &dsv, g_dsvHeap->GetCPUDescriptorHandleForHeapStart());
}

void ResizeSwapChain(UINT w, UINT h)
{
    if (!g_swapChain || w == 0 || h == 0)
        return;
    WaitForGpu();
    g_depthStencil.Reset();
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        g_renderTargets[i].Reset();
        g_swapSeenPresent[i] = false;
        g_frameFenceValues[i] = g_fence->GetCompletedValue();
    }
    DXGI_SWAP_CHAIN_DESC d{};
    ThrowIfFailed(g_swapChain->GetDesc(&d));
    ThrowIfFailed(g_swapChain->ResizeBuffers(kFrameCount, w, h, d.BufferDesc.Format, d.Flags));
    g_width = w;
    g_height = h;
    g_frameIndex = g_swapChain->GetCurrentBackBufferIndex();
    CreateRtv();
    CreateDepth();
    if (g_srvHeap && g_device)
    {
        g_renderSys.Resize(
            g_device.Get(), w, h, g_srvHeap.Get(), g_srvDescriptorSize);
        g_renderSys.GBufferTargets().CreateMotionVectorSrv(
            g_device.Get(), g_srvHeap.Get(), kMotionSrv, g_srvDescriptorSize);
        g_renderSys.GBufferTargets().CreateDepthSrv(
            g_device.Get(), g_srvHeap.Get(), kDepthSrv, g_srvDescriptorSize);
        g_temporalAA.Resize(g_device.Get(), w, h, g_srvHeap.Get());
        g_atmosphere.Resize(g_device.Get(), w, h, g_srvHeap.Get());
        g_rayTracing.Resize(g_device.Get(), g_srvHeap.Get(), w, h);
        g_temporalSample = 0;
        g_currentJitterUv = XMFLOAT2(0.0f, 0.0f);
        g_previousJitterUv = XMFLOAT2(0.0f, 0.0f);
        if (kPostProcessEnabled)
            g_postProcessSys.Resize(g_device.Get(), w, h, g_srvHeap.Get());
    }
}

ComPtr<ID3D12Resource> CreateUploadBuffer(const void* data, UINT64 size)
{
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = size;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buf;
    ThrowIfFailed(g_device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&buf)));
    void* mapped = nullptr;
    D3D12_RANGE rr{0, 0};
    ThrowIfFailed(buf->Map(0, &rr, &mapped));
    if (data != nullptr && size > 0)
        std::memcpy(mapped, data, static_cast<size_t>(size));
    else
        std::memset(mapped, 0, static_cast<size_t>(size));
    buf->Unmap(0, nullptr);
    return buf;
}

void CreateFrameCB()
{
    g_frameCBUpload = CreateUploadBuffer(
        nullptr, static_cast<UINT64>(kFrameCount) * kSceneFrameCbSlots * kCbAlign);
    D3D12_RANGE rr{0, 0};
    ThrowIfFailed(g_frameCBUpload->Map(0, &rr, reinterpret_cast<void**>(&g_frameCBMapped)));
}

void CreateSrvHeap()
{
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = kSrvHeapCount;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ThrowIfFailed(g_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_srvHeap)));
    g_srvDescriptorSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

void CreateGeometryPipeline()
{
    D3D12_DESCRIPTOR_RANGE range{};
    range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range.NumDescriptors = 4;
    range.BaseShaderRegister = 0;
    range.RegisterSpace = 0;
    range.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC samp{};
    samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samp.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    samp.MaxLOD = D3D12_FLOAT32_MAX;
    samp.ShaderRegister = 0;
    samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rs{};
    rs.NumParameters = 3;
    rs.pParameters = params;
    rs.NumStaticSamplers = 1;
    rs.pStaticSamplers = &samp;
    rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> sigBlob, rsErr;
    ThrowIfFailed(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &sigBlob, &rsErr));
    ThrowIfFailed(g_device->CreateRootSignature(
        0, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(&g_rootSignature)));

    const std::wstring sp = DeferredShaderPath();
    ComPtr<ID3DBlob> vs, ps;
    CompileShader(sp.c_str(), "GeometryVS", "vs_5_0", vs);
    CompileShader(sp.c_str(), "GeometryPS", "ps_5_0", ps);

    const D3D12_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 12, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso{};
    pso.pRootSignature = g_rootSignature.Get();
    pso.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pso.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    for (UINT rt = 0; rt < 3; ++rt)
        pso.BlendState.RenderTarget[rt].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso.RasterizerState.CullMode = D3D12_CULL_MODE_BACK;
    pso.RasterizerState.DepthClipEnable = TRUE;
    pso.DepthStencilState.DepthEnable = TRUE;
    pso.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    pso.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    pso.SampleMask = UINT_MAX;
    pso.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso.NumRenderTargets = 4;
    pso.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso.RTVFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pso.RTVFormats[2] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    pso.RTVFormats[3] = DXGI_FORMAT_R16G16_FLOAT;
    pso.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pso.SampleDesc.Count = 1;
    pso.InputLayout = {layout, _countof(layout)};
    ThrowIfFailed(g_device->CreateGraphicsPipelineState(&pso, IID_PPV_ARGS(&g_pipelineGeo)));
}

std::filesystem::path FindSponzaObj()
{
    const std::wstring rels[] = {
        L"Sponza\\sponza.obj",
        L"Sponza/sponza.obj",
        L"sponza.obj",
    };

    std::vector<std::filesystem::path> roots;
    auto tryAdd = [&roots](std::filesystem::path p) {
        if (p.empty())
            return;
        p = p.lexically_normal();
        for (const auto& existing : roots)
        {
            if (existing == p)
                return;
        }
        roots.push_back(std::move(p));
    };

    tryAdd(std::filesystem::path(ExeDirectory()));
    try
    {
        tryAdd(std::filesystem::current_path());
    }
    catch (...)
    {
    }

    // Расширяем базы родителями — только по индексу, без изменения вектора во время range-for.
    const size_t scanCount = roots.size();
    for (size_t i = 0; i < scanCount; ++i)
    {
        std::filesystem::path walk = roots[i];
        for (int depth = 0; depth < 4 && !walk.empty(); ++depth)
        {
            walk = walk.parent_path();
            tryAdd(walk);
        }
    }

    for (const auto& root : roots)
    {
        if (root.empty())
            continue;
        for (const auto& rel : rels)
        {
            const std::filesystem::path candidate = root / rel;
            if (std::filesystem::exists(candidate))
                return candidate;
        }
    }
    return {};
}

std::filesystem::path FindRobiTexture()
{
    std::vector<std::filesystem::path> roots;
    roots.emplace_back(ExeDirectory());
    try
    {
        roots.emplace_back(std::filesystem::current_path());
    }
    catch (...)
    {
    }

    const size_t initialRootCount = roots.size();
    for (size_t i = 0; i < initialRootCount; ++i)
    {
        std::filesystem::path parent = roots[i];
        for (int depth = 0; depth < 5 && !parent.empty(); ++depth)
        {
            parent = parent.parent_path();
            roots.push_back(parent);
        }
    }

    for (const std::filesystem::path& root : roots)
    {
        const std::filesystem::path candidate = root / L"Robi.jpg";
        if (std::filesystem::exists(candidate))
            return candidate;
    }
    return {};
}

std::filesystem::path FindCerberusObj()
{
    std::vector<std::filesystem::path> roots;
    roots.emplace_back(ExeDirectory());
    try
    {
        roots.emplace_back(std::filesystem::current_path());
    }
    catch (...)
    {
    }

    const size_t initialRootCount = roots.size();
    for (size_t i = 0; i < initialRootCount; ++i)
    {
        std::filesystem::path parent = roots[i];
        for (int depth = 0; depth < 6 && !parent.empty(); ++depth)
        {
            parent = parent.parent_path();
            roots.push_back(parent);
        }
    }

    for (const std::filesystem::path& root : roots)
    {
        const std::filesystem::path candidate =
            root / L"Cerberus_by_Andrew_Maximov" / L"Cerberus_LP.obj";
        if (std::filesystem::exists(candidate))
            return candidate;
    }
    return {};
}

std::filesystem::path FindWoodRootObj()
{
    std::vector<std::filesystem::path> roots;
    roots.emplace_back(ExeDirectory());
    try
    {
        roots.emplace_back(std::filesystem::current_path());
    }
    catch (...)
    {
    }

    const size_t initialRootCount = roots.size();
    for (size_t i = 0; i < initialRootCount; ++i)
    {
        std::filesystem::path parent = roots[i];
        for (int depth = 0; depth < 6 && !parent.empty(); ++depth)
        {
            parent = parent.parent_path();
            roots.push_back(parent);
        }
    }

    for (const std::filesystem::path& root : roots)
    {
        const std::filesystem::path candidate =
            root / L"wood_root" / L"Aset_wood_root_M_rkswd_LOD0.obj";
        if (std::filesystem::exists(candidate))
            return candidate;
    }
    return {};
}

std::filesystem::path FindMeshPipelineObj()
{
    std::vector<std::filesystem::path> roots;
    roots.emplace_back(ExeDirectory());
    try
    {
        roots.emplace_back(std::filesystem::current_path());
    }
    catch (...)
    {
    }

    const size_t initialRootCount = roots.size();
    for (size_t i = 0; i < initialRootCount; ++i)
    {
        std::filesystem::path parent = roots[i];
        for (int depth = 0; depth < 6 && !parent.empty(); ++depth)
        {
            parent = parent.parent_path();
            roots.push_back(parent);
        }
    }

    for (const std::filesystem::path& root : roots)
    {
        const std::filesystem::path candidate =
            root / L"free-datsun-280z" / L"source" / L"Datsun_280Z.obj";
        if (std::filesystem::exists(candidate))
            return candidate;
    }
    return {};
}

static bool MaterialPathSuggestUvAnim(const std::wstring& rel)
{
    std::wstring s = rel;
    for (wchar_t& c : s)
        c = static_cast<wchar_t>(towlower(static_cast<wint_t>(c)));

    static const wchar_t* keys[] = {
        L"fabric", L"banner", L"water", L"flag", L"vines", L"leaf", L"drape", nullptr};
    for (int k = 0; keys[k] != nullptr; ++k)
    {
        if (s.find(keys[k]) != std::wstring::npos)
            return true;
    }
    return false;
}

static bool MaterialPathSuggestSway(const std::wstring& rel)
{
    std::wstring s = rel;
    for (wchar_t& c : s)
        c = static_cast<wchar_t>(towlower(static_cast<wint_t>(c)));
    return s.find(L"curtain") != std::wstring::npos;
}

struct LodClusterKey
{
    int32_t x = 0;
    int32_t y = 0;
    int32_t z = 0;
    bool operator==(const LodClusterKey&) const = default;
};

struct LodClusterKeyHash
{
    size_t operator()(const LodClusterKey& key) const noexcept
    {
        const uint64_t x = static_cast<uint32_t>(key.x);
        const uint64_t y = static_cast<uint32_t>(key.y);
        const uint64_t z = static_cast<uint32_t>(key.z);
        return static_cast<size_t>(
            x * 0x9E3779B185EBCA87ull ^
            y * 0xC2B2AE3D27D4EB4Full ^
            z * 0x165667B19E3779F9ull);
    }
};

Obj::LoadedMesh BuildVertexClusterLod(
    const Obj::LoadedMesh& source,
    uint32_t gridResolution)
{
    Obj::LoadedMesh result{};
    result.materials = source.materials;
    if (source.vertices.empty() || source.indices.empty() || gridResolution == 0)
        return result;

    XMFLOAT3 minimum{FLT_MAX, FLT_MAX, FLT_MAX};
    XMFLOAT3 maximum{-FLT_MAX, -FLT_MAX, -FLT_MAX};
    for (const Obj::MeshVertex& vertex : source.vertices)
    {
        minimum.x = (std::min)(minimum.x, vertex.px);
        minimum.y = (std::min)(minimum.y, vertex.py);
        minimum.z = (std::min)(minimum.z, vertex.pz);
        maximum.x = (std::max)(maximum.x, vertex.px);
        maximum.y = (std::max)(maximum.y, vertex.py);
        maximum.z = (std::max)(maximum.z, vertex.pz);
    }
    const float largestExtent = (std::max)(
        maximum.x - minimum.x,
        (std::max)(maximum.y - minimum.y, maximum.z - minimum.z));
    const float cellSize = (std::max)(largestExtent / gridResolution, 1e-6f);

    for (const Obj::Submesh& sourceSubmesh : source.submeshes)
    {
        Obj::Submesh destination{};
        destination.indexStart = static_cast<uint32_t>(result.indices.size());
        destination.materialIndex = sourceSubmesh.materialIndex;
        std::unordered_map<LodClusterKey, uint32_t, LodClusterKeyHash> representatives;
        std::unordered_set<uint64_t> emittedTriangles;

        const uint32_t end = sourceSubmesh.indexStart + sourceSubmesh.indexCount;
        for (uint32_t index = sourceSubmesh.indexStart; index + 2u < end; index += 3u)
        {
            uint32_t remapped[3]{};
            bool valid = true;
            for (uint32_t corner = 0; corner < 3; ++corner)
            {
                const uint32_t sourceIndex = source.indices[index + corner];
                if (sourceIndex >= source.vertices.size())
                {
                    valid = false;
                    break;
                }
                const Obj::MeshVertex& vertex = source.vertices[sourceIndex];
                const LodClusterKey key{
                    static_cast<int32_t>(std::floor((vertex.px - minimum.x) / cellSize)),
                    static_cast<int32_t>(std::floor((vertex.py - minimum.y) / cellSize)),
                    static_cast<int32_t>(std::floor((vertex.pz - minimum.z) / cellSize))};
                auto found = representatives.find(key);
                if (found == representatives.end())
                {
                    const uint32_t created = static_cast<uint32_t>(result.vertices.size());
                    result.vertices.push_back(vertex);
                    representatives.emplace(key, created);
                    remapped[corner] = created;
                }
                else
                {
                    remapped[corner] = found->second;
                }
            }
            if (!valid || remapped[0] == remapped[1] ||
                remapped[1] == remapped[2] || remapped[2] == remapped[0])
                continue;

            std::array<uint32_t, 3> sorted = {remapped[0], remapped[1], remapped[2]};
            std::sort(sorted.begin(), sorted.end());
            const uint64_t triangleKey = static_cast<uint64_t>(sorted[0]) |
                (static_cast<uint64_t>(sorted[1]) << 21u) |
                (static_cast<uint64_t>(sorted[2]) << 42u);
            if (!emittedTriangles.insert(triangleKey).second)
                continue;
            result.indices.insert(
                result.indices.end(), {remapped[0], remapped[1], remapped[2]});
        }
        destination.indexCount =
            static_cast<uint32_t>(result.indices.size()) - destination.indexStart;
        if (destination.indexCount > 0)
            result.submeshes.push_back(destination);
    }
    return result;
}

XMMATRIX MeshWorldTransform()
{
    // The source mesh is already Y-up. Applying an additional half-turn around
    // X placed the whole building upside-down.
    return XMMatrixScaling(0.01f, 0.01f, 0.01f);
}

XMMATRIX CerberusWorldTransform(float timeSec = -1.0f)
{
    if (timeSec < 0.0f)
        timeSec = g_appTime;
    constexpr float scale = 2.2f;
    constexpr float floorSink = 0.18f;
    const float floorTranslation =
        g_particleFloorY - g_cerberusLocalMinY * scale - floorSink;
    // Center the gun next to the camera-facing PBR showcase cubes. Keeping its
    // original long axis horizontal makes the texture details easy to inspect.
    return XMMatrixTranslation(
               -g_cerberusLocalCenter.x, -g_cerberusLocalCenter.y, -g_cerberusLocalCenter.z)
        * XMMatrixScaling(scale, scale, scale)
        // A visible moving object for validating object motion vectors.
        * XMMatrixRotationY(XM_PIDIV2 + std::sin(timeSec * 0.75f) * 0.32f)
        * XMMatrixTranslation(
            g_sceneCenter.x, floorTranslation + g_cerberusLocalCenter.y * scale,
            g_sceneCenter.z + 1.0f);
}

XMMATRIX WoodRootWorldTransform()
{
    constexpr float scale = 2.4f;
    const float floorTranslation =
        g_particleFloorY - g_woodRootLocalMinY * scale + 0.02f;
    return XMMatrixTranslation(
               -g_woodRootLocalCenter.x, -g_woodRootLocalCenter.y, -g_woodRootLocalCenter.z)
        * XMMatrixScaling(scale, scale, scale)
        * XMMatrixRotationY(-0.42f)
        * XMMatrixTranslation(
            g_sceneCenter.x + 2.6f,
            floorTranslation + g_woodRootLocalCenter.y * scale,
            g_sceneCenter.z + 1.0f);
}

XMMATRIX MeshPipelineObjectWorldTransform()
{
    // Keep the Datsun in its standard scene position: centered horizontally
    // and standing with its lowest point directly on the upper Sponza floor.
    return XMMatrixTranslation(
               -g_meshPipelineLocalCenter.x,
               -g_meshPipelineLocalMinY,
               -g_meshPipelineLocalCenter.z)
        * XMMatrixTranslation(
            g_sceneCenter.x,
            g_particleFloorY,
            g_sceneCenter.z);
}

MeshPipelineSystem& MeshPipelineForLod(UINT lod)
{
    if (lod == 1u)
        return g_meshPipelineLod1;
    if (lod >= 2u)
        return g_meshPipelineLod2;
    return g_meshPipeline;
}

void UpdateMeshPipelineLod(const XMFLOAT3& cameraPosition)
{
    const XMMATRIX world = MeshPipelineObjectWorldTransform();
    const XMVECTOR localCenter = XMLoadFloat3(&g_meshPipelineLocalCenter);
    const XMVECTOR objectCenter = XMVector3TransformCoord(localCenter, world);
    const float distance = XMVectorGetX(XMVector3Length(
        XMVectorSubtract(XMLoadFloat3(&cameraPosition), objectCenter)));

    // Hysteresis prevents rapid LOD oscillation while the camera sits close to
    // a threshold. LOD0 is the full mesh, LOD1 and LOD2 are clustered meshes.
    if (g_activeMeshPipelineLod == 0u)
    {
        if (distance > 18.0f)
            g_activeMeshPipelineLod = 1u;
    }
    else if (g_activeMeshPipelineLod == 1u)
    {
        if (distance < 14.0f)
            g_activeMeshPipelineLod = 0u;
        else if (distance > 48.0f)
            g_activeMeshPipelineLod = 2u;
    }
    else if (distance < 42.0f)
    {
        g_activeMeshPipelineLod = 1u;
    }
}

static bool IsFloorMaterial(UINT materialIndex)
{
    if (materialIndex >= g_mesh.materials.size())
        return false;
    std::string name = g_mesh.materials[materialIndex].name;
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return name.find("floor") != std::string::npos;
}

void ComputeSceneMeasurements()
{
    if (g_mesh.vertices.empty())
        return;

    XMVECTOR bmin = XMVectorSet(FLT_MAX, FLT_MAX, FLT_MAX, 0.f);
    XMVECTOR bmax = XMVectorSet(-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.f);
    const XMMATRIX world = MeshWorldTransform();

    for (const Obj::MeshVertex& v : g_mesh.vertices)
    {
        const XMFLOAT3 p{v.px, v.py, v.pz};
        const XMVECTOR wp = XMVector3TransformCoord(XMLoadFloat3(&p), world);
        bmin = XMVectorMin(bmin, wp);
        bmax = XMVectorMax(bmax, wp);
    }

    const XMVECTOR center = XMVectorScale(XMVectorAdd(bmin, bmax), 0.5f);
    const XMVECTOR extent = XMVectorSubtract(bmax, bmin);
    XMStoreFloat3(&g_sceneCenter, center);
    g_sceneRadius = XMVectorGetX(XMVector3Length(extent)) * 0.5f + 2.f;

    float upperFloor = -FLT_MAX;
    for (const Obj::Submesh& submesh : g_mesh.submeshes)
    {
        if (!IsFloorMaterial(submesh.materialIndex))
            continue;
        const UINT end = submesh.indexStart + submesh.indexCount;
        for (UINT i = submesh.indexStart; i < end && i < g_mesh.indices.size(); ++i)
        {
            const UINT vertexIndex = g_mesh.indices[i];
            if (vertexIndex >= g_mesh.vertices.size())
                continue;
            const Obj::MeshVertex& vertex = g_mesh.vertices[vertexIndex];
            const XMVECTOR position = XMVector3TransformCoord(
                XMVectorSet(vertex.px, vertex.py, vertex.pz, 1.f), world);
            upperFloor = (std::max)(upperFloor, XMVectorGetY(position));
        }
    }
    // The known Sponza has two floor levels; the upper one is the maximum Y.
    // Fall back to the bottom of the scene only if the floor material is absent.
    g_particleFloorY = upperFloor != -FLT_MAX ? upperFloor : XMVectorGetY(bmin);
}

bool LoadScene()
{
    g_sceneReady = false;
    g_mesh = {};
    g_matSrvPairBase.clear();
    g_gpuTextures.clear();
    g_whiteTexture.Reset();
    g_blackTexture.Reset();
    g_flatNormalTexture.Reset();
    g_environmentTexture.Reset();
    g_meshVB.Reset();
    g_meshIB.Reset();
    g_matCBUpload.Reset();
    g_matCBMapped = nullptr;
    g_matCount = 0;
    g_cerberusMesh = {};
    g_cerberusVB.Reset();
    g_cerberusIB.Reset();
    g_cerberusFrameCBUpload.Reset();
    g_cerberusFrameCBMapped = nullptr;
    g_cerberusMatCBUpload.Reset();
    g_woodRootMesh = {};
    g_woodRootVB.Reset();
    g_woodRootIB.Reset();
    g_woodRootFrameCBUpload.Reset();
    g_woodRootFrameCBMapped = nullptr;
    g_woodRootMatCBUpload.Reset();
    g_meshPipelineMesh = {};
    g_meshPipelineLod1Mesh = {};
    g_meshPipelineLod2Mesh = {};
    g_meshPipelineMaterialSrvIndices.clear();
    g_activeMeshPipelineLod = 0;

    const std::filesystem::path objPath = FindSponzaObj();
    if (objPath.empty())
    {
        MessageBoxW(
            g_hwnd,
            L"Не найден sponza.obj.\n\nСкопируйте папку Sponza (sponza.obj + MTL + текстуры) в каталог exe:\n"
            L"  <папка_с_exe>\\Sponza\\sponza.obj",
            L"Sponza",
            MB_OK | MB_ICONWARNING);
        return false;
    }

    std::wstring err;
    if (!Obj::LoadObj(objPath, g_mesh, err))
    {
        MessageBoxW(g_hwnd, err.c_str(), L"OBJ", MB_OK | MB_ICONERROR);
        return false;
    }

    if (g_mesh.vertices.empty() || g_mesh.indices.empty() || g_mesh.submeshes.empty())
    {
        MessageBoxW(g_hwnd, L"OBJ пустой или без граней.", L"OBJ", MB_OK | MB_ICONERROR);
        return false;
    }

    const UINT vbSize = static_cast<UINT>(g_mesh.vertices.size() * sizeof(Obj::MeshVertex));
    const UINT ibSize = static_cast<UINT>(g_mesh.indices.size() * sizeof(uint32_t));
    g_meshVB = CreateUploadBuffer(g_mesh.vertices.data(), vbSize);
    g_meshIB = CreateUploadBuffer(g_mesh.indices.data(), ibSize);

    g_meshVbv.BufferLocation = g_meshVB->GetGPUVirtualAddress();
    g_meshVbv.SizeInBytes = vbSize;
    g_meshVbv.StrideInBytes = sizeof(Obj::MeshVertex);
    g_meshIbv.BufferLocation = g_meshIB->GetGPUVirtualAddress();
    g_meshIbv.SizeInBytes = ibSize;
    g_meshIbv.Format = DXGI_FORMAT_R32_UINT;

    const std::filesystem::path cerberusObjPath = FindCerberusObj();
    if (cerberusObjPath.empty())
    {
        MessageBoxW(
            g_hwnd,
            L"Не найден Cerberus_LP.obj. Запустите Blender со скриптом tools\\import_cerberus.py.",
            L"Cerberus", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!Obj::LoadObj(cerberusObjPath, g_cerberusMesh, err) ||
        g_cerberusMesh.vertices.empty() || g_cerberusMesh.indices.empty())
    {
        MessageBoxW(g_hwnd, err.c_str(), L"Cerberus OBJ", MB_OK | MB_ICONERROR);
        return false;
    }

    const UINT cerberusVbSize =
        static_cast<UINT>(g_cerberusMesh.vertices.size() * sizeof(Obj::MeshVertex));
    const UINT cerberusIbSize =
        static_cast<UINT>(g_cerberusMesh.indices.size() * sizeof(uint32_t));
    g_cerberusVB = CreateUploadBuffer(g_cerberusMesh.vertices.data(), cerberusVbSize);
    g_cerberusIB = CreateUploadBuffer(g_cerberusMesh.indices.data(), cerberusIbSize);
    g_cerberusVbv = {
        g_cerberusVB->GetGPUVirtualAddress(), cerberusVbSize, sizeof(Obj::MeshVertex)};
    g_cerberusIbv = {
        g_cerberusIB->GetGPUVirtualAddress(), cerberusIbSize, DXGI_FORMAT_R32_UINT};

    XMVECTOR cerberusMin = XMVectorSet(FLT_MAX, FLT_MAX, FLT_MAX, 0.0f);
    XMVECTOR cerberusMax = XMVectorSet(-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.0f);
    for (const Obj::MeshVertex& vertex : g_cerberusMesh.vertices)
    {
        const XMVECTOR position = XMVectorSet(vertex.px, vertex.py, vertex.pz, 0.0f);
        cerberusMin = XMVectorMin(cerberusMin, position);
        cerberusMax = XMVectorMax(cerberusMax, position);
    }
    XMStoreFloat3(
        &g_cerberusLocalCenter, XMVectorScale(XMVectorAdd(cerberusMin, cerberusMax), 0.5f));
    g_cerberusLocalMinY = XMVectorGetY(cerberusMin);

    const std::filesystem::path woodRootObjPath = FindWoodRootObj();
    if (woodRootObjPath.empty())
    {
        MessageBoxW(
            g_hwnd,
            L"Не найден wood_root OBJ. Запустите Blender со скриптом tools\\import_wood_root.py.",
            L"Wood root", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!Obj::LoadObj(woodRootObjPath, g_woodRootMesh, err) ||
        g_woodRootMesh.vertices.empty() || g_woodRootMesh.indices.empty())
    {
        MessageBoxW(g_hwnd, err.c_str(), L"Wood root OBJ", MB_OK | MB_ICONERROR);
        return false;
    }

    const UINT woodRootVbSize =
        static_cast<UINT>(g_woodRootMesh.vertices.size() * sizeof(Obj::MeshVertex));
    const UINT woodRootIbSize =
        static_cast<UINT>(g_woodRootMesh.indices.size() * sizeof(uint32_t));
    g_woodRootVB = CreateUploadBuffer(g_woodRootMesh.vertices.data(), woodRootVbSize);
    g_woodRootIB = CreateUploadBuffer(g_woodRootMesh.indices.data(), woodRootIbSize);
    g_woodRootVbv = {
        g_woodRootVB->GetGPUVirtualAddress(), woodRootVbSize, sizeof(Obj::MeshVertex)};
    g_woodRootIbv = {
        g_woodRootIB->GetGPUVirtualAddress(), woodRootIbSize, DXGI_FORMAT_R32_UINT};

    XMVECTOR woodRootMin = XMVectorSet(FLT_MAX, FLT_MAX, FLT_MAX, 0.0f);
    XMVECTOR woodRootMax = XMVectorSet(-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.0f);
    for (const Obj::MeshVertex& vertex : g_woodRootMesh.vertices)
    {
        const XMVECTOR position = XMVectorSet(vertex.px, vertex.py, vertex.pz, 0.0f);
        woodRootMin = XMVectorMin(woodRootMin, position);
        woodRootMax = XMVectorMax(woodRootMax, position);
    }
    XMStoreFloat3(
        &g_woodRootLocalCenter, XMVectorScale(XMVectorAdd(woodRootMin, woodRootMax), 0.5f));
    g_woodRootLocalMinY = XMVectorGetY(woodRootMin);

    const std::filesystem::path meshPipelineObjPath = FindMeshPipelineObj();
    if (meshPipelineObjPath.empty())
    {
        MessageBoxW(
            g_hwnd,
            L"Не найден free-datsun-280z\\source\\Datsun_280Z.obj.",
            L"Mesh Pipeline object", MB_OK | MB_ICONERROR);
        return false;
    }
    if (!Obj::LoadObj(meshPipelineObjPath, g_meshPipelineMesh, err) ||
        g_meshPipelineMesh.vertices.empty() || g_meshPipelineMesh.indices.empty() ||
        g_meshPipelineMesh.submeshes.empty())
    {
        MessageBoxW(g_hwnd, err.c_str(), L"Datsun OBJ", MB_OK | MB_ICONERROR);
        return false;
    }

    XMVECTOR meshPipelineMin = XMVectorSet(FLT_MAX, FLT_MAX, FLT_MAX, 0.0f);
    XMVECTOR meshPipelineMax = XMVectorSet(-FLT_MAX, -FLT_MAX, -FLT_MAX, 0.0f);
    for (const Obj::MeshVertex& vertex : g_meshPipelineMesh.vertices)
    {
        const XMVECTOR position = XMVectorSet(vertex.px, vertex.py, vertex.pz, 0.0f);
        meshPipelineMin = XMVectorMin(meshPipelineMin, position);
        meshPipelineMax = XMVectorMax(meshPipelineMax, position);
    }
    XMStoreFloat3(
        &g_meshPipelineLocalCenter,
        XMVectorScale(XMVectorAdd(meshPipelineMin, meshPipelineMax), 0.5f));
    g_meshPipelineLocalMinY = XMVectorGetY(meshPipelineMin);

    // Generate two progressively coarser static meshes once on the CPU. The
    // original OBJ is retained as LOD0; lower LODs merge nearby vertices and
    // remove collapsed/duplicate triangles while preserving material ranges.
    g_meshPipelineLod1Mesh = BuildVertexClusterLod(g_meshPipelineMesh, 96u);
    g_meshPipelineLod2Mesh = BuildVertexClusterLod(g_meshPipelineMesh, 48u);
    if (g_meshPipelineLod1Mesh.indices.empty() ||
        g_meshPipelineLod2Mesh.indices.empty())
    {
        MessageBoxW(
            g_hwnd, L"Не удалось построить LOD1/LOD2 для Datsun.",
            L"Mesh Pipeline LOD", MB_OK | MB_ICONERROR);
        return false;
    }

    const std::filesystem::path mtlDir = objPath.parent_path();
    g_matSrvPairBase.assign(g_mesh.materials.size(), 0);
    std::vector<uint8_t> matHasMetallicTex(g_mesh.materials.size(), 0);

    ThrowIfFailed(g_cmdAlloc[0]->Reset());
    ThrowIfFailed(g_cmdList->Reset(g_cmdAlloc[0].Get(), nullptr));

    std::vector<ComPtr<ID3D12Resource>> uploadKeep;
    uint32_t nextSlot = 0;

    ComPtr<ID3D12Resource> whiteTex;
    if (!Tex::CreateSolidTexture2D(
            g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(), nextSlot, g_srvDescriptorSize, 0xFFFFFFFFu,
            whiteTex, uploadKeep))
    {
        MessageBoxW(g_hwnd, L"Не удалось создать текстуру по умолчанию.", L"Текстуры", MB_OK | MB_ICONERROR);
        return false;
    }
    g_whiteTexture = whiteTex;
    g_gpuTextures.push_back(whiteTex);

    if (!Tex::CreateSolidTexture2D(
            g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(), nextSlot + 1u,
            g_srvDescriptorSize, 0xFF000000u, g_blackTexture, uploadKeep) ||
        !Tex::CreateSolidTexture2D(
            g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(), nextSlot + 3u,
            g_srvDescriptorSize, 0xFFFF8080u, g_flatNormalTexture, uploadKeep))
    {
        MessageBoxW(g_hwnd, L"Не удалось создать PBR-текстуры по умолчанию.", L"PBR", MB_OK | MB_ICONERROR);
        return false;
    }
    g_gpuTextures.push_back(g_blackTexture);
    g_gpuTextures.push_back(g_flatNormalTexture);
    Tex::WriteTexture2DSrv(
        g_device.Get(), whiteTex.Get(), g_srvHeap.Get(), nextSlot + 2u, g_srvDescriptorSize);
    nextSlot += 4;

    std::unordered_map<std::wstring, ComPtr<ID3D12Resource>> texCache;

    auto bindTextureSlot = [&](UINT slot, const std::filesystem::path& texPath) -> bool {
        if (!std::filesystem::exists(texPath))
        {
            Tex::WriteTexture2DSrv(
                g_device.Get(), g_whiteTexture.Get(), g_srvHeap.Get(), slot, g_srvDescriptorSize);
            return false;
        }
        const std::wstring key = texPath.lexically_normal().wstring();
        const auto cached = texCache.find(key);
        if (cached != texCache.end())
        {
            Tex::WriteTexture2DSrv(
                g_device.Get(), cached->second.Get(), g_srvHeap.Get(), slot, g_srvDescriptorSize);
            return true;
        }

        ComPtr<ID3D12Resource> texRes;
        std::wstring terr;
        if (!Tex::CreateTexture2DFromFile(
                g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(), slot, g_srvDescriptorSize, texPath,
                texRes, uploadKeep, terr))
        {
            Tex::WriteTexture2DSrv(
                g_device.Get(), g_whiteTexture.Get(), g_srvHeap.Get(), slot, g_srvDescriptorSize);
            return false;
        }

        g_gpuTextures.push_back(texRes);
        texCache[key] = texRes;
        return true;
    };

    for (size_t i = 0; i < g_mesh.materials.size(); ++i)
    {
        // The high descriptor area is reserved for the two PBR showcase
        // materials, G-buffer, shadows, particles, post process and IBL.
        if (nextSlot + 4u > kCerberusMaterialSrvBase)
        {
            MessageBoxW(
                g_hwnd, L"Слишком много текстур: достигнута зарезервированная область SRV.",
                L"Текстуры", MB_OK | MB_ICONWARNING);
            break;
        }

        const uint32_t materialBase = nextSlot;
        nextSlot += 4;
        g_matSrvPairBase[i] = materialBase;

        const Obj::Material& m = g_mesh.materials[i];

        if (m.diffuseMapRel.empty())
            Tex::WriteTexture2DSrv(
                g_device.Get(), g_whiteTexture.Get(), g_srvHeap.Get(), materialBase, g_srvDescriptorSize);
        else
            bindTextureSlot(materialBase, Tex::ResolveTexturePathInTexturesFolder(mtlDir, m.diffuseMapRel));

        Tex::WriteTexture2DSrv(
            g_device.Get(), g_blackTexture.Get(), g_srvHeap.Get(), materialBase + 1u, g_srvDescriptorSize);
        Tex::WriteTexture2DSrv(
            g_device.Get(), g_whiteTexture.Get(), g_srvHeap.Get(), materialBase + 2u, g_srvDescriptorSize);
        Tex::WriteTexture2DSrv(
            g_device.Get(), g_flatNormalTexture.Get(), g_srvHeap.Get(), materialBase + 3u, g_srvDescriptorSize);
        matHasMetallicTex[i] = 0;
    }

    // Datsun descriptors are independent of Sponza materials and are consumed
    // only by MeshPipelineSystem. One descriptor per material is sufficient
    // because the current Mesh PS samples only diffuse color.
    g_meshPipelineMaterialSrvIndices.resize(g_meshPipelineMesh.materials.size(), 0u);
    const std::filesystem::path meshPipelineTextures =
        meshPipelineObjPath.parent_path().parent_path() / L"textures";
    for (size_t i = 0; i < g_meshPipelineMesh.materials.size(); ++i)
    {
        if (nextSlot >= kCerberusMaterialSrvBase)
        {
            MessageBoxW(
                g_hwnd, L"Недостаточно свободных SRV для материалов Datsun.",
                L"Mesh Pipeline textures", MB_OK | MB_ICONERROR);
            return false;
        }
        const uint32_t slot = nextSlot++;
        g_meshPipelineMaterialSrvIndices[i] = slot;
        const Obj::Material& material = g_meshPipelineMesh.materials[i];
        if (material.diffuseMapRel.empty())
        {
            Tex::WriteTexture2DSrv(
                g_device.Get(), g_whiteTexture.Get(), g_srvHeap.Get(),
                slot, g_srvDescriptorSize);
        }
        else
        {
            bindTextureSlot(
                slot,
                meshPipelineTextures / std::filesystem::path(material.diffuseMapRel).filename());
        }
    }

    // The two newly added folders provide complete PBR texture sets. They are
    // assigned to the first two larger showcase cubes.
    const std::filesystem::path cerberus = mtlDir / L"Cerberus_by_Andrew_Maximov" / L"Textures";
    bindTextureSlot(kCerberusMaterialSrvBase + 0u, cerberus / L"Cerberus_A.jpg");
    bindTextureSlot(kCerberusMaterialSrvBase + 1u, cerberus / L"Cerberus_M.jpg");
    bindTextureSlot(kCerberusMaterialSrvBase + 2u, cerberus / L"Cerberus_R.jpg");
    bindTextureSlot(kCerberusMaterialSrvBase + 3u, cerberus / L"Cerberus_N.jpg");

    const std::filesystem::path wood = mtlDir / L"wood_root";
    bindTextureSlot(kWoodMaterialSrvBase + 0u, wood / L"Aset_wood_root_M_rkswd_2K_Albedo.jpg");
    Tex::WriteTexture2DSrv(
        g_device.Get(), g_blackTexture.Get(), g_srvHeap.Get(), kWoodMaterialSrvBase + 1u,
        g_srvDescriptorSize);
    bindTextureSlot(kWoodMaterialSrvBase + 2u, wood / L"Aset_wood_root_M_rkswd_2K_Roughness.jpg");
    bindTextureSlot(kWoodMaterialSrvBase + 3u, wood / L"Aset_wood_root_M_rkswd_2K_Normal_LOD0.jpg");

    // Procedural equirectangular environment map used as the image source for
    // diffuse irradiance and specular IBL.
    constexpr UINT environmentWidth = 256;
    constexpr UINT environmentHeight = 128;
    std::vector<uint8_t> environmentPixels(environmentWidth * environmentHeight * 4u);
    for (UINT y = 0; y < environmentHeight; ++y)
    {
        const float v = static_cast<float>(y) / static_cast<float>(environmentHeight - 1u);
        for (UINT x = 0; x < environmentWidth; ++x)
        {
            const float sun = std::pow((std::max)(0.0f,
                std::cos((static_cast<float>(x) / environmentWidth - 0.72f) * XM_2PI)), 32.0f)
                * std::pow((std::max)(0.0f, 1.0f - std::abs(v - 0.42f) * 8.0f), 8.0f);
            const XMFLOAT3 top{0.12f, 0.28f, 0.52f};
            const XMFLOAT3 horizon{0.62f, 0.72f, 0.78f};
            const XMFLOAT3 ground{0.10f, 0.075f, 0.045f};
            const float skyT = (std::min)(v * 2.0f, 1.0f);
            const bool isSky = v <= 0.5f;
            const float r = isSky ? top.x + (horizon.x - top.x) * skyT :
                horizon.x + (ground.x - horizon.x) * ((v - 0.5f) * 2.0f);
            const float g = isSky ? top.y + (horizon.y - top.y) * skyT :
                horizon.y + (ground.y - horizon.y) * ((v - 0.5f) * 2.0f);
            const float b = isSky ? top.z + (horizon.z - top.z) * skyT :
                horizon.z + (ground.z - horizon.z) * ((v - 0.5f) * 2.0f);
            const size_t pixel = (static_cast<size_t>(y) * environmentWidth + x) * 4u;
            environmentPixels[pixel + 0] = static_cast<uint8_t>((std::min)(1.0f, r + sun) * 255.0f);
            environmentPixels[pixel + 1] = static_cast<uint8_t>((std::min)(1.0f, g + sun * 0.82f) * 255.0f);
            environmentPixels[pixel + 2] = static_cast<uint8_t>((std::min)(1.0f, b + sun * 0.55f) * 255.0f);
            environmentPixels[pixel + 3] = 255;
        }
    }
    if (!Tex::CreateTexture2DFromRgba8(
            g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(), kIblSrvBase,
            g_srvDescriptorSize, environmentWidth, environmentHeight,
            environmentPixels.data(), g_environmentTexture, uploadKeep))
    {
        MessageBoxW(g_hwnd, L"Не удалось создать environment map для IBL.", L"IBL", MB_OK | MB_ICONERROR);
        return false;
    }
    g_gpuTextures.push_back(g_environmentTexture);

    // Keep t5 valid before DXR initialization. RayTracingSystem replaces this
    // white fallback with the real R8 visibility SRV.
    Tex::WriteTexture2DSrv(
        g_device.Get(), g_whiteTexture.Get(), g_srvHeap.Get(),
        kRayTracingOutputSrv, g_srvDescriptorSize);

    ExecuteCommandList();
    uploadKeep.clear();

    ThrowIfFailed(g_cmdAlloc[0]->Reset());
    ThrowIfFailed(g_cmdList->Reset(g_cmdAlloc[0].Get(), g_pipelineGeo.Get()));
    ThrowIfFailed(g_cmdList->Close());

    g_matCount = static_cast<UINT>(g_mesh.materials.size());
    if (g_matCount == 0)
        g_matCount = 1;

    const UINT64 matBufSize = static_cast<UINT64>(g_matCount) * kCbAlign;
    g_matCBUpload = CreateUploadBuffer(nullptr, matBufSize);
    D3D12_RANGE mr{0, 0};
    ThrowIfFailed(g_matCBUpload->Map(0, &mr, reinterpret_cast<void**>(&g_matCBMapped)));

    for (UINT i = 0; i < g_matCount; ++i)
    {
        MatCBGPU* slot = reinterpret_cast<MatCBGPU*>(g_matCBMapped + static_cast<size_t>(i) * kCbAlign);
        std::memset(slot, 0, sizeof(MatCBGPU));
        if (i < g_mesh.materials.size())
        {
            const Obj::Material& mm = g_mesh.materials[i];
            slot->Kd = XMFLOAT4(mm.Kd[0], mm.Kd[1], mm.Kd[2], 1.0f);
            slot->UvScale = XMFLOAT2(mm.uvScale[0], mm.uvScale[1]);
            slot->UvOffset = XMFLOAT2(mm.uvOffset[0], mm.uvOffset[1]);
            slot->Ks = XMFLOAT3(mm.Ks[0], mm.Ks[1], mm.Ks[2]);
            slot->Ns = mm.Ns;
            slot->UseUvAnim = MaterialPathSuggestUvAnim(mm.diffuseMapRel) ? 1u : 0u;
            slot->HasMetallicTex = matHasMetallicTex[i];
            slot->UseSwayAnim = MaterialPathSuggestSway(mm.diffuseMapRel) ? 1u : 0u;
            slot->Metallic = 0.0f;
            slot->Roughness = std::clamp(
                std::sqrt(2.0f / ((std::max)(mm.Ns, 1.0f) + 2.0f)), 0.12f, 1.0f);
            slot->HasNormalTex = 0;
        }
        else
        {
            slot->Kd = XMFLOAT4(1.0f, 1.0f, 1.0f, 1.0f);
            slot->UvScale = XMFLOAT2(1.0f, 1.0f);
            slot->UvOffset = XMFLOAT2(0.0f, 0.0f);
            slot->Ks = XMFLOAT3(0.2f, 0.2f, 0.2f);
            slot->Ns = 32.0f;
            slot->Metallic = 0.0f;
            slot->Roughness = 0.55f;
        }
    }

    g_cerberusMatCBUpload = CreateUploadBuffer(nullptr, kCbAlign);
    UINT8* cerberusMaterialMapped = nullptr;
    ThrowIfFailed(g_cerberusMatCBUpload->Map(
        0, &mr, reinterpret_cast<void**>(&cerberusMaterialMapped)));
    auto* cerberusMaterial = reinterpret_cast<MatCBGPU*>(cerberusMaterialMapped);
    std::memset(cerberusMaterial, 0, sizeof(MatCBGPU));
    cerberusMaterial->Kd = XMFLOAT4(1.f, 1.f, 1.f, 1.f);
    cerberusMaterial->UvScale = XMFLOAT2(1.f, 1.f);
    cerberusMaterial->Ks = XMFLOAT3(1.f, 1.f, 1.f);
    cerberusMaterial->Ns = 128.f;
    cerberusMaterial->Metallic = 1.f;
    cerberusMaterial->Roughness = 1.f;
    cerberusMaterial->HasMetallicTex = 1u;
    cerberusMaterial->HasNormalTex = 1u;
    g_cerberusMatCBUpload->Unmap(0, nullptr);

    g_cerberusFrameCBUpload = CreateUploadBuffer(
        nullptr, static_cast<UINT64>(kFrameCount) * kSceneFrameCbSlots * kCbAlign);
    ThrowIfFailed(g_cerberusFrameCBUpload->Map(
        0, &mr, reinterpret_cast<void**>(&g_cerberusFrameCBMapped)));

    g_woodRootMatCBUpload = CreateUploadBuffer(nullptr, kCbAlign);
    UINT8* woodRootMaterialMapped = nullptr;
    ThrowIfFailed(g_woodRootMatCBUpload->Map(
        0, &mr, reinterpret_cast<void**>(&woodRootMaterialMapped)));
    auto* woodRootMaterial = reinterpret_cast<MatCBGPU*>(woodRootMaterialMapped);
    std::memset(woodRootMaterial, 0, sizeof(MatCBGPU));
    woodRootMaterial->Kd = XMFLOAT4(1.f, 1.f, 1.f, 1.f);
    woodRootMaterial->UvScale = XMFLOAT2(1.f, 1.f);
    woodRootMaterial->Ks = XMFLOAT3(0.04f, 0.04f, 0.04f);
    woodRootMaterial->Ns = 32.f;
    woodRootMaterial->Metallic = 0.f;
    woodRootMaterial->Roughness = 1.f;
    woodRootMaterial->HasMetallicTex = 0u;
    woodRootMaterial->HasNormalTex = 1u;
    g_woodRootMatCBUpload->Unmap(0, nullptr);

    g_woodRootFrameCBUpload = CreateUploadBuffer(
        nullptr, static_cast<UINT64>(kFrameCount) * kSceneFrameCbSlots * kCbAlign);
    ThrowIfFailed(g_woodRootFrameCBUpload->Map(
        0, &mr, reinterpret_cast<void**>(&g_woodRootFrameCBMapped)));

    g_sceneReady = true;
    ComputeSceneMeasurements();
    return true;
}

void CreateCubes()
{
    std::vector<Obj::MeshVertex> vertices;
    std::vector<uint32_t> indices;
    vertices.reserve(kCubeCount * 24u);
    indices.reserve(kCubeCount * 36u);

    std::mt19937 random(0xC0BEEu);
    std::uniform_real_distribution<float> xDistribution(-8.0f, 8.0f);
    std::uniform_real_distribution<float> zDistribution(-5.0f, 5.0f);
    std::uniform_real_distribution<float> heightDistribution(0.0f, 8.0f);
    std::uniform_real_distribution<float> sizeDistribution(0.18f, 0.48f);
    std::uniform_real_distribution<float> colorDistribution(0.18f, 1.0f);

    const XMFLOAT3 normals[6] = {
        {1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f},
        {0.f, -1.f, 0.f}, {0.f, 0.f, 1.f}, {0.f, 0.f, -1.f}};
    const XMFLOAT3 tangents[6] = {
        {0.f, 0.f, -1.f}, {0.f, 0.f, 1.f}, {1.f, 0.f, 0.f},
        {1.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f}};
    const XMFLOAT3 bitangents[6] = {
        {0.f, 1.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, -1.f},
        {0.f, 0.f, 1.f}, {0.f, 1.f, 0.f}, {0.f, 1.f, 0.f}};
    const XMFLOAT2 uv[4] = {{0.f, 1.f}, {1.f, 1.f}, {1.f, 0.f}, {0.f, 0.f}};
    const float cornerSigns[4][2] = {{-1.f, -1.f}, {1.f, -1.f}, {1.f, 1.f}, {-1.f, 1.f}};

    g_cubeMatCBUpload = CreateUploadBuffer(nullptr, static_cast<UINT64>(kCubeCount) * kCbAlign);
    D3D12_RANGE noRead{0, 0};
    ThrowIfFailed(g_cubeMatCBUpload->Map(
        0, &noRead, reinterpret_cast<void**>(&g_cubeMatCBMapped)));

    for (UINT cube = 0; cube < kCubeCount; ++cube)
    {
        const float side = cube == 0u ? 1.20f : (cube == 1u ? 0.60f : sizeDistribution(random));
        const float half = side * 0.5f;
        const XMFLOAT3 center = cube < 2u
            ? XMFLOAT3(g_sceneCenter.x + (cube == 0u ? -1.25f : 1.25f),
                  g_particleFloorY + half + 0.02f, g_sceneCenter.z + 1.0f)
            : XMFLOAT3(xDistribution(random),
                  g_particleFloorY + half + 0.01f + heightDistribution(random),
                  zDistribution(random));

        const uint32_t cubeVertexStart = static_cast<uint32_t>(vertices.size());
        for (UINT face = 0; face < 6; ++face)
        {
            const XMFLOAT3& n = normals[face];
            const XMFLOAT3& t = tangents[face];
            const XMFLOAT3& b = bitangents[face];
            for (UINT corner = 0; corner < 4; ++corner)
            {
                const float ts = cornerSigns[corner][0];
                const float bs = cornerSigns[corner][1];
                Obj::MeshVertex vertex{};
                vertex.px = center.x + (n.x + t.x * ts + b.x * bs) * half;
                vertex.py = center.y + (n.y + t.y * ts + b.y * bs) * half;
                vertex.pz = center.z + (n.z + t.z * ts + b.z * bs) * half;
                vertex.nx = n.x;
                vertex.ny = n.y;
                vertex.nz = n.z;
                vertex.u = uv[corner].x;
                vertex.v = uv[corner].y;
                vertices.push_back(vertex);
            }
            const uint32_t base = cubeVertexStart + face * 4u;
            indices.insert(indices.end(), {base, base + 1u, base + 2u, base, base + 2u, base + 3u});
        }

        auto* material = reinterpret_cast<MatCBGPU*>(
            g_cubeMatCBMapped + static_cast<size_t>(cube) * kCbAlign);
        std::memset(material, 0, sizeof(MatCBGPU));
        material->Kd = XMFLOAT4(
            colorDistribution(random), colorDistribution(random), colorDistribution(random), 1.f);
        material->UvScale = XMFLOAT2(1.f, 1.f);
        material->Ks = XMFLOAT3(0.12f, 0.12f, 0.12f);
        material->Ns = 24.f;
        material->Metallic = 0.0f;
        material->Roughness = cube == 0u ? 1.0f : 0.55f;
        material->HasMetallicTex = 0u;
        material->HasNormalTex = cube == 0u ? 1u : 0u;
    }

    const UINT vbSize = static_cast<UINT>(vertices.size() * sizeof(Obj::MeshVertex));
    const UINT ibSize = static_cast<UINT>(indices.size() * sizeof(uint32_t));
    g_cubeVB = CreateUploadBuffer(vertices.data(), vbSize);
    g_cubeIB = CreateUploadBuffer(indices.data(), ibSize);
    g_cubeVbv = {g_cubeVB->GetGPUVirtualAddress(), vbSize, sizeof(Obj::MeshVertex)};
    g_cubeIbv = {g_cubeIB->GetGPUVirtualAddress(), ibSize, DXGI_FORMAT_R32_UINT};

    g_cubeFrameCBUpload = CreateUploadBuffer(
        nullptr, static_cast<UINT64>(kFrameCount) * kSceneFrameCbSlots * kCbAlign);
    ThrowIfFailed(g_cubeFrameCBUpload->Map(
        0, &noRead, reinterpret_cast<void**>(&g_cubeFrameCBMapped)));
}

void WriteFrameCBTo(
    UINT8* destination,
    const XMMATRIX& world,
    const XMMATRIX& viewProj,
    float timeSec,
    const XMMATRIX* previousWorld = nullptr)
{
    FrameCB data{};
    XMStoreFloat4x4(&data.World, world);
    XMStoreFloat4x4(&data.ViewProj, viewProj);
    XMStoreFloat4x4(&data.PrevWorld, previousWorld ? *previousWorld : world);
    XMStoreFloat4x4(&data.ViewProjNoJitter, g_currentViewProjNoJitter);
    XMStoreFloat4x4(&data.PrevViewProjNoJitter, g_previousViewProjNoJitter);
    data.TimeCamPos =
        XMFLOAT4(timeSec, g_camPos.x, g_camPos.y, g_camPos.z);
    // xy = UV scroll; z = sway amplitude (local OBJ units); w = sway speed scale
    data.UvAnimAndPad = XMFLOAT4(0.035f, 0.022f, 5.5f, 1.0f);
    data.PrevTimeAndPad = XMFLOAT4(g_previousAppTime, 0.0f, 0.0f, 0.0f);
    std::memcpy(destination, &data, sizeof(FrameCB));
}

UINT8* SceneFrameCbMapped(UINT frameIndex, UINT slot)
{
    return g_frameCBMapped
        + (static_cast<size_t>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

D3D12_GPU_VIRTUAL_ADDRESS SceneFrameCbAddress(UINT frameIndex, UINT slot)
{
    return g_frameCBUpload->GetGPUVirtualAddress()
        + (static_cast<UINT64>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

UINT8* CubeFrameCbMapped(UINT frameIndex, UINT slot = kGeometryFrameCbSlot)
{
    return g_cubeFrameCBMapped
        + (static_cast<size_t>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

D3D12_GPU_VIRTUAL_ADDRESS CubeFrameCbAddress(UINT frameIndex, UINT slot = kGeometryFrameCbSlot)
{
    return g_cubeFrameCBUpload->GetGPUVirtualAddress()
        + (static_cast<UINT64>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

UINT8* CerberusFrameCbMapped(UINT frameIndex, UINT slot = kGeometryFrameCbSlot)
{
    return g_cerberusFrameCBMapped
        + (static_cast<size_t>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

D3D12_GPU_VIRTUAL_ADDRESS CerberusFrameCbAddress(
    UINT frameIndex, UINT slot = kGeometryFrameCbSlot)
{
    return g_cerberusFrameCBUpload->GetGPUVirtualAddress()
        + (static_cast<UINT64>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

UINT8* WoodRootFrameCbMapped(UINT frameIndex, UINT slot = kGeometryFrameCbSlot)
{
    return g_woodRootFrameCBMapped
        + (static_cast<size_t>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

D3D12_GPU_VIRTUAL_ADDRESS WoodRootFrameCbAddress(
    UINT frameIndex, UINT slot = kGeometryFrameCbSlot)
{
    return g_woodRootFrameCBUpload->GetGPUVirtualAddress()
        + (static_cast<UINT64>(frameIndex) * kSceneFrameCbSlots + slot) * kCbAlign;
}

XMMATRIX CalcView()
{
    const XMVECTOR eye = XMLoadFloat3(&g_camPos);
    const XMVECTOR dir = XMVector3Normalize(XMVectorSet(
        sinf(g_camYaw) * cosf(g_camPitch), sinf(g_camPitch), cosf(g_camYaw) * cosf(g_camPitch), 0.0f));
    const XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    return XMMatrixLookToLH(eye, dir, up);
}

XMMATRIX CalcProj()
{
    const float aspect = static_cast<float>(g_width) / static_cast<float>((std::max)(1u, g_height));
    return XMMatrixPerspectiveFovLH(XM_PIDIV4, aspect, ShadowSystem::kCameraNear, ShadowSystem::kCameraFar);
}

XMMATRIX CalcObserverView(XMFLOAT3& observerPosition)
{
    // Stable overview of the whole 128x128 terrain. It looks at the controlled
    // camera, so WASD movement can be inspected without leaving observer mode.
    observerPosition = XMFLOAT3(92.0f, 68.0f, -92.0f);
    const XMVECTOR eye = XMLoadFloat3(&observerPosition);
    const XMVECTOR target = XMLoadFloat3(&g_camPos);
    return XMMatrixLookAtLH(eye, target, XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f));
}

XMMATRIX CalcFrustumDebugProj()
{
    const float aspect = static_cast<float>(g_width) / static_cast<float>((std::max)(1u, g_height));
    // Side planes exactly match the real camera. The displayed far plane is
    // capped so the cone remains readable in the overview.
    return XMMatrixPerspectiveFovLH(XM_PIDIV4, aspect, ShadowSystem::kCameraNear, 90.0f);
}

float Halton(uint32_t index, uint32_t base)
{
    float result = 0.0f;
    float fraction = 1.0f;
    while (index > 0)
    {
        fraction /= static_cast<float>(base);
        result += fraction * static_cast<float>(index % base);
        index /= base;
    }
    return result;
}

XMMATRIX ApplyProjectionJitter(const XMMATRIX& projection, const XMFLOAT2& jitterUv)
{
    XMMATRIX jittered = projection;
    // Row-vector DirectX projection: _31/_32 shift NDC. Y is inverted when
    // NDC is converted to texture UV, hence the negative vertical sign.
    jittered.r[2] = XMVectorAdd(
        jittered.r[2], XMVectorSet(jitterUv.x * 2.0f, -jitterUv.y * 2.0f, 0.0f, 0.0f));
    return jittered;
}

XMMATRIX CalcViewProj()
{
    return CalcView() * CalcProj();
}

XMFLOAT3 ParticleEmitterPosition()
{
    // Vertical offset of the emitter relative to the detected upper floor.
    constexpr float spawnClearance = -1.00f;
    return XMFLOAT3(
        g_sceneCenter.x, g_particleFloorY + spawnClearance, g_sceneCenter.z);
}

void UpdateCamera(float dt)
{
    if (!g_hwnd || dt <= 0.0f)
        return;

    constexpr float moveSpeed = 4.0f;
    constexpr float lookSpeed = 0.0022f;

    if ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0)
    {
        RECT cr{};
        GetClientRect(g_hwnd, &cr);
        POINT center{(cr.right - cr.left) / 2, (cr.bottom - cr.top) / 2};
        ClientToScreen(g_hwnd, &center);
        POINT cur{};
        GetCursorPos(&cur);
        if (g_camPrevRmb)
        {
            g_camYaw += static_cast<float>(cur.x - center.x) * lookSpeed;
            g_camPitch -= static_cast<float>(cur.y - center.y) * lookSpeed;
            g_camPitch = std::clamp(g_camPitch, -XM_PIDIV2 + 0.02f, XM_PIDIV2 - 0.02f);
        }
        SetCursorPos(center.x, center.y);
        g_camPrevRmb = true;

        POINT ul{0, 0};
        ClientToScreen(g_hwnd, &ul);
        POINT br{cr.right, cr.bottom};
        ClientToScreen(g_hwnd, &br);
        const RECT clip{ul.x, ul.y, br.x, br.y};
        ClipCursor(&clip);
    }
    else
    {
        ClipCursor(nullptr);
        g_camPrevRmb = false;
    }

    float moveX = 0.0f;
    float moveZ = 0.0f;
    float moveY = 0.0f;
    if ((GetAsyncKeyState('W') & 0x8000) != 0)
        moveZ += 1.0f;
    if ((GetAsyncKeyState('S') & 0x8000) != 0)
        moveZ -= 1.0f;
    if ((GetAsyncKeyState('D') & 0x8000) != 0)
        moveX += 1.0f;
    if ((GetAsyncKeyState('A') & 0x8000) != 0)
        moveX -= 1.0f;
    if ((GetAsyncKeyState(VK_SPACE) & 0x8000) != 0)
        moveY += 1.0f;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0)
        moveY -= 1.0f;

    const XMVECTOR forward = XMVector3Normalize(XMVectorSet(
        sinf(g_camYaw) * cosf(g_camPitch), sinf(g_camPitch), cosf(g_camYaw) * cosf(g_camPitch), 0.0f));
    const XMVECTOR worldUp = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const XMVECTOR right = XMVector3Normalize(XMVector3Cross(worldUp, forward));
    XMVECTOR delta =
        XMVectorScale(forward, moveZ) + XMVectorScale(right, moveX) + XMVectorScale(worldUp, moveY);
    if (XMVectorGetX(XMVector3LengthSq(delta)) > 1e-8f)
    {
        delta = XMVector3Normalize(delta);
        XMVECTOR pos = XMLoadFloat3(&g_camPos);
        pos = XMVectorAdd(pos, XMVectorScale(delta, moveSpeed * dt));
        XMStoreFloat3(&g_camPos, pos);
    }
}

bool UpdateAtmosphereControls(float dt)
{
    float azimuth = 0.0f;
    float elevation = 0.0f;
    if ((GetAsyncKeyState(VK_LEFT) & 0x8000) != 0)
        azimuth -= 0.65f * dt;
    if ((GetAsyncKeyState(VK_RIGHT) & 0x8000) != 0)
        azimuth += 0.65f * dt;
    if ((GetAsyncKeyState(VK_DOWN) & 0x8000) != 0)
        elevation -= 0.45f * dt;
    if ((GetAsyncKeyState(VK_UP) & 0x8000) != 0)
        elevation += 0.45f * dt;
    if (azimuth == 0.0f && elevation == 0.0f)
        return false;
    g_atmosphere.RotateSun(azimuth, elevation);
    return true;
}

void DrawScene(const XMMATRIX& viewProj)
{
    if (!g_sceneReady)
        return;

    ID3D12DescriptorHeap* heaps[] = {g_srvHeap.Get()};
    g_cmdList->SetDescriptorHeaps(1, heaps);
    g_cmdList->SetGraphicsRootSignature(g_rootSignature.Get());
    g_cmdList->SetPipelineState(g_pipelineGeo.Get());

    const XMMATRIX world = MeshWorldTransform();
    WriteFrameCBTo(
        SceneFrameCbMapped(g_frameIndex, kGeometryFrameCbSlot), world, viewProj, g_appTime);
    g_cmdList->SetGraphicsRootConstantBufferView(
        0, SceneFrameCbAddress(g_frameIndex, kGeometryFrameCbSlot));

    g_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_cmdList->IASetVertexBuffers(0, 1, &g_meshVbv);
    g_cmdList->IASetIndexBuffer(&g_meshIbv);

    const D3D12_GPU_DESCRIPTOR_HANDLE srvHeapStart = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
    for (const Obj::Submesh& sm : g_mesh.submeshes)
    {
        if (sm.materialIndex >= g_matSrvPairBase.size())
            continue;

        g_cmdList->SetGraphicsRootConstantBufferView(
            1, g_matCBUpload->GetGPUVirtualAddress() + static_cast<UINT64>(sm.materialIndex) * kCbAlign);

        const UINT pairBase = g_matSrvPairBase[sm.materialIndex];
        D3D12_GPU_DESCRIPTOR_HANDLE table = srvHeapStart;
        table.ptr += static_cast<SIZE_T>(pairBase) * g_srvDescriptorSize;
        g_cmdList->SetGraphicsRootDescriptorTable(2, table);
        g_cmdList->DrawIndexedInstanced(sm.indexCount, 1, sm.indexStart, 0, 0);
    }
}

void DrawCerberus(const XMMATRIX& viewProj)
{
    if (!g_cerberusVB || !g_cerberusIB || !g_cerberusMatCBUpload ||
        !g_cerberusFrameCBUpload)
        return;

    ID3D12DescriptorHeap* heaps[] = {g_srvHeap.Get()};
    g_cmdList->SetDescriptorHeaps(1, heaps);
    g_cmdList->SetGraphicsRootSignature(g_rootSignature.Get());
    g_cmdList->SetPipelineState(g_pipelineGeo.Get());

    const XMMATRIX currentWorld = CerberusWorldTransform(g_appTime);
    const XMMATRIX previousWorld = CerberusWorldTransform(g_previousAppTime);
    WriteFrameCBTo(
        CerberusFrameCbMapped(g_frameIndex), currentWorld, viewProj, g_appTime, &previousWorld);
    g_cmdList->SetGraphicsRootConstantBufferView(
        0, CerberusFrameCbAddress(g_frameIndex));
    g_cmdList->SetGraphicsRootConstantBufferView(
        1, g_cerberusMatCBUpload->GetGPUVirtualAddress());

    D3D12_GPU_DESCRIPTOR_HANDLE materialTable =
        g_srvHeap->GetGPUDescriptorHandleForHeapStart();
    materialTable.ptr +=
        static_cast<SIZE_T>(kCerberusMaterialSrvBase) * g_srvDescriptorSize;
    g_cmdList->SetGraphicsRootDescriptorTable(2, materialTable);
    g_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_cmdList->IASetVertexBuffers(0, 1, &g_cerberusVbv);
    g_cmdList->IASetIndexBuffer(&g_cerberusIbv);
    g_cmdList->DrawIndexedInstanced(
        static_cast<UINT>(g_cerberusMesh.indices.size()), 1, 0, 0, 0);
}

void DrawWoodRoot(const XMMATRIX& viewProj)
{
    if (!g_woodRootVB || !g_woodRootIB || !g_woodRootMatCBUpload ||
        !g_woodRootFrameCBUpload)
        return;

    ID3D12DescriptorHeap* heaps[] = {g_srvHeap.Get()};
    g_cmdList->SetDescriptorHeaps(1, heaps);
    g_cmdList->SetGraphicsRootSignature(g_rootSignature.Get());
    g_cmdList->SetPipelineState(g_pipelineGeo.Get());

    WriteFrameCBTo(
        WoodRootFrameCbMapped(g_frameIndex), WoodRootWorldTransform(), viewProj, g_appTime);
    g_cmdList->SetGraphicsRootConstantBufferView(
        0, WoodRootFrameCbAddress(g_frameIndex));
    g_cmdList->SetGraphicsRootConstantBufferView(
        1, g_woodRootMatCBUpload->GetGPUVirtualAddress());

    D3D12_GPU_DESCRIPTOR_HANDLE materialTable =
        g_srvHeap->GetGPUDescriptorHandleForHeapStart();
    materialTable.ptr += static_cast<SIZE_T>(kWoodMaterialSrvBase) * g_srvDescriptorSize;
    g_cmdList->SetGraphicsRootDescriptorTable(2, materialTable);
    g_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_cmdList->IASetVertexBuffers(0, 1, &g_woodRootVbv);
    g_cmdList->IASetIndexBuffer(&g_woodRootIbv);
    g_cmdList->DrawIndexedInstanced(
        static_cast<UINT>(g_woodRootMesh.indices.size()), 1, 0, 0, 0);
}

void DrawCubes(const XMMATRIX& viewProj)
{
    if (!g_cubeVB || !g_cubeIB || !g_cubeMatCBUpload)
        return;

    ID3D12DescriptorHeap* heaps[] = {g_srvHeap.Get()};
    g_cmdList->SetDescriptorHeaps(1, heaps);
    g_cmdList->SetGraphicsRootSignature(g_rootSignature.Get());
    g_cmdList->SetPipelineState(g_pipelineGeo.Get());

    WriteFrameCBTo(CubeFrameCbMapped(g_frameIndex), XMMatrixIdentity(), viewProj, g_appTime);
    g_cmdList->SetGraphicsRootConstantBufferView(
        0, CubeFrameCbAddress(g_frameIndex));
    g_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_cmdList->IASetVertexBuffers(0, 1, &g_cubeVbv);
    g_cmdList->IASetIndexBuffer(&g_cubeIbv);

    for (UINT cube = 0; cube < kCubeCount; ++cube)
    {
        UINT materialSrvBase = 0;
        D3D12_GPU_DESCRIPTOR_HANDLE materialTable =
            g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        materialTable.ptr += static_cast<SIZE_T>(materialSrvBase) * g_srvDescriptorSize;
        g_cmdList->SetGraphicsRootDescriptorTable(2, materialTable);
        g_cmdList->SetGraphicsRootConstantBufferView(
            1, g_cubeMatCBUpload->GetGPUVirtualAddress() + static_cast<UINT64>(cube) * kCbAlign);
        g_cmdList->DrawIndexedInstanced(36, 1, cube * 36u, 0, 0);
    }
}

void DrawSceneDepth(const XMMATRIX& lightViewProj, UINT cascadeIndex)
{
    if (!g_sceneReady)
        return;

    const XMMATRIX world = MeshWorldTransform();
    WriteFrameCBTo(
        SceneFrameCbMapped(g_frameIndex, cascadeIndex), world, lightViewProj, g_appTime);
    g_cmdList->SetGraphicsRootConstantBufferView(
        0, SceneFrameCbAddress(g_frameIndex, cascadeIndex));

    g_cmdList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_cmdList->IASetVertexBuffers(0, 1, &g_meshVbv);
    g_cmdList->IASetIndexBuffer(&g_meshIbv);

    for (const Obj::Submesh& sm : g_mesh.submeshes)
    {
        if (sm.materialIndex >= g_matSrvPairBase.size())
            continue;
        g_cmdList->SetGraphicsRootConstantBufferView(
            1, g_matCBUpload->GetGPUVirtualAddress() + static_cast<UINT64>(sm.materialIndex) * kCbAlign);
        g_cmdList->DrawIndexedInstanced(sm.indexCount, 1, sm.indexStart, 0, 0);
    }

    if (g_cerberusVB && g_cerberusIB && g_cerberusMatCBUpload &&
        g_cerberusFrameCBUpload)
    {
        WriteFrameCBTo(
            CerberusFrameCbMapped(g_frameIndex, cascadeIndex), CerberusWorldTransform(),
            lightViewProj, g_appTime);
        g_cmdList->SetGraphicsRootConstantBufferView(
            0, CerberusFrameCbAddress(g_frameIndex, cascadeIndex));
        g_cmdList->SetGraphicsRootConstantBufferView(
            1, g_cerberusMatCBUpload->GetGPUVirtualAddress());
        g_cmdList->IASetVertexBuffers(0, 1, &g_cerberusVbv);
        g_cmdList->IASetIndexBuffer(&g_cerberusIbv);
        g_cmdList->DrawIndexedInstanced(
            static_cast<UINT>(g_cerberusMesh.indices.size()), 1, 0, 0, 0);
    }

    if (g_woodRootVB && g_woodRootIB && g_woodRootMatCBUpload &&
        g_woodRootFrameCBUpload)
    {
        WriteFrameCBTo(
            WoodRootFrameCbMapped(g_frameIndex, cascadeIndex), WoodRootWorldTransform(),
            lightViewProj, g_appTime);
        g_cmdList->SetGraphicsRootConstantBufferView(
            0, WoodRootFrameCbAddress(g_frameIndex, cascadeIndex));
        g_cmdList->SetGraphicsRootConstantBufferView(
            1, g_woodRootMatCBUpload->GetGPUVirtualAddress());
        g_cmdList->IASetVertexBuffers(0, 1, &g_woodRootVbv);
        g_cmdList->IASetIndexBuffer(&g_woodRootIbv);
        g_cmdList->DrawIndexedInstanced(
            static_cast<UINT>(g_woodRootMesh.indices.size()), 1, 0, 0, 0);
    }

    // The cube field is part of the visible scene, so it must also be present
    // in every cascade. It was previously missing from the shadow map.
    if (!g_cubeVB || !g_cubeIB || !g_cubeMatCBUpload)
        return;
    WriteFrameCBTo(
        CubeFrameCbMapped(g_frameIndex, cascadeIndex),
        XMMatrixIdentity(), lightViewProj, g_appTime);
    g_cmdList->SetGraphicsRootConstantBufferView(
        0, CubeFrameCbAddress(g_frameIndex, cascadeIndex));
    g_cmdList->IASetVertexBuffers(0, 1, &g_cubeVbv);
    g_cmdList->IASetIndexBuffer(&g_cubeIbv);
    // ShadowVS only needs the animation flag from the material; all cubes are
    // static, so the entire concatenated index buffer is one shadow draw.
    g_cmdList->SetGraphicsRootConstantBufferView(1, g_cubeMatCBUpload->GetGPUVirtualAddress());
    g_cmdList->DrawIndexedInstanced(kCubeCount * 36u, 1, 0, 0, 0);
}

void DrawFrame(float dt)
{
    g_frameIndex = g_swapChain->GetCurrentBackBufferIndex();

    const UINT64 fenceToWait = g_frameFenceValues[g_frameIndex];
    if (g_fence->GetCompletedValue() < fenceToWait)
    {
        ThrowIfFailed(g_fence->SetEventOnCompletion(fenceToWait, g_fenceEvent));
        WaitForSingleObject(g_fenceEvent, INFINITE);
    }

    const XMFLOAT3 previousCameraPosition = g_camPos;
    const float previousCameraYaw = g_camYaw;
    const float previousCameraPitch = g_camPitch;
    UpdateCamera(dt);
    if (UpdateAtmosphereControls(dt))
        g_temporalAA.Invalidate();
    if (dt > 0.0f)
    {
        const XMVECTOR cameraDelta = XMVectorSubtract(
            XMLoadFloat3(&g_camPos), XMLoadFloat3(&previousCameraPosition));
        const float linearSpeed = XMVectorGetX(XMVector3Length(cameraDelta)) / dt;
        const float yawDelta = g_camYaw - previousCameraYaw;
        const float pitchDelta = g_camPitch - previousCameraPitch;
        if (XMVectorGetX(XMVector3Length(cameraDelta)) > 5.0f ||
            std::abs(yawDelta) > 0.75f || std::abs(pitchDelta) > 0.75f)
            g_temporalAA.Invalidate();
        const float angularSpeed = std::sqrt(yawDelta * yawDelta + pitchDelta * pitchDelta) / dt;
        // Camera rotation is motion too. Convert radians/s to an equivalent
        // linear speed so looking around also drives the post-process effect.
        const float cameraSpeed = linearSpeed + angularSpeed * 2.0f;
        const float smoothing = 1.0f - std::exp(-10.0f * dt);
        g_smoothedCameraSpeed += (cameraSpeed - g_smoothedCameraSpeed) * smoothing;
    }
    g_previousAppTime = g_appTime;
    g_appTime += dt;

    // The controlled camera always defines terrain LOD and culling. In the
    // observer mode only the render camera changes, which makes the rejected
    // part of the terrain and the controlled-camera frustum visible together.
    const XMMATRIX cullingView = CalcView();
    const XMMATRIX cullingProj = CalcProj();
    XMFLOAT3 renderCameraPosition = g_camPos;
    const XMMATRIX view = g_observerCamera
        ? CalcObserverView(renderCameraPosition)
        : cullingView;
    const XMMATRIX proj = cullingProj;
    g_currentViewProjNoJitter = view * proj;
    g_previousJitterUv = g_currentJitterUv;
    if (g_temporalAA.Enabled())
    {
        const uint32_t sampleIndex = (g_temporalSample++ % 16u) + 1u;
        g_currentJitterUv = XMFLOAT2(
            (Halton(sampleIndex, 2) - 0.5f) / static_cast<float>((std::max)(1u, g_width)),
            (Halton(sampleIndex, 3) - 0.5f) / static_cast<float>((std::max)(1u, g_height)));
    }
    else
    {
        g_currentJitterUv = XMFLOAT2(0.0f, 0.0f);
        g_previousJitterUv = g_currentJitterUv;
    }
    if (g_temporalSample <= 1u)
        g_previousViewProjNoJitter = g_currentViewProjNoJitter;
    const XMMATRIX jitteredProj = ApplyProjectionJitter(proj, g_currentJitterUv);
    const XMMATRIX viewProj = view * jitteredProj;

    // Keep direct light, cascaded shadows and the atmospheric sun disc in the
    // same world-space direction.
    g_renderSys.SetSunDirectionToSun(g_atmosphere.SunDirectionToSun());

    g_shadowSys.UpdateCascades(
        g_frameIndex, view, proj, renderCameraPosition,
        g_renderSys.SunDirection(), g_sceneCenter, g_sceneRadius);

    ThrowIfFailed(g_cmdAlloc[g_frameIndex]->Reset());
    ThrowIfFailed(g_cmdList->Reset(g_cmdAlloc[g_frameIndex].Get(), g_pipelineGeo.Get()));

    ID3D12DescriptorHeap* heaps[] = {g_srvHeap.Get()};
    g_cmdList->SetDescriptorHeaps(1, heaps);

    UINT shadowCascade = 0;
    g_shadowSys.DrawShadowPass(g_cmdList.Get(), [&shadowCascade](const XMMATRIX& lightViewProj) {
        DrawSceneDepth(lightViewProj, shadowCascade++);
    });
    g_shadowSys.TransitionToShaderResource(g_cmdList.Get());

    GBuffer& gb = g_renderSys.GBufferTargets();
    gb.TransitionToRenderTargets(g_cmdList.Get());

    const float gbClearRgb[] = {0.06f, 0.07f, 0.10f};
    gb.ClearAndSetAsRenderTarget(g_cmdList.Get(), gbClearRgb);

    D3D12_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(g_width);
    viewport.Height = static_cast<float>(g_height);
    viewport.MaxDepth = 1.0f;
    D3D12_RECT scissor{0, 0, static_cast<LONG>(g_width), static_cast<LONG>(g_height)};
    g_cmdList->RSSetViewports(1, &viewport);
    g_cmdList->RSSetScissorRects(1, &scissor);

    // Sponza always uses the original vertex/index pipeline.
    DrawScene(viewProj);
    DrawCerberus(viewProj);
    UpdateMeshPipelineLod(renderCameraPosition);
    MeshPipelineSystem& activeMeshPipeline =
        MeshPipelineForLod(g_activeMeshPipelineLod);
    if (activeMeshPipeline.Ready())
    {
        D3D12_GPU_DESCRIPTOR_HANDLE meshObjectTextures =
            g_srvHeap->GetGPUDescriptorHandleForHeapStart();
        const XMMATRIX meshObjectWorld = MeshPipelineObjectWorldTransform();
        activeMeshPipeline.Draw(
            g_meshCmdList.Get(), g_srvHeap.Get(), g_frameIndex,
            meshObjectWorld, meshObjectWorld, viewProj,
            g_currentViewProjNoJitter, g_previousViewProjNoJitter,
            meshObjectTextures, g_colorMeshlets, g_singleMeshlet, g_selectedMeshlet);
    }
    DrawWoodRoot(viewProj);
    DrawCubes(viewProj);
    g_terrainSys.Draw(
        g_cmdList.Get(), g_frameIndex, view, jitteredProj,
        g_currentViewProjNoJitter, g_previousViewProjNoJitter, g_height,
        renderCameraPosition, cullingView, cullingProj, g_camPos);
    g_particleSys.UpdateAndDraw(
        g_cmdList.Get(), g_srvHeap.Get(), g_frameIndex, dt, g_appTime, view, viewProj,
        renderCameraPosition, ParticleEmitterPosition(), g_particleFloorY);

    gb.TransitionToShaderResource(g_cmdList.Get());

    // The G-buffer now contains world positions and normals. DXR uses those
    // exact visible surface points as shadow-ray origins. Cerberus changes its
    // world matrix every frame, so the TLAS is updated before tracing.
    if (g_rayTracing.Ready())
    {
        const std::array<XMMATRIX, 4> rtTransforms = {
            MeshWorldTransform(),
            CerberusWorldTransform(g_appTime),
            WoodRootWorldTransform(),
            XMMatrixIdentity()};
        g_rayTracing.UpdateAndDispatch(
            g_cmdList.Get(), g_srvHeap.Get(), g_frameIndex,
            rtTransforms.data(), static_cast<UINT>(rtTransforms.size()),
            g_atmosphere.SunDirectionToSun(),
            g_rayTracedShadowMode, g_rtSourceAngularRadius,
            g_rtSamplesPerPixel);
    }

    ComPtr<ID3D12Resource> backBuffer = g_renderTargets[g_frameIndex];
    const D3D12_RESOURCE_STATES rtBefore =
        g_swapSeenPresent[g_frameIndex] ? D3D12_RESOURCE_STATE_PRESENT : D3D12_RESOURCE_STATE_COMMON;
    D3D12_RESOURCE_BARRIER toRt = MakeTransition(backBuffer.Get(), rtBefore, D3D12_RESOURCE_STATE_RENDER_TARGET);
    g_cmdList->ResourceBarrier(1, &toRt);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(g_frameIndex) * g_rtvDescriptorSize;

    g_renderSys.UploadFrameConstants(g_frameIndex, renderCameraPosition, g_width, g_height);
    g_renderSys.SetRayTracingShadowSettings(
        g_rayTracing.Ready() ? static_cast<UINT>(g_rayTracedShadowMode) : 0u,
        g_rayTracing.Ready() && g_rayTracedVisibilityDebug,
        g_rtSourceAngularRadius,
        g_rtSamplesPerPixel);
    // Motion-vector inspection is a temporal diagnostic pass, but it must be
    // available with accumulation/jitter disabled as required by the lab.
    const bool runTemporalPass =
        g_temporalAA.Enabled() || g_temporalAA.MotionDebugEnabled();
    const D3D12_CPU_DESCRIPTOR_HANDLE lightingRtv =
        g_atmosphere.BeginScene(g_cmdList.Get());
    g_renderSys.DrawLightingPass(
        g_cmdList.Get(), g_srvHeap.Get(), g_shadowSys, lightingRtv, g_width, g_height);
    const D3D12_CPU_DESCRIPTOR_HANDLE atmosphereOutputRtv = runTemporalPass
        ? g_temporalAA.BeginCurrent(g_cmdList.Get())
        : rtv;
    g_atmosphere.Apply(
        g_cmdList.Get(), g_srvHeap.Get(), atmosphereOutputRtv, kDepthSrv,
        g_frameIndex, viewProj, renderCameraPosition, g_width, g_height);
    if (runTemporalPass)
        g_temporalAA.Resolve(
            g_cmdList.Get(), g_srvHeap.Get(), rtv, kMotionSrv, kDepthSrv,
            g_currentJitterUv, g_previousJitterUv);
    if (g_observerCamera)
    {
        // Overlay is intentionally drawn after TAA so the thin diagnostic
        // lines are not blurred or accumulated into history.
        // Resolve binds the back buffer and history simultaneously; restore a
        // single RTV because the line pipeline writes only to the back buffer.
        g_cmdList->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        g_frustumDebug.Draw(
            g_cmdList.Get(), g_frameIndex, view * proj,
            cullingView * CalcFrustumDebugProj());
    }

    D3D12_RESOURCE_BARRIER toPresent =
        MakeTransition(backBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    g_cmdList->ResourceBarrier(1, &toPresent);
    g_swapSeenPresent[g_frameIndex] = true;

    ThrowIfFailed(g_cmdList->Close());
    ID3D12CommandList* lists[] = {g_cmdList.Get()};
    g_queue->ExecuteCommandLists(1, lists);
    ThrowIfFailed(g_swapChain->Present(1, 0));

    static float titleUpdateAt = 0.0f;
    if (g_appTime >= titleUpdateAt)
    {
        titleUpdateAt = g_appTime + 0.25f;
        const TerrainSystem::Stats& stats = g_terrainSys.LastStats();
        const wchar_t* rtMode = g_rayTracedShadowMode == RayTracedShadowMode::Disabled
            ? L"NONE"
            : (g_rayTracedShadowMode == RayTracedShadowMode::Hard ? L"HARD" : L"SOFT");
        wchar_t title[1024]{};
        swprintf_s(
            title,
            L"CG2 | Mesh [%s LOD%u] | K colors [%s] | N single [%s:%u] | vertices %u | triangles %u | meshlets %u | DXR [%s] | F1/F2/F3 shadow [%s] | J mask [%s] | +/- %.2f deg | rays %u | TAA [%s] | O atmosphere [%s] | B objects [%s] | G %s | R %.1f | Mie %.1f | F observer [%s] | V wire [%s] | C culling [%s] | nodes %u | terrain triangles %u | culled %u",
            activeMeshPipeline.Ready() ? L"READY" : L"OFF",
            g_activeMeshPipelineLod,
            g_colorMeshlets ? L"ON" : L"OFF",
            g_singleMeshlet ? L"ON" : L"OFF",
            g_selectedMeshlet,
            activeMeshPipeline.VertexCount(),
            activeMeshPipeline.SourceTriangleCount(),
            activeMeshPipeline.MeshletCount(),
            g_rayTracing.Ready() ? L"READY" : L"OFF",
            rtMode,
            g_rayTracedVisibilityDebug ? L"ON" : L"OFF",
            XMConvertToDegrees(g_rtSourceAngularRadius),
            g_rtSamplesPerPixel,
            g_temporalAA.Enabled() ? L"ON" : L"OFF",
            g_atmosphere.Enabled() ? L"ON" : L"OFF",
            g_atmosphere.ObjectAerialPerspectiveEnabled() ? L"ON" : L"OFF",
            g_atmosphere.CurrentPreset() == AtmosphereSystem::Preset::Clean
                ? L"clean" : L"dirty",
            g_atmosphere.RayleighStrength(),
            g_atmosphere.MieStrength(),
            g_observerCamera ? L"ON" : L"OFF",
            g_terrainSys.WireframeEnabled() ? L"ON" : L"OFF",
            g_terrainSys.CullingEnabled() ? L"ON" : L"OFF",
            stats.submittedNodes,
            stats.submittedTriangles,
            stats.culledSubtrees);
        SetWindowTextW(g_hwnd, title);
    }

    const UINT64 signalValue = ++g_fenceValue;
    ThrowIfFailed(g_queue->Signal(g_fence.Get(), signalValue));
    g_frameFenceValues[g_frameIndex] = signalValue;
    g_previousViewProjNoJitter = g_currentViewProjNoJitter;
}

void InitD3D(HWND hwnd)
{
    UINT dxgiFactoryFlags = 0;
#ifdef _DEBUG
    ComPtr<ID3D12Debug> debugController;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController))))
    {
        debugController->EnableDebugLayer();
        dxgiFactoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
    }
#endif
    ThrowIfFailed(CreateDXGIFactory2(dxgiFactoryFlags, IID_PPV_ARGS(&g_factory)));

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; g_factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i)
    {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            continue;
        ComPtr<ID3D12Device5> candidate;
        if (SUCCEEDED(D3D12CreateDevice(
                adapter.Get(), D3D_FEATURE_LEVEL_12_1,
                IID_PPV_ARGS(&candidate))))
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options{};
            if (SUCCEEDED(candidate->CheckFeatureSupport(
                    D3D12_FEATURE_D3D12_OPTIONS5,
                    &options, sizeof(options))) &&
                options.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0)
            {
                g_rayTracingTier = options.RaytracingTier;
                g_device = candidate;
                D3D12_FEATURE_DATA_D3D12_OPTIONS7 meshOptions{};
                if (SUCCEEDED(candidate->CheckFeatureSupport(
                        D3D12_FEATURE_D3D12_OPTIONS7,
                        &meshOptions, sizeof(meshOptions))))
                    g_meshShaderTier = meshOptions.MeshShaderTier;
                break;
            }
        }
        adapter.Reset();
    }
    if (!g_device)
    {
        MessageBoxW(
            hwnd,
            L"Не найден GPU с Feature Level 12_1 и поддержкой DXR 1.0.",
            L"DirectX Raytracing", MB_OK | MB_ICONERROR);
        ThrowIfFailed(E_NOINTERFACE);
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ThrowIfFailed(g_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&g_queue)));

    DXGI_SWAP_CHAIN_DESC1 swapDesc{};
    swapDesc.Width = g_width;
    swapDesc.Height = g_height;
    swapDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    swapDesc.SampleDesc.Count = 1;
    swapDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swapDesc.BufferCount = kFrameCount;
    swapDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> swapChain1;
    ThrowIfFailed(g_factory->CreateSwapChainForHwnd(
        g_queue.Get(), hwnd, &swapDesc, nullptr, nullptr, &swapChain1));
    ThrowIfFailed(swapChain1.As(&g_swapChain));
    ThrowIfFailed(g_factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER));

    g_rtvDescriptorSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc{};
    rtvHeapDesc.NumDescriptors = kFrameCount;
    rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    ThrowIfFailed(g_device->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&g_rtvHeap)));
    CreateRtv();

    D3D12_DESCRIPTOR_HEAP_DESC dsvHeapDesc{};
    dsvHeapDesc.NumDescriptors = 1;
    dsvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    ThrowIfFailed(g_device->CreateDescriptorHeap(&dsvHeapDesc, IID_PPV_ARGS(&g_dsvHeap)));
    CreateDepth();

    for (UINT i = 0; i < kFrameCount; ++i)
        ThrowIfFailed(g_device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_cmdAlloc[i])));
    ThrowIfFailed(g_device->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_cmdAlloc[0].Get(), nullptr, IID_PPV_ARGS(&g_cmdList)));
    // ID3D12GraphicsCommandList6 adds DispatchMesh. The base command list is
    // still kept as interface 4 because DXR uses DispatchRays from that level.
    g_cmdList.As(&g_meshCmdList);
    ThrowIfFailed(g_cmdList->Close());

    ThrowIfFailed(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)));
    g_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_fenceEvent)
        ThrowIfFailed(HRESULT_FROM_WIN32(GetLastError()));

    CreateFrameCB();
    CreateSrvHeap();
    CreateGeometryPipeline();
    g_renderSys.Init(
        g_device.Get(),
        g_width,
        g_height,
        g_srvHeap.Get(),
        kDeferredSrvBase,
        kShadowSrvBase,
        kIblSrvBase,
        g_srvDescriptorSize,
        DeferredShaderPath().c_str());
    g_renderSys.GBufferTargets().CreateMotionVectorSrv(
        g_device.Get(), g_srvHeap.Get(), kMotionSrv, g_srvDescriptorSize);
    g_renderSys.GBufferTargets().CreateDepthSrv(
        g_device.Get(), g_srvHeap.Get(), kDepthSrv, g_srvDescriptorSize);
    g_temporalAA.Init(
        g_device.Get(), g_width, g_height, g_srvHeap.Get(),
        kTaaCurrentSrv, kTaaHistorySrv0, kTaaHistorySrv1,
        g_srvDescriptorSize, TemporalShaderPath().c_str());
    g_atmosphere.Init(
        g_device.Get(), g_width, g_height, g_srvHeap.Get(),
        kAtmosphereSceneSrv, g_srvDescriptorSize, AtmosphereShaderPath().c_str());
    std::wstring frustumDebugError;
    if (!g_frustumDebug.Init(
            g_device.Get(), FrustumDebugShaderPath().c_str(), frustumDebugError))
        MessageBoxW(g_hwnd, frustumDebugError.c_str(), L"Frustum debug", MB_OK | MB_ICONERROR);
    g_shadowSys.Init(
        g_device.Get(),
        g_srvHeap.Get(),
        kShadowSrvBase,
        g_srvDescriptorSize,
        DeferredShaderPath().c_str());
    if (kPostProcessEnabled)
    {
        g_postProcessSys.Init(
            g_device.Get(), g_width, g_height, g_srvHeap.Get(), kPostProcessSrvBase,
            g_srvDescriptorSize, PostProcessShaderPath().c_str());
    }
    LoadScene();
    CreateCubes();

    std::wstring terrainError;
    const std::filesystem::path highDirectory = FindHighDirectory();
    if (highDirectory.empty() ||
        !g_terrainSys.Init(g_device.Get(), highDirectory, TerrainShaderPath().c_str(), terrainError))
    {
        if (terrainError.empty())
            terrainError = L"Не найден полный набор карт в каталоге High";
        MessageBoxW(g_hwnd, terrainError.c_str(), L"Terrain", MB_OK | MB_ICONERROR);
    }

    // Particle buffers live in the default heap, so their initial contents and
    // Append/Consume counters are uploaded once through the command list.
    ThrowIfFailed(g_cmdAlloc[0]->Reset());
    ThrowIfFailed(g_cmdList->Reset(g_cmdAlloc[0].Get(), nullptr));
    std::wstring meshPipelineError;
    auto initMeshLod = [&](MeshPipelineSystem& system,
                           const Obj::LoadedMesh& mesh,
                           UINT srvBase,
                           const wchar_t* name) {
        std::wstring error;
        if (system.Init(
                g_device.Get(), g_cmdList.Get(), g_meshCmdList.Get(),
                g_srvHeap.Get(), srvBase, g_srvDescriptorSize,
                mesh.vertices, mesh.indices, mesh.submeshes, mesh.materials,
                g_meshPipelineMaterialSrvIndices,
                MeshPipelineShaderPath().c_str(), error))
            return true;
        meshPipelineError = name;
        meshPipelineError += L": ";
        meshPipelineError += error;
        return false;
    };
    const bool meshLodsReady =
        initMeshLod(g_meshPipeline, g_meshPipelineMesh,
            kMeshPipelineSrvBase, L"LOD0") &&
        initMeshLod(g_meshPipelineLod1, g_meshPipelineLod1Mesh,
            kMeshPipelineSrvBase + 4u, L"LOD1") &&
        initMeshLod(g_meshPipelineLod2, g_meshPipelineLod2Mesh,
            kMeshPipelineSrvBase + 8u, L"LOD2");
    if (!meshLodsReady)
    {
        MessageBoxW(
            hwnd, meshPipelineError.c_str(),
            L"Mesh Pipeline", MB_OK | MB_ICONWARNING);
    }
    g_particleSys.Init(
        g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(), kParticleSrvBase,
        g_srvDescriptorSize, ParticleShaderPath().c_str(), ParticleEmitterPosition());
    std::wstring rayTracingError;
    std::array<RayTracingGeometryInput, 4> rtGeometry{};
    auto fillRtGeometry = [](
        RayTracingGeometryInput& destination,
        ID3D12Resource* vertexBuffer,
        const D3D12_VERTEX_BUFFER_VIEW& vbv,
        ID3D12Resource* indexBuffer,
        const D3D12_INDEX_BUFFER_VIEW& ibv,
        const XMMATRIX& localToWorld) {
        destination.VertexBuffer = vertexBuffer->GetGPUVirtualAddress();
        destination.VertexCount = vbv.SizeInBytes / vbv.StrideInBytes;
        destination.VertexStride = vbv.StrideInBytes;
        destination.IndexBuffer = indexBuffer->GetGPUVirtualAddress();
        destination.IndexCount = ibv.SizeInBytes /
            (ibv.Format == DXGI_FORMAT_R16_UINT ? sizeof(uint16_t) : sizeof(uint32_t));
        destination.IndexFormat = ibv.Format;
        XMStoreFloat4x4(&destination.LocalToWorld, localToWorld);
    };
    const bool rtGeometryReady =
        g_meshVB && g_meshIB && g_cerberusVB && g_cerberusIB &&
        g_woodRootVB && g_woodRootIB && g_cubeVB && g_cubeIB;
    if (rtGeometryReady)
    {
        fillRtGeometry(rtGeometry[0], g_meshVB.Get(), g_meshVbv,
            g_meshIB.Get(), g_meshIbv, MeshWorldTransform());
        fillRtGeometry(rtGeometry[1], g_cerberusVB.Get(), g_cerberusVbv,
            g_cerberusIB.Get(), g_cerberusIbv, CerberusWorldTransform());
        fillRtGeometry(rtGeometry[2], g_woodRootVB.Get(), g_woodRootVbv,
            g_woodRootIB.Get(), g_woodRootIbv, WoodRootWorldTransform());
        fillRtGeometry(rtGeometry[3], g_cubeVB.Get(), g_cubeVbv,
            g_cubeIB.Get(), g_cubeIbv, XMMatrixIdentity());
    }
    else
    {
        rayTracingError = L"Не все vertex/index buffers сцены готовы для DXR.";
    }

    if (!rtGeometryReady || !g_rayTracing.Init(
            g_device.Get(), g_cmdList.Get(), g_srvHeap.Get(),
            kRayTracingTlasSrv, kRayTracingOutputUav, kRayTracingOutputSrv,
            kDeferredSrvBase + 2u, kDeferredSrvBase + 1u,
            g_srvDescriptorSize, g_width, g_height,
            rtGeometry.data(), static_cast<UINT>(rtGeometry.size()),
            RayTracingShaderPath().c_str(), rayTracingError))
    {
        MessageBoxW(
            hwnd, rayTracingError.c_str(),
            L"DirectX Raytracing", MB_OK | MB_ICONERROR);
    }
    ExecuteCommandList();
    g_meshPipeline.ReleaseUploadResources();
    g_meshPipelineLod1.ReleaseUploadResources();
    g_meshPipelineLod2.ReleaseUploadResources();
    g_particleSys.ReleaseUploadResources();
    g_rayTracing.ReleaseBuildResources();
}

void ShutdownD3D()
{
    WaitForGpu();
    if (g_fenceEvent)
    {
        CloseHandle(g_fenceEvent);
        g_fenceEvent = nullptr;
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE)
            g_running = false;
        if ((lp & (1LL << 30)) == 0)
        {
            if (wp == VK_F1 || wp == VK_F2 || wp == VK_F3)
            {
                g_rayTracedShadowMode = wp == VK_F1
                    ? RayTracedShadowMode::Disabled
                    : (wp == VK_F2 ? RayTracedShadowMode::Hard : RayTracedShadowMode::Soft);
                g_temporalAA.Invalidate();
                g_temporalSample = 0;
            }
            else if (wp == 'J')
            {
                g_rayTracedVisibilityDebug = !g_rayTracedVisibilityDebug;
                g_temporalAA.Invalidate();
            }
            else if (wp == 'K')
            {
                g_colorMeshlets = !g_colorMeshlets;
                g_temporalAA.Invalidate();
            }
            else if (wp == 'N')
            {
                g_singleMeshlet = !g_singleMeshlet;
                g_temporalAA.Invalidate();
            }
            else if ((wp == VK_OEM_COMMA || wp == VK_OEM_PERIOD) &&
                     MeshPipelineForLod(g_activeMeshPipelineLod).MeshletCount() > 0)
            {
                const UINT count =
                    MeshPipelineForLod(g_activeMeshPipelineLod).MeshletCount();
                g_selectedMeshlet = wp == VK_OEM_PERIOD
                    ? (g_selectedMeshlet + 1u) % count
                    : (g_selectedMeshlet + count - 1u) % count;
                g_temporalAA.Invalidate();
            }
            else if (wp == VK_OEM_MINUS || wp == VK_SUBTRACT ||
                     wp == VK_OEM_PLUS || wp == VK_ADD)
            {
                const float step = XMConvertToRadians(0.25f);
                const bool increase = wp == VK_OEM_PLUS || wp == VK_ADD;
                g_rtSourceAngularRadius = std::clamp(
                    g_rtSourceAngularRadius + (increase ? step : -step),
                    XMConvertToRadians(0.05f), XMConvertToRadians(5.0f));
                g_temporalAA.Invalidate();
                g_temporalSample = 0;
            }
            else if (wp == 'V')
                g_terrainSys.ToggleWireframe();
            else if (wp == 'C')
                g_terrainSys.ToggleCulling();
            else if (wp == 'T')
            {
                g_temporalAA.Toggle();
                g_temporalSample = 0;
                g_currentJitterUv = XMFLOAT2(0.0f, 0.0f);
                g_previousJitterUv = XMFLOAT2(0.0f, 0.0f);
            }
            else if (wp == 'M')
                g_temporalAA.ToggleMotionDebug();
            else if (wp == 'H')
                g_temporalAA.ToggleHistoryClamping();
            else if (wp == 'F')
            {
                g_observerCamera = !g_observerCamera;
                g_temporalAA.Invalidate();
                g_temporalSample = 0;
            }
            else if (wp == 'O')
            {
                g_atmosphere.ToggleEnabled();
                g_temporalAA.Invalidate();
            }
            else if (wp == 'B')
            {
                g_atmosphere.ToggleObjectAerialPerspective();
                g_temporalAA.Invalidate();
            }
            else if (wp == 'G')
            {
                g_atmosphere.CyclePreset();
                g_temporalAA.Invalidate();
            }
            else if (wp == '1' || wp == '2')
            {
                g_atmosphere.AdjustRayleigh(wp == '1' ? -0.1f : 0.1f);
                g_temporalAA.Invalidate();
            }
            else if (wp == '3' || wp == '4')
            {
                g_atmosphere.AdjustMie(wp == '3' ? -0.2f : 0.2f);
                g_temporalAA.Invalidate();
            }
        }
        return 0;
    case WM_SIZE:
        if (g_swapChain && wp != SIZE_MINIMIZED)
            ResizeSwapChain(LOWORD(lp), HIWORD(lp));
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    const HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(coHr) && coHr != RPC_E_CHANGED_MODE)
        return static_cast<int>(coHr);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = L"SecondSemCG_Sponza";
    RegisterClassExW(&wc);

    RECT windowRect{0, 0, static_cast<LONG>(kClientW), static_cast<LONG>(kClientH)};
    AdjustWindowRect(&windowRect, WS_OVERLAPPEDWINDOW, FALSE);

    g_hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"SecondSem CG — Sponza: текстуры, MTL, тайлинг, UV-анимация", WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, windowRect.right - windowRect.left, windowRect.bottom - windowRect.top,
        nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd)
        return static_cast<int>(HRESULT_FROM_WIN32(GetLastError()));

    InitD3D(g_hwnd);
    ShowWindow(g_hwnd, SW_SHOW);
    UpdateWindow(g_hwnd);

    MSG msg{};
    while (g_running)
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
                g_running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!g_running)
            break;

        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (g_qpcFreq.QuadPart == 0)
            QueryPerformanceFrequency(&g_qpcFreq);
        float dt = static_cast<float>(now.QuadPart - g_qpcLast.QuadPart) /
                   static_cast<float>(g_qpcFreq.QuadPart);
        g_qpcLast = now;
        if (dt > 0.1f)
            dt = 0.1f;
        DrawFrame(dt);
    }

    ShutdownD3D();
    DestroyWindow(g_hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (SUCCEEDED(coHr))
        CoUninitialize();
    return static_cast<int>(msg.wParam);
}
