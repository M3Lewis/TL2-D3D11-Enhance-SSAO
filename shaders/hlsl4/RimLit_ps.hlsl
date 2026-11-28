struct VS_OUTPUT
{
    float4 Pos       : SV_POSITION;
    float4 Color     : COLOR0;
    float4 ColorSpec : COLOR1;
    float  fogDist   : FOGDISTANCE;
    float4 Texcoord0 : TEXCOORD0;
    float4 Texcoord1 : TEXCOORD1;
    float4 Texcoord2 : TEXCOORD2;
    float4 Texcoord3 : TEXCOORD3;
    float4 Texcoord4 : TEXCOORD4;
    float4 Texcoord5 : TEXCOORD5;
    float4 Texcoord6 : TEXCOORD6;
    float4 Texcoord7 : TEXCOORD7;
};

Texture2D    Texture0     : register(t0);
SamplerState Sampler0     : register(s0);
Texture2D    Texture1     : register(t1);
TextureCube  TextureCube1 : register(t1);
SamplerState Sampler1     : register(s1);
TextureCube  TextureCube2 : register(t2);
SamplerState Sampler2     : register(s2);
Texture2D    Texture3     : register(t3); // Optional companion _tl2n.dds (DXT5nm: A = nx, G = ny)
Texture2D    Texture4     : register(t4); // Optional companion _tl2s.dds (DXT1: R = smoothness, G = metal, B = cavityAO)

float4x4 View;
float4 BaseLightAmbient;
float4 DirectionalLight0_Direction;
float4 DirectionalLight0_Diffuse;
float4 PointLight0_Diffuse;
float4 PointLight0_Specular;
float3 PointLight0_Position;
float  PointLight0_Range;
float3 PointLight0_Attenuation;
float4 PointLight1_Diffuse;
float4 PointLight1_Specular;
float3 PointLight1_Position;
float  PointLight1_Range;
float3 PointLight1_Attenuation;
float4 PointLight2_Diffuse;
float4 PointLight2_Specular;
float3 PointLight2_Position;
float  PointLight2_Range;
float3 PointLight2_Attenuation;
float4 MaterialDiffuse;
float  MaterialPower;

float  AlphaRejectValue;
float4 FogColor;
float  FogStart;
float  FogEnd;
float  FogDensity;

// p3Flags:
//   x = rim stage blend op (0=none, 1=modulate, 2=add, 3=alpha_blend, 4=modulate_x2, 5=modulate_x4)
//   y = alpha reject compare func (Ogre CompareFunction: 0=fail,1=pass,2=<,3<=,4==,5!=,6>=,7>)
//   z = fog mode (0=none, 1=exp, 2=exp2, 3=linear)
//   w = unused
float4 p3Flags = float4(2.0, 1.0, 0.0, 1.0);

// p3Flags2:
//   x = stage1 blend op in 3-stage RimLit (0=none, 1=modulate, 2=add, 3=alpha_blend, 4=modulate_x2, 5=modulate_x4)
//   y = enviro coord swap in 3-stage RimLit (0: tc1=uv2D, tc2=cubeDir; 1: tc1=cubeDir, tc2=uv2D)
//   z = companion map mode (0=none, 1=norm only, 2=spec only, 3=both _tl2n and _tl2s)
//   w = isSkinned VS (0=fixed-func VS using FFP light uniforms, 1=HardwareSkinning* using Texcoord3..5)
float4 p3Flags2 = float4(0.0, 0.0, 0.0, 0.0);

// p3EnhanceFlags:
//   x = F11 AF+PointLight scale (0..2)
//   y = P0-1 RimLit dynamic relief, metallic specular & 3-stage _GLO boost scale (0..2)
//   z = Phase 3 material clarity & micro-normal slope scale (0..2)
//   w = Dynamic weather rain wetness scale (0..1)
float4 p3EnhanceFlags = float4(1.0, 1.0, 1.0, 0.0);

// p3CurvatureParams (Direction B: 3D Geometric Derivative Curvature & Specular AA):
//   x = Convexity dry-brush highlight scale (0..2, 0 = off)
//   y = Concavity micro-crevice darkening scale (0..2, 0 = off)
//   z = Geometric Specular AA strength (0..1)
//   w = Reserved (0)
float4 p3CurvatureParams = float4(1.0, 1.0, 1.0, 0.0);

float3 ApplyTextureStageOp(float3 baseColor, float4 tSample, int op)
{
    if (op == 1)
        return saturate(baseColor * tSample.rgb);
    if (op == 2)
        return saturate(baseColor + tSample.rgb);
    if (op == 3)
        return saturate(lerp(baseColor, tSample.rgb, tSample.a));
    if (op == 4)
        return saturate(baseColor * (tSample.rgb * 2.0));
    if (op == 5)
        return saturate(baseColor * (tSample.rgb * 4.0));
    return baseColor;
}

float3 CombineRim(float3 baseColor, float4 rimSample, float fresnelWeight, int op)
{
    if (op == 1)
        return baseColor * lerp(float3(1.0, 1.0, 1.0), rimSample.rgb, saturate(fresnelWeight));
    if (op == 2)
        return baseColor + rimSample.rgb * fresnelWeight;
    if (op == 3)
        return lerp(baseColor, rimSample.rgb, saturate(rimSample.a * fresnelWeight));
    if (op == 4)
        return baseColor * lerp(float3(1.0, 1.0, 1.0), rimSample.rgb * 2.0, saturate(fresnelWeight));
    if (op == 5)
        return saturate(baseColor * lerp(float3(1.0, 1.0, 1.0), rimSample.rgb * 4.0, saturate(fresnelWeight)));
    return baseColor + rimSample.rgb * fresnelWeight;
}

