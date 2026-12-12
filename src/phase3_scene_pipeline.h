#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace routeb {

using Phase3LogFn = void (*)(const char* fmt, ...);

struct Phase3Stats {
    uint64_t setpass_calls = 0;
    uint64_t diffpass_opaque_binds = 0;
    uint64_t diffpass_alpha_binds = 0;
    uint64_t skinned_diff_binds = 0;
    uint64_t lightpass_binds = 0;
    uint64_t rimlit_2d_binds = 0;
    uint64_t rimlit_cube_binds = 0;
    uint64_t rimlit_3cube_binds = 0;
    uint64_t vs_texcoord_injections = 0;
    uint64_t vs_missing_vcol_fixes = 0;
    uint64_t ff_explicit_syncs = 0;
    uint64_t sampler_hook_calls = 0;
    uint64_t sampler_af_upgrades = 0;
    uint64_t p1_soft_shader_patches = 0;
    uint64_t p1_soft_particle_binds = 0;
    uint64_t pass_cache_hits = 0;
    uint64_t pass_cache_misses = 0;
    bool hooked = false;
    bool sampler_hooked = false;
    bool shared_params_ready = false;
};

// Matches D3D9 FFP semantics (D3DMCS_COLOR1 fallback to D3DMATERIAL9): when the vertex
// declaration omits COLOR0, ignore MaterialTrack and keep MaterialAmbient/Diffuse/Specular/Emissive.
inline bool PatchFixedFuncMissingVertexColour(std::string& hlsl_src) {
    if (hlsl_src.find("input.Diffuse0") != std::string::npos ||
        hlsl_src.find(" : COLOR") != std::string::npos) {
        return false;
    }
    static constexpr const char kTarget[] =
        "float4 ambient=lerp(MaterialAmbient,vertexColour,MaterialTrack.x); "
        "float4 diffuse=lerp(MaterialDiffuse,vertexColour,MaterialTrack.y);\n"
        "float4 specular=lerp(MaterialSpecular,vertexColour,MaterialTrack.z); "
        "float4 emissive=lerp(MaterialEmissive,vertexColour,MaterialTrack.w);\n";
    static constexpr const char kReplacement[] =
        "float4 ambient=MaterialAmbient; float4 diffuse=MaterialDiffuse;\n"
        "float4 specular=MaterialSpecular; float4 emissive=MaterialEmissive;\n";
    const size_t pos = hlsl_src.find(kTarget);
    if (pos == std::string::npos) {
        return false;
    }
    hlsl_src.replace(pos, sizeof(kTarget) - 1, kReplacement);
    return true;
}

