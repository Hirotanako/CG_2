#include "RayTracingSystem.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <dxcapi.h>

#include <algorithm>
#include <cstring>
#include <vector>

#pragma comment(lib, "dxcompiler.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
constexpr UINT Align(UINT value, UINT alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

constexpr UINT64 Align64(UINT64 value, UINT64 alignment)
{
    return (value + alignment - 1u) & ~(alignment - 1u);
}

ComPtr<ID3D12Resource> CreateBuffer(
    ID3D12Device* device,
    UINT64 size,
    D3D12_HEAP_TYPE heapType,
    D3D12_RESOURCE_STATES initialState,
    D3D12_RESOURCE_FLAGS flags)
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
    description.Flags = flags;
    ComPtr<ID3D12Resource> result;
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &description, initialState,
            nullptr, IID_PPV_ARGS(&result))))
        return nullptr;
    return result;
}

D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* resource)
{
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.UAV.pResource = resource;
    return barrier;
}

D3D12_RESOURCE_BARRIER TransitionBarrier(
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

void StoreDxrTransform(float destination[3][4], const XMMATRIX& localToWorld)
{
    // DirectXMath uses row vectors in this application. DXR's instance
    // descriptor stores a row-major 3x4 matrix used with column vectors, so
    // the application matrix must be transposed before copying.
    XMFLOAT4X4 transposed{};
    XMStoreFloat4x4(&transposed, XMMatrixTranspose(localToWorld));
    std::memcpy(destination, &transposed, sizeof(float) * 12u);
}

bool CompileLibrary(
    const wchar_t* path,
    ComPtr<IDxcBlob>& bytecode,
    std::wstring& error)
{
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcCompiler3> compiler;
    if (FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
        FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
    {
        error = L"Не удалось загрузить DXC. Рядом с exe должны находиться dxcompiler.dll и dxil.dll.";
        return false;
    }

    ComPtr<IDxcBlobEncoding> source;
    if (FAILED(utils->LoadFile(path, nullptr, &source)))
    {
        error = L"Не удалось открыть RayTracing.hlsl";
        return false;
    }

    const DxcBuffer sourceBuffer{
        source->GetBufferPointer(), source->GetBufferSize(), DXC_CP_UTF8};
    const wchar_t* arguments[] = {
        L"-T", L"lib_6_3",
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
            &sourceBuffer, arguments, _countof(arguments), nullptr,
            IID_PPV_ARGS(&result))))
    {
        error = L"DXC не смог запустить компиляцию RT-библиотеки";
        return false;
    }

    ComPtr<IDxcBlobUtf8> diagnostics;
    result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&diagnostics), nullptr);
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status))
    {
        error = L"Ошибка компиляции RayTracing.hlsl";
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

    if (FAILED(result->GetOutput(
            DXC_OUT_OBJECT, IID_PPV_ARGS(&bytecode), nullptr)))
    {
        error = L"DXC не вернул DXIL-библиотеку";
        return false;
    }
    return true;
}
} // namespace

