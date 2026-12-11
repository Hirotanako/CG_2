#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

enum class RayTracedShadowMode : uint32_t
{
    Disabled = 0,
    Hard = 1,
    Soft = 2,
};

struct RayTracingGeometryInput
{
    D3D12_GPU_VIRTUAL_ADDRESS VertexBuffer = 0;
    UINT VertexCount = 0;
    UINT VertexStride = 0;
    D3D12_GPU_VIRTUAL_ADDRESS IndexBuffer = 0;
    UINT IndexCount = 0;
    DXGI_FORMAT IndexFormat = DXGI_FORMAT_R32_UINT;
    DirectX::XMFLOAT4X4 LocalToWorld{};
};

// Laboratory work 4: DXR visibility rays for hard and stochastic soft shadows.
// The system owns one BLAS per input mesh, a TLAS with one instance per BLAS,
// an RT pipeline, a shader table and an R8 visibility texture.
class RayTracingSystem
{
public:
    bool Init(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        UINT tlasSrvSlot,
        UINT outputUavSlot,
        UINT outputSrvSlot,
        UINT positionSrvSlot,
        UINT normalSrvSlot,
        UINT descriptorIncrement,
        UINT width,
        UINT height,
        const RayTracingGeometryInput* geometries,
        UINT geometryCount,
        const wchar_t* shaderPath,
        std::wstring& error);

    void Resize(
        ID3D12Device5* device,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        UINT width,
        UINT height);

    void UpdateAndDispatch(
        ID3D12GraphicsCommandList4* commandList,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        UINT frameIndex,
        const DirectX::XMMATRIX* instanceTransforms,
        UINT transformCount,
        const DirectX::XMFLOAT3& directionToLight,
        RayTracedShadowMode mode,
        float sourceAngularRadius,
        UINT samplesPerPixel);

    // Call only after the initialization command list has finished on the GPU.
    void ReleaseBuildResources();

    bool Ready() const { return m_ready; }
    ID3D12Resource* Output() const { return m_output.Get(); }
    ID3D12Resource* TopLevelAccelerationStructure() const { return m_tlas.Get(); }
    UINT InstanceCount() const { return m_instanceCount; }

private:
    static constexpr UINT kBufferedFrames = 2;

    bool CreatePipeline(
        ID3D12Device5* device,
        const wchar_t* shaderPath,
        std::wstring& error);
    bool BuildAccelerationStructures(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList4* commandList,
        const RayTracingGeometryInput* geometries,
        UINT geometryCount,
        std::wstring& error);
    bool CreateShaderTable(ID3D12Device5* device, std::wstring& error);
    void CreateDescriptorsAndOutput(
        ID3D12Device5* device,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        UINT width,
        UINT height);
    void WriteInstanceDescriptions(
        UINT frameIndex,
        const DirectX::XMMATRIX* transforms,
        UINT transformCount);
    void UpdateTopLevelAccelerationStructure(
        ID3D12GraphicsCommandList4* commandList,
        UINT frameIndex);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_globalRootSignature;
    Microsoft::WRL::ComPtr<ID3D12StateObject> m_stateObject;
    Microsoft::WRL::ComPtr<ID3D12StateObjectProperties> m_stateObjectProperties;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_blas;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_blasScratch;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_tlas;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_tlasScratch;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_instanceDescriptions;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_shaderTable;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_output;

    uint8_t* m_instanceDescriptionsMapped = nullptr;
    UINT64 m_instanceFrameStride = 0;
    UINT m_instanceCount = 0;
    UINT m_tlasSrvSlot = 0;
    UINT m_outputUavSlot = 0;
    UINT m_outputSrvSlot = 0;
    UINT m_positionSrvSlot = 0;
    UINT m_normalSrvSlot = 0;
    UINT m_descriptorIncrement = 0;
    UINT m_width = 0;
    UINT m_height = 0;
    UINT m_rayGenerationOffset = 0;
    UINT m_missOffset = 0;
    UINT m_hitGroupOffset = 0;
    UINT m_shaderRecordSize = 0;
    UINT m_dispatchIndex = 0;
    D3D12_RESOURCE_STATES m_outputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    bool m_ready = false;
};
