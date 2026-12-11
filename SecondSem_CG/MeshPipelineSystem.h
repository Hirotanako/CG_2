#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <d3d12.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include "ObjLoader.h"

// CPU and HLSL share this exact 16-byte layout.
struct MeshletGpu
{
    uint32_t vertexOffset = 0;
    uint32_t vertexCount = 0;
    uint32_t primitiveOffset = 0;
    uint32_t primitiveCount = 0;
    uint32_t albedoSrvIndex = 0;
    uint32_t padding0 = 0;
    uint32_t padding1 = 0;
    uint32_t padding2 = 0;
    DirectX::XMFLOAT4 baseColor{1.f, 1.f, 1.f, 1.f};
    DirectX::XMFLOAT4 uvScaleOffset{1.f, 1.f, 0.f, 0.f};
};

class MeshPipelineSystem
{
public:
    static constexpr uint32_t kMaxMeshletVertices = 64;
    static constexpr uint32_t kMaxMeshletPrimitives = 126;

    bool Init(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList* commandList,
        ID3D12GraphicsCommandList6* meshCommandList,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        uint32_t geometrySrvBase,
        uint32_t descriptorIncrement,
        const std::vector<Obj::MeshVertex>& vertices,
        const std::vector<uint32_t>& indices,
        const std::vector<Obj::Submesh>& submeshes,
        const std::vector<Obj::Material>& materials,
        const std::vector<uint32_t>& materialAlbedoSrvIndices,
        const wchar_t* shaderPath,
        std::wstring& error);

    void Draw(
        ID3D12GraphicsCommandList6* commandList,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        uint32_t frameIndex,
        const DirectX::XMMATRIX& world,
        const DirectX::XMMATRIX& previousWorld,
        const DirectX::XMMATRIX& viewProjection,
        const DirectX::XMMATRIX& viewProjectionNoJitter,
        const DirectX::XMMATRIX& previousViewProjectionNoJitter,
        D3D12_GPU_DESCRIPTOR_HANDLE textureTable,
        bool colorMeshlets,
        bool singleMeshlet,
        uint32_t selectedMeshlet);

    void ReleaseUploadResources();

    bool Ready() const { return m_ready; }
    uint32_t VertexCount() const { return m_vertexCount; }
    uint32_t SourceTriangleCount() const { return m_sourceTriangleCount; }
    uint32_t MeshletTriangleCount() const { return m_meshletTriangleCount; }
    uint32_t MeshletCount() const { return static_cast<uint32_t>(m_meshletsCpu.size()); }

private:
    static constexpr uint32_t kFrameCount = 2;
    static constexpr uint32_t kConstantBufferStride = 512;

    bool BuildMeshlets(
        const std::vector<uint32_t>& indices,
        uint32_t vertexCount,
        const std::vector<Obj::Submesh>& submeshes,
        const std::vector<Obj::Material>& materials,
        const std::vector<uint32_t>& materialAlbedoSrvIndices,
        std::wstring& error);
    bool CreatePipeline(
        ID3D12Device5* device,
        const wchar_t* shaderPath,
        std::wstring& error);
    bool CreateGpuResources(
        ID3D12Device5* device,
        ID3D12GraphicsCommandList* commandList,
        ID3D12DescriptorHeap* shaderVisibleHeap,
        const std::vector<Obj::MeshVertex>& vertices,
        std::wstring& error);

    Microsoft::WRL::ComPtr<ID3D12RootSignature> m_rootSignature;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> m_pipelineState;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_vertexBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_meshletBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_uniqueVertexIndexBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_primitiveIndexBuffer;
    Microsoft::WRL::ComPtr<ID3D12Resource> m_frameConstants;
    std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> m_uploadResources;

    std::vector<MeshletGpu> m_meshletsCpu;
    std::vector<uint32_t> m_uniqueVertexIndicesCpu;
    std::vector<uint32_t> m_primitiveIndicesCpu;

    uint8_t* m_frameConstantsMapped = nullptr;
    uint32_t m_geometrySrvBase = 0;
    uint32_t m_descriptorIncrement = 0;
    uint32_t m_vertexCount = 0;
    uint32_t m_sourceTriangleCount = 0;
    uint32_t m_meshletTriangleCount = 0;
    bool m_ready = false;
};
