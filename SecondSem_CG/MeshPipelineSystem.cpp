#include "MeshPipelineSystem.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <dxcapi.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>

#pragma comment(lib, "dxcompiler.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
template<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T>
struct alignas(void*) PipelineSubobject
{
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    T value{};
};

using RootSignatureSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*>;
using MeshShaderSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE>;
using PixelShaderSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE>;
using BlendSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC>;
using SampleMaskSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT>;
using RasterizerSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC>;
using DepthStencilSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC>;
using TopologySubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE>;
using RenderTargetsSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY>;
using DepthFormatSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT>;
using SampleDescSubobject = PipelineSubobject<
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC>;

struct MeshPipelineStream
{
    RootSignatureSubobject rootSignature;
    MeshShaderSubobject meshShader;
    PixelShaderSubobject pixelShader;
    BlendSubobject blend;
    SampleMaskSubobject sampleMask;
    RasterizerSubobject rasterizer;
    DepthStencilSubobject depthStencil;
    TopologySubobject topology;
    RenderTargetsSubobject renderTargets;
    DepthFormatSubobject depthFormat;
    SampleDescSubobject sampleDescription;
};

struct alignas(256) MeshFrameConstantsGpu
{
    XMFLOAT4X4 world;
    XMFLOAT4X4 viewProjection;
    XMFLOAT4X4 previousWorld;
    XMFLOAT4X4 viewProjectionNoJitter;
    XMFLOAT4X4 previousViewProjectionNoJitter;
    XMFLOAT4 baseColor{1.f, 1.f, 1.f, 1.f};
    uint32_t debugMeshlets = 0;
    uint32_t firstMeshlet = 0;
    uint32_t drawMeshletCount = 0;
    uint32_t padding0 = 0;
    float padding[40]{};
};

static_assert(sizeof(MeshFrameConstantsGpu) == 512);
static_assert(sizeof(MeshletGpu) == 64);
static_assert(sizeof(Obj::MeshVertex) == 32);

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

ComPtr<ID3D12Resource> CreateBuffer(
    ID3D12Device* device,
    uint64_t size,
    D3D12_HEAP_TYPE heapType,
    D3D12_RESOURCE_STATES initialState)
{
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = heapType;
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.SampleDesc.Count = 1;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> resource;
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &description, initialState,
            nullptr, IID_PPV_ARGS(&resource))))
        return nullptr;
    return resource;
}

ComPtr<ID3D12Resource> CreateDefaultBuffer(
    ID3D12Device* device,
    ID3D12GraphicsCommandList* commandList,
    const void* data,
    uint64_t size,
    std::vector<ComPtr<ID3D12Resource>>& uploads)
{
    ComPtr<ID3D12Resource> destination = CreateBuffer(
        device, size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> upload = CreateBuffer(
        device, size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!destination || !upload)
        return nullptr;

    void* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (FAILED(upload->Map(0, &noRead, &mapped)))
        return nullptr;
    std::memcpy(mapped, data, static_cast<size_t>(size));
    upload->Unmap(0, nullptr);

    commandList->CopyBufferRegion(destination.Get(), 0, upload.Get(), 0, size);
    const D3D12_RESOURCE_BARRIER barrier = Transition(
        destination.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    commandList->ResourceBarrier(1, &barrier);
    uploads.push_back(upload);
    return destination;
}

bool CompileShader(
    const wchar_t* path,
    const wchar_t* entryPoint,
    const wchar_t* target,
    ComPtr<IDxcBlob>& bytecode,
    std::wstring& error)
{
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    if (FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
        FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
    {
        error = L"Не удалось загрузить DXC для Mesh Pipeline.";
        return false;
    }

    ComPtr<IDxcBlobEncoding> source;
    if (FAILED(utils->LoadFile(path, nullptr, &source)))
    {
        error = L"Не удалось открыть MeshPipeline.hlsl.";
        return false;
    }

    const DxcBuffer sourceBuffer{
        source->GetBufferPointer(), source->GetBufferSize(), DXC_CP_UTF8};
    std::vector<const wchar_t*> arguments = {
        L"-E", entryPoint,
        L"-T", target,
        L"-HV", L"2021",
        L"-Ges",
#ifdef _DEBUG
        L"-Zi", L"-Qembed_debug",
#else
        L"-O3",
#endif
    };

    ComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(
            &sourceBuffer, arguments.data(), static_cast<uint32_t>(arguments.size()),
            nullptr, IID_PPV_ARGS(&result))))
    {
        error = L"DXC не смог запустить компиляцию Mesh Pipeline.";
        return false;
    }

    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status))
    {
        error = L"Ошибка компиляции MeshPipeline.hlsl";
        ComPtr<IDxcBlobUtf8> diagnostics;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&diagnostics), nullptr);
        if (diagnostics && diagnostics->GetStringLength() > 0)
        {
            const int count = MultiByteToWideChar(
                CP_UTF8, 0, diagnostics->GetStringPointer(),
                static_cast<int>(diagnostics->GetStringLength()), nullptr, 0);
            if (count > 0)
            {
                std::wstring details(static_cast<size_t>(count), L'\0');
                MultiByteToWideChar(
                    CP_UTF8, 0, diagnostics->GetStringPointer(),
                    static_cast<int>(diagnostics->GetStringLength()),
                    details.data(), count);
                error += L"\n" + details;
            }
        }
        return false;
    }
    return SUCCEEDED(result->GetOutput(
        DXC_OUT_OBJECT, IID_PPV_ARGS(&bytecode), nullptr));
}