// Screen-space soft particles (P1): smoothly softens intersections between unlit
// FixedFunc transparent particles/glows and opaque world depth while protecting
// floor-parallel decals via pixel gradient comparison.
// Uses Texture2D<float4> (t6) instead of a second cbuffer because Ogre 1.7's
// D3D11HLSLProgram::loadFromSource rejects shaders with >1 constant buffer
// ("Use one global constant buffer for Ogre HLSL programs").
inline bool PatchFixedFuncSoftParticles(std::string& hlsl_src) {
    if (hlsl_src.find("gP1SceneDepthTex") != std::string::npos ||
        hlsl_src.find("gP1SoftParamsTex") != std::string::npos ||
        hlsl_src.find("register(t6)") != std::string::npos ||
        hlsl_src.find("register(t7)") != std::string::npos ||
        hlsl_src.find("register(b6)") != std::string::npos) {
        return false;
    }
    if (hlsl_src.find("Pos:SV_POSITION") == std::string::npos &&
        hlsl_src.find("Pos : SV_POSITION") == std::string::npos &&
        hlsl_src.find("Pos : SV_Position") == std::string::npos) {
        return false;
    }
    static constexpr const char kPsAnchor[] = "float4 result=input.Color;";
    const size_t ps_pos = hlsl_src.find(kPsAnchor);
    if (ps_pos == std::string::npos) {
        return false;
    }
    if (hlsl_src.find("AlphaRejectValue", ps_pos) != std::string::npos ||
        hlsl_src.find("discard", ps_pos) != std::string::npos) {
        return false;
    }
    static constexpr const char kReturnHdr[] =
        "HdrOverlayOutput output; output.colour=result; output.coverage=1; return output; }";
    static constexpr const char kReturnStd[] = "return result; }";
    size_t ret_pos = hlsl_src.find(kReturnHdr, ps_pos);
    if (ret_pos == std::string::npos) {
        ret_pos = hlsl_src.find(kReturnStd, ps_pos);
        if (ret_pos == std::string::npos) {
            return false;
        }
    }

    static constexpr const char kGlobalDecl[] =
        "Texture2D<float4> gP1SoftParamsTex : register(t6);\n"
        "Texture2D<float> gP1SceneDepthTex : register(t7);\n";
    static constexpr const char kPsSoftBody[] =
        "\n{ float4 p1SoftParams = gP1SoftParamsTex.Load(int3(0, 0, 0));\n"
        "  float p1PartDist = p1SoftParams.w / min(input.Pos.z + p1SoftParams.z, -1e-6f);\n"
        "  float2 p1GradP = float2(ddx(p1PartDist), ddy(p1PartDist));\n"
        "  [branch] if (p1SoftParams.x > 0.5f) {\n"
        "    int4 p1DepthClamp = int4(gP1SoftParamsTex.Load(int3(1, 0, 0)));\n"
        "    int2 p1Pix = clamp(int2(input.Pos.xy), p1DepthClamp.xy, p1DepthClamp.zw);\n"
        "    float p1SceneRaw = gP1SceneDepthTex.Load(int3(p1Pix, 0));\n"
        "    if (p1SceneRaw < 0.99998f) {\n"
        "      float p1SceneDist = p1SoftParams.w / min(p1SceneRaw + p1SoftParams.z, -1e-6f);\n"
        "      float p1Diff = p1SceneDist - p1PartDist;\n"
        "      int2 p1PixR = clamp(p1Pix + int2(1, 0), p1DepthClamp.xy, p1DepthClamp.zw);\n"
        "      int2 p1PixL = clamp(p1Pix - int2(1, 0), p1DepthClamp.xy, p1DepthClamp.zw);\n"
        "      int2 p1PixD = clamp(p1Pix + int2(0, 1), p1DepthClamp.xy, p1DepthClamp.zw);\n"
        "      int2 p1PixU = clamp(p1Pix - int2(0, 1), p1DepthClamp.xy, p1DepthClamp.zw);\n"
        "      float p1RawR = gP1SceneDepthTex.Load(int3(p1PixR, 0));\n"
        "      float p1RawL = gP1SceneDepthTex.Load(int3(p1PixL, 0));\n"
        "      float p1RawD = gP1SceneDepthTex.Load(int3(p1PixD, 0));\n"
        "      float p1RawU = gP1SceneDepthTex.Load(int3(p1PixU, 0));\n"
        "      float p1DistR = (p1RawR < 0.99998f) ? (p1SoftParams.w / min(p1RawR + p1SoftParams.z, -1e-6f)) : p1SceneDist;\n"
        "      float p1DistL = (p1RawL < 0.99998f) ? (p1SoftParams.w / min(p1RawL + p1SoftParams.z, -1e-6f)) : p1SceneDist;\n"
        "      float p1DistD = (p1RawD < 0.99998f) ? (p1SoftParams.w / min(p1RawD + p1SoftParams.z, -1e-6f)) : p1SceneDist;\n"
        "      float p1DistU = (p1RawU < 0.99998f) ? (p1SoftParams.w / min(p1RawU + p1SoftParams.z, -1e-6f)) : p1SceneDist;\n"
        "      float p1GxR = p1DistR - p1SceneDist;\n"
        "      float p1GxL = p1SceneDist - p1DistL;\n"
        "      float p1GyD = p1DistD - p1SceneDist;\n"
        "      float p1GyU = p1SceneDist - p1DistU;\n"
        "      float2 p1GradS = float2(\n"
        "          (abs(p1GxR - p1GradP.x) < abs(p1GxL - p1GradP.x)) ? p1GxR : p1GxL,\n"
        "          (abs(p1GyD - p1GradP.y) < abs(p1GyU - p1GradP.y)) ? p1GyD : p1GyU);\n"
        "      float p1GradLen = length(p1GradP);\n"
        "      bool p1ParallelFloor = (p1GradLen > 0.004f && length(p1GradS - p1GradP) < p1GradLen * 0.50f && p1Diff > 0.005f);\n"
        "      if (!p1ParallelFloor) {\n"
        "        if (p1SoftParams.x < 1.5f) {\n"
        "          float p1T = saturate(p1Diff * p1SoftParams.y);\n"
        "          float p1Soft = p1T * p1T * (3.0f - 2.0f * p1T);\n"
        "          result.a *= p1Soft;\n"
        "        } else {\n"
        "          float p1T = saturate(p1Diff * (p1SoftParams.y * 2.8f));\n"
        "          float p1Soft = 1.0f - (1.0f - p1T) * (1.0f - p1T);\n"
        "          float p1Peak = max(result.r, max(result.g, result.b));\n"
        "          if (p1SoftParams.x > 2.5f) { p1Peak *= saturate(result.a); }\n"
        "          float p1MinGlow = lerp(0.45f, 0.88f, smoothstep(0.28f, 0.85f, p1Peak));\n"
        "          result.rgb *= lerp(p1MinGlow, 1.0f, p1Soft);\n"
        "        }\n"
        "      }\n"
        "    }\n"
        "  }\n"
        "}\n";

    hlsl_src.insert(ret_pos, kPsSoftBody);
    hlsl_src.insert(0, kGlobalDecl);
    return true;
}

