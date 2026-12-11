RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float4> GPosition : register(t1);
Texture2D<float4> GNormal : register(t2);
RWTexture2D<float> VisibilityOutput : register(u0);

cbuffer ShadowRayConstants : register(b0)
{
    float3 DirectionToLight;
    float SourceAngularRadius;
    uint ShadowMode;
    uint FrameIndex;
    uint SamplesPerPixel;
    uint Padding0;
    float NormalBias;
    float MaxRayDistance;
    float2 InvResolution;
};

struct ShadowPayload
{
    float visibility;
};

uint Hash(uint value)
{
    value ^= value >> 16;
    value *= 0x7feb352du;
    value ^= value >> 15;
    value *= 0x846ca68bu;
    value ^= value >> 16;
    return value;
}

float Random01(inout uint state)
{
    state = Hash(state);
    return (state & 0x00ffffffu) / 16777216.0;
}

float3 SampleDirectionalDisk(float3 centerDirection, float angularRadius, float2 randomSample)
{
    const float radius = sqrt(randomSample.x) * tan(angularRadius);
    const float phi = 6.28318530718 * randomSample.y;
    const float2 disk = radius * float2(cos(phi), sin(phi));
    const float3 helper = abs(centerDirection.y) < 0.999
        ? float3(0.0, 1.0, 0.0)
        : float3(1.0, 0.0, 0.0);
    const float3 tangent = normalize(cross(helper, centerDirection));
    const float3 bitangent = cross(centerDirection, tangent);
    return normalize(centerDirection + tangent * disk.x + bitangent * disk.y);
}

float TraceVisibility(float3 origin, float3 direction)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001;
    ray.TMax = MaxRayDistance;

    ShadowPayload payload;
    payload.visibility = 1.0;
    TraceRay(
        Scene,
        RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH,
        0xff,
        0,
        1,
        0,
        ray,
        payload);
    return payload.visibility;
}

[shader("raygeneration")]
void RayGeneration()
{
    const uint2 pixel = DispatchRaysIndex().xy;
    if (ShadowMode == 0)
    {
        VisibilityOutput[pixel] = 1.0;
        return;
    }

    const float3 position = GPosition.Load(int3(pixel, 0)).xyz;
    const float3 packedNormal = GNormal.Load(int3(pixel, 0)).xyz;
    if (dot(packedNormal, packedNormal) < 1e-8)
    {
        VisibilityOutput[pixel] = 1.0;
        return;
    }

    const float3 normal = normalize(packedNormal);
    const float3 centerDirection = normalize(DirectionToLight);
    const float3 origin = position + normal * NormalBias
        + centerDirection * (NormalBias * 0.25);

    const uint rayCount = ShadowMode == 1 ? 1u : clamp(SamplesPerPixel, 1u, 16u);
    float visibility = 0.0;
    [loop]
    for (uint sampleIndex = 0; sampleIndex < rayCount; ++sampleIndex)
    {
        float3 rayDirection = centerDirection;
        if (ShadowMode == 2)
        {
            uint randomState = Hash(
                pixel.x + pixel.y * DispatchRaysDimensions().x
                + FrameIndex * 0x9e3779b9u + sampleIndex * 0x85ebca6bu);
            const float2 randomSample = float2(
                Random01(randomState), Random01(randomState));
            rayDirection = SampleDirectionalDisk(
                centerDirection, SourceAngularRadius, randomSample);
        }
        visibility += TraceVisibility(origin, rayDirection);
    }
    VisibilityOutput[pixel] = visibility / rayCount;
}

[shader("miss")]
void Miss(inout ShadowPayload payload)
{
    payload.visibility = 1.0;
}

[shader("closesthit")]
void ClosestHit(
    inout ShadowPayload payload,
    BuiltInTriangleIntersectionAttributes attributes)
{
    payload.visibility = 0.0;
}