void CreateStructuredSrv(
    ID3D12Device* device,
    ID3D12Resource* resource,
    ID3D12DescriptorHeap* heap,
    uint32_t slot,
    uint32_t increment,
    uint32_t elementCount,
    uint32_t elementStride)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC description{};
    description.Format = DXGI_FORMAT_UNKNOWN;
    description.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    description.Buffer.NumElements = elementCount;
    description.Buffer.StructureByteStride = elementStride;
    D3D12_CPU_DESCRIPTOR_HANDLE handle = heap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(slot) * increment;
    device->CreateShaderResourceView(resource, &description, handle);
}
} // namespace

bool MeshPipelineSystem::BuildMeshlets(
    const std::vector<uint32_t>& indices,
    uint32_t vertexCount,
    const std::vector<Obj::Submesh>& submeshes,
    const std::vector<Obj::Material>& materials,
    const std::vector<uint32_t>& materialAlbedoSrvIndices,
    std::wstring& error)
{
    m_meshletsCpu.clear();
    m_uniqueVertexIndicesCpu.clear();
    m_primitiveIndicesCpu.clear();
    if (indices.empty() || indices.size() % 3u != 0u)
    {
        error = L"Индексный буфер модели пуст или не состоит из треугольников.";
        return false;
    }

    std::unordered_map<uint32_t, uint32_t> localIndex;
    std::vector<uint32_t> currentVertices;
    std::vector<uint32_t> currentPrimitives;
    uint32_t currentAlbedoSrvIndex = 0;
    XMFLOAT4 currentBaseColor{1.f, 1.f, 1.f, 1.f};
    XMFLOAT4 currentUvScaleOffset{1.f, 1.f, 0.f, 0.f};

    auto flush = [&]() {
        if (currentPrimitives.empty())
            return;
        MeshletGpu meshlet{};
        meshlet.vertexOffset = static_cast<uint32_t>(m_uniqueVertexIndicesCpu.size());
        meshlet.vertexCount = static_cast<uint32_t>(currentVertices.size());
        meshlet.primitiveOffset = static_cast<uint32_t>(m_primitiveIndicesCpu.size());
        meshlet.primitiveCount = static_cast<uint32_t>(currentPrimitives.size());
        meshlet.albedoSrvIndex = currentAlbedoSrvIndex;
        meshlet.baseColor = currentBaseColor;
        meshlet.uvScaleOffset = currentUvScaleOffset;
        m_meshletsCpu.push_back(meshlet);
        m_uniqueVertexIndicesCpu.insert(
            m_uniqueVertexIndicesCpu.end(), currentVertices.begin(), currentVertices.end());
        m_primitiveIndicesCpu.insert(
            m_primitiveIndicesCpu.end(), currentPrimitives.begin(), currentPrimitives.end());
        localIndex.clear();
        currentVertices.clear();
        currentPrimitives.clear();
    };

    auto appendTriangle = [&](uint32_t triangle) -> bool {
        const std::array<uint32_t, 3> global = {
            indices[triangle * 3u], indices[triangle * 3u + 1u], indices[triangle * 3u + 2u]};
        if (global[0] >= vertexCount || global[1] >= vertexCount || global[2] >= vertexCount)
        {
            error = L"Индекс исходной модели выходит за границы vertex buffer.";
            return false;
        }

        uint32_t newVertices = 0;
        for (uint32_t corner = 0; corner < 3; ++corner)
        {
            if (localIndex.contains(global[corner]))
                continue;
            bool repeatedInTriangle = false;
            for (uint32_t earlier = 0; earlier < corner; ++earlier)
                repeatedInTriangle |= global[earlier] == global[corner];
            if (!repeatedInTriangle)
                ++newVertices;
        }

        if (!currentPrimitives.empty() &&
            (currentPrimitives.size() >= kMaxMeshletPrimitives ||
             currentVertices.size() + newVertices > kMaxMeshletVertices))
            flush();

        uint32_t local[3]{};
        for (uint32_t corner = 0; corner < 3; ++corner)
        {
            auto found = localIndex.find(global[corner]);
            if (found == localIndex.end())
            {
                const uint32_t created = static_cast<uint32_t>(currentVertices.size());
                currentVertices.push_back(global[corner]);
                localIndex.emplace(global[corner], created);
                local[corner] = created;
            }
            else
            {
                local[corner] = found->second;
            }
        }
        currentPrimitives.push_back(
            local[0] | (local[1] << 8u) | (local[2] << 16u));
        return true;
    };

    const uint32_t triangleCount = static_cast<uint32_t>(indices.size() / 3u);
    if (submeshes.empty())
    {
        for (uint32_t triangle = 0; triangle < triangleCount; ++triangle)
            if (!appendTriangle(triangle))
                return false;
        flush();
    }
    else
    {
        std::vector<uint8_t> triangleVisited(triangleCount, 0u);
        for (const Obj::Submesh& submesh : submeshes)
        {
            if ((submesh.indexStart % 3u) != 0u || (submesh.indexCount % 3u) != 0u ||
                static_cast<uint64_t>(submesh.indexStart) + submesh.indexCount > indices.size())
            {
                error = L"Submesh Sponza содержит некорректный диапазон индексов.";
                return false;
            }

            // A meshlet never crosses a material boundary, so all of its
            // primitives can use one texture slot and one material constant.
            flush();
            currentAlbedoSrvIndex = submesh.materialIndex < materialAlbedoSrvIndices.size()
                ? materialAlbedoSrvIndices[submesh.materialIndex]
                : 0u;
            if (submesh.materialIndex < materials.size())
            {
                const Obj::Material& material = materials[submesh.materialIndex];
                currentBaseColor = XMFLOAT4(
                    material.Kd[0], material.Kd[1], material.Kd[2], 1.f);
                currentUvScaleOffset = XMFLOAT4(
                    material.uvScale[0], material.uvScale[1],
                    material.uvOffset[0], material.uvOffset[1]);
            }
            else
            {
                currentBaseColor = XMFLOAT4(1.f, 1.f, 1.f, 1.f);
                currentUvScaleOffset = XMFLOAT4(1.f, 1.f, 0.f, 0.f);
            }

            const uint32_t firstTriangle = submesh.indexStart / 3u;
            const uint32_t count = submesh.indexCount / 3u;
            for (uint32_t localTriangle = 0; localTriangle < count; ++localTriangle)
            {
                const uint32_t triangle = firstTriangle + localTriangle;
                if (triangleVisited[triangle] != 0u)
                {
                    error = L"Диапазоны submesh Sponza перекрываются.";
                    return false;
                }
                triangleVisited[triangle] = 1u;
                if (!appendTriangle(triangle))
                    return false;
            }
            flush();
        }
        if (std::find(triangleVisited.begin(), triangleVisited.end(), 0u) != triangleVisited.end())
        {
            error = L"Не все треугольники Sponza принадлежат submesh.";
            return false;
        }
    }

    m_sourceTriangleCount = triangleCount;
    m_meshletTriangleCount = static_cast<uint32_t>(m_primitiveIndicesCpu.size());
    if (m_meshletTriangleCount != m_sourceTriangleCount || m_meshletsCpu.empty())
    {
        error = L"Количество треугольников после разбиения на meshlets не совпало с исходным.";
        return false;
    }

    for (const MeshletGpu& meshlet : m_meshletsCpu)
    {
        if (meshlet.vertexCount == 0 || meshlet.vertexCount > kMaxMeshletVertices ||
            meshlet.primitiveCount == 0 || meshlet.primitiveCount > kMaxMeshletPrimitives)
        {
            error = L"Meshlet нарушает ограничения 64 вершины / 126 треугольников.";
            return false;
        }
        for (uint32_t primitive = 0; primitive < meshlet.primitiveCount; ++primitive)
        {
            const uint32_t packed =
                m_primitiveIndicesCpu[meshlet.primitiveOffset + primitive];
            if ((packed & 0xffu) >= meshlet.vertexCount ||
                ((packed >> 8u) & 0xffu) >= meshlet.vertexCount ||
                ((packed >> 16u) & 0xffu) >= meshlet.vertexCount)
            {
                error = L"Локальный индекс треугольника выходит за границы meshlet.";
                return false;
            }
        }
    }
    return true;
}

