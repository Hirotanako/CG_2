#pragma once

// RenderingSystem — G-buffer + полноэкранное освещение с каскадными тенями (CSM + PCF).

#include <cstdint>

#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include "GBuffer.h"

class ShadowSystem;

class RenderingSystem
{
public:
    void Init(
        ID3D12Device* device,
        UINT width,
        UINT height,
        ID3D12DescriptorHeap* shaderVisibleSrvHeap,
        UINT gbufferSrvStartIndex,
        UINT shadowSrvStartIndex,
        UINT iblSrvIndex,
        UINT srvDescriptorIncrement,
        const wchar_t* deferredHlslPath);

    void Resize(
        ID3D12Device* device,
        UINT width,
        UINT height,
        ID3D12DescriptorHeap* shaderVisibleSrvHeap,
        UINT srvDescriptorIncrement);

    void UploadFrameConstants(
        UINT frameIndex,
        const DirectX::XMFLOAT3& cameraPos,
        UINT screenW,
        UINT screenH);

    void DrawLightingPass(
        ID3D12GraphicsCommandList* cmd,
        ID3D12DescriptorHeap* srvHeapShaderVisible,
        ShadowSystem& shadows,
        D3D12_CPU_DESCRIPTOR_HANDLE backbufferRtv,
        UINT screenW,
        UINT screenH);

    GBuffer& GBufferTargets() { return m_gbuffer; }

    DirectX::XMFLOAT3 SunDirection() const { return m_sunDirection; }
    void SetSunDirectionToSun(const DirectX::XMFLOAT3& directionToSun);
    void SetRayTracingShadowSettings(
        UINT mode,
        bool debugVisibility,
        float sourceAngularRadius,
        UINT samplesPerPixel);

private:
    void CreateLightingPipeline(ID3D12Device* device, const wchar_t* hlslPath);
    void WriteDefaultLights();

    GBuffer m_gbuffer;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSigLight;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_psoLight;
    static constexpr UINT kFrameCount = 2;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_lightingCB[kFrameCount];
    uint8_t* m_lightingCBMapped[kFrameCount]{};
    UINT m_currentFrame = 0;

    UINT m_gbufferSrvBase = 0;
    UINT m_shadowSrvBase = 0;
    UINT m_iblSrvIndex = 0;
    UINT m_srvDescriptorIncrement = 0;
    DirectX::XMFLOAT3 m_sunDirection{0.35f, 0.82f, 0.45f};
};
