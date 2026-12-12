#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3dcommon.h>
#include <d3d11shader.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#include "../src/fixed_func_manual_uniforms.h"
#include "../src/phase3_scene_pipeline.h"

namespace {

using PluginFn = void (*)();
using GenLayerBlendOpFn = std::string*(__fastcall*)(std::string* out, const routeb::OgreLayerBlendModeExRaw* blend, uint8_t is_alpha);

constexpr uintptr_t kRvaGetOrCreateSamplerState = 0x11240U;
constexpr char kSymSetPass[] =
    "?_setPass@SceneManager@Ogre@@UEAAPEBVPass@2@PEBV32@_N1@Z";
constexpr char kSymOgreLogMessage[] =
    "?logMessage@Log@Ogre@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@W4LogMessageLevel@2@_N@Z";
constexpr char kSymPassDtor[] = "??1Pass@Ogre@@UEAA@XZ";
constexpr uintptr_t kRvaGetFixedFuncSrc = 0x352B0U;
constexpr uintptr_t kRvaSetFixedFuncParams = 0x37ED0U;
constexpr uintptr_t kRvaGetFfShaderPrograms = 0x32480U;
constexpr uintptr_t kRvaGenLayerBlendOp = 0x33580U;
constexpr uintptr_t kRvaGenLayerBlendOperand = 0x34F10U;
constexpr uintptr_t kRvaRenderDrawIndexed = 0x17BC7U;
constexpr uintptr_t kRvaRenderDraw = 0x17D27U;

constexpr uint8_t kExpectedGetSamplerState[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20};
constexpr uint8_t kExpectedSetPass[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kExpectedOgreLogMessage[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x70, 0x20, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60};
constexpr uint8_t kExpectedPassDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20};
constexpr uint8_t kExpectedGetShaderSrc[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x50, 0x10, 0x55, 0x56, 0x57};
constexpr uint8_t kExpectedSetFfParams[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kExpectedGetFfPrograms[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20};
constexpr uint8_t kExpectedGenBlendOp[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kExpectedGenBlendOperand[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x20, 0x48, 0x89, 0x4C, 0x24, 0x08};
constexpr uint8_t kExpectedRenderDrawIndexed[16] = {
    0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00, 0x49, 0x8B, 0x54, 0x24, 0x10, 0x4D, 0x8B, 0x0C, 0x24};
constexpr uint8_t kExpectedRenderDraw[14] = {
    0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00, 0x49, 0x8B, 0x14, 0x24, 0x48, 0x8B, 0x01};

std::string ReadWholeLog(const char* path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

bool TestManualNormalizationAndDeclInjection() {
    routeb::OgreTextureLayerStateRaw frame_a[2]{};
    routeb::OgreTextureLayerStateRaw frame_b[2]{};

    // Stage 0: animated LBS_MANUAL colour arg2 + animated LBS_MANUAL alpha arg1 + LBX_BLEND_MANUAL colour factor.
    frame_a[0].tex_type = 2;
    frame_a[0].colour.operation = routeb::kLayerBlendOpManual;
    frame_a[0].colour.source1 = 1;  // LBS_TEXTURE
    frame_a[0].colour.source2 = routeb::kLayerBlendSrcManual;
    frame_a[0].colour.colour_arg2[0] = 0.639f;
    frame_a[0].colour.colour_arg2[1] = 0.745f;
    frame_a[0].colour.colour_arg2[2] = 0.784f;
    frame_a[0].colour.colour_arg2[3] = 1.0f;
    frame_a[0].colour.factor = 0.25f;
    frame_a[0].alpha.operation = 2;  // LBX_MODULATE
    frame_a[0].alpha.source1 = routeb::kLayerBlendSrcManual;
    frame_a[0].alpha.source2 = 0;  // LBS_CURRENT
    frame_a[0].alpha.alpha_arg1 = 0.42f;

    // Stage 1: standard non-manual stage with residual floats + uninitialized pad[3] must still
    // normalize to identical 132B memcmp keys (matching Ogre FixedFuncState::operator<) and restore bit-identically.
    frame_a[1].tex_type = 2;
    frame_a[1].colour.operation = 2;
    frame_a[1].colour.source1 = 1;
    frame_a[1].colour.source2 = 0;
    frame_a[1].colour.colour_arg1[0] = 0.11f;
    frame_a[1].colour.factor = 0.5f;
    frame_a[1].pad[0] = 0xAA;
    frame_a[1].pad[1] = 0xBB;
    frame_a[1].pad[2] = 0xCC;

    std::memcpy(frame_b, frame_a, sizeof(frame_a));
    frame_b[0].colour.colour_arg2[0] = 0.637f;
    frame_b[0].colour.alpha_arg2 = 0.19f;          // cross-channel float on colour blend
    frame_b[0].colour.factor = 0.87f;
    frame_b[0].alpha.colour_arg1[2] = 0.77f;       // cross-channel float on alpha blend
    frame_b[0].alpha.alpha_arg1 = 0.91f;
    frame_b[1].colour.colour_arg1[0] = 0.99f;      // non-manual residual float
    frame_b[1].colour.factor = 0.12f;
    frame_b[1].pad[0] = 0x11;
    frame_b[1].pad[1] = 0x22;
    frame_b[1].pad[2] = 0x33;

    routeb::ManualFrameSnapshot snap_a{};
    routeb::ManualFrameSnapshot snap_b{};
    routeb::CaptureAndNormalizeManualLayers(frame_a, 2, &snap_a);
    routeb::CaptureAndNormalizeManualLayers(frame_b, 2, &snap_b);

    if (!snap_a.has_any || !snap_b.has_any || !snap_a.has_raw_backup || !snap_b.has_raw_backup) {
        std::printf("FAILED: expected has_any=true and has_raw_backup=true for manual layers\n");
        return false;
    }
    if (std::memcmp(frame_a, frame_b, sizeof(frame_a)) != 0) {
        std::printf("FAILED: normalized layer keys must match across animated manual/cross-channel/non-manual floats & pad[3]\n");
        return false;
    }

    routeb::RestoreManualLayers(frame_a, 2, snap_a);
    if (frame_a[0].colour.colour_arg2[0] != 0.639f ||
        frame_a[0].colour.factor != 0.25f ||
        frame_a[0].alpha.alpha_arg1 != 0.42f ||
        frame_a[1].colour.colour_arg1[0] != 0.11f ||
        frame_a[1].colour.factor != 0.5f ||
        frame_a[1].pad[0] != 0xAA || frame_a[1].pad[1] != 0xBB || frame_a[1].pad[2] != 0xCC) {
        std::printf("FAILED: RestoreManualLayers did not preserve exact original float & pad bytes\n");
        return false;
    }

    routeb::ManualUniformMask mask{};
    mask.col_arg2 = 0x1;
    mask.col_factor = 0x1;
    mask.alpha_arg1 = 0x1;
    std::string dummy_hlsl =
        "float FogDensity, FogStart, FogEnd; float4 FogColor; float AlphaRejectValue;\n"
        "float4 ps_main() : SV_Target { return float4(1,1,1,1); }\n";
    if (!routeb::InjectManualUniformDeclarations(dummy_hlsl, mask)) {
        std::printf("FAILED: InjectManualUniformDeclarations returned false\n");
        return false;
    }
    if (dummy_hlsl.find("float4 FFManC0A2;\n") == std::string::npos ||
        dummy_hlsl.find("float FFManC0F;\n") == std::string::npos ||
        dummy_hlsl.find("float FFManA0A1;\n") == std::string::npos) {
        std::printf("FAILED: injected uniform declarations missing:\n%s\n", dummy_hlsl.c_str());
        return false;
    }
    return true;
}

bool TestMissingVertexColourFallback() {
    // Case 1: Mesh without COLOR0 stream + lit shader -> MaterialTrack lerp must fall back to Material*.
    std::string no_vcol_lit =
        "struct VS_INPUT { float3 Position0 : POSITION0; float3 Normal0 : NORMAL0; float2 Uv0 : TEXCOORD0; };\n"
        "VS_OUTPUT vs_main(VS_INPUT input) { VS_OUTPUT output=(VS_OUTPUT)0;\n"
        "float4 vertexColour=float4(1,1,1,1);\n"
        "float4 ambient=lerp(MaterialAmbient,vertexColour,MaterialTrack.x); "
        "float4 diffuse=lerp(MaterialDiffuse,vertexColour,MaterialTrack.y);\n"
        "float4 specular=lerp(MaterialSpecular,vertexColour,MaterialTrack.z); "
        "float4 emissive=lerp(MaterialEmissive,vertexColour,MaterialTrack.w);\n"
        "return output; }\n";
    if (!routeb::PatchFixedFuncMissingVertexColour(no_vcol_lit)) {
        std::printf("FAILED: expected PatchFixedFuncMissingVertexColour to patch no-COLOR0 lit VS\n");
        return false;
    }
    if (no_vcol_lit.find("float4 diffuse=MaterialDiffuse;") == std::string::npos ||
        no_vcol_lit.find("float4 ambient=MaterialAmbient;") == std::string::npos ||
        no_vcol_lit.find("MaterialTrack") != std::string::npos) {
        std::printf("FAILED: patched no-COLOR0 lit VS mismatch:\n%s\n", no_vcol_lit.c_str());
        return false;
    }

    // Case 2: Mesh WITH COLOR0 stream -> must preserve MaterialTrack lerp untouched.
    std::string with_vcol_lit =
        "struct VS_INPUT { float3 Position0 : POSITION0; uint Diffuse0 : COLOR0; };\n"
        "VS_OUTPUT vs_main(VS_INPUT input) { VS_OUTPUT output=(VS_OUTPUT)0;\n"
        "float4 vertexColour=float4(1,1,1,1);\n"
        "vertexColour=float4((input.Diffuse0>>16)&255,0,0,255)/255.0;\n"
        "float4 ambient=lerp(MaterialAmbient,vertexColour,MaterialTrack.x); "
        "float4 diffuse=lerp(MaterialDiffuse,vertexColour,MaterialTrack.y);\n"
        "float4 specular=lerp(MaterialSpecular,vertexColour,MaterialTrack.z); "
        "float4 emissive=lerp(MaterialEmissive,vertexColour,MaterialTrack.w);\n"
        "return output; }\n";
    const std::string with_vcol_orig = with_vcol_lit;
    if (routeb::PatchFixedFuncMissingVertexColour(with_vcol_lit) || with_vcol_lit != with_vcol_orig) {
        std::printf("FAILED: VS with COLOR0 stream must not be modified\n");
        return false;
    }

    // Case 3: Unlit shader without COLOR0 -> keeps vertexColour = float4(1,1,1,1) untouched.
    std::string no_vcol_unlit =
        "struct VS_INPUT { float3 Position0 : POSITION0; };\n"
        "VS_OUTPUT vs_main(VS_INPUT input) { VS_OUTPUT output=(VS_OUTPUT)0;\n"
        "float4 vertexColour=float4(1,1,1,1);\n"
        "output.Color=vertexColour;\n"
        "return output; }\n";
    const std::string no_vcol_unlit_orig = no_vcol_unlit;
    if (routeb::PatchFixedFuncMissingVertexColour(no_vcol_unlit) || no_vcol_unlit != no_vcol_unlit_orig) {
        std::printf("FAILED: unlit VS must not be modified\n");
        return false;
    }
    return true;
}

bool TestSoftParticleShaderPatching() {
    using D3DCompileFn = HRESULT(WINAPI*)(
        LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    using D3DReflectFn = HRESULT(WINAPI*)(LPCVOID, SIZE_T, REFIID, void**);
    HMODULE d3dcomp = ::LoadLibraryW(L"d3dcompiler_47.dll");
    D3DCompileFn compile_fn = d3dcomp ? reinterpret_cast<D3DCompileFn>(::GetProcAddress(d3dcomp, "D3DCompile")) : nullptr;
    D3DReflectFn reflect_fn = d3dcomp ? reinterpret_cast<D3DReflectFn>(::GetProcAddress(d3dcomp, "D3DReflect")) : nullptr;

    std::string std_src =
        "struct VS_OUTPUT { float4 Pos:SV_POSITION; float4 Color:COLOR0; };\n"
        "float4 ps_main(VS_OUTPUT input):SV_Target { float4 result=input.Color;\n"
        "return result; }\n";
    if (!routeb::PatchFixedFuncSoftParticles(std_src) ||
        std_src.find("gP1SceneDepthTex") == std::string::npos ||
        std_src.find("gP1SoftParamsTex") == std::string::npos ||
        std_src.find("register(t6)") == std::string::npos ||
        std_src.find("register(t7)") == std::string::npos ||
        std_src.find("cbuffer P1SoftParticleCb") != std::string::npos ||
        std_src.find("p1ParallelFloor") == std::string::npos) {
        std::printf("FAILED: PatchFixedFuncSoftParticles failed on standard FixedFunc PS\n");
        return false;
    }
    const std::string std_patched = std_src;
    if (routeb::PatchFixedFuncSoftParticles(std_src) || std_src != std_patched) {
        std::printf("FAILED: PatchFixedFuncSoftParticles must be idempotent\n");
        return false;
    }

    // Fogged / $Globals FixedFunc PS must compile cleanly with at most ONE cbuffer ($Globals)
    // because Ogre 1.7 D3D11HLSLProgram throws when ConstantBuffers > 1.
    std::string fog_src =
        "float FogStart;\n"
        "float FogEnd;\n"
        "float4 FogColor;\n"
        "float AlphaRejectValue;\n"
        "struct VS_OUTPUT { float4 Pos:SV_POSITION; float4 Color:COLOR0; float FogDist:FOGDISTANCE0; };\n"
        "float4 ps_main(VS_OUTPUT input):SV_Target { float4 result=input.Color;\n"
        "result.rgb=lerp(FogColor.rgb, result.rgb, saturate((FogEnd-abs(input.FogDist))/max(FogEnd-FogStart,1e-5f)));\n"
        "return result; }\n";
    if (!routeb::PatchFixedFuncSoftParticles(fog_src)) {
        std::printf("FAILED: PatchFixedFuncSoftParticles failed on fogged FixedFunc PS\n");
        return false;
    }

    // Alpha-rejected FixedFunc shaders (UI / foliage cutout) must be skipped cleanly.
    std::string alpha_reject_src =
        "float AlphaRejectValue;\n"
        "struct VS_OUTPUT { float4 Pos:SV_POSITION; float4 Color:COLOR0; };\n"
        "float4 ps_main(VS_OUTPUT input):SV_Target { float4 result=input.Color;\n"
        "if (result.a <= AlphaRejectValue) discard;\n"
        "return result; }\n";
    const std::string alpha_reject_orig = alpha_reject_src;
    if (routeb::PatchFixedFuncSoftParticles(alpha_reject_src) || alpha_reject_src != alpha_reject_orig) {
        std::printf("FAILED: shader using AlphaRejectValue must not be patched\n");
        return false;
    }

    std::string hdr_src =
        "struct VS_OUTPUT { float4 Pos:SV_POSITION; float4 Color:COLOR0; };\n"
        "struct HdrOverlayOutput { float4 colour:SV_Target0; float coverage:SV_Target1; };\n"
        "HdrOverlayOutput ps_main(VS_OUTPUT input):SV_Target { float4 result=input.Color;\n"
        "HdrOverlayOutput output; output.colour=result; output.coverage=1; return output; }\n";
    if (!routeb::PatchFixedFuncSoftParticles(hdr_src)) {
        std::printf("FAILED: PatchFixedFuncSoftParticles failed on HdrOverlayOutput PS\n");
        return false;
    }

    std::string conflict_src =
        "struct VS_OUTPUT { float4 Pos:SV_POSITION; float4 Color:COLOR0; };\n"
        "Texture2D<float4> userTex :register(t7);\n"
        "float4 ps_main(VS_OUTPUT input):SV_Target { float4 result=input.Color;\n"
        "return result; }\n";
    const std::string conflict_orig = conflict_src;
    if (routeb::PatchFixedFuncSoftParticles(conflict_src) || conflict_src != conflict_orig) {
        std::printf("FAILED: shader using :register(t7) must not be patched\n");
        return false;
    }

    if (compile_fn) {
        constexpr UINT kWarnAsErr = 1U << 15;  // D3DCOMPILE_WARNINGS_ARE_ERRORS
        for (const std::string* s : {&std_src, &fog_src, &hdr_src}) {
            ID3DBlob* code = nullptr;
            ID3DBlob* err = nullptr;
            const HRESULT hr = compile_fn(
                s->data(), s->size(), "ff_soft_test.hlsl", nullptr, nullptr,
                "ps_main", "ps_4_0", kWarnAsErr, 0, &code, &err);
            if (FAILED(hr) || !code) {
                const char* msg = err ? static_cast<const char*>(err->GetBufferPointer()) : "<none>";
                std::printf("FAILED: patched HLSL compile failed (hr=0x%08X): %s\n",
                            static_cast<unsigned>(hr), msg);
                if (err) err->Release();
                if (code) code->Release();
                return false;
            }
            if (err) err->Release();
            if (reflect_fn) {
                ID3D11ShaderReflection* refl = nullptr;
                if (FAILED(reflect_fn(code->GetBufferPointer(), code->GetBufferSize(), __uuidof(ID3D11ShaderReflection), reinterpret_cast<void**>(&refl))) || !refl) {
                    std::printf("FAILED: D3DReflect failed on patched shader\n");
                    code->Release();
                    return false;
                }
                D3D11_SHADER_DESC sh_desc{};
                refl->GetDesc(&sh_desc);
                refl->Release();
                if (sh_desc.ConstantBuffers > 1) {
                    std::printf("FAILED: patched shader uses %u cbuffers (>1 breaks Ogre 1.7 D3D11HLSLProgram)\n",
                                sh_desc.ConstantBuffers);
                    code->Release();
                    return false;
                }
            }
            code->Release();
        }
    }
    if (d3dcomp) {
        ::FreeLibrary(d3dcomp);
    }
    return true;
}

bool TestDerivativeCurvatureAndSpecularAaMath() {
    struct Vec3 {
        float x, y, z;
    };
    auto dot3 = [](Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    auto smoothstep = [](float e0, float e1, float x) {
        const float t = (std::clamp)((x - e0) / (std::max)(e1 - e0, 1e-6f), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };
    auto eval_curv = [&](Vec3 N, Vec3 V, Vec3 dNdx, Vec3 dNdy, Vec3 dPdx, Vec3 dPdy,
                         float& out_convex, float& out_concave, float& out_rough2) {
        out_convex = 0.0f;
        out_concave = 0.0f;
        const float normal_var = dot3(dNdx, dNdx) + dot3(dNdy, dNdy);
        out_rough2 = (std::min)(normal_var * 0.45f, 0.16f);

        const float dp_x2 = dot3(dPdx, dPdx);
        const float dp_y2 = dot3(dPdy, dPdy);
        float kappa = 0.0f;
        float dist_fade = 1.0f;
        if (dp_x2 > 1e-8f || dp_y2 > 1e-8f) {
            const float kx = (dp_x2 > 1e-8f) ? (dot3(dNdx, dPdx) / (std::max)(dp_x2, 0.00004f)) : 0.0f;
            const float ky = (dp_y2 > 1e-8f) ? (dot3(dNdy, dPdy) / (std::max)(dp_y2, 0.00004f)) : 0.0f;
            kappa = kx + ky;
            const float pix_span = std::sqrt((std::max)(dp_x2, dp_y2));
            dist_fade = 1.0f - smoothstep(0.22f, 0.75f, pix_span);
        } else {
            kappa = (dNdx.x - dNdy.y) * 65.0f;
        }
        const float view_gate = smoothstep(0.05f, 0.22f, (std::clamp)(dot3(N, V), 0.0f, 1.0f));
        const float weight = view_gate * dist_fade;
        if (kappa > 0.0f) {
            const float gated = (std::max)(kappa - 5.5f, 0.0f);
            const float soft_mag = (gated * 0.055f) / (1.0f + gated * 0.055f);
            out_convex = (soft_mag * soft_mag) * weight;
        } else {
            const float gated = (std::max)(-kappa - 2.0f, 0.0f);
            const float soft_mag = (gated * 0.12f) / (1.0f + gated * 0.12f);
            out_concave = soft_mag * weight;
        }
    };
    auto eval_ggx = [](float ndh, float smoothness, float geom_rough2) {
        const float alpha = 0.48f + (0.10f - 0.48f) * smoothness;
        const float alpha2 = alpha * alpha;
        const float eff_alpha2 = (std::min)(alpha2 + geom_rough2, 0.64f);
        const float denom = ndh * ndh * (eff_alpha2 - 1.0f) + 1.0f;
        const float ratio = eff_alpha2 / (std::max)(denom, 1e-4f);
        const float energy_atten = alpha2 / (std::max)(eff_alpha2, 1e-4f);
        return ratio * ratio * energy_atten;
    };

    const Vec3 kN{0.0f, 0.0f, 1.0f};
    const Vec3 kV{0.0f, 0.0f, 1.0f};
    // D3D11 screen space: +x -> view +X, +y -> view -Y (2cm pixel footprint at ~22m camera dist)
    const Vec3 kDpX{0.02f, 0.0f, 0.0f};
    const Vec3 kDpY{0.0f, -0.02f, 0.0f};

    // 1. Flat surface, broad tree/rock (R=0.25m, kappa=4 m^-1 < 5.5 deadzone) & smooth character limb (R=0.25m sphere, kappa=8 m^-1)
    {
        float cv = 0.0f, cc = 0.0f, r2 = 0.0f;
        eval_curv(kN, kV, {0, 0, 0}, {0, 0, 0}, kDpX, kDpY, cv, cc, r2);
        if (cv != 0.0f || cc != 0.0f || r2 != 0.0f) {
            std::printf("FAILED curvature flat-plane invariance: cv=%.4f cc=%.4f r2=%.4f\n", cv, cc, r2);
            return false;
        }
        eval_curv(kN, kV, {0.08f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, kDpX, kDpY, cv, cc, r2);
        if (cv != 0.0f || cc != 0.0f) {
            std::printf("FAILED broad cylinder deadzone (kappa=4 < 5.5): cv=%.4f cc=%.4f\n", cv, cc);
            return false;
        }
        // Regression guard against full-model whitening: rounded hood/pauldron (R=0.25m sphere, kappa=8 m^-1) stays < 3%
        eval_curv(kN, kV, {0.08f, 0.0f, 0.0f}, {0.0f, -0.08f, 0.0f}, kDpX, kDpY, cv, cc, r2);
        if (cv > 0.03f || cc != 0.0f) {
            std::printf("FAILED rounded-body anti-whitening guard (kappa=8): cv=%.4f cc=%.4f\n", cv, cc);
            return false;
        }
    }

    // 2. Tight 3D bevel ridge (R=0.05m sphere, kappa=40 m^-1) + resolution invariance
    {
        float cv_1080 = 0.0f, cc_1080 = 0.0f, r2_1080 = 0.0f;
        float cv_4k = 0.0f, cc_4k = 0.0f, r2_4k = 0.0f;
        eval_curv(kN, kV, {0.40f, 0.0f, 0.0f}, {0.0f, -0.40f, 0.0f}, kDpX, kDpY, cv_1080, cc_1080, r2_1080);
        // At higher resolution (1cm footprint, dN scales proportionally), kappa remains identical!
        eval_curv(kN, kV, {0.20f, 0.0f, 0.0f}, {0.0f, -0.20f, 0.0f}, {0.01f, 0, 0}, {0, -0.01f, 0}, cv_4k, cc_4k, r2_4k);
        if (cv_1080 < 0.35f || cv_1080 > 0.55f || cc_1080 != 0.0f || std::fabs(cv_1080 - cv_4k) > 1e-3f) {
            std::printf("FAILED sharp convex bevel & resolution invariance: cv1080=%.4f cv4k=%.4f cc=%.4f\n",
                        cv_1080, cv_4k, cc_1080);
            return false;
        }
    }

    // 3. Concave armor seam / inner wall corner (kappa=-8 m^-1): gentler 2.0 m^-1 deadzone triggers clearly
    {
        float cv = 0.0f, cc = 0.0f, r2 = 0.0f;
        eval_curv(kN, kV, {-0.08f, 0.0f, 0.0f}, {0.0f, 0.08f, 0.0f}, kDpX, kDpY, cv, cc, r2);
        if (cc < 0.35f || cc > 0.50f || cv != 0.0f) {
            std::printf("FAILED concave seam sign/magnitude: cv=%.4f cc=%.4f\n", cv, cc);
            return false;
        }
    }

    // 4. Hard-edge / extreme curvature soft-saturation clamp & fallback without cameraPos (dP==0)
    {
        float cv_huge = 0.0f, cc_huge = 0.0f, r2_huge = 0.0f;
        eval_curv(kN, kV, {1.414f, 0.0f, 0.0f}, {0.0f, -1.414f, 0.0f}, kDpX, kDpY, cv_huge, cc_huge, r2_huge);
        if (cv_huge >= 1.0f || cv_huge < 0.70f || r2_huge > 0.1601f) {
            std::printf("FAILED extreme curvature soft saturation clamp: cvHuge=%.4f r2Huge=%.4f\n",
                        cv_huge, r2_huge);
            return false;
        }
        float cv_fb = 0.0f, cc_fb = 0.0f, r2_fb = 0.0f;
        eval_curv(kN, kV, {0.35f, 0.0f, 0.0f}, {0.0f, -0.35f, 0.0f}, {0, 0, 0}, {0, 0, 0}, cv_fb, cc_fb, r2_fb);
        if (cv_fb < 0.40f || cc_fb != 0.0f) {
            std::printf("FAILED screen-space fallback when dP==0: cvFb=%.4f ccFb=%.4f\n", cv_fb, cc_fb);
            return false;
        }
    }

    // 5. Outer silhouette grazing guard (NdotV = 0.03): curvature suppressed so Direction A Ink owns silhouettes
    {
        float cv = 0.0f, cc = 0.0f, r2 = 0.0f;
        const Vec3 grazing_n{0.9995f, 0.0f, 0.03f};
        eval_curv(grazing_n, kV, {0.15f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, kDpX, kDpY, cv, cc, r2);
        if (cv > 1e-4f || cc > 1e-4f) {
            std::printf("FAILED silhouette grazing guard: cv=%.4f cc=%.4f\n", cv, cc);
            return false;
        }
    }

    // 6. Energy-preserving Geometric Specular AA: flat surface matches legacy GGX; high variance lowers peak
    {
        const float peak_flat = eval_ggx(1.0f, 0.85f, 0.0f);
        const float peak_aa = eval_ggx(1.0f, 0.85f, 0.08f);
        if (std::fabs(peak_flat - 1.0f) > 1e-4f || peak_aa >= peak_flat * 0.45f || peak_aa <= 0.05f) {
            std::printf("FAILED energy-preserving Specular AA peak attenuation: flat=%.4f aa=%.4f\n",
                        peak_flat, peak_aa);
            return false;
        }
    }

    // 7. Authoritative Ogre::Log layout-path main-menu detector & 2-present level warmup guard
    //    (covers ALL 4 Acts' randomized main menus including textureless MAINMENU_TOWN4, plus fallback)
    {
        using routeb::ActiveLayoutKind;
        constexpr uintptr_t kSameLvl = 0x10001000ULL;
        constexpr uintptr_t kGameLvl = 0x20002000ULL;

        if (routeb::ClassifyOgreLayoutLogMessage("Unrelated log line") != ActiveLayoutKind::Unknown ||
            routeb::ClassifyOgreLayoutLogMessage("Logging level template data for media/layouts/act1_town/town1_rules.template") != ActiveLayoutKind::Unknown ||
            routeb::ClassifyOgreLayoutLogMessage("Layout Chunk 0 has path MEDIA/LAYOUTS/MAINMENUS/1X1SINGLE_ROOM_TOWN4/MAINMENU_TOWN4_LM.LAYOUT") != ActiveLayoutKind::MainMenu ||
            routeb::ClassifyOgreLayoutLogMessage("Layout Chunk 0 has path MEDIA/LAYOUTS/MAINMENUS/1X1SINGLE_ROOM_SALTFLATS/MAINMENU_SALTFLATS_JT.LAYOUT") != ActiveLayoutKind::MainMenu ||
            routeb::ClassifyOgreLayoutLogMessage("Layout Chunk 0 has path MEDIA/LAYOUTS/ACT1_TOWN/1X1SINGLE_ROOM_A/ACT1_TOWN.LAYOUT") != ActiveLayoutKind::Gameplay) {
            std::printf("FAILED Ogre layout-path classification verification\n");
            return false;
        }
        // When layout hook is active: Unknown/MainMenu always => true (even with zero mainmenu textures!),
        // Gameplay always => false (even with identical singleton level ptr or stale menuSeq!).
        if (!routeb::EvaluateMainMenuActiveState(0, true, ActiveLayoutKind::Gameplay, 100, 0) ||
            !routeb::EvaluateMainMenuActiveState(kSameLvl, true, ActiveLayoutKind::Unknown, 100, 0) ||
            !routeb::EvaluateMainMenuActiveState(kSameLvl, true, ActiveLayoutKind::MainMenu, 500, 0) ||
            routeb::EvaluateMainMenuActiveState(kSameLvl, true, ActiveLayoutKind::Gameplay, 10, 9)) {
            std::printf("FAILED authoritative layout-hook main-menu state verification\n");
            return false;
        }
        // Fallback when layout hook is inactive: present-sequence window still protects menu & exits in 5 frames.
        if (!routeb::EvaluateMainMenuActiveState(0, false, ActiveLayoutKind::Unknown, 10, 0) ||
            routeb::EvaluateMainMenuActiveState(kSameLvl, false, ActiveLayoutKind::Unknown, 10, 0) ||
            !routeb::EvaluateMainMenuActiveState(kSameLvl, false, ActiveLayoutKind::Unknown, 1, 1) ||
            !routeb::EvaluateMainMenuActiveState(kSameLvl, false, ActiveLayoutKind::Unknown, 5, 1) ||
            routeb::EvaluateMainMenuActiveState(kSameLvl, false, ActiveLayoutKind::Unknown, 6, 1)) {
            std::printf("FAILED fallback present-sequence main-menu state verification\n");
            return false;
        }
        uintptr_t tracked = 0;
        uint32_t presents = 0;
        if (routeb::IsLevelPresentWarmupReady(kSameLvl, tracked, presents)) {
            std::printf("FAILED warmup guard: frame 0 must not be ready\n");
            return false;
        }
        routeb::UpdateLevelPresentWarmup(kSameLvl, tracked, presents);
        if (routeb::IsLevelPresentWarmupReady(kSameLvl, tracked, presents)) {
            std::printf("FAILED warmup guard: present #1 must still wait for present #2\n");
            return false;
        }
        routeb::UpdateLevelPresentWarmup(kSameLvl, tracked, presents);
        if (!routeb::IsLevelPresentWarmupReady(kSameLvl, tracked, presents)) {
            std::printf("FAILED warmup guard: present #2 must be ready\n");
            return false;
        }
        if (routeb::IsLevelPresentWarmupReady(kGameLvl, tracked, presents)) {
            std::printf("FAILED warmup guard: new level switch must immediately block frame 0\n");
            return false;
        }
        routeb::UpdateLevelPresentWarmup(kGameLvl, tracked, presents);
        if (routeb::IsLevelPresentWarmupReady(kGameLvl, tracked, presents)) {
            std::printf("FAILED warmup guard: new level present #1 must wait\n");
            return false;
        }
        routeb::UpdateLevelPresentWarmup(kGameLvl, tracked, presents);
        if (!routeb::IsLevelPresentWarmupReady(kGameLvl, tracked, presents)) {
            std::printf("FAILED warmup guard: new level present #2 must be ready\n");
            return false;
        }
    }

    // 8. Regression guard: RimLit_ps.hlsl & DiffPass_ps.hlsl must never run unguarded normalize(mul(..., View))
    // (HardwareSkinning* passes do not forward View via setFixedFuncProgramsParameters, causing View==0 -> NaN -> black characters)
    {
        char exe_path[MAX_PATH] = {};
        const DWORD len = ::GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
        std::string root_dir;
        if (len > 0 && len < MAX_PATH) {
            std::string full(exe_path, len);
            const size_t s1 = full.find_last_of("\\/");
            if (s1 != std::string::npos) {
                const size_t s2 = full.find_last_of("\\/", s1 - 1);
                if (s2 != std::string::npos) {
                    root_dir = full.substr(0, s2 + 1);
                }
            }
        }
        const std::string rim_src = ReadWholeLog((root_dir + "shaders\\hlsl4\\RimLit_ps.hlsl").c_str());
        const std::string diff_src = ReadWholeLog((root_dir + "shaders\\hlsl4\\DiffPass_ps.hlsl").c_str());
        constexpr char kUnsafeViewUp[] = "normalize(mul(float3(0.0, 1.0, 0.0), (float3x3)View))";
        if (rim_src.empty() || diff_src.empty()) {
            std::printf("FAILED View-up NaN regression guard: could not read RimLit_ps.hlsl / DiffPass_ps.hlsl\n");
            return false;
        }
        if (rim_src.find(kUnsafeViewUp) != std::string::npos ||
            diff_src.find(kUnsafeViewUp) != std::string::npos ||
            rim_src.find("float3 rawViewUp = (p3Flags2.w > 0.5)") == std::string::npos ||
            rim_src.find("viewUpLenSq > 1e-6") == std::string::npos ||
            diff_src.find("viewUpLenSq > 1e-6") == std::string::npos) {
            std::printf("FAILED View-up NaN regression guard in RimLit_ps.hlsl / DiffPass_ps.hlsl\n");
            return false;
        }
    }
    return true;
}

}  // namespace

int main() {
    if (!TestManualNormalizationAndDeclInjection() ||
        !TestMissingVertexColourFallback() ||
        !TestSoftParticleShaderPatching() ||
        !TestDerivativeCurvatureAndSpecularAaMath()) {
        return 10;
    }

    ::SetDllDirectoryW(LR"(H:\Steam\steamapps\Common\Torchlight II)");
    ::SetCurrentDirectoryW(LR"(J:\Software\TL2-RE\自制2x高清mod 20260705\源文件\mods\tl2_d3d11_route_b\obj)");

    HMODULE ogre = ::LoadLibraryW(L"OgreMain.dll");
    HMODULE gui = ::LoadLibraryW(L"OgreGUIRenderer.dll");
    HMODULE d3d = ::LoadLibraryW(L"RenderSystem_Direct3D11.dll");
    if (!ogre || !gui || !d3d) {
        std::printf("FAILED LoadLibrary game DLLs (ogre=%p gui=%p d3d=%p err=%lu)\n",
                    ogre, gui, d3d, ::GetLastError());
        return 1;
    }

    HMODULE plugin = ::LoadLibraryW(
        LR"(J:\Software\TL2-RE\自制2x高清mod 20260705\源文件\mods\tl2_d3d11_route_b\bin\Plugin_TL2_DX11_Enhance_SSAO.dll)");
    if (!plugin) {
        std::printf("FAILED LoadLibrary Plugin_TL2_DX11_Enhance_SSAO.dll err=%lu\n", ::GetLastError());
        return 1;
    }

    auto start_fn = reinterpret_cast<PluginFn>(::GetProcAddress(plugin, "dllStartPlugin"));
    auto stop_fn = reinterpret_cast<PluginFn>(::GetProcAddress(plugin, "dllStopPlugin"));
    if (!start_fn || !stop_fn) {
        std::printf("FAILED GetProcAddress dllStartPlugin/dllStopPlugin\n");
        return 1;
    }

    const auto d3d_base = reinterpret_cast<uintptr_t>(d3d);
    const auto* p_sampler = reinterpret_cast<const uint8_t*>(d3d_base + kRvaGetOrCreateSamplerState);
    const auto* p_setpass = reinterpret_cast<const uint8_t*>(::GetProcAddress(ogre, kSymSetPass));
    const auto* p_ogre_log = reinterpret_cast<const uint8_t*>(::GetProcAddress(ogre, kSymOgreLogMessage));
    const auto* p_pass_dtor = reinterpret_cast<const uint8_t*>(::GetProcAddress(ogre, kSymPassDtor));
    if (!p_setpass || !p_ogre_log || !p_pass_dtor) {
        std::printf("FAILED GetProcAddress for SceneManager::_setPass, Log::logMessage, or Pass::~Pass\n");
        return 1;
    }
    const auto* p_getsrc = reinterpret_cast<const uint8_t*>(d3d_base + kRvaGetFixedFuncSrc);
    const auto* p_setff = reinterpret_cast<const uint8_t*>(d3d_base + kRvaSetFixedFuncParams);
    const auto* p_getprog = reinterpret_cast<const uint8_t*>(d3d_base + kRvaGetFfShaderPrograms);
    const auto* p_blendop = reinterpret_cast<const uint8_t*>(d3d_base + kRvaGenLayerBlendOp);
    const auto* p_operand = reinterpret_cast<const uint8_t*>(d3d_base + kRvaGenLayerBlendOperand);
    const auto* p_draw_indexed = reinterpret_cast<const uint8_t*>(d3d_base + kRvaRenderDrawIndexed);
    const auto* p_draw = reinterpret_cast<const uint8_t*>(d3d_base + kRvaRenderDraw);

    if (std::memcmp(p_sampler, kExpectedGetSamplerState, sizeof(kExpectedGetSamplerState)) != 0 ||
        std::memcmp(p_setpass, kExpectedSetPass, sizeof(kExpectedSetPass)) != 0 ||
        std::memcmp(p_ogre_log, kExpectedOgreLogMessage, sizeof(kExpectedOgreLogMessage)) != 0 ||
        std::memcmp(p_pass_dtor, kExpectedPassDtor, sizeof(kExpectedPassDtor)) != 0 ||
        std::memcmp(p_getsrc, kExpectedGetShaderSrc, sizeof(kExpectedGetShaderSrc)) != 0 ||
        std::memcmp(p_setff, kExpectedSetFfParams, sizeof(kExpectedSetFfParams)) != 0 ||
        std::memcmp(p_getprog, kExpectedGetFfPrograms, sizeof(kExpectedGetFfPrograms)) != 0 ||
        std::memcmp(p_blendop, kExpectedGenBlendOp, sizeof(kExpectedGenBlendOp)) != 0 ||
        std::memcmp(p_operand, kExpectedGenBlendOperand, sizeof(kExpectedGenBlendOperand)) != 0 ||
        std::memcmp(p_draw_indexed, kExpectedRenderDrawIndexed, sizeof(kExpectedRenderDrawIndexed)) != 0 ||
        std::memcmp(p_draw, kExpectedRenderDraw, sizeof(kExpectedRenderDraw)) != 0) {
        std::printf("FAILED pre-hook prologue signature mismatch on OgreMain/D3D11\n");
        return 2;
    }

    start_fn();

    if (*reinterpret_cast<const uint16_t*>(p_sampler) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_setpass) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_ogre_log) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_pass_dtor) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_getsrc) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_setff) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_getprog) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_blendop) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_operand) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_draw_indexed) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_draw) != 0x25FF) {
        std::printf("FAILED Phase 3 / FFManual hook prologues were not patched with FF 25 jmp\n");
        stop_fn();
        return 3;
    }

    // Exercise live trampoline roundtrip through RenderSystem_Direct3D11::sub_180033580 when shader gen is inactive.
    routeb::OgreLayerBlendModeExRaw passthrough_blend{};
    passthrough_blend.operation = 2;  // LBX_MODULATE
    passthrough_blend.source1 = 1;    // LBS_TEXTURE
    passthrough_blend.source2 = 0;    // LBS_CURRENT
    std::string live_expr;
    auto gen_blend_op = reinterpret_cast<GenLayerBlendOpFn>(d3d_base + kRvaGenLayerBlendOp);
    gen_blend_op(&live_expr, &passthrough_blend, 0);
    if (live_expr.find("sampled.rgb") == std::string::npos ||
        live_expr.find("previous.rgb") == std::string::npos) {
        std::printf("FAILED live trampoline sub_180033580 returned unexpected expr: %s\n", live_expr.c_str());
        stop_fn();
        return 6;
    }

    using VerifyRouteCShadersFn = bool(*)();
    auto verify_rc_shaders = reinterpret_cast<VerifyRouteCShadersFn>(::GetProcAddress(plugin, "RouteB_VerifyRouteCShaders"));
    if (!verify_rc_shaders || !verify_rc_shaders()) {
        std::printf("FAILED Route C HLSL shader compilation verification (vs_4_0 / ps_4_0 / ps_4_1)\n");
        stop_fn();
        return 7;
    }

    stop_fn();

    if (std::memcmp(p_sampler, kExpectedGetSamplerState, sizeof(kExpectedGetSamplerState)) != 0 ||
        std::memcmp(p_setpass, kExpectedSetPass, sizeof(kExpectedSetPass)) != 0 ||
        std::memcmp(p_ogre_log, kExpectedOgreLogMessage, sizeof(kExpectedOgreLogMessage)) != 0 ||
        std::memcmp(p_pass_dtor, kExpectedPassDtor, sizeof(kExpectedPassDtor)) != 0 ||
        std::memcmp(p_getsrc, kExpectedGetShaderSrc, sizeof(kExpectedGetShaderSrc)) != 0 ||
        std::memcmp(p_setff, kExpectedSetFfParams, sizeof(kExpectedSetFfParams)) != 0 ||
        std::memcmp(p_getprog, kExpectedGetFfPrograms, sizeof(kExpectedGetFfPrograms)) != 0 ||
        std::memcmp(p_blendop, kExpectedGenBlendOp, sizeof(kExpectedGenBlendOp)) != 0 ||
        std::memcmp(p_operand, kExpectedGenBlendOperand, sizeof(kExpectedGenBlendOperand)) != 0 ||
        std::memcmp(p_draw_indexed, kExpectedRenderDrawIndexed, sizeof(kExpectedRenderDrawIndexed)) != 0 ||
        std::memcmp(p_draw, kExpectedRenderDraw, sizeof(kExpectedRenderDraw)) != 0) {
        std::printf("FAILED clean unhook restoration of Phase 3 / FFManual prologues\n");
        return 4;
    }

    const std::string log = ReadWholeLog("TL2_RouteB_D3D11.log");
    if (log.find("scene_p3=ON") == std::string::npos ||
        log.find("passCache=1") == std::string::npos ||
        log.find("ogreLog=1") == std::string::npos ||
        log.find("ramHits=") == std::string::npos ||
        log.find("waterDraw=1") == std::string::npos ||
        log.find("samplerAF=1") == std::string::npos ||
        log.find("[RouteB][Phase3][Stats] Scene hooked=1 samplerHook=1") == std::string::npos ||
        log.find("vsVColFix=") == std::string::npos ||
        log.find("[RouteB][FFManual][Stats] hooked=1") == std::string::npos ||
        log.find("nullCb=") == std::string::npos) {
        std::printf("FAILED log check: Phase 3 / FFManual / CB breakdown stats missing from TL2_RouteB_D3D11.log\n");
        return 5;
    }

    ::FreeLibrary(plugin);
    ::FreeLibrary(d3d);
    ::FreeLibrary(gui);
    ::FreeLibrary(ogre);

    std::printf("[PASS] Phase 3 + FFManual verification succeeded (6 detours patched & restored cleanly, key normalization & decl injection passed)!\n");
    return 0;
}
