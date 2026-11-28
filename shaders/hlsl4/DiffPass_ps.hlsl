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

Texture2D    Texture0 : register(t0);
SamplerState Sampler0 : register(s0);
Texture2D    Texture1 : register(t1);
SamplerState Sampler1 : register(s1);
Texture2D    Texture2 : register(t2);
SamplerState Sampler2 : register(s2);
Texture2D    Texture3 : register(t3); // Optional _tl2n.dds (DXT5nm: A = nx, G = ny)
Texture2D    Texture4 : register(t4); // Optional _tl2s.dds (DXT1: R = smoothness, G = metal, B = cavityAO)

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
float4 MaterialAmbient;
float4 MaterialDiffuse;
float4 MaterialEmissive;
float  MaterialPower;
float  AlphaRejectValue;
float4 FogColor;
float  FogStart;
float  FogEnd;
float  FogDensity;

// p3Flags:
//   x = stage1 blend op (0=none, 1=modulate, 2=add, 3=alpha_blend, 4=modulate_x2, 5=modulate_x4)
//   y = alpha reject compare func (Ogre CompareFunction: 0=fail,1=pass,2=<,3<=,4==,5!=,6>=,7>)
//   z = fog mode (0=none, 1=exp, 2=exp2, 3=linear)
//   w = stage1 projective flag (0=planar .xy, 1=projective .xy/.w)
float4 p3Flags = float4(0.0, 1.0, 0.0, 0.0);

// p3Flags2:
//   x = stage2 blend op (0=none, 1=modulate, 2=add, 3=alpha_blend, 4=modulate_x2, 5=modulate_x4)
//   y = stage2 projective flag (0=planar .xy, 1=projective .xy/.w)
//   z = companion _tl2n normal map bound in t3 (0/1)
//   w = companion _tl2s spec/cavity map bound in t4 (0/1)
float4 p3Flags2 = float4(0.0, 0.0, 0.0, 0.0);

// p3EnhanceFlags:
//   x = F11 dynamic PointLight micro-normal relief + GGX specular scale (0..2)
//   z = Phase 3 material clarity, micro-normal relief & directional specular scale (0..2)
//   w = Dynamic weather rain wetness scale (0..1)
float4 p3EnhanceFlags = float4(0.0, 0.0, 1.0, 0.0);

// p3IblSky (N5):
//   rgb = Continuous Time-of-Day analytical sky reflection tint
//   w   = Dual-hemisphere IBL metallic sheen scale (0..2)
float4 p3IblSky = float4(0.24, 0.31, 0.40, 1.0);

// p3CurvatureParams (Direction B: 3D Geometric Derivative Curvature & Specular AA):
//   x = Convexity dry-brush highlight scale (0..2, 0 = off)
//   y = Concavity micro-crevice darkening scale (0..2, 0 = off)
//   z = Geometric Specular AA strength (0..1)
//   w = Reserved (0)
float4 p3CurvatureParams = float4(1.0, 1.0, 1.0, 0.0);