bool MeshPipelineSystem::CreatePipeline(
    ID3D12Device5* device,
    const wchar_t* shaderPath,
    std::wstring& error)
{
    D3D12_DESCRIPTOR_RANGE geometryRange{};
    geometryRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    geometryRange.NumDescriptors = 4;
    geometryRange.BaseShaderRegister = 0;
    geometryRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE textureRange{};
    textureRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    // Sponza diffuse textures occupy the descriptor area below the reserved
    // PBR slots. Meshlets store an absolute index into this table.
    textureRange.NumDescriptors = 380;
    textureRange.BaseShaderRegister = 4;
    textureRange.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER parameters[3]{};
    parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameters[0].Descriptor.ShaderRegister = 0;
    parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[1].DescriptorTable.NumDescriptorRanges = 1;
    parameters[1].DescriptorTable.pDescriptorRanges = &geometryRange;
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[2].DescriptorTable.NumDescriptorRanges = 1;
    parameters[2].DescriptorTable.pDescriptorRanges = &textureRange;
    parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;

    D3D12_ROOT_SIGNATURE_DESC rootDescription{};
    rootDescription.NumParameters = _countof(parameters);
    rootDescription.pParameters = parameters;
    rootDescription.NumStaticSamplers = 1;
    rootDescription.pStaticSamplers = &sampler;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> rootErrors;
    if (FAILED(D3D12SerializeRootSignature(
            &rootDescription, D3D_ROOT_SIGNATURE_VERSION_1,
            &serialized, &rootErrors)) ||
        FAILED(device->CreateRootSignature(
            0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
            IID_PPV_ARGS(&m_rootSignature))))
    {
        error = L"Не удалось создать Mesh Pipeline root signature.";
        return false;
    }

    ComPtr<IDxcBlob> meshShader;
    ComPtr<IDxcBlob> pixelShader;
    if (!CompileShader(shaderPath, L"MeshMain", L"ms_6_5", meshShader, error) ||
        !CompileShader(shaderPath, L"MeshPixelMain", L"ps_6_0", pixelShader, error))
        return false;

    MeshPipelineStream stream{};
    stream.rootSignature.value = m_rootSignature.Get();
    stream.meshShader.value = {
        meshShader->GetBufferPointer(), meshShader->GetBufferSize()};
    stream.pixelShader.value = {
        pixelShader->GetBufferPointer(), pixelShader->GetBufferSize()};

    for (D3D12_RENDER_TARGET_BLEND_DESC& target : stream.blend.value.RenderTarget)
    {
        target.SrcBlend = D3D12_BLEND_ONE;
        target.DestBlend = D3D12_BLEND_ZERO;
        target.BlendOp = D3D12_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D12_BLEND_ONE;
        target.DestBlendAlpha = D3D12_BLEND_ZERO;
        target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        target.LogicOp = D3D12_LOGIC_OP_NOOP;
        target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    }
    stream.sampleMask.value = UINT_MAX;
    stream.rasterizer.value.FillMode = D3D12_FILL_MODE_SOLID;
    stream.rasterizer.value.CullMode = D3D12_CULL_MODE_BACK;
    stream.rasterizer.value.FrontCounterClockwise = FALSE;
    stream.rasterizer.value.DepthClipEnable = TRUE;
    stream.depthStencil.value.DepthEnable = TRUE;
    stream.depthStencil.value.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    stream.depthStencil.value.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
    stream.depthStencil.value.StencilEnable = FALSE;
    stream.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.renderTargets.value.NumRenderTargets = 4;
    stream.renderTargets.value.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    stream.renderTargets.value.RTFormats[1] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    stream.renderTargets.value.RTFormats[2] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    stream.renderTargets.value.RTFormats[3] = DXGI_FORMAT_R16G16_FLOAT;
    stream.depthFormat.value = DXGI_FORMAT_D32_FLOAT;
    stream.sampleDescription.value.Count = 1;

    D3D12_PIPELINE_STATE_STREAM_DESC streamDescription{};
    streamDescription.SizeInBytes = sizeof(stream);
    streamDescription.pPipelineStateSubobjectStream = &stream;
    if (FAILED(device->CreatePipelineState(
            &streamDescription, IID_PPV_ARGS(&m_pipelineState))))
    {
        error = L"Не удалось создать Mesh Shader PSO.";
        return false;
    }
    return true;
}