float3 CombineDiffuseAndSpec(float3 diff, float3 spec)
{
    float3 baseDiff = max(diff, 0.0);
    float3 raw = baseDiff + max(spec, 0.0);

    const float knee = 0.90;
    const float headroom = 1.0 - knee; // 0.10
    float3 over = max(raw - knee, 0.0);
    // Asymptotic compression: as over -> inf, compressed -> knee + headroom = 1.0
    float3 compressed = min(raw, knee) + (over * headroom) / (headroom + over);

    // AgX-style highlight desaturation towards bright white core on extreme highlights (> 0.90)
    float rawLum = dot(raw, float3(0.299, 0.587, 0.114));
    float desat = saturate((rawLum - knee) * 2.8);
    compressed = lerp(compressed, float3(1.0, 1.0, 1.0), desat * 0.65);

    // Critical protection: lantern cores, white hair, bright diffuse retain full brightness to trigger Bloom
    return saturate(max(compressed, min(baseDiff, 1.0)));
}

float3 ApplyOgreFog(float3 color, float rawFogDist, int fogMode)
{
    if (fogMode <= 0)
        return color;

    float d = abs(rawFogDist);
    float f = 1.0;
    if (fogMode == 1)
        f = saturate(exp(-FogDensity * d));
    else if (fogMode == 2)
    {
        float k = FogDensity * d;
        f = saturate(exp(-(k * k)));
    }
    else if (fogMode == 3)
    {
        f = saturate((FogEnd - d) / max(FogEnd - FogStart, 1e-5));
    }
    return lerp(FogColor.rgb, color, f);
}

bool PassesAlphaReject(float alpha, float threshold, int func)
{
    if (func == 0) return false;
    if (func == 2) return alpha < threshold;
    if (func == 3) return alpha <= threshold;
    if (func == 4) return abs(alpha - threshold) < 1e-4;
    if (func == 5) return abs(alpha - threshold) >= 1e-4;
    if (func == 6) return alpha >= threshold;
    if (func == 7) return alpha > threshold;
    return true;
}

struct SurfaceDetail
{
    float3 albedo;
    float3 microNormal;
    float  detailFade;
    float  smoothness;
    float  metalMask;
    float  cavityMask;
};

SurfaceDetail AnalyzeSurfaceDetail(
    float2 uv,
    float2 duvX,
    float2 duvY,
    float3 centerAlbedo,
    float3 baseNormal,
    bool hasNormal,
    bool hasCompanionMaps,
    float p3Scale,
    bool needCavity)
{
    SurfaceDetail sd;
    sd.albedo = centerAlbedo;
    sd.microNormal = baseNormal;
    sd.detailFade = 0.0;
    sd.smoothness = 0.0;
    sd.metalMask = 0.0;
    sd.cavityMask = 0.0;

    // Early-exit when companion normal & spec maps are present:
    // avoids 4 redundant texture fetches and eliminates double crevice AO darkening.
    if (hasCompanionMaps)
    {
        return sd;
    }

    float lenX = length(duvX);
    float lenY = length(duvY);
    float uvFoot = max(lenX, lenY);
    float fade = 1.0 - smoothstep(0.004, 0.016, uvFoot);
    float cavityFade = 1.0 - smoothstep(0.012, 0.042, uvFoot);

    float3 avg4 = centerAlbedo;
    float gx = 0.0;
    float gy = 0.0;

    if ((fade > 0.01 || (needCavity && cavityFade > 0.01)) && uvFoot > 1e-6 && uvFoot < 0.048)
    {
        float maxStep = 0.0034;
        float2 stepX = (lenX > maxStep) ? (duvX * (maxStep / lenX)) : duvX;
        float2 stepY = (lenY > maxStep) ? (duvY * (maxStep / lenY)) : duvY;

        float3 sXp = Texture0.SampleGrad(Sampler0, uv + stepX * 0.85, duvX, duvY).rgb;
        float3 sXm = Texture0.SampleGrad(Sampler0, uv - stepX * 0.85, duvX, duvY).rgb;
        float3 sYp = Texture0.SampleGrad(Sampler0, uv + stepY * 0.85, duvX, duvY).rgb;
        float3 sYm = Texture0.SampleGrad(Sampler0, uv - stepY * 0.85, duvX, duvY).rgb;

        avg4 = (sXp + sXm + sYp + sYm) * 0.25;

        const float3 lumaW = float3(0.299, 0.587, 0.114);
        float lumC = dot(centerAlbedo, lumaW);
        float lumAvg = dot(avg4, lumaW);
        gx = dot(sXp - sXm, lumaW);
        gy = -dot(sYp - sYm, lumaW);

        // Filter out DXT1 block artifacts on smooth skin/clothing
        float fineSignal = abs(lumC - lumAvg) + max(abs(gx), abs(gy)) * 0.5;
        float dxtGate = smoothstep(0.005, 0.022, fineSignal);

        // Zero-mean micro-detail clarity + subtle crevice etching
        float lumHeadroom = saturate(min(lumC, 1.0 - lumC) * 4.5);
        float3 highFreq = clamp(centerAlbedo - avg4, -0.07, 0.07);
        float3 enhanced = saturate(centerAlbedo + highFreq * (0.42 * fade * lumHeadroom * dxtGate * p3Scale));

        float dip = max(lumAvg - lumC, 0.0);
        float crevice = 1.0 - saturate(dip * 1.15) * saturate(0.16 * fade * p3Scale);
        sd.albedo = enhanced * crevice;
        sd.detailFade = fade;

        // Zero-extra-fetch armor/weapon seam cavity mask for Direction B
        float relDip = dip / max(lumAvg, 0.12);
        sd.cavityMask = saturate(relDip * 1.65) * smoothstep(0.014, 0.055, dip) * cavityFade * dxtGate * smoothstep(0.04, 0.15, lumAvg);

        if (hasNormal)
        {
            float3 rawGrad = float3(gx * 1.65, gy * 1.65, 0.0) * dxtGate;
            float3 tanGrad = rawGrad - baseNormal * dot(rawGrad, baseNormal);
            float gradLen = length(tanGrad);
            if (gradLen > 1e-5)
            {
                float shapedLen = (gradLen * 1.8) / (1.0 + gradLen * 2.4);
                tanGrad *= (shapedLen / gradLen);
            }
            sd.microNormal = normalize(baseNormal - tanGrad * (fade * p3Scale));
        }
    }

    float maxC = max(sd.albedo.r, max(sd.albedo.g, sd.albedo.b));
    float minC = min(sd.albedo.r, min(sd.albedo.g, sd.albedo.b));
    float sat = (maxC > 1e-4) ? ((maxC - minC) / maxC) : 0.0;
    float lum = dot(sd.albedo, float3(0.299, 0.587, 0.114));
    float lumAvg = dot(avg4, float3(0.299, 0.587, 0.114));
    float localNoise = saturate(abs(lum - lumAvg) * 3.5 + (abs(gx) + abs(gy)) * 1.5);

    sd.smoothness = saturate((1.0 - localNoise * 0.62) * smoothstep(0.08, 0.34, lum));
    sd.metalMask = (1.0 - smoothstep(0.16, 0.38, sat)) *
                   smoothstep(0.14, 0.28, lum) *
                   (1.0 - smoothstep(0.72, 0.88, lum)) *
                   saturate(1.0 - localNoise * 0.45);
    // Non-metals (skin, beard, fabric, wood, stone) MUST be matte; high lum != polished mirror
    sd.smoothness = min(sd.smoothness, lerp(0.18, 0.95, sd.metalMask));
    return sd;
}