float2 ResolveFixedFuncUv(float4 rawUv, bool isProjective)
{
    if (isProjective)
    {
        return (abs(rawUv.w) > 1e-5) ? (rawUv.xy / rawUv.w) : float2(-1.0, -1.0);
    }
    return rawUv.xy;
}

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
    float  reliefFade;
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
    float detailWeight,
    bool hasCompanionMaps,
    float p3Scale,
    bool needCavity)
{
    SurfaceDetail sd;
    sd.albedo = centerAlbedo;
    sd.microNormal = baseNormal;
    sd.detailFade = 0.0;
    sd.reliefFade = 0.0;
    sd.smoothness = 0.0;
    sd.metalMask = 0.0;
    sd.cavityMask = 0.0;

    // Early-exit when companion normal & spec maps are present:
    // avoids 8 redundant texture fetches and eliminates double crevice AO darkening.
    if (hasCompanionMaps)
    {
        return sd;
    }

    float lenX = length(duvX);
    float lenY = length(duvY);
    float uvFoot = max(lenX, lenY);

    // Isometric camera keeps walls/floors around uvFoot 0.004..0.025; keep relief active without horizon shimmer.
    float fadeFine  = (1.0 - smoothstep(0.008, 0.026, uvFoot)) * detailWeight;
    float fadeMacro = (1.0 - smoothstep(0.010, 0.034, uvFoot)) * detailWeight;
    float cavityFade = (1.0 - smoothstep(0.014, 0.044, uvFoot)) * detailWeight;

    float3 avgFine = centerAlbedo;
    float3 avgMacro = centerAlbedo;
    float gxFine = 0.0;
    float gyFine = 0.0;
    float gxMacro = 0.0;
    float gyMacro = 0.0;

    if ((fadeMacro > 0.01 || (needCavity && cavityFade > 0.01)) && uvFoot > 1e-6 && uvFoot < 0.052)
    {
        float maxFineStep = 0.0055;
        float2 fineX = (lenX > maxFineStep) ? (duvX * (maxFineStep / lenX)) : duvX;
        float2 fineY = (lenY > maxFineStep) ? (duvY * (maxFineStep / lenY)) : duvY;

        float maxMacroStep = 0.0080;
        float2 macroX = (lenX > maxMacroStep) ? (duvX * (maxMacroStep / lenX)) : duvX;
        float2 macroY = (lenY > maxMacroStep) ? (duvY * (maxMacroStep / lenY)) : duvY;

        float3 sXp = Texture0.SampleGrad(Sampler0, uv + fineX * 0.85, duvX, duvY).rgb;
        float3 sXm = Texture0.SampleGrad(Sampler0, uv - fineX * 0.85, duvX, duvY).rgb;
        float3 sYp = Texture0.SampleGrad(Sampler0, uv + fineY * 0.85, duvX, duvY).rgb;
        float3 sYm = Texture0.SampleGrad(Sampler0, uv - fineY * 0.85, duvX, duvY).rgb;
        avgFine = (sXp + sXm + sYp + sYm) * 0.25;

        float3 dPP = Texture0.SampleGrad(Sampler0, uv + (macroX + macroY) * 1.45, duvX, duvY).rgb;
        float3 dMP = Texture0.SampleGrad(Sampler0, uv + (-macroX + macroY) * 1.45, duvX, duvY).rgb;
        float3 dPM = Texture0.SampleGrad(Sampler0, uv + (macroX - macroY) * 1.45, duvX, duvY).rgb;
        float3 dMM = Texture0.SampleGrad(Sampler0, uv + (-macroX - macroY) * 1.45, duvX, duvY).rgb;
        avgMacro = (dPP + dMP + dPM + dMM) * 0.25;

        const float3 lumaW = float3(0.299, 0.587, 0.114);
        float lumC = dot(centerAlbedo, lumaW);
        float lumFine = dot(avgFine, lumaW);
        float lumMacro = dot(avgMacro, lumaW);

        gxFine = dot(sXp - sXm, lumaW);
        gyFine = -dot(sYp - sYm, lumaW);
        gxMacro = (dot(dPP + dPM, lumaW) - dot(dMP + dMM, lumaW)) * 0.5;
        gyMacro = -(dot(dPP + dMP, lumaW) - dot(dPM + dMM, lumaW)) * 0.5;

        // Avoid exaggerating faint 8-bit/DXT block noise on ultra-flat gradients while keeping real edges sharp.
        float fineSignal = abs(lumC - lumFine) + max(abs(gxFine), abs(gyFine)) * 0.5;
        float dxtGate = smoothstep(0.005, 0.022, fineSignal);

        // Zero-mean two-scale detail clarity + relative-contrast mortar/crack depth (no global brightness drift).
        float lumHeadroom = saturate(min(lumC, 1.0 - lumC * 0.92) * 5.0);
        float3 fineHF = clamp(centerAlbedo - avgFine, -0.11, 0.11);
        float3 macroHF = clamp(centerAlbedo - avgMacro, -0.10, 0.10);
        float3 enhanced = saturate(
            centerAlbedo +
            (fineHF * (0.62 * fadeFine * dxtGate) + macroHF * (0.48 * fadeMacro)) * lumHeadroom * p3Scale);

        float dip = max(lumFine - lumC, 0.0) * 0.40 + max(lumMacro - lumC, 0.0) * 0.85;
        float relDip = dip / max(lumMacro, 0.12);
        float crevice = 1.0 - saturate(relDip * 0.85) * saturate(0.28 * fadeMacro * smoothstep(0.02, 0.10, lumMacro) * p3Scale);

        sd.albedo = enhanced * crevice;
        sd.detailFade = fadeFine;
        sd.reliefFade = fadeMacro;

        // Zero-extra-fetch seam & mortar cavity mask for Direction B (filtered against flat snow & DXT noise).
        float seamDipGate = smoothstep(0.016, 0.062, dip);
        float snowFlatGuard = 1.0 - smoothstep(0.72, 0.92, lumMacro) * (1.0 - smoothstep(0.05, 0.14, dip)) * 0.65;
        sd.cavityMask = saturate(relDip * 1.45) * seamDipGate * cavityFade * smoothstep(0.04, 0.15, lumMacro) * snowFlatGuard;

        if (hasNormal)
        {
            float gx = gxFine * (1.35 * fadeFine * dxtGate) + gxMacro * (2.20 * fadeMacro);
            float gy = gyFine * (1.35 * fadeFine * dxtGate) + gyMacro * (2.20 * fadeMacro);
            float3 rawGrad = float3(gx, gy, 0.0);
            float3 tanGrad = rawGrad - baseNormal * dot(rawGrad, baseNormal);
            float gradLen = length(tanGrad);
            if (gradLen > 1e-5)
            {
                // Soft-saturation curve: boosts subtle brick/stone bevel slopes while bounding sharp edges cleanly.
                float shapedLen = (gradLen * 2.6) / (1.0 + gradLen * 2.8);
                tanGrad *= (shapedLen / gradLen);
            }
            sd.microNormal = normalize(baseNormal - tanGrad * p3Scale);
        }
    }

    const float3 lumaW2 = float3(0.299, 0.587, 0.114);
    float maxC = max(sd.albedo.r, max(sd.albedo.g, sd.albedo.b));
    float minC = min(sd.albedo.r, min(sd.albedo.g, sd.albedo.b));
    float sat = (maxC > 1e-4) ? ((maxC - minC) / maxC) : 0.0;
    float lum = dot(sd.albedo, lumaW2);
    float lumFine2 = dot(avgFine, lumaW2);
    float lumMacro2 = dot(avgMacro, lumaW2);

    float fineRough = saturate(abs(lum - lumFine2) * 4.2 + (abs(gxFine) + abs(gyFine)) * 1.4);
    float macroVar = saturate(abs(lum - lumMacro2) * 3.0 + (abs(gxMacro) + abs(gyMacro)) * 1.1);
    float roughness = saturate(fineRough * 0.65 + macroVar * 0.35);

    sd.smoothness = saturate((1.0 - roughness * 0.72) * smoothstep(0.08, 0.34, lum));
    // Heavily damp procedural metalness on environment (stone/dirt/wood is not chrome)
    sd.metalMask = (1.0 - smoothstep(0.14, 0.34, sat)) *
                   smoothstep(0.16, 0.30, lum) *
                   (1.0 - smoothstep(0.66, 0.82, lum)) *
                   (1.0 - smoothstep(0.15, 0.45, fineRough)) * 0.35;
    // Non-metals (ground, rock, wood, plaster) MUST be matte; high lum != mirror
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
    // Resolution- & zoom-invariant: high-pass sharp ridge filter avoids whitening smooth limbs/hoods/rocks.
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
        // Fallback when a FixedFunc VS omits cameraPos (constant Texcoord7):
        // View-space screen divergence (D3D11 +y points along View -Y, so convex => dNdx.x - dNdy.y > 0).
        kappa = (dNdx.x - dNdy.y) * 65.0;
    }

    // Protect only the outermost grazing silhouette (owned by Direction A Ink & RimLit).
    float viewGate = smoothstep(0.05, 0.22, saturate(dot(N, V)));
    float weight = viewGate * distFade * detailWeight;

    if (kappa > 0.0)
    {
        // High-pass sharp ridge filter: deadzone 5.5 m^-1 + squared soft-saturation ignores broad rounded meshes
        // (R >= 15cm) while sharply catching tight 3D bevels & ridges (R <= 5cm, kappa >= 20 m^-1).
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

void AccumulatePointLightRelief(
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
    float  detailWeight,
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
    pointReliefSum += lightDiffuseRgb * MaterialDiffuse.rgb * (reliefDelta * atten * 1.25 * reliefFade);

    float3 H = normalize(L + V);
    float HdotV = saturate(dot(H, V));
    float fresnel = F0 + (1.0 - F0) * pow(1.0 - HdotV, 5.0);
    float ndh = max(dot(Nmicro, H), 0.0);
    float ggx = EvaluateGgxLobe(ndh, smoothness, geomRoughness2);
    float termMask = saturate(dot(Nmicro, L) * 2.5 + 0.12);
    float specScalar = ggx * matScale * fresnel * termMask * detailWeight * atten;
    float specLum = dot(lightSpecularRgb, float3(0.299, 0.587, 0.114));
    float3 effSpecCol = (specLum > 1e-4) ? lightSpecularRgb : (lightDiffuseRgb * 0.90);
    specAdd += effSpecCol * MaterialDiffuse.rgb * surfTint * specScalar;
}

float4 ShadeDiffPass(VS_OUTPUT input, bool doAlphaReject)
{
    float2 duvX = ddx(input.Texcoord0.xy);
    float2 duvY = ddy(input.Texcoord0.xy);
    float4 albedo = Texture0.Sample(Sampler0, input.Texcoord0.xy);
    float outAlpha = saturate(albedo.a * input.Color.a);

    float detailWeight = 1.0;
    if (doAlphaReject)
    {
        int cmpFunc = (int)(p3Flags.y + 0.5);
        if (!PassesAlphaReject(outAlpha, AlphaRejectValue, cmpFunc))
            discard;
        if (cmpFunc >= 6 && AlphaRejectValue > 0.01)
        {
            float alphaInterior = smoothstep(AlphaRejectValue, min(AlphaRejectValue + 0.25, 0.96), outAlpha);
            detailWeight = lerp(0.20, 1.0, alphaInterior);
        }
    }

    bool hasNormal = false;
    float3 N = float3(0.0, 0.0, 1.0);
    float3 V = float3(0.0, 0.0, 1.0);
    if (input.Texcoord6.w > 0.5)
    {
        float nLenSq = dot(input.Texcoord6.xyz, input.Texcoord6.xyz);
        float vLenSq = dot(input.Texcoord7.xyz, input.Texcoord7.xyz);
        if (nLenSq > 1e-6 && vLenSq > 1e-6)
        {
            N = input.Texcoord6.xyz * rsqrt(nLenSq);
            V = input.Texcoord7.xyz * rsqrt(vLenSq);
            hasNormal = true;
        }
    }

    float p3Scale = max(p3EnhanceFlags.z, 0.0);
    bool hasNormMap = (p3Flags2.z > 0.5);
    bool hasSpecMap = (p3Flags2.w > 0.5);
    bool hasCompanionMaps = (hasNormMap && hasSpecMap);

    // Direction B: compute 3D geometric curvature & Specular AA in uniform control flow.
    // Exempt alpha-cutout grass/foliage cards from convex edge brightening while keeping Specular AA active.
    float curvDetailWeight = doAlphaReject ? 0.0 : detailWeight;
    GeometricCurvature gc = EvaluateGeometricCurvature(
        N, input.Texcoord7.xyz, V, hasNormal, curvDetailWeight, p3CurvatureParams);

    bool needCavity = (p3CurvatureParams.y > 0.005);
    SurfaceDetail sd = AnalyzeSurfaceDetail(input.Texcoord0.xy, duvX, duvY, albedo.rgb, N, hasNormal, detailWeight, hasCompanionMaps, p3Scale, needCavity);

    if (hasNormMap || hasSpecMap)
    {
        float uvFoot2 = max(length(duvX), length(duvY));
        sd.detailFade = (1.0 - smoothstep(0.014, 0.052, uvFoot2)) * detailWeight;
        sd.reliefFade = (1.0 - smoothstep(0.018, 0.068, uvFoot2)) * detailWeight;

        if (hasSpecMap)
        {
            float3 spSample = Texture4.SampleGrad(Sampler0, input.Texcoord0.xy, duvX, duvY).rgb;
            sd.smoothness = saturate(spSample.r);
            sd.metalMask = saturate(spSample.g);
            float cavityAO = saturate(spSample.b);
            // Single cavity AO without double-multiplying procedural crevice dip
            float aoScale = hasCompanionMaps ? 1.0 : 0.65;
            sd.albedo = saturate(sd.albedo * lerp(1.0, lerp(0.72, 1.00, cavityAO), saturate(sd.detailFade * p3Scale * aoScale)));
            sd.cavityMask = max(sd.cavityMask, saturate((1.0 - cavityAO) * 1.35) * sd.detailFade);
        }

        if (hasNormMap && hasNormal && sd.reliefFade > 0.01 && p3Scale > 0.001)
        {
            float4 nSample = Texture3.SampleGrad(Sampler0, input.Texcoord0.xy, duvX, duvY);
            float2 xy = float2(nSample.a, nSample.g) * 2.0 - 1.0;
            float nz = sqrt(saturate(1.0 - dot(xy, xy)));
            sd.microNormal = PerturbNormalFromMap(N, input.Texcoord7.xyz, input.Texcoord0.xy, float3(xy, nz), 1.45 * sd.reliefFade * p3Scale);
        }
    }

    float3 litEnv = input.Color.rgb;
    float3 specAdd = float3(0.0, 0.0, 0.0);

    // Pre-sample Texture1 and Texture2 to compute shadow awareness & sky ambient tint
    int op1 = (int)(p3Flags.x + 0.5);
    bool isProj1 = (p3Flags.w > 0.5);
    float4 tSample1 = float4(1.0, 1.0, 1.0, 1.0);
    if (op1 > 0)
    {
        float2 uv1 = ResolveFixedFuncUv(input.Texcoord1, isProj1);
        tSample1 = Texture1.Sample(Sampler1, uv1);
    }

    int op2 = (int)(p3Flags2.x + 0.5);
    bool isProj2 = (p3Flags2.y > 0.5);
    float4 tSample2 = float4(1.0, 1.0, 1.0, 1.0);
    if (op2 > 0)
    {
        float2 uv2 = ResolveFixedFuncUv(input.Texcoord2, isProj2);
        tSample2 = Texture2.Sample(Sampler2, uv2);
    }

    // Directional shadow attenuation from projective shadow maps (ProjectorRTT_104 / ProjectorRTTLight_105)
    float dirShadowAtten = 1.0;
    if (isProj1 && op1 == 1)
    {
        dirShadowAtten *= saturate(dot(tSample1.rgb, float3(0.299, 0.587, 0.114)));
    }
    else if (isProj1 && op1 == 4)
    {
        dirShadowAtten *= saturate(dot(tSample1.rgb, float3(0.299, 0.587, 0.114)) * 2.0);
    }

    if (isProj2 && op2 == 1)
    {
        dirShadowAtten *= saturate(dot(tSample2.rgb, float3(0.299, 0.587, 0.114)));
    }
    else if (isProj2 && op2 == 4)
    {
        dirShadowAtten *= saturate(dot(tSample2.rgb, float3(0.299, 0.587, 0.114)) * 2.0);
    }

    if (hasNormal)
    {
        float3 Nmicro = sd.microNormal;
        float NdotV = saturate(dot(Nmicro, V));

        // View-up hemisphere micro-relief replaces camera-headlight bevel.
        // Why NOT: do not simplify to unguarded normalize(mul(..., View)) — an unforwarded zero View
        // matrix would produce NaN and collapse litEnv to black via saturate(NaN) == 0.
        float3 rawViewUp = mul(float3(0.0, 1.0, 0.0), (float3x3)View);
        float viewUpLenSq = dot(rawViewUp, rawViewUp);
        float3 viewUp = (viewUpLenSq > 1e-6)
            ? (rawViewUp * rsqrt(viewUpLenSq))
            : float3(0.0, 0.80, 0.60);
        float worldUpY = dot(Nmicro, viewUp);
        float skyRelief = worldUpY - dot(N, viewUp);
        litEnv *= saturate(1.0 + skyRelief * (0.22 * sd.reliefFade * p3Scale));

        // Rain weather global surface wetness linkage:
        // Rain falls from the sky, wetting upward-facing surfaces (worldUpY > 0.20).
        // 1. Porous dielectric darkening (stone/cloth/ground becomes richer and darker).
        // 2. Liquid water film glossiness: elevates smoothness to produce wet GGX sheen under lights.
        float rainMask = saturate(p3EnhanceFlags.w) * smoothstep(0.20, 0.75, worldUpY);
        sd.albedo *= lerp(1.0, 0.82, rainMask * (1.0 - sd.metalMask));
        sd.smoothness = lerp(sd.smoothness, max(sd.smoothness, 0.80), rainMask);

        // Dual-hemisphere ambient modulation (luminance neutral ~ 1.0):
        // Cool sky (0.96, 1.00, 1.06) on skyward surfaces, warm earth bounce (1.06, 0.99, 0.93) on groundward surfaces
        float hemiT = worldUpY * 0.5 + 0.5;
        float3 hemiTint = lerp(float3(1.06, 0.99, 0.93), float3(0.96, 1.00, 1.06), hemiT);
        float shadowWeight = 1.0;

        float effSmoothness = max(sd.smoothness, sd.metalMask);
        float matScale = lerp(0.22, 0.88, sd.smoothness * sd.smoothness);
        float F0 = lerp(0.04, 0.78, sd.metalMask);
        float3 surfTint = lerp(lerp(float3(1.0, 1.0, 1.0), sd.albedo, 0.15), sd.albedo, sd.metalMask);

        float dirLum = dot(DirectionalLight0_Diffuse.rgb, float3(0.299, 0.587, 0.114));
        if (dirLum > 1e-4)
        {
            float3 rawL0 = mul(-DirectionalLight0_Direction.xyz, (float3x3)View);
            float l0LenSq = dot(rawL0, rawL0);
            if (l0LenSq > 1e-6)
            {
                float3 L0 = rawL0 * rsqrt(l0LenSq);
                float ndl0 = saturate(dot(Nmicro, L0));
                shadowWeight = saturate(1.0 - ndl0 * (0.35 + 0.65 * dirShadowAtten));

                // Saturated back-face truncation eliminates ghost relief in shadow
                float relief = ndl0 - saturate(dot(N, L0));
                float effectiveRelief = relief * (0.35 + 0.65 * dirShadowAtten);
                litEnv *= saturate(1.0 + effectiveRelief * (0.60 * sd.reliefFade * p3Scale));

                float ndlRaw = dot(Nmicro, L0);
                float3 H = normalize(L0 + V);
                float HdotV = saturate(dot(H, V));
                float fresnel = F0 + (1.0 - F0) * pow(1.0 - HdotV, 5.0);
                float ndh = max(dot(Nmicro, H), 0.0);
                float ggx = EvaluateGgxLobe(ndh, effSmoothness, gc.geomRoughness2);
                float termMask = saturate(ndlRaw * 2.5 + 0.15);
                float specShadowMask = smoothstep(0.25, 0.85, dirShadowAtten);
                float specScalar = ggx * matScale * fresnel * termMask * detailWeight * p3Scale * specShadowMask;

                specAdd = DirectionalLight0_Diffuse.rgb * MaterialDiffuse.rgb * surfTint * specScalar;

                // Foliage Translucency with normal perturbation, back-face masking & saturation gate
                if (doAlphaReject)
                {
                    float3 backDir = normalize(-L0 + Nmicro * 0.35);
                    float vDotBack = saturate(dot(V, backDir));
                    float backlight = pow(vDotBack, 4.0);
                    float maxC = max(sd.albedo.r, max(sd.albedo.g, sd.albedo.b));
                    float minC = min(sd.albedo.r, min(sd.albedo.g, sd.albedo.b));
                    float sat = (maxC > 1e-4) ? ((maxC - minC) / maxC) : 0.0;
                    float leafSat = smoothstep(0.10, 0.30, sat);
                    float backSide = saturate(1.0 - max(dot(N, L0), 0.0) * 0.7);
                    float transMask = (1.0 - sd.metalMask) * leafSat * backSide * saturate(sd.reliefFade * 1.5);
                    float3 transColor = DirectionalLight0_Diffuse.rgb * sd.albedo * (backlight * 0.24 * transMask * dirShadowAtten);
                    specAdd += transColor;
                }
            }
        }

        // Dual-hemisphere ambient weighting: higher in shadow/ambient crevices, subtler on direct sunlit surfaces
        float hemiWeight = lerp(0.50, 0.95, shadowWeight) * saturate(p3Scale);
        litEnv *= lerp(float3(1.0, 1.0, 1.0), hemiTint, hemiWeight * 0.70);

        // N5: Analytical Continuous ToD Dual-Hemisphere IBL Metallic Sheen & Grazing Sky Reflection
        float iblScale = max(p3IblSky.w, 0.0);
        if (iblScale > 0.005)
        {
            float3 R = reflect(-V, Nmicro);
            float rUp = dot(R, viewUp);
            float skyBlend = smoothstep(-0.35, 0.55, rUp);
            float3 groundCol = lerp(float3(0.16, 0.12, 0.09), float3(0.08, 0.10, 0.15), saturate((0.35 - p3IblSky.r) * 2.5));
            float3 envCol = lerp(groundCol, p3IblSky.rgb, skyBlend);
            float fresnelEnv = F0 + (1.0 - F0) * pow(1.0 - NdotV, 3.5);
            float specGate = lerp(0.14, 1.0, effSmoothness);
            float sheenMask = saturate(0.35 + 0.65 * sd.reliefFade);
            specAdd += envCol * surfTint * (fresnelEnv * specGate * iblScale * 0.48 * sheenMask * (0.45 + 0.55 * dirShadowAtten) * gc.envAaAtten);
            litEnv += envCol * (sd.metalMask * 0.24 * iblScale * sheenMask);
        }

        float afPointScale = max(p3EnhanceFlags.x, 0.0);
        if (afPointScale > 0.01)
        {
            float3 Pview = -input.Texcoord7.xyz;
            float3 pointReliefSum = float3(0.0, 0.0, 0.0);
            float3 pointSpecSum = float3(0.0, 0.0, 0.0);
            AccumulatePointLightRelief(
                PointLight0_Position, PointLight0_Diffuse.rgb, PointLight0_Specular.rgb,
                PointLight0_Range, PointLight0_Attenuation,
                Pview, N, Nmicro, V, effSmoothness, gc.geomRoughness2, F0, matScale, surfTint,
                sd.reliefFade, detailWeight, pointReliefSum, pointSpecSum);
            AccumulatePointLightRelief(
                PointLight1_Position, PointLight1_Diffuse.rgb, PointLight1_Specular.rgb,
                PointLight1_Range, PointLight1_Attenuation,
                Pview, N, Nmicro, V, effSmoothness, gc.geomRoughness2, F0, matScale, surfTint,
                sd.reliefFade, detailWeight, pointReliefSum, pointSpecSum);
            AccumulatePointLightRelief(
                PointLight2_Position, PointLight2_Diffuse.rgb, PointLight2_Specular.rgb,
                PointLight2_Range, PointLight2_Attenuation,
                Pview, N, Nmicro, V, effSmoothness, gc.geomRoughness2, F0, matScale, surfTint,
                sd.reliefFade, detailWeight, pointReliefSum, pointSpecSum);
            litEnv = max(litEnv + pointReliefSum * (afPointScale * 0.75), float3(0.0, 0.0, 0.0));
            specAdd += pointSpecSum * afPointScale;
        }

        // Direction B: High-pass 3D Convexity Dry-Brush Highlight & Dual-Source Cavity/Seam Darkening
        float combinedCrevice = saturate(max(gc.concave, sd.cavityMask * 0.92) + min(gc.concave, sd.cavityMask) * 0.25);
        if (gc.convex > 0.001 || combinedCrevice > 0.001)
        {
            float upDot = saturate(dot(N, viewUp) * 0.5 + 0.5);
            float upBias = lerp(0.20, 1.15, upDot * upDot);
            if (gc.convex > 0.001 && p3CurvatureParams.x > 0.005)
            {
                float edgeAmt = gc.convex * p3CurvatureParams.x * upBias;
                float albedoLum = dot(sd.albedo, float3(0.299, 0.587, 0.114));
                float lumHeadroom = saturate((1.05 - albedoLum) * 2.2);
                float litMask = saturate(dot(litEnv, float3(0.299, 0.587, 0.114)) * 1.45);
                // Hue-preserving lift for stone/wood/cloth; crisp metallic silver wear for metal edges
                float3 chromaLift = saturate(sd.albedo * 1.65 + sd.albedo * sd.albedo * 0.35 + float3(0.05, 0.045, 0.04));
                float3 metalWear = lerp(chromaLift, float3(0.98, 0.96, 0.92), 0.65);
                float3 edgeTint = lerp(chromaLift, metalWear, sd.metalMask);
                float dryBlend = saturate(edgeAmt * lerp(0.32, 0.56, sd.metalMask) * lumHeadroom * litMask);
                sd.albedo = lerp(sd.albedo, edgeTint, dryBlend);
                specAdd += edgeTint * litEnv * (edgeAmt * lerp(0.10, 0.34, sd.metalMask) * (0.40 + 0.60 * dirShadowAtten));
            }
            if (combinedCrevice > 0.001 && p3CurvatureParams.y > 0.005)
            {
                float creviceWeight = doAlphaReject ? 0.35 : 1.0;
                float creviceDark = min(combinedCrevice * p3CurvatureParams.y * 0.56 * creviceWeight, 0.72);
                litEnv *= (1.0 - creviceDark);
                specAdd *= (1.0 - creviceDark * 0.75);
            }
        }
    }

    float3 color = CombineDiffuseAndSpec(sd.albedo * litEnv, specAdd);

    // Apply texture stages cleanly without washing out deep shadows
    if (op1 > 0)
    {
        color = ApplyTextureStageOp(color, tSample1, op1);
    }

    if (op2 > 0)
    {
        color = ApplyTextureStageOp(color, tSample2, op2);
    }

    color = saturate(color + input.ColorSpec.rgb);
    color = ApplyOgreFog(color, input.fogDist, (int)(p3Flags.z + 0.5));
    return float4(color, outAlpha);
}

float4 main_opaque(VS_OUTPUT input) : SV_TARGET
{
    return ShadeDiffPass(input, false);
}

float4 main_alpha(VS_OUTPUT input) : SV_TARGET
{
    return ShadeDiffPass(input, true);
}
