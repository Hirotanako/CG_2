Texture2D<float4> SceneColor : register(t0);
Texture2D<float> SceneDepth : register(t1);
SamplerState LinearClamp : register(s0);

cbuffer AtmosphereConstants : register(b0)
{
    row_major float4x4 InverseViewProjection;
    float4 CameraPositionAndWorldToKm;
    float4 SunDirectionAndIntensity;
    float4 BetaRayleighAndStrength;
    float4 BetaMieAndG;
    // x = Mie strength, y = atmosphere enabled, z = affect objects, w = exposure.
    float4 Controls;
    float4 Resolution;
    float Padding[24];
};

struct FullscreenOutput
{
    float4 position : SV_POSITION;
    float2 uv : TEXCOORD0;
};

FullscreenOutput AtmosphereVS(uint vertexId : SV_VertexID)
{
    FullscreenOutput output;
    const float2 uv = float2((vertexId << 1) & 2, vertexId & 2);
    output.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    output.uv = uv;
    return output;
}

static const float Pi = 3.14159265359;

float RayleighPhase(float cosineTheta)
{
    return 3.0 / (16.0 * Pi) * (1.0 + cosineTheta * cosineTheta);
}

float MiePhase(float cosineTheta, float g)
{
    // Cornette-Shanks, a stable Henyey-Greenstein-style approximation used
    // for forward-scattering aerosols.
    const float g2 = g * g;
    const float denominator = max(1.0 + g2 - 2.0 * g * cosineTheta, 1e-3);
    return 3.0 / (8.0 * Pi) * (1.0 - g2) * (1.0 + cosineTheta * cosineTheta)
        / ((2.0 + g2) * pow(denominator, 1.5));
}

float3 ReconstructWorldPosition(float2 uv, float depth)
{
    const float2 ndc = float2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    float4 world = mul(float4(ndc, depth, 1.0), InverseViewProjection);
    return world.xyz / max(abs(world.w), 1e-6);
}

float3 ToneMap(float3 linearColor)
{
    linearColor = max(linearColor * Controls.w, 0.0);
    linearColor = linearColor / (1.0 + linearColor);
    return pow(saturate(linearColor), 1.0 / 2.2);
}

float3 SunTransmittance(float3 betaRayleigh, float3 betaMie, float3 sunDirection)
{
    // 8.4 km and 1.25 km are the Rayleigh and aerosol zenith optical paths
    // from the lecture. The air-mass term lengthens them near the horizon.
    const float airMass = 1.0 / max(sunDirection.y + 0.12, 0.08);
    return exp(-(betaRayleigh * 8.4 + betaMie * 1.25) * airMass);
}

float3 SkyRadiance(
    float3 viewDirection,
    float3 sunDirection,
    float3 betaRayleigh,
    float3 betaMie)
{
    const float cosineTheta = dot(viewDirection, sunDirection);
    const float horizonAirMass = 1.0 / max(viewDirection.y + 0.12, 0.08);
    const float3 rayleighOpticalDepth = betaRayleigh * (8.4 * horizonAirMass);
    const float3 mieOpticalDepth = betaMie * (1.25 * horizonAirMass);
    const float3 rayleighScatter = 1.0 - exp(-rayleighOpticalDepth);
    const float3 mieScatter = 1.0 - exp(-mieOpticalDepth);
    const float3 sunTransmittance = SunTransmittance(
        betaRayleigh, betaMie, sunDirection);
    return SunDirectionAndIntensity.w * sunTransmittance *
        (rayleighScatter * RayleighPhase(cosineTheta) +
         mieScatter * MiePhase(cosineTheta, BetaMieAndG.w));
}

float3 ApplyAerialPerspective(
    float3 surfaceColor,
    float3 viewDirection,
    float distanceKm,
    float3 sunDirection,
    float3 betaRayleigh,
    float3 betaMie)
{
    const float3 extinction = betaRayleigh + betaMie;
    const float3 transmittance = exp(-extinction * max(distanceKm, 0.0));
    const float cosineTheta = dot(viewDirection, sunDirection);
    const float3 phaseWeightedScattering =
        betaRayleigh * RayleighPhase(cosineTheta) +
        betaMie * MiePhase(cosineTheta, BetaMieAndG.w);
    const float3 sourceRatio = phaseWeightedScattering / max(extinction, 1e-5);
    const float3 inScattering = SunDirectionAndIntensity.w *
        SunTransmittance(betaRayleigh, betaMie, sunDirection) *
        sourceRatio * (1.0 - transmittance);
    return surfaceColor * transmittance + inScattering;
}

float4 AtmospherePS(FullscreenOutput input) : SV_Target0
{
    const int2 pixel = clamp(
        int2(input.position.xy), int2(0, 0), int2(Resolution.xy) - 1);
    const float3 sceneColor = SceneColor.Load(int3(pixel, 0)).rgb;
    const float depth = SceneDepth.Load(int3(pixel, 0));

    if (Controls.y < 0.5)
        return float4(ToneMap(sceneColor), 1.0);

    const float3 cameraPosition = CameraPositionAndWorldToKm.xyz;
    const float3 farPoint = ReconstructWorldPosition(input.uv, 1.0);
    const float3 viewDirection = normalize(farPoint - cameraPosition);
    const float3 sunDirection = normalize(SunDirectionAndIntensity.xyz);
    const float3 betaRayleigh =
        BetaRayleighAndStrength.rgb * BetaRayleighAndStrength.w;
    const float3 betaMie = BetaMieAndG.rgb * Controls.x;

    float3 result;
    if (depth >= 0.99999)
    {
        result = SkyRadiance(
            viewDirection, sunDirection, betaRayleigh, betaMie);
    }
    else if (Controls.z > 0.5)
    {
        const float3 worldPosition = ReconstructWorldPosition(input.uv, depth);
        const float distanceKm = length(worldPosition - cameraPosition) *
            CameraPositionAndWorldToKm.w;
        result = ApplyAerialPerspective(
            sceneColor, viewDirection, distanceKm,
            sunDirection, betaRayleigh, betaMie);
    }
    else
    {
        result = sceneColor;
    }

    return float4(ToneMap(result), 1.0);
}