float3 PerturbNormalFromMap(float3 N, float3 V_unnorm, float2 uv, float3 tsNormal, float bumpScale)
{
    float3 dp1 = ddx(-V_unnorm);
    float3 dp2 = ddy(-V_unnorm);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);

    float3 dp2perp = cross(N, dp2);
    float3 dp1perp = cross(dp1, N);
    float3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    float3 B = dp2perp * duv1.y + dp1perp * duv2.y;

    float maxSq = max(dot(T, T), dot(B, B));
    if (maxSq < 1e-10)
        return N;

    float invmax = rsqrt(maxSq);
    float3x3 tbn = float3x3(T * invmax, B * invmax, N);
    float3 scaled = float3(tsNormal.x * bumpScale, tsNormal.y * bumpScale, max(tsNormal.z, 0.05));
    return normalize(mul(scaled, tbn));
}

struct GeometricCurvature
{
    float convex;
    float concave;
    float geomRoughness2;
    float envAaAtten;
};

// Direction B: Resolution-independent 3D world-space mean curvature + Tokuyoshi-Kaplanyan Specular AA.
// Strictly uses geometric base normal N (never 2D texture microNormal) and soft-saturation clamp.
GeometricCurvature EvaluateGeometricCurvature(
    float3 N,
    float3 V_unnorm,
    float3 V,
    bool   hasNormal,
    float  detailWeight,
    float4 curvParams)
{
    GeometricCurvature gc;
    gc.convex = 0.0;
    gc.concave = 0.0;
    gc.geomRoughness2 = 0.0;
    gc.envAaAtten = 1.0;

    if (max(curvParams.x, max(curvParams.y, curvParams.z)) <= 0.005)
        return gc;

    float3 dNdx = ddx(N);
    float3 dNdy = ddy(N);
    float3 Pview = -V_unnorm;
    float3 dPdx = ddx(Pview);
    float3 dPdy = ddy(Pview);

    if (!hasNormal)
        return gc;

    if (curvParams.z > 0.005)
    {
        float normalVar = dot(dNdx, dNdx) + dot(dNdy, dNdy);
        gc.geomRoughness2 = min(normalVar * (0.45 * curvParams.z), 0.16);
        gc.envAaAtten = 1.0 / (1.0 + normalVar * (1.25 * curvParams.z));
    }

    if (curvParams.x <= 0.005 && curvParams.y <= 0.005)
        return gc;

    // World-space mean curvature kappa = (dNdx . dPdx)/|dPdx|^2 + (dNdy . dPdy)/|dPdy|^2 (1/meter).
    // Resolution- & zoom-invariant: high-pass sharp ridge filter avoids whitening smooth limbs/hoods/armor plates.
    float dpX2 = dot(dPdx, dPdx);
    float dpY2 = dot(dPdy, dPdy);
    float kappa = 0.0;
    float distFade = 1.0;

    if (dpX2 > 1e-8 || dpY2 > 1e-8)
    {
        float kx = (dpX2 > 1e-8) ? (dot(dNdx, dPdx) / max(dpX2, 0.00004)) : 0.0;
        float ky = (dpY2 > 1e-8) ? (dot(dNdy, dPdy) / max(dpY2, 0.00004)) : 0.0;
        kappa = kx + ky;
        float pixSpan = sqrt(max(dpX2, dpY2));
        distFade = 1.0 - smoothstep(0.22, 0.75, pixSpan);
    }
    else
    {
        kappa = (dNdx.x - dNdy.y) * 65.0;
    }

    // Protect only the outermost grazing silhouette (owned by Direction A Ink & RimLit).
    float viewGate = smoothstep(0.05, 0.22, saturate(dot(N, V)));
    float weight = viewGate * distFade * detailWeight;

    if (kappa > 0.0)
    {
        // High-pass sharp ridge filter: deadzone 5.5 m^-1 + squared soft-saturation ignores broad rounded limbs
        // (R >= 15cm) while sharply catching tight 3D armor bevels & weapon ridges (R <= 5cm, kappa >= 20 m^-1).
        float gated = max(kappa - 5.5, 0.0);
        float softMag = (gated * 0.055) / (1.0 + gated * 0.055);
        gc.convex = (softMag * softMag) * weight;
    }
    else
    {
        // Concave geometry is scarce on convex-assembled low-poly meshes; use a gentler deadzone (2.0 m^-1).
        float gated = max(-kappa - 2.0, 0.0);
        float softMag = (gated * 0.12) / (1.0 + gated * 0.12);
        gc.concave = softMag * weight;
    }

    return gc;
}