bool MeshPipelineSystem::CreateGpuResources(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList* commandList,
    ID3D12DescriptorHeap* shaderVisibleHeap,
    const std::vector<Obj::MeshVertex>& vertices,
    std::wstring& error)
{
    m_vertexBuffer = CreateDefaultBuffer(
        device, commandList, vertices.data(),
        vertices.size() * sizeof(Obj::MeshVertex), m_uploadResources);
    m_meshletBuffer = CreateDefaultBuffer(
        device, commandList, m_meshletsCpu.data(),
        m_meshletsCpu.size() * sizeof(MeshletGpu), m_uploadResources);
    m_uniqueVertexIndexBuffer = CreateDefaultBuffer(
        device, commandList, m_uniqueVertexIndicesCpu.data(),
        m_uniqueVertexIndicesCpu.size() * sizeof(uint32_t), m_uploadResources);
    m_primitiveIndexBuffer = CreateDefaultBuffer(
        device, commandList, m_primitiveIndicesCpu.data(),
        m_primitiveIndicesCpu.size() * sizeof(uint32_t), m_uploadResources);
    if (!m_vertexBuffer || !m_meshletBuffer || !m_uniqueVertexIndexBuffer ||
        !m_primitiveIndexBuffer)
    {
        error = L"Не удалось создать GPU-буферы Mesh Pipeline.";
        return false;
    }

    CreateStructuredSrv(device, m_vertexBuffer.Get(), shaderVisibleHeap,
        m_geometrySrvBase + 0u, m_descriptorIncrement,
        static_cast<uint32_t>(vertices.size()), sizeof(Obj::MeshVertex));
    CreateStructuredSrv(device, m_meshletBuffer.Get(), shaderVisibleHeap,
        m_geometrySrvBase + 1u, m_descriptorIncrement,
        static_cast<uint32_t>(m_meshletsCpu.size()), sizeof(MeshletGpu));
    CreateStructuredSrv(device, m_uniqueVertexIndexBuffer.Get(), shaderVisibleHeap,
        m_geometrySrvBase + 2u, m_descriptorIncrement,
        static_cast<uint32_t>(m_uniqueVertexIndicesCpu.size()), sizeof(uint32_t));
    CreateStructuredSrv(device, m_primitiveIndexBuffer.Get(), shaderVisibleHeap,
        m_geometrySrvBase + 3u, m_descriptorIncrement,
        static_cast<uint32_t>(m_primitiveIndicesCpu.size()), sizeof(uint32_t));

    m_frameConstants = CreateBuffer(
        device, static_cast<uint64_t>(kFrameCount) * kConstantBufferStride,
        D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    if (!m_frameConstants)
    {
        error = L"Не удалось создать constant buffer Mesh Pipeline.";
        return false;
    }
    D3D12_RANGE noRead{0, 0};
    if (FAILED(m_frameConstants->Map(
            0, &noRead, reinterpret_cast<void**>(&m_frameConstantsMapped))))
    {
        error = L"Не удалось отобразить constant buffer Mesh Pipeline.";
        return false;
    }
    return true;
}

bool MeshPipelineSystem::Init(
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
    std::wstring& error)
{
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 options{};
    if (!meshCommandList || FAILED(device->CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS7, &options, sizeof(options))) ||
        options.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED)
    {
        error = L"GPU или драйвер не поддерживает DirectX 12 Mesh Shader Tier 1.";
        return false;
    }
    m_geometrySrvBase = geometrySrvBase;
    m_descriptorIncrement = descriptorIncrement;
    m_vertexCount = static_cast<uint32_t>(vertices.size());
    if (!BuildMeshlets(
            indices, m_vertexCount, submeshes, materials,
            materialAlbedoSrvIndices, error) ||
        !CreatePipeline(device, shaderPath, error) ||
        !CreateGpuResources(device, commandList, shaderVisibleHeap, vertices, error))
        return false;
    m_ready = true;
    return true;
}

