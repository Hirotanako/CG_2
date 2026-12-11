struct SourceVertex
{
    float3 position;
    float3 normal;
    float2 uv;
};

struct Meshlet
{
    uint vertexOffset;
    uint vertexCount;
    uint primitiveOffset;
    uint primitiveCount;
    uint albedoSrvIndex;
    uint3 padding;
    float4 baseColor;
    float4 uvScaleOffset;
};

StructuredBuffer<SourceVertex> SourceVertices : register(t0);
StructuredBuffer<Meshlet> Meshlets : register(t1);
StructuredBuffer<uint> UniqueVertexIndices : register(t2);
StructuredBuffer<uint> PackedPrimitiveIndices : register(t3);
Texture2D AlbedoTextures[380] : register(t4);
SamplerState LinearWrap : register(s0);

cbuffer MeshFrameConstants : register(b0)
{
    row_major float4x4 World;
    row_major float4x4 ViewProjection;
    row_major float4x4 PreviousWorld;
    row_major float4x4 ViewProjectionNoJitter;
    row_major float4x4 PreviousViewProjectionNoJitter;
    float4 BaseColor;
    uint DebugMeshlets;
    uint FirstMeshlet;
    uint DrawMeshletCount;
    uint Padding0;
};

struct MeshVertexOutput
{
    float4 position : SV_Position;
    float3 worldPosition : TEXCOORD0;
    float3 worldNormal : TEXCOORD1;
    float2 uv : TEXCOORD2;
    float2 motion : TEXCOORD3;
    nointerpolation uint meshletIndex : TEXCOORD4;
    nointerpolation uint albedoSrvIndex : TEXCOORD5;
    nointerpolation float3 materialBaseColor : TEXCOORD6;
};

float2 ClipToUv(float4 clipPosition)
{
    const float2 ndc = clipPosition.xy / max(abs(clipPosition.w), 1e-6);
    return float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
}

[outputtopology("triangle")]
[numthreads(128, 1, 1)]
void MeshMain(
    uint3 groupId : SV_GroupID,
    uint groupThreadId : SV_GroupThreadID,
    out vertices MeshVertexOutput outputVertices[64],
    out indices uint3 outputTriangles[126])
{
    const uint meshletIndex = FirstMeshlet + groupId.x;
    const Meshlet meshlet = Meshlets[meshletIndex];
    SetMeshOutputCounts(meshlet.vertexCount, meshlet.primitiveCount);

    if (groupThreadId < meshlet.vertexCount)
    {
        const uint sourceVertexIndex =
            UniqueVertexIndices[meshlet.vertexOffset + groupThreadId];
        const SourceVertex source = SourceVertices[sourceVertexIndex];

        const float4 worldPosition = mul(float4(source.position, 1.0), World);
        const float4 currentClip = mul(worldPosition, ViewProjection);
        const float4 currentStableClip = mul(worldPosition, ViewProjectionNoJitter);
        const float4 previousWorldPosition =
            mul(float4(source.position, 1.0), PreviousWorld);
        const float4 previousStableClip =
            mul(previousWorldPosition, PreviousViewProjectionNoJitter);

        MeshVertexOutput output;
        output.position = currentClip;
        output.worldPosition = worldPosition.xyz;
        output.worldNormal = normalize(mul(source.normal, (float3x3)World));
        output.uv = source.uv * meshlet.uvScaleOffset.xy + meshlet.uvScaleOffset.zw;
        output.motion = ClipToUv(currentStableClip) - ClipToUv(previousStableClip);
        output.meshletIndex = meshletIndex;
        output.albedoSrvIndex = meshlet.albedoSrvIndex;
        output.materialBaseColor = meshlet.baseColor.rgb;
        outputVertices[groupThreadId] = output;
    }

    if (groupThreadId < meshlet.primitiveCount)
    {
        const uint packed =
            PackedPrimitiveIndices[meshlet.primitiveOffset + groupThreadId];
        outputTriangles[groupThreadId] = uint3(
            packed & 0xffu,
            (packed >> 8u) & 0xffu,
            (packed >> 16u) & 0xffu);
    }
}

float3 MeshletDebugColor(uint meshletIndex)
{
    uint value = meshletIndex * 1664525u + 1013904223u;
    value ^= value >> 16u;
    const float3 color = float3(
        (value & 0xffu) / 255.0,
        ((value >> 8u) & 0xffu) / 255.0,
        ((value >> 16u) & 0xffu) / 255.0);
    return 0.18 + color * 0.82;
}

struct GBufferOutput
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 position : SV_Target2;
    float2 motion : SV_Target3;
};

GBufferOutput MeshPixelMain(MeshVertexOutput input)
{
    GBufferOutput output;
    float3 albedo = pow(
        saturate(AlbedoTextures[NonUniformResourceIndex(input.albedoSrvIndex)]
            .Sample(LinearWrap, input.uv).rgb), 2.2)
        * input.materialBaseColor * BaseColor.rgb;
    if (DebugMeshlets != 0)
        albedo = MeshletDebugColor(input.meshletIndex);

    output.albedo = float4(albedo, 0.0);
    output.normal = float4(normalize(input.worldNormal), 0.72);
    output.position = float4(input.worldPosition, 1.0);
    output.motion = input.motion;
    return output;
}