// Stylized microfacet GGX distribution with energy-preserving Tokuyoshi-Kaplanyan Specular AA
float EvaluateGgxLobe(float ndh, float smoothness, float geomRoughness2)
{
    float alpha = lerp(0.48, 0.10, smoothness);
    float alpha2 = alpha * alpha;
    float effAlpha2 = min(alpha2 + geomRoughness2, 0.64);
    float denom = ndh * ndh * (effAlpha2 - 1.0) + 1.0;
    float ratio = effAlpha2 / max(denom, 1e-4);
    float energyAtten = alpha2 / max(effAlpha2, 1e-4);
    return ratio * ratio * energyAtten;
}

void AccumulatePointLightRim(
    float3 lightWorldPos,
    float3 lightDiffuseRgb,
    float3 lightSpecularRgb,
    float  lightRange,
    float3 lightAtten,
    float3 Pview,
    float3 N,
    float3 Nmicro,
    float3 V,
    float  smoothness,
    float  geomRoughness2,
    float  F0,
    float  matScale,
    float3 surfTint,
    float  reliefFade,
    inout float3 pointReliefSum,
    inout float3 specAdd)
{
    float lightLum = dot(lightDiffuseRgb, float3(0.299, 0.587, 0.114));
    if (lightLum <= 1e-4 || lightRange <= 0.01)
        return;

    float3 lightViewPos = mul(float4(lightWorldPos, 1.0), View).xyz;
    float3 deltaView = lightViewPos - Pview;
    float distSq = dot(deltaView, deltaView);
    if (distSq <= 1e-6 || distSq > lightRange * lightRange)
        return;

    float dist = sqrt(distSq);
    float3 L = deltaView / dist;
    float attenDenom = dot(lightAtten, float3(1.0, dist, distSq));
    float atten = min(1.0 / max(attenDenom, 1e-5), 2.0);
    float rangeT = dist / lightRange;
    float rangeSq = rangeT * rangeT;
    atten *= saturate(1.0 - rangeSq * rangeSq);

    float ndlBase = saturate(dot(N, L));
    float ndlMicro = saturate(dot(Nmicro, L));
    float reliefDelta = ndlMicro - ndlBase;
    pointReliefSum += lightDiffuseRgb * MaterialDiffuse.rgb * (reliefDelta * atten * 1.15 * reliefFade);

    float3 H = normalize(L + V);
    float HdotV = saturate(dot(H, V));
    float fresnel = F0 + (1.0 - F0) * pow(1.0 - HdotV, 5.0);
    float ndh = max(dot(Nmicro, H), 0.0);
    float ggx = EvaluateGgxLobe(ndh, smoothness, geomRoughness2);
    float termMask = saturate(dot(Nmicro, L) * 2.5 + 0.15);
    float specScalar = ggx * matScale * fresnel * termMask * atten;
    float specLum = dot(lightSpecularRgb, float3(0.299, 0.587, 0.114));
    float3 effSpecCol = (specLum > 1e-4) ? lightSpecularRgb : (lightDiffuseRgb * 0.90);
    specAdd += effSpecCol * MaterialDiffuse.rgb * surfTint * specScalar;
}

