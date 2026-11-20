// Этап геометрии отложенного рендера (G-buffer) + каскадные тени (CSM) + PCF.

cbuffer FrameCB : register(b0)
{
    row_major float4x4 World;
    row_major float4x4 ViewProj;
    row_major float4x4 PrevWorld;
    row_major float4x4 ViewProjNoJitter;
    row_major float4x4 PrevViewProjNoJitter;
    float4 TimeCamPos;
    float4 UvAnimAndPad;
    float4 PrevTimeAndPad;
    float _PadRest[36];
};

cbuffer MatCB : register(b1)
{
    float4 Kd;
    float2 UvScale;
    float2 UvOffset;
    float3 Ks;
    float Ns;
    uint UseUvAnim;
    uint HasMetallicTex;
    uint UseSwayAnim;
    float Metallic;
    float Roughness;
    uint HasNormalTex;
    float2 PadMaterial;
    float4 _PadMat[11];
};

Texture2D Albedo : register(t0);
Texture2D MetallicMap : register(t1);
Texture2D RoughnessMap : register(t2);
Texture2D NormalMap : register(t3);
SamplerState Samp : register(s0);

struct GeoVsIn
{
    float3 pos : POSITION;
    float3 normal : NORMAL;
    float2 uv : TEXCOORD0;
};

struct GeoVsOut
{
    float4 clipPos : SV_POSITION;
    float3 nrmW : NORMAL;
    float3 posW : POSITION0;
    float2 uv : TEXCOORD0;
    float2 motion : TEXCOORD1;
};

float3 ApplyCurtainSway(float3 posL, float time)
{
    float hang = saturate(posL.y * 0.0065);
    float phase = posL.x * 0.028 + posL.z * 0.022;
    float s1 = sin(time * (1.05 * UvAnimAndPad.w) + phase);
    float s2 = sin(time * 1.55 + phase * 1.35 + 1.7) * 0.42;
    float sway = (s1 + s2) * UvAnimAndPad.z * hang;
    posL.x += sway;
    posL.z += sway * 0.28;
    return posL;
}

GeoVsOut GeometryVS(GeoVsIn input)
{
    GeoVsOut o;
    float3 posL = input.pos;
    float3 prevPosL = input.pos;
    if (UseSwayAnim != 0)
    {
        posL = ApplyCurtainSway(posL, TimeCamPos.x);
        prevPosL = ApplyCurtainSway(prevPosL, PrevTimeAndPad.x);
    }

    float4 wpos = mul(float4(posL, 1.0f), World);
    float4 prevWpos = mul(float4(prevPosL, 1.0f), PrevWorld);
    o.clipPos = mul(wpos, ViewProj);
    float3x3 W = (float3x3)World;
    o.nrmW = normalize(mul(input.normal, W));
    o.posW = wpos.xyz;
    o.uv = input.uv;
    float4 currentNoJitter = mul(wpos, ViewProjNoJitter);
    float4 previousNoJitter = mul(prevWpos, PrevViewProjNoJitter);
    float2 currentUv = currentNoJitter.xy / currentNoJitter.w * float2(0.5, -0.5) + 0.5;
    float2 previousUv = previousNoJitter.xy / previousNoJitter.w * float2(0.5, -0.5) + 0.5;
    o.motion = currentUv - previousUv;
    return o;
}

GeoVsOut ShadowVS(GeoVsIn input)
{
    GeoVsOut o;
    float3 posL = input.pos;
    if (UseSwayAnim != 0)
        posL = ApplyCurtainSway(posL, TimeCamPos.x);
    float4 wpos = mul(float4(posL, 1.0f), World);
    o.clipPos = mul(wpos, ViewProj);
    o.nrmW = float3(0, 0, 0);
    o.posW = wpos.xyz;
    o.uv = input.uv;
    o.motion = 0.0;
    return o;
}

struct GeoRtOut
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 position : SV_Target2;
    float2 motion : SV_Target3;
};

