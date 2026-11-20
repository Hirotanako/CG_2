#pragma once

#include <cstdint>

#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

// Full-screen atmospheric scattering pass. Deferred lighting writes a linear
// HDR scene into this system; the pass adds the sky/aerial perspective and
// performs tone mapping before the image is sent to TAA or the swap chain.
class AtmosphereSystem
{
public:
    enum class Preset
    {
        Clean,
        Dirty,
    };

    void Init(
        ID3D12Device* device,
        UINT width,
        UINT height,
        ID3D12DescriptorHeap* srvHeap,
        UINT sceneColorSrvSlot,
        UINT srvIncrement,
        const wchar_t* shaderPath);

    void Resize(
        ID3D12Device* device,
        UINT width,
        UINT height,
        ID3D12DescriptorHeap* srvHeap);

    D3D12_CPU_DESCRIPTOR_HANDLE BeginScene(ID3D12GraphicsCommandList* commandList);

    void Apply(
        ID3D12GraphicsCommandList* commandList,
        ID3D12DescriptorHeap* srvHeap,
        D3D12_CPU_DESCRIPTOR_HANDLE outputRtv,
        UINT depthSrvSlot,
        UINT frameIndex,
        const DirectX::XMMATRIX& viewProjection,
        const DirectX::XMFLOAT3& cameraPosition,
        UINT screenWidth,
        UINT screenHeight);

    void ToggleEnabled() { m_enabled = !m_enabled; }
    void ToggleObjectAerialPerspective() { m_affectObjects = !m_affectObjects; }
    void CyclePreset();
    void AdjustRayleigh(float delta);
    void AdjustMie(float delta);
    void RotateSun(float azimuthDelta, float elevationDelta);

    bool Enabled() const { return m_enabled; }
    bool ObjectAerialPerspectiveEnabled() const { return m_affectObjects; }
    Preset CurrentPreset() const { return m_preset; }
    float RayleighStrength() const { return m_rayleighStrength; }
    float MieStrength() const { return m_mieStrength; }
    DirectX::XMFLOAT3 SunDirectionToSun() const;

private:
    static constexpr UINT kFrameCount = 2;

    struct alignas(256) Constants
    {
        DirectX::XMFLOAT4X4 inverseViewProjection{};
        DirectX::XMFLOAT4 cameraPositionAndWorldToKm{};
        DirectX::XMFLOAT4 sunDirectionAndIntensity{};
        DirectX::XMFLOAT4 betaRayleighAndStrength{};
        DirectX::XMFLOAT4 betaMieAndG{};
        DirectX::XMFLOAT4 controls{};
        DirectX::XMFLOAT4 resolution{};
        float padding[24]{};
    };

    static_assert(sizeof(Constants) == 256);

    void CreatePipeline(ID3D12Device* device, const wchar_t* shaderPath);
    void CreateSceneTarget(
        ID3D12Device* device,
        UINT width,
        UINT height,
        ID3D12DescriptorHeap* srvHeap);
    void ApplyPreset(Preset preset);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pipeline;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_sceneColor;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> m_rtvHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_constants[kFrameCount];
    uint8_t* m_constantsMapped[kFrameCount]{};

    UINT m_sceneColorSrvSlot = 0;
    UINT m_srvIncrement = 0;
    UINT m_width = 0;
    UINT m_height = 0;
    bool m_enabled = true;
    bool m_affectObjects = true;
    Preset m_preset = Preset::Clean;
    float m_rayleighStrength = 1.0f;
    float m_mieStrength = 0.6f;
    float m_mieG = 0.76f;
    float m_exposure = 1.15f;
    float m_sunAzimuth = 0.65f;
    float m_sunElevation = 0.62f;
};