void ComputeRimLitLighting(
    VS_OUTPUT input,
    SurfaceDetail sd,
    float3 N,
    bool hasNormal,
    GeometricCurvature gc,
    out float3 litBase,
    out float fresnelWeight)
{
    litBase = sd.albedo * input.Color.rgb;
    fresnelWeight = 1.0;

    if (!hasNormal)
        return;

    float vLenSq = dot(input.Texcoord7.xyz, input.Texcoord7.xyz);
    if (vLenSq <= 1e-6)
        return;

    float3 V = input.Texcoord7.xyz * rsqrt(vLenSq);
    float3 Nmicro = sd.microNormal;

    // View-up hemisphere micro-relief replaces camera-headlight bevel.
    // Why NOT: do not unconditionally read View when p3Flags2.w > 0.5 (HardwareSkinning* VS) —
    // HookSetFixedFuncProgramsParameters only forwards View for fixed-func VS passes, so skinned
    // RimLitCube/RimLit3Cube slots start with View == 0, making normalize(0) = NaN and collapsing
    // litEnv to pure black via saturate(NaN) == 0.
    float3 rawViewUp = (p3Flags2.w > 0.5)
        ? float3(0.0, 0.80, 0.60)
        : mul(float3(0.0, 1.0, 0.0), (float3x3)View);
    float viewUpLenSq = dot(rawViewUp, rawViewUp);
    float3 viewUp = (viewUpLenSq > 1e-6)
        ? (rawViewUp * rsqrt(viewUpLenSq))
        : float3(0.0, 0.80, 0.60);
    float worldUpY = dot(Nmicro, viewUp);
    float skyRelief = worldUpY - dot(N, viewUp);

    float maxC = max(sd.albedo.r, max(sd.albedo.g, sd.albedo.b));
    float minC = min(sd.albedo.r, min(sd.albedo.g, sd.albedo.b));
    float sat = (maxC > 1e-4) ? ((maxC - minC) / maxC) : 0.0;
    float warmHue = smoothstep(0.03, 0.14, sd.albedo.r - sd.albedo.b) *
                    smoothstep(-0.02, 0.08, sd.albedo.r - sd.albedo.g);
    float isFlesh = saturate(1.0 - sd.metalMask * 1.8) * smoothstep(0.12, 0.35, sat) * warmHue;

    float rimScale = max(p3EnhanceFlags.y, 0.0);
    if (rimScale <= 0.01)
    {
        float3 litEnvFallback = input.Color.rgb * saturate(1.0 + skyRelief * (0.12 * sd.detailFade));
        float3 specFallback = float3(0.0, 0.0, 0.0);
        float combinedCreviceFb = saturate(max(gc.concave, sd.cavityMask * 0.92) + min(gc.concave, sd.cavityMask) * 0.25);
        if (gc.convex > 0.001 || combinedCreviceFb > 0.001)
        {
            float albedoLumFb = dot(sd.albedo, float3(0.299, 0.587, 0.114));
            float curvSkinGuardFb = isFlesh * (1.0 - smoothstep(0.58, 0.78, sat)) * smoothstep(0.22, 0.38, albedoLumFb);
            float upDotFb = saturate(dot(N, viewUp) * 0.5 + 0.5);
            float upBiasFb = lerp(0.20, 1.15, upDotFb * upDotFb);
            if (gc.convex > 0.001 && p3CurvatureParams.x > 0.005)
            {
                float edgeAmtFb = gc.convex * p3CurvatureParams.x * upBiasFb * (1.0 - curvSkinGuardFb * 0.75);
                float lumHeadroomFb = saturate((1.05 - albedoLumFb) * 2.2);
                float litMaskFb = saturate(dot(litEnvFallback, float3(0.299, 0.587, 0.114)) * 1.45);
                float3 chromaLiftFb = saturate(sd.albedo * 1.65 + sd.albedo * sd.albedo * 0.35 + float3(0.05, 0.045, 0.04));
                float3 metalWearFb = lerp(chromaLiftFb, float3(0.98, 0.96, 0.92), 0.65);
                float3 edgeTintFb = lerp(chromaLiftFb, metalWearFb, sd.metalMask);
                float dryBlendFb = saturate(edgeAmtFb * lerp(0.30, 0.58, sd.metalMask) * lumHeadroomFb * litMaskFb);
                sd.albedo = lerp(sd.albedo, edgeTintFb, dryBlendFb);
                specFallback += edgeTintFb * litEnvFallback * (edgeAmtFb * lerp(0.08, 0.36, sd.metalMask));
            }
            if (combinedCreviceFb > 0.001 && p3CurvatureParams.y > 0.005)
            {
                float creviceDarkFb = min(combinedCreviceFb * p3CurvatureParams.y * 0.56 * (1.0 - curvSkinGuardFb * 0.78), 0.72);
                litEnvFallback *= (1.0 - creviceDarkFb);
                specFallback *= (1.0 - creviceDarkFb * 0.75);
            }
        }
        litBase = CombineDiffuseAndSpec(sd.albedo * litEnvFallback, specFallback);
        fresnelWeight = 1.0;
        return;
    }

    // P0-1 Enhanced RimLit: micro-normal dynamic relief + physically-based dielectric/metal specular
    float3 litEnv = input.Color.rgb;
    float3 specAdd = float3(0.0, 0.0, 0.0);

    float NdotV = saturate(dot(Nmicro, V));
    litEnv *= saturate(1.0 + skyRelief * (0.20 * sd.detailFade * rimScale));

    // Rain weather global surface wetness linkage:
    float rainMask = saturate(p3EnhanceFlags.w) * smoothstep(0.20, 0.75, worldUpY);
    sd.albedo *= lerp(1.0, 0.82, rainMask * (1.0 - sd.metalMask));
    sd.smoothness = lerp(sd.smoothness, max(sd.smoothness, 0.80), rainMask);

    // Dual-hemisphere ambient modulation (luminance neutral ~ 1.0):
    // Cool sky (0.96, 1.00, 1.06) on skyward surfaces, warm earth bounce (1.06, 0.99, 0.93) on groundward surfaces
    float hemiT = worldUpY * 0.5 + 0.5;
    float3 hemiTint = lerp(float3(1.06, 0.99, 0.93), float3(0.96, 1.00, 1.06), hemiT);
    float shadowWeight = 1.0;

    // Rim light silhouette contour with metal baseline protection
    float baseMin = lerp(0.12, 0.50, sd.metalMask);
    fresnelWeight = lerp(baseMin, 1.15, pow(1.0 - NdotV, 2.6)) * (0.70 + 0.35 * rimScale);

    float effSmoothness = max(sd.smoothness, sd.metalMask);
    float matScale = lerp(0.22, 0.88, sd.smoothness * sd.smoothness);
    float F0 = lerp(0.04, 0.78, sd.metalMask);
    float3 surfTint = lerp(lerp(float3(1.0, 1.0, 1.0), sd.albedo, 0.15), sd.albedo, sd.metalMask);
    float afPointScale = max(p3EnhanceFlags.x, 0.0);

    if (p3Flags2.w > 0.5)
    {
        // HardwareSkinning* path (monsters, bosses, characters, armor)
        float l0LenSq = dot(input.Texcoord5.xyz, input.Texcoord5.xyz);
        if (l0LenSq > 1e-6 && dot(input.Texcoord4.rgb, float3(0.299, 0.587, 0.114)) > 1e-4)
        {
            float3 L0 = input.Texcoord5.xyz * rsqrt(l0LenSq);
            float ndlRaw0 = dot(Nmicro, L0);
            shadowWeight = saturate(1.0 - saturate(ndlRaw0));

            // Saturated back-face truncation eliminates ghost relief in shadow
            float relief0 = saturate(ndlRaw0) - saturate(dot(N, L0));
            litEnv *= saturate(1.0 + relief0 * (0.45 * sd.detailFade * rimScale));

            // Soft organic wrapped diffuse for warm flesh / skin tones, modulated by light color
            if (isFlesh > 0.05)
            {
                float wrapNdl0 = saturate((ndlRaw0 + 0.30) / 1.30);
                float scatterTerm0 = pow(1.0 - abs(ndlRaw0), 2.2) * wrapNdl0;
                float3 sssColor0 = input.Texcoord4.rgb * float3(0.90, 0.38, 0.16) * (scatterTerm0 * 0.16 * isFlesh * rimScale);
                litEnv += sssColor0;
            }

            float3 H0 = normalize(L0 + V);
            float HdotV0 = saturate(dot(H0, V));
            float fresnel0 = F0 + (1.0 - F0) * pow(1.0 - HdotV0, 5.0);
            float ndh0 = max(dot(Nmicro, H0), 0.0);
            float ggx0 = EvaluateGgxLobe(ndh0, effSmoothness, gc.geomRoughness2);
            float ndlMask0 = saturate(ndlRaw0 * 2.5 + 0.18);
            float specScalar0 = ggx0 * matScale * fresnel0 * ndlMask0;
            specAdd += input.Texcoord4.rgb * surfTint * (specScalar0 * rimScale);
        }

        float l1LenSq = dot(input.Texcoord3.xyz, input.Texcoord3.xyz);
        if (afPointScale > 0.01 && input.Texcoord3.w > 1e-4 && l1LenSq > 1e-6)
        {
            float3 L1 = input.Texcoord3.xyz * rsqrt(l1LenSq);
            float relief1 = saturate(dot(Nmicro, L1)) - saturate(dot(N, L1));
            float l1Strength = saturate(input.Texcoord3.w) * afPointScale;
            float3 envTint = input.Color.rgb / max(max(input.Color.r, max(input.Color.g, input.Color.b)), 0.05);
            float3 l1Tint = lerp(float3(1.0, 0.92, 0.82), saturate(envTint), 0.65);

            litEnv = max(litEnv + l1Tint * (relief1 * l1Strength * 0.65 * sd.detailFade * rimScale), float3(0.0, 0.0, 0.0));

            float3 H1 = normalize(L1 + V);
            float HdotV1 = saturate(dot(H1, V));
            float fresnel1 = F0 + (1.0 - F0) * pow(1.0 - HdotV1, 5.0);
            float ndh1 = max(dot(Nmicro, H1), 0.0);
            float ggx1 = EvaluateGgxLobe(ndh1, effSmoothness, gc.geomRoughness2);
            float ndlMask1 = saturate(dot(Nmicro, L1) * 2.5 + 0.15);
            float specScalar1 = ggx1 * matScale * fresnel1 * ndlMask1 * l1Strength;
            specAdd += l1Tint * surfTint * (specScalar1 * rimScale);
        }
    }
    else
    {
        // Fixed-function VS path (unskeletonized weapons/cannons/shields/props)
        float dirLum = dot(DirectionalLight0_Diffuse.rgb, float3(0.299, 0.587, 0.114));
        if (dirLum > 1e-4)
        {
            float3 rawL0 = mul(-DirectionalLight0_Direction.xyz, (float3x3)View);
            float l0LenSq = dot(rawL0, rawL0);
            if (l0LenSq > 1e-6)
            {
                float3 L0 = rawL0 * rsqrt(l0LenSq);
                float ndlRaw = dot(Nmicro, L0);
                shadowWeight = saturate(1.0 - saturate(ndlRaw));

                float relief = saturate(ndlRaw) - saturate(dot(N, L0));
                litEnv *= saturate(1.0 + relief * (0.50 * sd.detailFade * rimScale));

                if (isFlesh > 0.05)
                {
                    float wrapNdl = saturate((ndlRaw + 0.30) / 1.30);
                    float scatterTerm = pow(1.0 - abs(ndlRaw), 2.2) * wrapNdl;
                    float3 sssColor = DirectionalLight0_Diffuse.rgb * MaterialDiffuse.rgb * float3(0.90, 0.38, 0.16) * (scatterTerm * 0.16 * isFlesh * rimScale);
                    litEnv += sssColor;
                }

                float3 H = normalize(L0 + V);
                float HdotV = saturate(dot(H, V));
                float fresnel = F0 + (1.0 - F0) * pow(1.0 - HdotV, 5.0);
                float ndh = max(dot(Nmicro, H), 0.0);
                float ggx = EvaluateGgxLobe(ndh, effSmoothness, gc.geomRoughness2);
                float termMask = saturate(ndlRaw * 2.5 + 0.15);
                float specScalar = ggx * matScale * fresnel * termMask;
                specAdd += DirectionalLight0_Diffuse.rgb * MaterialDiffuse.rgb * surfTint * (specScalar * rimScale);
            }
        }

        if (afPointScale > 0.01)
        {
            float3 Pview = -input.Texcoord7.xyz;
            float3 pointReliefSum = float3(0.0, 0.0, 0.0);
            float3 pointSpecSum = float3(0.0, 0.0, 0.0);
            AccumulatePointLightRim(
                PointLight0_Position, PointLight0_Diffuse.rgb, PointLight0_Specular.rgb,
                PointLight0_Range, PointLight0_Attenuation,
                Pview, N, Nmicro, V, effSmoothness, gc.geomRoughness2, F0, matScale, surfTint, sd.detailFade,
                pointReliefSum, pointSpecSum);
            AccumulatePointLightRim(
                PointLight1_Position, PointLight1_Diffuse.rgb, PointLight1_Specular.rgb,
                PointLight1_Range, PointLight1_Attenuation,
                Pview, N, Nmicro, V, effSmoothness, gc.geomRoughness2, F0, matScale, surfTint, sd.detailFade,
                pointReliefSum, pointSpecSum);
            AccumulatePointLightRim(
                PointLight2_Position, PointLight2_Diffuse.rgb, PointLight2_Specular.rgb,
                PointLight2_Range, PointLight2_Attenuation,
                Pview, N, Nmicro, V, effSmoothness, gc.geomRoughness2, F0, matScale, surfTint, sd.detailFade,
                pointReliefSum, pointSpecSum);
            litEnv = max(litEnv + pointReliefSum * (afPointScale * rimScale), float3(0.0, 0.0, 0.0));
            specAdd += pointSpecSum * (afPointScale * rimScale);
        }
    }

    // Dual-hemisphere ambient weighting: higher in shadow/ambient crevices, subtler on direct sunlit surfaces
    float hemiWeight = lerp(0.50, 0.95, shadowWeight) * saturate(rimScale);
    litEnv *= lerp(float3(1.0, 1.0, 1.0), hemiTint, hemiWeight * 0.70);

    // Direction B: High-pass 3D Convexity Dry-Brush Highlight & Dual-Source Cavity/Seam Darkening
    float combinedCrevice = saturate(max(gc.concave, sd.cavityMask * 0.92) + min(gc.concave, sd.cavityMask) * 0.25);
    if (gc.convex > 0.001 || combinedCrevice > 0.001)
    {
        float albedoLum = dot(sd.albedo, float3(0.299, 0.587, 0.114));
        float curvSkinGuard = isFlesh * (1.0 - smoothstep(0.58, 0.78, sat)) * smoothstep(0.22, 0.38, albedoLum);
        float upDot = saturate(dot(N, viewUp) * 0.5 + 0.5);
        float upBias = lerp(0.20, 1.15, upDot * upDot);
        if (gc.convex > 0.001 && p3CurvatureParams.x > 0.005)
        {
            float edgeAmt = gc.convex * p3CurvatureParams.x * upBias * (1.0 - curvSkinGuard * 0.75);
            float lumHeadroom = saturate((1.05 - albedoLum) * 2.2);
            float litMask = saturate(dot(litEnv, float3(0.299, 0.587, 0.114)) * 1.45);
            float3 chromaLift = saturate(sd.albedo * 1.65 + sd.albedo * sd.albedo * 0.35 + float3(0.05, 0.045, 0.04));
            float3 metalWear = lerp(chromaLift, float3(0.98, 0.96, 0.92), 0.65);
            float3 edgeTint = lerp(chromaLift, metalWear, sd.metalMask);
            float dryBlend = saturate(edgeAmt * lerp(0.30, 0.58, sd.metalMask) * lumHeadroom * litMask);
            sd.albedo = lerp(sd.albedo, edgeTint, dryBlend);
            specAdd += edgeTint * litEnv * (edgeAmt * lerp(0.08, 0.38, sd.metalMask));
        }
        if (combinedCrevice > 0.001 && p3CurvatureParams.y > 0.005)
        {
            float creviceDark = min(combinedCrevice * p3CurvatureParams.y * 0.56 * (1.0 - curvSkinGuard * 0.78), 0.72);
            litEnv *= (1.0 - creviceDark);
            specAdd *= (1.0 - creviceDark * 0.75);
        }
    }

    litBase = CombineDiffuseAndSpec(sd.albedo * litEnv, specAdd);
}