void MeshPipelineSystem::Draw(
    ID3D12GraphicsCommandList6* commandList,
    ID3D12DescriptorHeap* shaderVisibleHeap,
    uint32_t frameIndex,
    const XMMATRIX& world,
    const XMMATRIX& previousWorld,
    const XMMATRIX& viewProjection,
    const XMMATRIX& viewProjectionNoJitter,
    const XMMATRIX& previousViewProjectionNoJitter,
    D3D12_GPU_DESCRIPTOR_HANDLE textureTable,
    bool colorMeshlets,
    bool singleMeshlet,
    uint32_t selectedMeshlet)
{
    if (!m_ready || !commandList || m_meshletsCpu.empty())
        return;
    const uint32_t currentFrame = frameIndex % kFrameCount;
    auto* constants = reinterpret_cast<MeshFrameConstantsGpu*>(
        m_frameConstantsMapped + static_cast<size_t>(currentFrame) * kConstantBufferStride);
    MeshFrameConstantsGpu data{};
    XMStoreFloat4x4(&data.world, world);
    XMStoreFloat4x4(&data.viewProjection, viewProjection);
    XMStoreFloat4x4(&data.previousWorld, previousWorld);
    XMStoreFloat4x4(&data.viewProjectionNoJitter, viewProjectionNoJitter);
    XMStoreFloat4x4(
        &data.previousViewProjectionNoJitter, previousViewProjectionNoJitter);
    data.debugMeshlets = colorMeshlets ? 1u : 0u;
    data.firstMeshlet = singleMeshlet
        ? selectedMeshlet % static_cast<uint32_t>(m_meshletsCpu.size())
        : 0u;
    data.drawMeshletCount = singleMeshlet
        ? 1u
        : static_cast<uint32_t>(m_meshletsCpu.size());
    std::memcpy(constants, &data, sizeof(data));

    ID3D12DescriptorHeap* heaps[] = {shaderVisibleHeap};
    commandList->SetDescriptorHeaps(1, heaps);
    commandList->SetGraphicsRootSignature(m_rootSignature.Get());
    commandList->SetPipelineState(m_pipelineState.Get());
    commandList->SetGraphicsRootConstantBufferView(
        0, m_frameConstants->GetGPUVirtualAddress()
            + static_cast<uint64_t>(currentFrame) * kConstantBufferStride);
    D3D12_GPU_DESCRIPTOR_HANDLE geometry =
        shaderVisibleHeap->GetGPUDescriptorHandleForHeapStart();
    geometry.ptr += static_cast<uint64_t>(m_geometrySrvBase) * m_descriptorIncrement;
    commandList->SetGraphicsRootDescriptorTable(1, geometry);
    commandList->SetGraphicsRootDescriptorTable(2, textureTable);
    commandList->DispatchMesh(data.drawMeshletCount, 1, 1);
}

void MeshPipelineSystem::ReleaseUploadResources()
{
    m_uploadResources.clear();
    m_uploadResources.shrink_to_fit();
}