GeoRtOut GeometryPS(GeoVsOut input)
{
    GeoRtOut o;
    float time = TimeCamPos.x;
    float2 uv = input.uv * UvScale + UvOffset;
    if (UseUvAnim != 0)
        uv += UvAnimAndPad.xy * time;
    // Base-color images are authored in sRGB, while all BRDF math must happen
    // in linear space. Metallic, roughness and normals remain linear data.
    float3 a = pow(saturate(Albedo.Sample(Samp, uv).rgb), 2.2) * Kd.rgb;
    float metallic = saturate(Metallic);
    if (HasMetallicTex != 0)
        metallic = saturate(metallic * MetallicMap.Sample(Samp, uv).r);
    float roughness = clamp(Roughness * RoughnessMap.Sample(Samp, uv).r, 0.045, 1.0);

    float3 normalW = normalize(input.nrmW);
    if (HasNormalTex != 0)
    {
        float3 tangentNormal = NormalMap.Sample(Samp, uv).xyz * 2.0 - 1.0;
        float3 dpdx = ddx(input.posW);
        float3 dpdy = ddy(input.posW);
        float2 duvdx = ddx(uv);
        float2 duvdy = ddy(uv);
        float determinant = duvdx.x * duvdy.y - duvdx.y * duvdy.x;
        float inverseDeterminant = sign(determinant) / max(abs(determinant), 1e-8);
        float3 tangent = (dpdx * duvdy.y - dpdy * duvdx.y) * inverseDeterminant;
        tangent = normalize(tangent - normalW * dot(normalW, tangent));
        float3 bitangent = normalize(
            (-dpdx * duvdy.x + dpdy * duvdx.x) * inverseDeterminant);
        normalW = normalize(
            tangent * tangentNormal.x + bitangent * tangentNormal.y + normalW * tangentNormal.z);
    }

    // Albedo.a and Normal.a carry the PBR parameters through the G-buffer.
    o.albedo = float4(a, metallic);
    o.normal = float4(normalW, roughness);
    o.position = float4(input.posW, 1);
    o.motion = input.motion;
    return o;
}

// --- Lighting pass ---

Texture2D GAlbedo : register(t0);
Texture2D GNormal : register(t1);
Texture2D GPos : register(t2);
Texture2DArray ShadowMap : register(t3);
Texture2D EnvironmentMap : register(t4);
Texture2D ShadowOverlayMap : register(t5);
SamplerState GSamp : register(s0);
SamplerComparisonState ShadowSamp : register(s1);
SamplerState EnvironmentSamp : register(s2);

#define LIGHT_DIR 0
#define LIGHT_POINT 1
#define LIGHT_SPOT 2
#define MAX_LIGHTS 8
#define MAX_CASCADES 4
#define SHADOW_OVERLAY_ENABLED 0

struct GpuLight
{
    float4 position_range;
    float4 direction_cosOuter;
    float4 color_intensity;
    uint type;
    float spotCosInner;
    uint2 pad;
};

cbuffer LightingCB : register(b0)
{
    float4 CameraPos_pad;
    float4 InvScreen_pad;
    uint LightCount;
    uint3 padHdr;
    GpuLight Lights[MAX_LIGHTS];
};

cbuffer ShadowCB : register(b1)
{
    row_major float4x4 LightViewProj[MAX_CASCADES];
    row_major float4x4 CameraView;
    float4 CascadeSplits;
    float4 ShadowParams;
};

struct FsOut
{
    float4 pos : SV_POSITION;
    float2 uv : TEXCOORD0;
};

FsOut LightingFullscreenVS(uint vid : SV_VertexID)
{
    FsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv * float2(2.f, -2.f) + float2(-1.f, 1.f), 0.f, 1.f);
    // Render directly to the swap chain. The removed post-process used to do
    // a second Y flip, so keeping the old flip here inverted the whole image.
    o.uv = uv;
    return o;
}

uint SelectCascade(float viewDepth)
{
    if (viewDepth < CascadeSplits.x)
        return 0;
    if (viewDepth < CascadeSplits.y)
        return 1;
    if (viewDepth < CascadeSplits.z)
        return 2;
    return 3;
}

float SampleShadowCascade(float3 samplePos, float3 N, float3 Ldir, uint cascade)
{
    float4 clip = mul(float4(samplePos, 1.f), LightViewProj[cascade]);
    float3 ndc = clip.xyz / clip.w;
    if (ndc.x < -1.f || ndc.x > 1.f || ndc.y < -1.f || ndc.y > 1.f ||
        ndc.z <= 0.f || ndc.z >= 1.f)
        return 1.f;

    float2 uv = ndc.xy * 0.5f + 0.5f;
    uv.y = 1.f - uv.y;
    float depth = ndc.z;

    float ndotl = saturate(dot(N, Ldir));
    float slope = sqrt(1.f - ndotl * ndotl) / max(ndotl, 0.08f);
    float bias = ShadowParams.y + min(ShadowParams.w * slope, 0.004f);

    float texel = ShadowParams.x * 1.25f;
    float shadow = 0.f;

    [unroll]
    for (int dy = -2; dy <= 2; ++dy)
    {
        [unroll]
        for (int dx = -2; dx <= 2; ++dx)
        {
            float2 offset = float2(dx, dy) * texel;
            shadow += ShadowMap.SampleCmpLevelZero(
                ShadowSamp,
                float3(uv + offset, cascade),
                depth - bias);
        }
    }
    return shadow / 25.f;
}

