#include "AtmosphereSystem.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3dcompiler.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "d3dcompiler.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
void Check(HRESULT result, const wchar_t* message)
{
    if (SUCCEEDED(result))
        return;
    MessageBoxW(nullptr, message, L"Atmosphere", MB_OK | MB_ICONERROR);
    std::exit(static_cast<int>(result));
}

D3D12_RESOURCE_BARRIER Transition(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    return barrier;
}

ComPtr<ID3DBlob> Compile(const wchar_t* path, const char* entry, const char* target)
{
    ComPtr<ID3DBlob> shader;
    ComPtr<ID3DBlob> errors;
    UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
    flags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#endif
    const HRESULT result = D3DCompileFromFile(
        path, nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry, target, flags, 0, &shader, &errors);
    if (FAILED(result) && errors)
        OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
    Check(result, L"Не удалось скомпилировать Atmosphere.hlsl");
    return shader;
}

ComPtr<ID3D12Resource> CreateUploadBuffer(ID3D12Device* device, UINT64 size)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> result;
    Check(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&result)),
        L"Не удалось создать constant buffer атмосферы");
    return result;
}
} // namespace

void AtmosphereSystem::CreatePipeline(ID3D12Device* device, const wchar_t* shaderPath)
{
    D3D12_DESCRIPTOR_RANGE ranges[2]{};
    D3D12_ROOT_PARAMETER parameters[3]{};
    for (UINT index = 0; index < 2; ++index)
    {
        ranges[index].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[index].NumDescriptors = 1;
        ranges[index].BaseShaderRegister = index;
        ranges[index].OffsetInDescriptorsFromTableStart = 0;
        parameters[index].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[index].DescriptorTable.NumDescriptorRanges = 1;
        parameters[index].DescriptorTable.pDescriptorRanges = &ranges[index];
        parameters[index].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[2].Descriptor.ShaderRegister = 0;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ShaderRegister = 0;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC rootDescription{};
    rootDescription.NumParameters = _countof(parameters);
    rootDescription.pParameters = parameters;
    rootDescription.NumStaticSamplers = 1;
    rootDescription.pStaticSamplers = &sampler;
    rootDescription.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> errors;
    Check(D3D12SerializeRootSignature(
        &rootDescription, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &errors),
        L"Не удалось сериализовать root signature атмосферы");
    Check(device->CreateRootSignature(
        0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
        IID_PPV_ARGS(&m_rootSignature)),
        L"Не удалось создать root signature атмосферы");

    const ComPtr<ID3DBlob> vertexShader = Compile(shaderPath, "AtmosphereVS", "vs_5_0");
    const ComPtr<ID3DBlob> pixelShader = Compile(shaderPath, "AtmospherePS", "ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = m_rootSignature.Get();
    pipeline.VS = {vertexShader->GetBufferPointer(), vertexShader->GetBufferSize()};
    pipeline.PS = {pixelShader->GetBufferPointer(), pixelShader->GetBufferSize()};
    pipeline.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pipeline.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pipeline.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pipeline.DepthStencilState.DepthEnable = FALSE;
    pipeline.SampleMask = UINT_MAX;
    pipeline.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pipeline.NumRenderTargets = 1;
    pipeline.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pipeline.SampleDesc.Count = 1;
    Check(device->CreateGraphicsPipelineState(&pipeline, IID_PPV_ARGS(&m_pipeline)),
        L"Не удалось создать PSO атмосферы");
}

void AtmosphereSystem::CreateSceneTarget(
    ID3D12Device* device,
    UINT width,
    UINT height,
    ID3D12DescriptorHeap* srvHeap)
{
    m_sceneColor.Reset();
    m_width = width;
    m_height = height;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    description.SampleDesc.Count = 1;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE clear{};
    clear.Format = description.Format;
    clear.Color[3] = 1.0f;
    Check(device->CreateCommittedResource(
        &heap, D3D12_HEAP_FLAG_NONE, &description,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &clear,
        IID_PPV_ARGS(&m_sceneColor)),
        L"Не удалось создать HDR target атмосферы");

    D3D12_RENDER_TARGET_VIEW_DESC rtv{};
    rtv.Format = description.Format;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(
        m_sceneColor.Get(), &rtv, m_rtvHeap->GetCPUDescriptorHandleForHeapStart());

    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format = description.Format;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv.Texture2D.MipLevels = 1;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = srvHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(m_sceneColorSrvSlot) * m_srvIncrement;
    device->CreateShaderResourceView(m_sceneColor.Get(), &srv, handle);
}

void AtmosphereSystem::Init(
    ID3D12Device* device,
    UINT width,
    UINT height,
    ID3D12DescriptorHeap* srvHeap,
    UINT sceneColorSrvSlot,
    UINT srvIncrement,
    const wchar_t* shaderPath)
{
    m_sceneColorSrvSlot = sceneColorSrvSlot;
    m_srvIncrement = srvIncrement;
    D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDescription{};
    rtvHeapDescription.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvHeapDescription.NumDescriptors = 1;
    Check(device->CreateDescriptorHeap(&rtvHeapDescription, IID_PPV_ARGS(&m_rtvHeap)),
        L"Не удалось создать RTV heap атмосферы");
    CreatePipeline(device, shaderPath);
    CreateSceneTarget(device, width, height, srvHeap);

    D3D12_RANGE noRead{0, 0};
    for (UINT frame = 0; frame < kFrameCount; ++frame)
    {
        m_constants[frame] = CreateUploadBuffer(device, sizeof(Constants));
        Check(m_constants[frame]->Map(
            0, &noRead, reinterpret_cast<void**>(&m_constantsMapped[frame])),
            L"Не удалось отобразить constant buffer атмосферы");
    }
    ApplyPreset(Preset::Clean);
}

void AtmosphereSystem::Resize(
    ID3D12Device* device,
    UINT width,
    UINT height,
    ID3D12DescriptorHeap* srvHeap)
{
    if (width != m_width || height != m_height)
        CreateSceneTarget(device, width, height, srvHeap);
}

D3D12_CPU_DESCRIPTOR_HANDLE AtmosphereSystem::BeginScene(
    ID3D12GraphicsCommandList* commandList)
{
    const D3D12_RESOURCE_BARRIER barrier = Transition(
        m_sceneColor.Get(),
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    commandList->ResourceBarrier(1, &barrier);
    return m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
}

void AtmosphereSystem::Apply(
    ID3D12GraphicsCommandList* commandList,
    ID3D12DescriptorHeap* srvHeap,
    D3D12_CPU_DESCRIPTOR_HANDLE outputRtv,
    UINT depthSrvSlot,
    UINT frameIndex,
    const XMMATRIX& viewProjection,
    const XMFLOAT3& cameraPosition,
    UINT screenWidth,
    UINT screenHeight)
{
    const UINT frame = frameIndex % kFrameCount;
    Constants constants{};
    const XMMATRIX inverseViewProjection = XMMatrixInverse(nullptr, viewProjection);
    XMStoreFloat4x4(&constants.inverseViewProjection, inverseViewProjection);
    constants.cameraPositionAndWorldToKm = XMFLOAT4(
        cameraPosition.x, cameraPosition.y, cameraPosition.z, 0.05f);
    const XMFLOAT3 sun = SunDirectionToSun();
    constants.sunDirectionAndIntensity = XMFLOAT4(sun.x, sun.y, sun.z, 18.0f);
    constants.betaRayleighAndStrength = XMFLOAT4(
        0.0058f, 0.0135f, 0.0331f, m_rayleighStrength);
    constants.betaMieAndG = XMFLOAT4(0.020f, 0.020f, 0.020f, m_mieG);
    constants.controls = XMFLOAT4(
        m_mieStrength,
        m_enabled ? 1.0f : 0.0f,
        m_affectObjects ? 1.0f : 0.0f,
        m_exposure);
    constants.resolution = XMFLOAT4(
        static_cast<float>(screenWidth), static_cast<float>(screenHeight),
        screenWidth > 0 ? 1.0f / static_cast<float>(screenWidth) : 1.0f,
        screenHeight > 0 ? 1.0f / static_cast<float>(screenHeight) : 1.0f);
    std::memcpy(m_constantsMapped[frame], &constants, sizeof(constants));

    const D3D12_RESOURCE_BARRIER toShaderResource = Transition(
        m_sceneColor.Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    commandList->ResourceBarrier(1, &toShaderResource);
    commandList->OMSetRenderTargets(1, &outputRtv, FALSE, nullptr);
    commandList->SetGraphicsRootSignature(m_rootSignature.Get());
    commandList->SetPipelineState(m_pipeline.Get());
    ID3D12DescriptorHeap* heaps[] = {srvHeap};
    commandList->SetDescriptorHeaps(1, heaps);
    auto descriptor = [&](UINT slot) {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = srvHeap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<UINT64>(slot) * m_srvIncrement;
        return handle;
    };
    commandList->SetGraphicsRootDescriptorTable(0, descriptor(m_sceneColorSrvSlot));
    commandList->SetGraphicsRootDescriptorTable(1, descriptor(depthSrvSlot));
    commandList->SetGraphicsRootConstantBufferView(
        2, m_constants[frame]->GetGPUVirtualAddress());

    D3D12_VIEWPORT viewport{};
    viewport.Width = static_cast<float>(screenWidth);
    viewport.Height = static_cast<float>(screenHeight);
    viewport.MaxDepth = 1.0f;
    D3D12_RECT scissor{0, 0, static_cast<LONG>(screenWidth), static_cast<LONG>(screenHeight)};
    commandList->RSSetViewports(1, &viewport);
    commandList->RSSetScissorRects(1, &scissor);
    commandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    commandList->IASetVertexBuffers(0, 0, nullptr);
    commandList->IASetIndexBuffer(nullptr);
    commandList->DrawInstanced(3, 1, 0, 0);
}

void AtmosphereSystem::ApplyPreset(Preset preset)
{
    m_preset = preset;
    if (preset == Preset::Clean)
    {
        m_rayleighStrength = 1.0f;
        m_mieStrength = 0.6f;
        m_mieG = 0.76f;
        m_exposure = 1.15f;
    }
    else
    {
        m_rayleighStrength = 0.85f;
        m_mieStrength = 4.0f;
        m_mieG = 0.84f;
        m_exposure = 1.0f;
    }
}

void AtmosphereSystem::CyclePreset()
{
    ApplyPreset(m_preset == Preset::Clean ? Preset::Dirty : Preset::Clean);
}

void AtmosphereSystem::AdjustRayleigh(float delta)
{
    m_rayleighStrength = std::clamp(m_rayleighStrength + delta, 0.0f, 4.0f);
}

void AtmosphereSystem::AdjustMie(float delta)
{
    m_mieStrength = std::clamp(m_mieStrength + delta, 0.0f, 10.0f);
}

void AtmosphereSystem::RotateSun(float azimuthDelta, float elevationDelta)
{
    m_sunAzimuth += azimuthDelta;
    m_sunElevation = std::clamp(
        m_sunElevation + elevationDelta, 0.04f, DirectX::XM_PIDIV2 - 0.04f);
}

XMFLOAT3 AtmosphereSystem::SunDirectionToSun() const
{
    const float horizontal = std::cos(m_sunElevation);
    return XMFLOAT3(
        horizontal * std::sin(m_sunAzimuth),
        std::sin(m_sunElevation),
        horizontal * std::cos(m_sunAzimuth));
}