void PrepareRimLitSurface(
    VS_OUTPUT input,
    float4 albedo,
    out SurfaceDetail sd,
    out float3 N,
    out bool hasNormal,
    out float3 base,
    out float fresnelWeight)
{
    float2 duvX = ddx(input.Texcoord0.xy);
    float2 duvY = ddy(input.Texcoord0.xy);

    float nLenSq = dot(input.Texcoord6.xyz, input.Texcoord6.xyz);
    float vLenSq = dot(input.Texcoord7.xyz, input.Texcoord7.xyz);
    hasNormal = (input.Texcoord6.w > 0.5 && nLenSq > 1e-6);
    N = hasNormal ? (input.Texcoord6.xyz * rsqrt(nLenSq)) : float3(0.0, 0.0, 1.0);
    float3 V = (vLenSq > 1e-6) ? (input.Texcoord7.xyz * rsqrt(vLenSq)) : float3(0.0, 0.0, 1.0);

    // Direction B: compute 3D geometric curvature & Specular AA in uniform control flow
    GeometricCurvature gc = EvaluateGeometricCurvature(
        N, input.Texcoord7.xyz, V, hasNormal && (vLenSq > 1e-6), 1.0, p3CurvatureParams);

    float p3Scale = max(p3EnhanceFlags.z, 0.0);
    int compCode = (int)(p3Flags2.z + 0.5);
    bool hasNormMap = (compCode == 1 || compCode == 3);
    bool hasSpecMap = (compCode == 2 || compCode == 3);
    bool hasCompanionMaps = (hasNormMap && hasSpecMap);

    bool needCavity = (p3CurvatureParams.y > 0.005);
    sd = AnalyzeSurfaceDetail(input.Texcoord0.xy, duvX, duvY, albedo.rgb, N, hasNormal, hasCompanionMaps, p3Scale, needCavity);

    if (hasNormMap || hasSpecMap)
    {
        float uvFoot2 = max(length(duvX), length(duvY));
        sd.detailFade = 1.0 - smoothstep(0.012, 0.048, uvFoot2);

        if (hasSpecMap)
        {
            float3 spSample = Texture4.SampleGrad(Sampler0, input.Texcoord0.xy, duvX, duvY).rgb;
            sd.smoothness = saturate(spSample.r);
            sd.metalMask = saturate(spSample.g);
            float cavityAO = saturate(spSample.b);
            // Single cavity AO without double-multiplying procedural crevice dip
            float aoScale = hasCompanionMaps ? 1.0 : 0.65;
            sd.albedo = saturate(sd.albedo * lerp(1.0, lerp(0.75, 1.00, cavityAO), saturate(sd.detailFade * p3Scale * aoScale)));
            sd.cavityMask = max(sd.cavityMask, saturate((1.0 - cavityAO) * 1.35) * sd.detailFade);
        }

        if (hasNormMap && hasNormal && sd.detailFade > 0.01 && p3Scale > 0.001)
        {
            float4 nSample = Texture3.SampleGrad(Sampler0, input.Texcoord0.xy, duvX, duvY);
            float2 xy = float2(nSample.a, nSample.g) * 2.0 - 1.0;
            float nz = sqrt(saturate(1.0 - dot(xy, xy)));
            sd.microNormal = PerturbNormalFromMap(N, input.Texcoord7.xyz, input.Texcoord0.xy, float3(xy, nz), 1.35 * sd.detailFade * p3Scale);
        }
    }

    base = 0.0;
    fresnelWeight = 1.0;
    ComputeRimLitLighting(input, sd, N, hasNormal, gc, base, fresnelWeight);
}