float SampleShadowPCF(float3 worldPos, float3 N, float3 Ldir)
{
    const float3 samplePos = worldPos + N * ShadowParams.z;
    const float viewDepth = mul(float4(samplePos, 1.f), CameraView).z;
    const uint cascade = SelectCascade(viewDepth);
    float result = SampleShadowCascade(samplePos, N, Ldir, cascade);

    // Blend the last 12% of a cascade with the next one. Without this, the
    // change in texel density creates a visible line/pop at every split.
    if (cascade < MAX_CASCADES - 1)
    {
        const float cascadeNear = cascade == 0 ? 0.1f : CascadeSplits[cascade - 1];
        const float cascadeFar = CascadeSplits[cascade];
        const float blendWidth = max((cascadeFar - cascadeNear) * 0.12f, 0.001f);
        const float blend = saturate((viewDepth - (cascadeFar - blendWidth)) / blendWidth);
        if (blend > 0.f)
        {
            const float nextShadow = SampleShadowCascade(samplePos, N, Ldir, cascade + 1);
            result = lerp(result, nextShadow, blend);
        }
    }
    return result;
}

static const float PI = 3.14159265359;

float DistributionGGX(float3 N, float3 H, float roughness)
{
    float a = roughness * roughness;
    float a2 = a * a;
    float nDotH = saturate(dot(N, H));
    float denominator = nDotH * nDotH * (a2 - 1.0) + 1.0;
    return a2 / max(PI * denominator * denominator, 1e-5);
}

float GeometrySchlickGGX(float nDotV, float roughness)
{
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return nDotV / max(nDotV * (1.0 - k) + k, 1e-5);
}

float GeometrySmith(float3 N, float3 V, float3 L, float roughness)
{
    return GeometrySchlickGGX(saturate(dot(N, V)), roughness)
        * GeometrySchlickGGX(saturate(dot(N, L)), roughness);
}

float3 FresnelSchlick(float cosTheta, float3 f0)
{
    return f0 + (1.0 - f0) * pow(1.0 - saturate(cosTheta), 5.0);
}

float3 FresnelSchlickRoughness(float cosTheta, float3 f0, float roughness)
{
    return f0 + (max(float3(1.0 - roughness, 1.0 - roughness, 1.0 - roughness), f0) - f0)
        * pow(1.0 - saturate(cosTheta), 5.0);
}

float2 DirectionToLatLong(float3 direction)
{
    direction = normalize(direction);
    return float2(atan2(direction.z, direction.x) / (2.0 * PI) + 0.5,
        acos(clamp(direction.y, -1.0, 1.0)) / PI);
}

float3 SampleEnvironment(float3 direction)
{
    return EnvironmentMap.SampleLevel(EnvironmentSamp, DirectionToLatLong(direction), 0).rgb;
}