bool InstallPhase3ScenePipeline(void* d3d11_base, void* ogre_main_base, Phase3LogFn logger);
void RemovePhase3ScenePipeline();
Phase3Stats GetPhase3Stats();
void LogPhase3PassDiagnostics(Phase3LogFn logger);

void SetPhase3RuntimeEnhanceEnabled(bool enabled);
bool IsPhase3RuntimeEnhanceEnabled();
bool TogglePhase3RuntimeEnhance();

void SetF11VisualEnhanceEnabled(bool enabled);
bool IsF11VisualEnhanceEnabled();
bool ToggleF11VisualEnhance();

void SetP0RimLitEnhanceEnabled(bool enabled);
bool IsP0RimLitEnhanceEnabled();
bool ToggleP0RimLitEnhance();

void SetP2FilterPreset(int preset);
int GetP2FilterPreset();
int CycleP2FilterPreset();
const char* P2FilterPresetName(int preset);

void SetPhase3StrengthPct(int pct);
int GetPhase3StrengthPct();
void SetF11PointLightStrengthPct(int pct);
int GetF11PointLightStrengthPct();
void SetP0RimLitStrengthPct(int pct);
int GetP0RimLitStrengthPct();
void SetP2FilterStrengthPct(int pct);
int GetP2FilterStrengthPct();
void SetPhase3IblWrapEnabled(bool enabled);
bool IsPhase3IblWrapEnabled();
bool TogglePhase3IblWrap();
void SetPhase3IblWrapStrengthPct(int pct);
int GetPhase3IblWrapStrengthPct();

void SetPhase3CurvatureEnabled(bool enabled);
bool IsPhase3CurvatureEnabled();
bool TogglePhase3Curvature();
void SetPhase3CurvHighlightPct(int pct);
int GetPhase3CurvHighlightPct();
void SetPhase3CurvCrevicePct(int pct);
int GetPhase3CurvCrevicePct();

bool WasP2PostShaderSeenRecently();
bool ConsumeFrameWaterPassHint();

enum class ActiveLayoutKind : int {
    Unknown = 0,
    MainMenu = 1,
    Gameplay = 2,
};