float4 main_2d(VS_OUTPUT input) : SV_TARGET
{
    float4 albedo = Texture0.Sample(Sampler0, input.Texcoord0.xy);
    float outAlpha = saturate(albedo.a * input.Color.a);

    int cmpFunc = (int)(p3Flags.y + 0.5);
    if (!PassesAlphaReject(outAlpha, AlphaRejectValue, cmpFunc))
        discard;

    SurfaceDetail sd;
    float3 N;
    bool hasNormal;
    float3 base;
    float fresnelWeight;
    PrepareRimLitSurface(input, albedo, sd, N, hasNormal, base, fresnelWeight);

    float2 rimUv = input.Texcoord1.xy;
    float4 rimSample = Texture1.Sample(Sampler1, rimUv);
    int texOp = (int)(p3Flags.x + 0.5);
    float3 color = CombineRim(base, rimSample, fresnelWeight, texOp);

    color = saturate(color + input.ColorSpec.rgb);
    color = ApplyOgreFog(color, input.fogDist, (int)(p3Flags.z + 0.5));
    return float4(color, outAlpha);
}

float4 main_cube(VS_OUTPUT input) : SV_TARGET
{
    float4 albedo = Texture0.Sample(Sampler0, input.Texcoord0.xy);
    float outAlpha = saturate(albedo.a * input.Color.a);

    int cmpFunc = (int)(p3Flags.y + 0.5);
    if (!PassesAlphaReject(outAlpha, AlphaRejectValue, cmpFunc))
        discard;

    SurfaceDetail sd;
    float3 N;
    bool hasNormal;
    float3 base;
    float fresnelWeight;
    PrepareRimLitSurface(input, albedo, sd, N, hasNormal, base, fresnelWeight);

    float3 cubeDir = input.Texcoord1.xyz;
    float rimScale = max(p3EnhanceFlags.y, 0.0);
    if (hasNormal)
    {
        if (dot(cubeDir, cubeDir) <= 1e-6)
            cubeDir = N;
        if (rimScale > 0.01 && sd.detailFade > 0.01)
            cubeDir = normalize(cubeDir + (sd.microNormal - N) * (0.45 * sd.detailFade * rimScale));
    }

    float4 rimSample = TextureCube1.Sample(Sampler1, cubeDir);
    int texOp = (int)(p3Flags.x + 0.5);
    float3 color = CombineRim(base, rimSample, fresnelWeight, texOp);

    color = saturate(color + input.ColorSpec.rgb);
    color = ApplyOgreFog(color, input.fogDist, (int)(p3Flags.z + 0.5));
    return float4(color, outAlpha);
}