float4 LightingPS(FsOut pin) : SV_Target0
{
    float4 albedoMetallic = GAlbedo.Sample(GSamp, pin.uv);
    float3 alb = albedoMetallic.rgb;
    float metallic = saturate(albedoMetallic.a);
    float4 normalRoughness = GNormal.Sample(GSamp, pin.uv);
    float3 N = normalRoughness.xyz;
    float roughness = clamp(normalRoughness.a, 0.045, 1.0);
    float3 P = GPos.Sample(GSamp, pin.uv).xyz;

    if (dot(N, N) < 1e-6f)
        return float4(alb, 1.f);

    N = normalize(N);
    float3 V = normalize(CameraPos_pad.xyz - P);
    float nDotV = saturate(dot(N, V));
    float3 f0 = lerp(float3(0.04, 0.04, 0.04), alb, metallic);
    float3 directLighting = 0.0;
    float directionalShadowVisibility = 1.0;

    for (uint i = 0; i < LightCount; ++i)
    {
        GpuLight Lg = Lights[i];
        float3 Lc = Lg.color_intensity.xyz;
        float I = Lg.color_intensity.w;
        float3 Ldir = float3(0, 0, 0);
        float att = 1.f;
        float shadow = 1.f;

        if (Lg.type == LIGHT_DIR)
        {
            Ldir = normalize(-Lg.direction_cosOuter.xyz);
            shadow = SampleShadowPCF(P, N, Ldir);
            directionalShadowVisibility = min(directionalShadowVisibility, shadow);
        }
        else if (Lg.type == LIGHT_POINT)
        {
            float3 toL = Lg.position_range.xyz - P;
            float dist = length(toL);
            if (dist > Lg.position_range.w)
                continue;
            Ldir = toL / max(dist, 1e-5);
            float t = 1.f - saturate(dist / Lg.position_range.w);
            att = t * t / max(dist * dist, 0.04);
        }
        else
        {
            float3 toL = Lg.position_range.xyz - P;
            float dist = length(toL);
            if (dist > Lg.position_range.w)
                continue;
            Ldir = toL / max(dist, 1e-5);
            float t = 1.f - saturate(dist / Lg.position_range.w);
            att = t * t / max(dist * dist, 0.04);
            float3 axis = normalize(Lg.direction_cosOuter.xyz);
            float rho = dot(-Ldir, axis);
            float cosO = Lg.direction_cosOuter.w;
            float cosI = Lg.spotCosInner;
            float spot = saturate((rho - cosO) / max(cosI - cosO, 1e-4));
            att *= spot * spot;
        }

        float nDotL = saturate(dot(N, Ldir));
        float3 H = normalize(Ldir + V);
        float3 fresnel = FresnelSchlick(saturate(dot(H, V)), f0);
        float distribution = DistributionGGX(N, H, roughness);
        float geometry = GeometrySmith(N, V, Ldir, roughness);
        float3 specular = distribution * geometry * fresnel
            / max(4.0 * nDotV * nDotL, 1e-4);
        float3 diffuseWeight = (1.0 - fresnel) * (1.0 - metallic);
        float3 radiance = Lc * I * att * shadow;
        directLighting += (diffuseWeight * alb / PI + specular) * radiance * nDotL;
    }

    // IBL ambient: the normal samples diffuse irradiance, while the reflected
    // view vector samples the specular environment. Rough surfaces blend the
    // reflection toward the low-frequency irradiance direction.
    float3 reflection = reflect(-V, N);
    float3 irradiance = SampleEnvironment(N);
    float3 reflectedEnvironment = SampleEnvironment(reflection);
    float3 prefilteredEnvironment = lerp(reflectedEnvironment, irradiance, roughness * roughness);
    float3 ambientFresnel = FresnelSchlickRoughness(nDotV, f0, roughness);
    float3 ambientDiffuseWeight = (1.0 - ambientFresnel) * (1.0 - metallic);
    float2 environmentBrdf = float2(1.0 - roughness * 0.55, roughness * 0.04);
    float3 ambient = ambientDiffuseWeight * irradiance * alb
        + prefilteredEnvironment * (ambientFresnel * environmentBrdf.x + environmentBrdf.y);

    float3 color = directLighting + ambient * 0.45;

    // Use the existing PCF visibility as a soft mask. Robi is projected in
    // world space so it stays attached to the wall when the camera moves.
#if SHADOW_OVERLAY_ENABLED
    const float3 absNormal = abs(N);
    const float wallMask = smoothstep(0.72, 0.92, 1.0 - absNormal.y);
    float2 overlayUv = absNormal.x > absNormal.z
        ? float2(P.z, -P.y)
        : float2(P.x, -P.y);
    // One image tile per 5 world units. frac() makes the texture repeat
    // independently on differently oriented vertical walls.
    overlayUv = frac(overlayUv * 0.20);
    float3 overlaySrgb = ShadowOverlayMap.Sample(GSamp, overlayUv).rgb;
    float3 overlayLinear = pow(saturate(overlaySrgb), 2.2);
    // Ignore the noisiest edge of the PCF penumbra: it changes with tiny
    // sub-texel camera movements and previously made the full-screen image
    // flash. The transition remains soft, but Robi appears only in a stable,
    // sufficiently deep part of the shadow.
    float shadowMask = smoothstep(0.35, 0.82, 1.0 - directionalShadowVisibility);
    color = lerp(color, overlayLinear, shadowMask * wallMask * 0.82);
#endif

    // AtmosphereSystem consumes this linear HDR result. Scattering must happen
    // before the single tone-map/gamma conversion in Atmosphere.hlsl.
    return float4(color, 1.f);
}