bool RayTracingSystem::CreatePipeline(
    ID3D12Device5* device,
    const wchar_t* shaderPath,
    std::wstring& error)
{
    D3D12_DESCRIPTOR_RANGE ranges[4]{};
    for (UINT i = 0; i < 3; ++i)
    {
        ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[i].NumDescriptors = 1;
        ranges[i].BaseShaderRegister = i;
        ranges[i].OffsetInDescriptorsFromTableStart = 0;
    }
    ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    ranges[3].NumDescriptors = 1;
    ranges[3].BaseShaderRegister = 0;
    ranges[3].OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER parameters[5]{};
    for (UINT i = 0; i < 4; ++i)
    {
        parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[i].DescriptorTable.NumDescriptorRanges = 1;
        parameters[i].DescriptorTable.pDescriptorRanges = &ranges[i];
        parameters[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    parameters[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[4].Constants.ShaderRegister = 0;
    parameters[4].Constants.RegisterSpace = 0;
    parameters[4].Constants.Num32BitValues = 12;
    parameters[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rootDescription{};
    rootDescription.NumParameters = _countof(parameters);
    rootDescription.pParameters = parameters;
    ComPtr<ID3DBlob> serialized;
    ComPtr<ID3DBlob> rootErrors;
    if (FAILED(D3D12SerializeRootSignature(
            &rootDescription, D3D_ROOT_SIGNATURE_VERSION_1,
            &serialized, &rootErrors)) ||
        FAILED(device->CreateRootSignature(
            0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
            IID_PPV_ARGS(&m_globalRootSignature))))
    {
        error = L"Не удалось создать глобальную RT root signature";
        return false;
    }

    ComPtr<IDxcBlob> library;
    if (!CompileLibrary(shaderPath, library, error))
        return false;

    const wchar_t* rayGenerationName = L"RayGeneration";
    const wchar_t* missName = L"Miss";
    const wchar_t* closestHitName = L"ClosestHit";
    const wchar_t* hitGroupName = L"OpaqueHitGroup";

    D3D12_EXPORT_DESC exports[3]{};
    exports[0].Name = rayGenerationName;
    exports[1].Name = missName;
    exports[2].Name = closestHitName;

    D3D12_DXIL_LIBRARY_DESC libraryDescription{};
    libraryDescription.DXILLibrary = {
        library->GetBufferPointer(), library->GetBufferSize()};
    libraryDescription.NumExports = _countof(exports);
    libraryDescription.pExports = exports;

    D3D12_HIT_GROUP_DESC hitGroup{};
    hitGroup.HitGroupExport = hitGroupName;
    hitGroup.Type = D3D12_HIT_GROUP_TYPE_TRIANGLES;
    hitGroup.ClosestHitShaderImport = closestHitName;

    D3D12_RAYTRACING_SHADER_CONFIG shaderConfig{};
    shaderConfig.MaxPayloadSizeInBytes = sizeof(float);
    shaderConfig.MaxAttributeSizeInBytes =
        D3D12_RAYTRACING_MAX_ATTRIBUTE_SIZE_IN_BYTES;

    D3D12_GLOBAL_ROOT_SIGNATURE globalRoot{};
    globalRoot.pGlobalRootSignature = m_globalRootSignature.Get();

    D3D12_RAYTRACING_PIPELINE_CONFIG pipelineConfig{};
    pipelineConfig.MaxTraceRecursionDepth = 1;

    D3D12_STATE_SUBOBJECT subobjects[5]{};
    subobjects[0].Type = D3D12_STATE_SUBOBJECT_TYPE_DXIL_LIBRARY;
    subobjects[0].pDesc = &libraryDescription;
    subobjects[1].Type = D3D12_STATE_SUBOBJECT_TYPE_HIT_GROUP;
    subobjects[1].pDesc = &hitGroup;
    subobjects[2].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_SHADER_CONFIG;
    subobjects[2].pDesc = &shaderConfig;
    subobjects[3].Type = D3D12_STATE_SUBOBJECT_TYPE_GLOBAL_ROOT_SIGNATURE;
    subobjects[3].pDesc = &globalRoot;
    subobjects[4].Type = D3D12_STATE_SUBOBJECT_TYPE_RAYTRACING_PIPELINE_CONFIG;
    subobjects[4].pDesc = &pipelineConfig;

    D3D12_STATE_OBJECT_DESC stateObjectDescription{};
    stateObjectDescription.Type = D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE;
    stateObjectDescription.NumSubobjects = _countof(subobjects);
    stateObjectDescription.pSubobjects = subobjects;
    if (FAILED(device->CreateStateObject(
            &stateObjectDescription, IID_PPV_ARGS(&m_stateObject))) ||
        FAILED(m_stateObject.As(&m_stateObjectProperties)))
    {
        error = L"Не удалось создать DXR State Object";
        return false;
    }
    return true;
}

bool RayTracingSystem::BuildAccelerationStructures(
    ID3D12Device5* device,
    ID3D12GraphicsCommandList4* commandList,
    const RayTracingGeometryInput* geometries,
    UINT geometryCount,
    std::wstring& error)
{
    if (!geometries || geometryCount == 0)
    {
        error = L"Для DXR не передана геометрия";
        return false;
    }

    m_instanceCount = geometryCount;
    m_blas.resize(geometryCount);
    m_blasScratch.resize(geometryCount);

    for (UINT i = 0; i < geometryCount; ++i)
    {
        const RayTracingGeometryInput& input = geometries[i];
        if (!input.VertexBuffer || !input.IndexBuffer || input.VertexCount == 0 ||
            input.IndexCount == 0 || input.VertexStride < sizeof(float) * 3u)
        {
            error = L"Некорректное описание геометрии BLAS";
            return false;
        }

        D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
        geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
        geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
        geometry.Triangles.VertexBuffer.StartAddress = input.VertexBuffer;
        geometry.Triangles.VertexBuffer.StrideInBytes = input.VertexStride;
        geometry.Triangles.VertexCount = input.VertexCount;
        geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
        geometry.Triangles.IndexBuffer = input.IndexBuffer;
        geometry.Triangles.IndexCount = input.IndexCount;
        geometry.Triangles.IndexFormat = input.IndexFormat;

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
        blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
        blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
        blasInputs.NumDescs = 1;
        blasInputs.pGeometryDescs = &geometry;
        blasInputs.Flags =
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;

        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo{};
        device->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);
        if (blasInfo.ResultDataMaxSizeInBytes == 0)
        {
            error = L"GPU не вернул размер BLAS";
            return false;
        }

        m_blasScratch[i] = CreateBuffer(
            device,
            Align64(blasInfo.ScratchDataSizeInBytes,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
            D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        m_blas[i] = CreateBuffer(
            device,
            Align64(blasInfo.ResultDataMaxSizeInBytes,
                D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
            D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        if (!m_blasScratch[i] || !m_blas[i])
        {
            error = L"Не удалось выделить память для BLAS";
            return false;
        }

        D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
        build.Inputs = blasInputs;
        build.ScratchAccelerationStructureData =
            m_blasScratch[i]->GetGPUVirtualAddress();
        build.DestAccelerationStructureData = m_blas[i]->GetGPUVirtualAddress();
        commandList->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
        const D3D12_RESOURCE_BARRIER barrier = UavBarrier(m_blas[i].Get());
        commandList->ResourceBarrier(1, &barrier);
    }

    m_instanceFrameStride = Align64(
        static_cast<UINT64>(geometryCount) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC),
        D3D12_RAYTRACING_INSTANCE_DESCS_BYTE_ALIGNMENT);
    m_instanceDescriptions = CreateBuffer(
        device, m_instanceFrameStride * kBufferedFrames,
        D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ,
        D3D12_RESOURCE_FLAG_NONE);
    if (!m_instanceDescriptions)
    {
        error = L"Не удалось создать instance buffer для TLAS";
        return false;
    }
    D3D12_RANGE noRead{0, 0};
    if (FAILED(m_instanceDescriptions->Map(
            0, &noRead, reinterpret_cast<void**>(&m_instanceDescriptionsMapped))))
    {
        error = L"Не удалось отобразить instance buffer TLAS";
        return false;
    }

    std::vector<XMMATRIX> initialTransforms(geometryCount);
    for (UINT i = 0; i < geometryCount; ++i)
        initialTransforms[i] = XMLoadFloat4x4(&geometries[i].LocalToWorld);
    WriteInstanceDescriptions(0, initialTransforms.data(), geometryCount);

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
    tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    tlasInputs.NumDescs = geometryCount;
    tlasInputs.InstanceDescs = m_instanceDescriptions->GetGPUVirtualAddress();
    tlasInputs.Flags =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;

    D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
    device->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
    if (tlasInfo.ResultDataMaxSizeInBytes == 0)
    {
        error = L"GPU не вернул размер TLAS";
        return false;
    }

    m_tlasScratch = CreateBuffer(
        device,
        Align64((std::max)(tlasInfo.ScratchDataSizeInBytes,
                tlasInfo.UpdateScratchDataSizeInBytes),
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
        D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    m_tlas = CreateBuffer(
        device,
        Align64(tlasInfo.ResultDataMaxSizeInBytes,
            D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT),
        D3D12_HEAP_TYPE_DEFAULT,
        D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE,
        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    if (!m_tlasScratch || !m_tlas)
    {
        error = L"Не удалось выделить память для TLAS";
        return false;
    }

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasBuild{};
    tlasBuild.Inputs = tlasInputs;
    tlasBuild.ScratchAccelerationStructureData =
        m_tlasScratch->GetGPUVirtualAddress();
    tlasBuild.DestAccelerationStructureData = m_tlas->GetGPUVirtualAddress();
    commandList->BuildRaytracingAccelerationStructure(&tlasBuild, 0, nullptr);
    const D3D12_RESOURCE_BARRIER tlasBarrier = UavBarrier(m_tlas.Get());
    commandList->ResourceBarrier(1, &tlasBarrier);
    return true;
}

void RayTracingSystem::WriteInstanceDescriptions(
    UINT frameIndex,
    const XMMATRIX* transforms,
    UINT transformCount)
{
    if (!m_instanceDescriptionsMapped || !transforms || transformCount != m_instanceCount)
        return;

    const UINT bufferedFrame = frameIndex % kBufferedFrames;
    auto* descriptions = reinterpret_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(
        m_instanceDescriptionsMapped + bufferedFrame * m_instanceFrameStride);
    std::memset(
        descriptions, 0,
        static_cast<size_t>(m_instanceCount) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
    for (UINT i = 0; i < m_instanceCount; ++i)
    {
        StoreDxrTransform(descriptions[i].Transform, transforms[i]);
        descriptions[i].InstanceID = i;
        descriptions[i].InstanceMask = 0xff;
        descriptions[i].InstanceContributionToHitGroupIndex = 0;
        descriptions[i].Flags = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
        descriptions[i].AccelerationStructure = m_blas[i]->GetGPUVirtualAddress();
    }
}

void RayTracingSystem::UpdateTopLevelAccelerationStructure(
    ID3D12GraphicsCommandList4* commandList,
    UINT frameIndex)
{
    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
    inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
    inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
    inputs.NumDescs = m_instanceCount;
    inputs.InstanceDescs = m_instanceDescriptions->GetGPUVirtualAddress()
        + (frameIndex % kBufferedFrames) * m_instanceFrameStride;
    inputs.Flags =
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE |
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE |
        D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;

    D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
    build.Inputs = inputs;
    build.SourceAccelerationStructureData = m_tlas->GetGPUVirtualAddress();
    build.DestAccelerationStructureData = m_tlas->GetGPUVirtualAddress();
    build.ScratchAccelerationStructureData = m_tlasScratch->GetGPUVirtualAddress();
    commandList->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
    const D3D12_RESOURCE_BARRIER barrier = UavBarrier(m_tlas.Get());
    commandList->ResourceBarrier(1, &barrier);
}

bool RayTracingSystem::CreateShaderTable(
    ID3D12Device5* device,
    std::wstring& error)
{
    m_shaderRecordSize = Align(
        D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES,
        D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT);
    m_rayGenerationOffset = 0;
    m_missOffset = Align(
        m_rayGenerationOffset + m_shaderRecordSize,
        D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT);
    m_hitGroupOffset = Align(
        m_missOffset + m_shaderRecordSize,
        D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT);
    const UINT tableSize = m_hitGroupOffset + m_shaderRecordSize;
    m_shaderTable = CreateBuffer(
        device, tableSize, D3D12_HEAP_TYPE_UPLOAD,
        D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
    if (!m_shaderTable)
    {
        error = L"Не удалось создать shader table";
        return false;
    }

    uint8_t* mapped = nullptr;
    D3D12_RANGE noRead{0, 0};
    if (FAILED(m_shaderTable->Map(
            0, &noRead, reinterpret_cast<void**>(&mapped))))
    {
        error = L"Не удалось отобразить shader table";
        return false;
    }
    const void* rayGeneration =
        m_stateObjectProperties->GetShaderIdentifier(L"RayGeneration");
    const void* miss = m_stateObjectProperties->GetShaderIdentifier(L"Miss");
    const void* hitGroup =
        m_stateObjectProperties->GetShaderIdentifier(L"OpaqueHitGroup");
    if (!rayGeneration || !miss || !hitGroup)
    {
        m_shaderTable->Unmap(0, nullptr);
        error = L"RT PSO не вернул идентификаторы шейдеров";
        return false;
    }
    std::memcpy(mapped + m_rayGenerationOffset, rayGeneration,
        D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    std::memcpy(mapped + m_missOffset, miss,
        D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    std::memcpy(mapped + m_hitGroupOffset, hitGroup,
        D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
    m_shaderTable->Unmap(0, nullptr);
    return true;
}

void RayTracingSystem::CreateDescriptorsAndOutput(
    ID3D12Device5* device,
    ID3D12DescriptorHeap* shaderVisibleHeap,
    UINT width,
    UINT height)
{
    m_output.Reset();
    m_width = width;
    m_height = height;
    m_outputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC outputDescription{};
    outputDescription.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    outputDescription.Width = width;
    outputDescription.Height = height;
    outputDescription.DepthOrArraySize = 1;
    outputDescription.MipLevels = 1;
    outputDescription.Format = DXGI_FORMAT_R8_UNORM;
    outputDescription.SampleDesc.Count = 1;
    outputDescription.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    if (FAILED(device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &outputDescription,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            IID_PPV_ARGS(&m_output))))
        return;

    D3D12_CPU_DESCRIPTOR_HANDLE handle =
        shaderVisibleHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(m_tlasSrvSlot) * m_descriptorIncrement;
    D3D12_SHADER_RESOURCE_VIEW_DESC tlasSrv{};
    tlasSrv.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
    tlasSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    tlasSrv.RaytracingAccelerationStructure.Location =
        m_tlas->GetGPUVirtualAddress();
    device->CreateShaderResourceView(nullptr, &tlasSrv, handle);

    handle = shaderVisibleHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(m_outputUavSlot) * m_descriptorIncrement;
    D3D12_UNORDERED_ACCESS_VIEW_DESC outputUav{};
    outputUav.Format = outputDescription.Format;
    outputUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    device->CreateUnorderedAccessView(
        m_output.Get(), nullptr, &outputUav, handle);

    handle = shaderVisibleHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += static_cast<SIZE_T>(m_outputSrvSlot) * m_descriptorIncrement;
    D3D12_SHADER_RESOURCE_VIEW_DESC outputSrv{};
    outputSrv.Format = outputDescription.Format;
    outputSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    outputSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    outputSrv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(m_output.Get(), &outputSrv, handle);
}

bool RayTracingSystem::Init(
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
    std::wstring& error)
{
    m_tlasSrvSlot = tlasSrvSlot;
    m_outputUavSlot = outputUavSlot;
    m_outputSrvSlot = outputSrvSlot;
    m_positionSrvSlot = positionSrvSlot;
    m_normalSrvSlot = normalSrvSlot;
    m_descriptorIncrement = descriptorIncrement;
    if (!CreatePipeline(device, shaderPath, error) ||
        !BuildAccelerationStructures(
            device, commandList, geometries, geometryCount, error) ||
        !CreateShaderTable(device, error))
        return false;

    CreateDescriptorsAndOutput(device, shaderVisibleHeap, width, height);
    if (!m_output)
    {
        error = L"Не удалось создать RT visibility texture";
        return false;
    }
    m_ready = true;
    return true;
}

void RayTracingSystem::Resize(
    ID3D12Device5* device,
    ID3D12DescriptorHeap* shaderVisibleHeap,
    UINT width,
    UINT height)
{
    if (!m_ready || (width == m_width && height == m_height))
        return;
    CreateDescriptorsAndOutput(device, shaderVisibleHeap, width, height);
}

void RayTracingSystem::UpdateAndDispatch(
    ID3D12GraphicsCommandList4* commandList,
    ID3D12DescriptorHeap* shaderVisibleHeap,
    UINT frameIndex,
    const XMMATRIX* instanceTransforms,
    UINT transformCount,
    const XMFLOAT3& directionToLight,
    RayTracedShadowMode mode,
    float sourceAngularRadius,
    UINT samplesPerPixel)
{
    if (!m_ready || !commandList || !shaderVisibleHeap ||
        transformCount != m_instanceCount)
        return;

    WriteInstanceDescriptions(frameIndex, instanceTransforms, transformCount);
    UpdateTopLevelAccelerationStructure(commandList, frameIndex);

    if (m_outputState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
    {
        const D3D12_RESOURCE_BARRIER toUav = TransitionBarrier(
            m_output.Get(), m_outputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        commandList->ResourceBarrier(1, &toUav);
        m_outputState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    }

    ID3D12DescriptorHeap* heaps[] = {shaderVisibleHeap};
    commandList->SetDescriptorHeaps(1, heaps);
    commandList->SetComputeRootSignature(m_globalRootSignature.Get());
    auto gpuHandle = [&](UINT slot) {
        D3D12_GPU_DESCRIPTOR_HANDLE handle =
            shaderVisibleHeap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<UINT64>(slot) * m_descriptorIncrement;
        return handle;
    };
    commandList->SetComputeRootDescriptorTable(0, gpuHandle(m_tlasSrvSlot));
    commandList->SetComputeRootDescriptorTable(1, gpuHandle(m_positionSrvSlot));
    commandList->SetComputeRootDescriptorTable(2, gpuHandle(m_normalSrvSlot));
    commandList->SetComputeRootDescriptorTable(3, gpuHandle(m_outputUavSlot));

    struct ShadowConstants
    {
        XMFLOAT3 directionToLight;
        float angularRadius;
        UINT mode;
        UINT frameIndex;
        UINT samplesPerPixel;
        UINT padding;
        float normalBias;
        float maxRayDistance;
        XMFLOAT2 invResolution;
    } constants{};
    constants.directionToLight = directionToLight;
    constants.angularRadius = (std::max)(0.0f, sourceAngularRadius);
    constants.mode = static_cast<UINT>(mode);
    constants.frameIndex = m_dispatchIndex++;
    constants.samplesPerPixel = (std::clamp)(samplesPerPixel, 1u, 16u);
    constants.normalBias = 0.012f;
    constants.maxRayDistance = 1000.0f;
    constants.invResolution = XMFLOAT2(
        1.0f / static_cast<float>((std::max)(1u, m_width)),
        1.0f / static_cast<float>((std::max)(1u, m_height)));
    static_assert(sizeof(ShadowConstants) == sizeof(UINT) * 12u);
    commandList->SetComputeRoot32BitConstants(4, 12, &constants, 0);
    commandList->SetPipelineState1(m_stateObject.Get());

    const D3D12_GPU_VIRTUAL_ADDRESS base =
        m_shaderTable->GetGPUVirtualAddress();
    D3D12_DISPATCH_RAYS_DESC dispatch{};
    dispatch.RayGenerationShaderRecord.StartAddress =
        base + m_rayGenerationOffset;
    dispatch.RayGenerationShaderRecord.SizeInBytes = m_shaderRecordSize;
    dispatch.MissShaderTable.StartAddress = base + m_missOffset;
    dispatch.MissShaderTable.SizeInBytes = m_shaderRecordSize;
    dispatch.MissShaderTable.StrideInBytes = m_shaderRecordSize;
    dispatch.HitGroupTable.StartAddress = base + m_hitGroupOffset;
    dispatch.HitGroupTable.SizeInBytes = m_shaderRecordSize;
    dispatch.HitGroupTable.StrideInBytes = m_shaderRecordSize;
    dispatch.Width = m_width;
    dispatch.Height = m_height;
    dispatch.Depth = 1;
    commandList->DispatchRays(&dispatch);

    const D3D12_RESOURCE_BARRIER outputBarrier = UavBarrier(m_output.Get());
    commandList->ResourceBarrier(1, &outputBarrier);
    const D3D12_RESOURCE_BARRIER toSrv = TransitionBarrier(
        m_output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    commandList->ResourceBarrier(1, &toSrv);
    m_outputState = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
}

void RayTracingSystem::ReleaseBuildResources()
{
    m_blasScratch.clear();
    m_blasScratch.shrink_to_fit();
}