float4 main_cube3(VS_OUTPUT input) : SV_TARGET
{
    float4 albedo = Texture0.Sample(Sampler0, input.Texcoord0.xy);
    float outAlpha = saturate(albedo.a * input.Color.a);

    int cmpFunc = (int)(p3Flags.y + 0.5);
    if (!PassesAlphaReject(outAlpha, AlphaRejectValue, cmpFunc))
        discard;

    SurfaceDetail sd;
    float3 N;
    bool hasNormal;
    float3 base;
    float fresnelWeight;
    PrepareRimLitSurface(input, albedo, sd, N, hasNormal, base, fresnelWeight);

    bool enviroSwap = (p3Flags2.y > 0.5);
    float2 stage1Uv = enviroSwap ? input.Texcoord2.xy : input.Texcoord1.xy;
    float3 cubeDir  = enviroSwap ? input.Texcoord1.xyz : input.Texcoord2.xyz;

    float rimScale = max(p3EnhanceFlags.y, 0.0);
    int stage1Op = (int)(p3Flags2.x + 0.5);
    if (stage1Op > 0)
    {
        float4 stage1Sample = Texture1.Sample(Sampler1, stage1Uv);
        if (stage1Op == 2 && rimScale > 0.01)
        {
            // Accentuate _GLO emissive runes/backpack cores cleanly
            stage1Sample.rgb *= (1.0 + 0.24 * rimScale);
        }
        base = ApplyTextureStageOp(base, stage1Sample, stage1Op);
    }

    if (hasNormal)
    {
        if (dot(cubeDir, cubeDir) <= 1e-6)
            cubeDir = N;
        if (rimScale > 0.01 && sd.detailFade > 0.01)
            cubeDir = normalize(cubeDir + (sd.microNormal - N) * (0.45 * sd.detailFade * rimScale));
    }

    float4 rimSample = TextureCube2.Sample(Sampler2, cubeDir);
    int texOp = (int)(p3Flags.x + 0.5);
    float3 color = CombineRim(base, rimSample, fresnelWeight, texOp);

    color = saturate(color + input.ColorSpec.rgb);
    color = ApplyOgreFog(color, input.fogDist, (int)(p3Flags.z + 0.5));
    return float4(color, outAlpha);
}