// Parses Ogre.log lines emitted by Torchlight II on EVERY active level load (all 4 Acts'
// randomized main menus AND all gameplay towns/dungeons/resumed saves):
//   "Layout Chunk 0 has path MEDIA/LAYOUTS/MAINMENUS/1X1SINGLE_ROOM_TOWN4/MAINMENU_TOWN4_LM.LAYOUT" -> MainMenu
//   "Layout Chunk 0 has path MEDIA/LAYOUTS/ACT1_TOWN/1X1SINGLE_ROOM_A/ACT1_TOWN.LAYOUT"             -> Gameplay
// Returns Unknown for unrelated log lines (caller must preserve current state).
inline ActiveLayoutKind ClassifyOgreLayoutLogMessage(std::string_view msg) {
    constexpr std::string_view kPrefix = "Layout Chunk 0 has path ";
    const size_t pos = msg.find(kPrefix);
    if (pos == std::string_view::npos) {
        return ActiveLayoutKind::Unknown;
    }
    const std::string_view path = msg.substr(pos + kPrefix.size());
    if (path.empty()) {
        return ActiveLayoutKind::Unknown;
    }
    constexpr char kNeedle[] = "mainmenu";
    constexpr size_t kNeedleLen = 8;
    if (path.size() >= kNeedleLen) {
        for (size_t i = 0; i + kNeedleLen <= path.size(); ++i) {
            bool match = true;
            for (size_t j = 0; j < kNeedleLen; ++j) {
                unsigned char c = static_cast<unsigned char>(path[i + j]);
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<unsigned char>(c - 'A' + 'a');
                }
                if (c != static_cast<unsigned char>(kNeedle[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                return ActiveLayoutKind::MainMenu;
            }
        }
    }
    return ActiveLayoutKind::Gameplay;
}

// Why NOT: do not rely solely on 3D scene texture names ("mainmenu") or GetActiveGameLevelPtr() —
// (1) Randomized main menus like Act 4 MAINMENU_TOWN4_LM.LAYOUT (Dwarvenlab) contain ZERO
//     3D textures named "mainmenu", letting Ink/SMAA/SSR leak onto the main menu and causing
//     white diagonal triangle / white top-left button artifacts;
// (2) GetActiveLevel() is non-null on main menus and may reuse the same address in gameplay.
// Hooking Ogre::Log::logMessage captures "Layout Chunk 0 has path ..." BEFORE frame 0 of EVERY
// main menu (Acts 1-4) and EVERY gameplay level with 100% accuracy; the present-sequence window
// remains only as fallback if the log hook is unavailable.
constexpr uint64_t kMainMenuPresentGraceFrames = 4ULL;

inline bool EvaluateMainMenuActiveState(
    uintptr_t cur_level_ptr,
    bool layout_hook_active,
    ActiveLayoutKind layout_kind,
    uint64_t cur_present_seq,
    uint64_t last_menu_present_seq) {
    if (cur_level_ptr == 0) {
        return true;
    }
    if (layout_hook_active) {
        return layout_kind != ActiveLayoutKind::Gameplay;
    }
    if (last_menu_present_seq == 0) {
        return false;
    }
    return (cur_present_seq >= last_menu_present_seq) &&
           ((cur_present_seq - last_menu_present_seq) <= kMainMenuPresentGraceFrames);
}

// Why NOT: do not dispatch SMAA/RouteC/WaterHook on frame 0..1 of a newly loaded level —
// waiting for 2 successful swapBuffers lets startup Fullscreen Switch finish before touching
// the SwapChain BackBuffer (prevents AMD DXGI 0x887A0020) and gives fallback paths a full frame.
inline void UpdateLevelPresentWarmup(
    uintptr_t cur_level_ptr,
    uintptr_t& tracked_level_ptr,
    uint32_t& completed_presents) {
    if (cur_level_ptr == 0) {
        tracked_level_ptr = 0;
        completed_presents = 0;
        return;
    }
    if (cur_level_ptr != tracked_level_ptr) {
        tracked_level_ptr = cur_level_ptr;
        completed_presents = 1;
        return;
    }
    if (completed_presents < 16U) {
        ++completed_presents;
    }
}

inline bool IsLevelPresentWarmupReady(
    uintptr_t cur_level_ptr,
    uintptr_t tracked_level_ptr,
    uint32_t completed_presents) {
    return cur_level_ptr != 0 && cur_level_ptr == tracked_level_ptr && completed_presents >= 2U;
}

void NotifyMainSwapBuffersPresented();
void RefreshPhase3FrameSnapshot();
void SetPhase3AuxRttScope(bool active);
bool IsCurrentLevelWarmedUp();
ActiveLayoutKind GetActiveLayoutKind();
uint64_t GetMainPresentSeq();
uint64_t GetLastMainMenuPresentSeq();

bool IsDynamicRainRecentlyObserved();
bool IsDesertSceneActive();
bool IsMainMenuActive();
float UpdateRainWetnessPerFrame();
float GetEffectiveRainStrength();

using Phase3PassObserverFn = void (*)(
    const char* pass_name,
    bool lighting,
    bool depth_write,
    bool transparent,
    bool alpha_reject,
    bool has_vp,
    bool has_fp);
void SetPhase3PassObserver(Phase3PassObserverFn observer);

}  // namespace routeb
