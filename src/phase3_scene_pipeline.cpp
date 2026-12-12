#include "phase3_scene_pipeline.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <unordered_map>

#include "fixed_func_manual_uniforms.h"
#include "frame_profiler.h"
#include "hlsl_cbuffer_fastpath.h"
#include "hook_utils.h"
#include "render_hook_manager.h"
#include "game_time_weather.h"
#include "d3d11_post_renderer.h"
#include "d3d11_overlay_pass.h"

namespace routeb {

namespace {

// Preferred RVAs for RenderSystem_Direct3D11.dll (used as fast-path before signature scan fallback)
constexpr uintptr_t kRvaGetOrCreateSamplerState = 0x11240;
constexpr uintptr_t kRvaGetFixedFuncShaderSource = 0x352B0;
constexpr uintptr_t kRvaSetFixedFuncParams = 0x37ED0;
constexpr uintptr_t kRvaRenderBindSrvs = 0x179FF;
constexpr uintptr_t kRvaRenderDrawIndexed = 0x17BC7;
constexpr uintptr_t kRvaRenderDraw = 0x17D27;

// Exported symbols in OgreMain.dll (resolved dynamically via GetProcAddress)
constexpr char kSymSceneMgrSetPass[] =
    "?_setPass@SceneManager@Ogre@@UEAAPEBVPass@2@PEBV32@_N1@Z";
constexpr char kSymOgreLogMessage[] =
    "?logMessage@Log@Ogre@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@W4LogMessageLevel@2@_N@Z";
constexpr char kSymPassDtor[] = "??1Pass@Ogre@@UEAA@XZ";
constexpr char kSymPassGetHash[] = "?getHash@Pass@Ogre@@QEBAIXZ";

// Verified D3D11RenderSystem / D3D11Texture offsets
constexpr uintptr_t kRsOffDeviceContext = 0x03D0;
constexpr uintptr_t kRsOffBoundFragmentProgram = 0x0EF8;
constexpr uintptr_t kD3D11TexOffSrv = 0x0198;  // 408 bytes: ID3D11ShaderResourceView*
constexpr size_t kRsVtblBindGpuProgram = 0x300 / sizeof(uintptr_t);            // 96
constexpr size_t kRsVtblBindGpuProgramParameters = 0x308 / sizeof(uintptr_t);  // 97

// Verified Ogre::Resource / GpuProgram vtable offsets (decompiled.c L19310-19311 & sub_180031180)
constexpr size_t kGpuProgVtblLoad = 120 / sizeof(uintptr_t);               // 15
constexpr size_t kGpuProgVtblBindingDelegate = 424 / sizeof(uintptr_t);    // 53
constexpr size_t kGpuProgVtblCreateParameters = 440 / sizeof(uintptr_t);   // 55
constexpr size_t kResVtblLoad = 184 / sizeof(uintptr_t);                   // 23
constexpr size_t kResVtblIsLoaded = 216 / sizeof(uintptr_t);               // 27

// Verified SceneManager offset (+72 -> mDestRenderSystem, +17457 -> mSuppressRenderStateChanges)
constexpr uintptr_t kSmOffDestRenderSystem = 72;
constexpr uintptr_t kSmOffSuppressRenderState = 17457;

constexpr uint8_t kExpectedGetSamplerState[16] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x20};
constexpr uint8_t kScanGetSamplerState[24] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x41, 0x56,
    0x48, 0x83, 0xEC, 0x20, 0x4D, 0x8B, 0xF1, 0x49, 0x8B, 0xF8, 0x4C, 0x8B};
constexpr uint8_t kExpectedSetPass[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kExpectedGetShaderSource[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x50, 0x10, 0x55, 0x56, 0x57};
constexpr uint8_t kScanGetShaderSource[24] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x50, 0x10, 0x55,
    0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D};
constexpr uint8_t kExpectedSetFfParams[14] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55};
constexpr uint8_t kScanSetFfParams[24] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54,
    0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0x88, 0xFE, 0xFF};
constexpr uint8_t kExpectedRenderBindSrvs[16] = {
    0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00, 0x48, 0x8B, 0x01, 0x45, 0x33, 0xC9, 0x45, 0x33, 0xC0};
constexpr uint8_t kExpectedRenderDrawIndexed[33] = {
    0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00,
    0x49, 0x8B, 0x54, 0x24, 0x10,
    0x4D, 0x8B, 0x0C, 0x24,
    0x48, 0x8B, 0x01,
    0x45, 0x8B, 0x49, 0x20,
    0x44, 0x8B, 0x42, 0x20,
    0x8B, 0x52, 0x28,
    0xFF, 0x50, 0x60};
constexpr uint8_t kExpectedRenderDraw[24] = {
    0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00,
    0x49, 0x8B, 0x14, 0x24,
    0x48, 0x8B, 0x01,
    0x44, 0x8B, 0x42, 0x20,
    0x8B, 0x52, 0x28,
    0xFF, 0x50, 0x68};
constexpr uint8_t kExpectedOgreLogMessage[16] = {
    0x48, 0x8B, 0xC4, 0x48, 0x89, 0x70, 0x20, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x60};
constexpr uint8_t kExpectedPassDtor[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20};

// Ogre ABI compatible POD layouts (MSVC x64 /MD)
struct OgreSharedPtr {
    void* vftable = nullptr;
    void* rep = nullptr;
    long* use_count = nullptr;
    int free_method = 0;
};
static_assert(sizeof(OgreSharedPtr) == 32, "Ogre::SharedPtr must be 32 bytes");

struct OgreColourValue {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 1.0f;
};

struct OgreMatrix4Raw {
    float m[4][4] = {};
};
static_assert(sizeof(OgreMatrix4Raw) == 64, "Ogre::Matrix4 must be 64 bytes");

enum OgreCompareFunction : int {
    kCmpAlwaysFail = 0,
    kCmpAlwaysPass = 1,
};

enum OgreTextureType : int {
    kTexType2D = 2,
    kTexTypeCubeMap = 4,
};

enum OgreLayerBlendOp : int {
    kLbxSource1 = 0,
    kLbxSource2 = 1,
    kLbxModulate = 2,
    kLbxModulateX2 = 3,
    kLbxModulateX4 = 4,
    kLbxAdd = 5,
    kLbxBlendTextureAlpha = 10,
};

enum OgreLayerBlendSource : int {
    kLbsCurrent = 0,
    kLbsTexture = 1,
    kLbsDiffuse = 2,
};

enum class PassArchetype {
    None = 0,
    DiffPassOpaque,
    DiffPassAlpha,
    SkinnedDiffOpaque,
    SkinnedDiffAlpha,
    LightPass,
    RimLit2D,
    RimLitCube,
    RimLit3Cube,
};

struct ExplicitPsOffsets {
    int32_t p3_flags = -1;
    int32_t p3_flags2 = -1;
    int32_t p3_enhance = -1;
    int32_t p3_ibl_sky = -1;
    int32_t p3_curvature = -1;
    int32_t fog_color = -1;
    int32_t fog_start = -1;
    int32_t fog_end = -1;
    int32_t fog_density = -1;
    int32_t alpha_reject = -1;
    bool resolved = false;
};

struct ExplicitProgramSlot {
    const char* program_name = nullptr;
    OgreSharedPtr resource_sp{};
    OgreSharedPtr params_sp{};
    uintptr_t delegate = 0;
    ExplicitPsOffsets offsets{};
    bool attempted = false;
    bool ready = false;
};

struct ActiveExplicitBinding {
    uintptr_t rs = 0;
    uintptr_t ps_delegate = 0;
    const OgreSharedPtr* params_sp = nullptr;
    uintptr_t params_raw = 0;
    bool is_fixed_func_vs = false;
};

struct ActiveSoftParticleBinding {
    uintptr_t rs = 0;
    int soft_mode = 0;  // 0=off, 1=alpha blend, 2=additive/rgb blend
    float inv_soft_range = 0.0f;
    bool valid = false;
};

// Function pointer typedefs
using SceneMgrSetPassFn = const void*(__fastcall*)(uintptr_t sm, const void* pass, bool even_if_suppressed, bool shadow_deriv);
using GetFfShaderSourceFn = void*(__fastcall*)(uintptr_t self, std::string* out_src, const void* ve, const void* fe, const void* vdecl, const void* state);
using SetFfProgramsParamsFn = void(__fastcall*)(uintptr_t ff_progs, uintptr_t ff_state);
using GetOrCreateSamplerStateFn = HRESULT(__fastcall*)(
    void* cached_slot,
    ID3D11Device* device,
    const D3D11_SAMPLER_DESC* desc,
    ID3D11SamplerState** out_sampler);

using GetSingletonPtrFn = uintptr_t(__cdecl*)();
using GetByNameFn = void(__fastcall*)(uintptr_t mgr, OgreSharedPtr* out_sp, const std::string& name, bool is_manual);
using CreateSharedParamsFn = void(__fastcall*)(uintptr_t mgr, OgreSharedPtr* out_sp, const std::string& name);
using GetSharedParamsFn = void(__fastcall*)(uintptr_t mgr, OgreSharedPtr* out_sp, const std::string& name);
using AddSharedConstDefFn = void(__fastcall*)(uintptr_t shared_params, const std::string& name, int const_type, size_t array_size);

using PassGetStringFn = const std::string&(__fastcall*)(const void* pass);
using PassGetFpParamsFn = OgreSharedPtr*(__fastcall*)(const void* pass, OgreSharedPtr* out_sp);
using PassGetBoolFn = bool(__fastcall*)(const void* pass);
using PassGetU16Fn = uint16_t(__fastcall*)(const void* pass);
using PassGetU32Fn = uint32_t(__fastcall*)(const void* pass);
using PassGetTusFn = const void*(__fastcall*)(const void* pass, uint16_t index);
using PassGetIntFn = int(__fastcall*)(const void* pass);
using PassGetU8Fn = uint8_t(__fastcall*)(const void* pass);
using PassGetFloatFn = float(__fastcall*)(const void* pass);
using PassGetColourFn = const OgreColourValue&(__fastcall*)(const void* pass);

using SmGetIntFn = int(__fastcall*)(uintptr_t sm);
using SmGetFloatFn = float(__fastcall*)(uintptr_t sm);
using SmGetColourFn = const OgreColourValue&(__fastcall*)(uintptr_t sm);

using TusGetIntFn = int(__fastcall*)(const void* tus);
using TusGetU32Fn = uint32_t(__fastcall*)(const void* tus);
using TusGetBoolFn = bool(__fastcall*)(const void* tus);
using TusGetStringFn = const std::string&(__fastcall*)(const void* tus);
using TusGetMatrixFn = const OgreMatrix4Raw&(__fastcall*)(const void* tus);
using TusGetBlendModeFn = const OgreLayerBlendModeExRaw&(__fastcall*)(const void* tus);

using RgmExistsAnyFn = bool(__fastcall*)(void* rgm, const std::string& filename);
using RgmFindGroupFn = const std::string&(__fastcall*)(void* rgm, const std::string& filename);
using TexMgrLoadFn = OgreSharedPtr*(__fastcall*)(
    void* tex_mgr,
    OgreSharedPtr* out_sp,
    const std::string& name,
    const std::string& group,
    int tex_type,
    int num_mipmaps,
    float gamma,
    bool is_alpha,
    int desired_format,
    bool hw_gamma_read);

struct OgreApiTable {
    GetSingletonPtrFn hl_mgr_singleton = nullptr;
    GetSingletonPtrFn gpu_mgr_singleton = nullptr;
    GetByNameFn gpu_mgr_get_by_name = nullptr;
    CreateSharedParamsFn create_shared_params = nullptr;
    GetSharedParamsFn get_shared_params = nullptr;
    AddSharedConstDefFn add_shared_const_def = nullptr;

    void** rgm_singleton_ptr = nullptr;
    void** tex_mgr_singleton_ptr = nullptr;
    RgmExistsAnyFn rgm_exists_any = nullptr;
    RgmFindGroupFn rgm_find_group = nullptr;
    TexMgrLoadFn tex_mgr_load = nullptr;

    PassGetStringFn pass_get_name = nullptr;
    PassGetBoolFn pass_has_vp = nullptr;
    PassGetBoolFn pass_has_fp = nullptr;
    PassGetStringFn pass_get_vp_name = nullptr;
    PassGetStringFn pass_get_fp_name = nullptr;
    PassGetFpParamsFn pass_get_fp_params = nullptr;
    PassGetU16Fn pass_get_num_tus = nullptr;
    PassGetU32Fn pass_get_hash = nullptr;
    PassGetTusFn pass_get_tus = nullptr;
    PassGetIntFn pass_get_alpha_reject_func = nullptr;
    PassGetU8Fn pass_get_alpha_reject_val = nullptr;
    PassGetBoolFn pass_get_lighting_enabled = nullptr;
    PassGetBoolFn pass_get_depth_check_enabled = nullptr;
    PassGetIntFn pass_get_depth_func = nullptr;
    PassGetBoolFn pass_get_depth_write_enabled = nullptr;
    PassGetBoolFn pass_is_transparent = nullptr;
    PassGetIntFn pass_get_src_blend = nullptr;
    PassGetIntFn pass_get_dst_blend = nullptr;
    PassGetBoolFn pass_get_fog_override = nullptr;
    PassGetIntFn pass_get_fog_mode = nullptr;
    PassGetColourFn pass_get_fog_colour = nullptr;
    PassGetFloatFn pass_get_fog_start = nullptr;
    PassGetFloatFn pass_get_fog_end = nullptr;
    PassGetFloatFn pass_get_fog_density = nullptr;

    SmGetIntFn sm_get_fog_mode = nullptr;
    SmGetColourFn sm_get_fog_colour = nullptr;
    SmGetFloatFn sm_get_fog_start = nullptr;
    SmGetFloatFn sm_get_fog_end = nullptr;
    SmGetFloatFn sm_get_fog_density = nullptr;

    TusGetStringFn tus_get_name = nullptr;
    TusGetStringFn tus_get_texture_name = nullptr;
    TusGetIntFn tus_get_tex_type = nullptr;
    TusGetU32Fn tus_get_coord_set = nullptr;
    TusGetU32Fn tus_get_num_frames = nullptr;
    TusGetBoolFn tus_is_blank = nullptr;
    TusGetBoolFn tus_has_view_rel_texgen = nullptr;
    TusGetMatrixFn tus_get_tex_transform = nullptr;
    TusGetBlendModeFn tus_get_colour_blend = nullptr;
    TusGetBlendModeFn tus_get_alpha_blend = nullptr;
};

struct Phase3Toggles {
    bool diff_pass = true;
    bool skinned_diff = true;
    bool light_pass = true;
    bool rim_lit = true;
};

OgreApiTable g_api{};
Phase3Toggles g_toggles{};
Phase3LogFn g_log = nullptr;

using OgreLogMessageFn = void(__fastcall*)(void* self, const void* msvc_str_msg, int lml, uint8_t mask_debug);
using PassDtorFn = void(__fastcall*)(void* pass);

Detour64 g_detour_get_sampler;
Detour64 g_detour_set_pass;
Detour64 g_detour_pass_dtor;
Detour64 g_detour_ogre_log;
Detour64 g_detour_get_shader_src;
Detour64 g_detour_set_ff_params;
RawPatch64 g_patch_render_bind_srvs;
RawPatch64 g_patch_render_draw_indexed;
RawPatch64 g_patch_render_draw;

GetOrCreateSamplerStateFn g_orig_get_sampler = nullptr;
SceneMgrSetPassFn g_orig_set_pass = nullptr;
PassDtorFn g_orig_pass_dtor = nullptr;
OgreLogMessageFn g_orig_ogre_log = nullptr;
GetFfShaderSourceFn g_orig_get_shader_src = nullptr;
SetFfProgramsParamsFn g_orig_set_ff_params = nullptr;

constexpr size_t kPassEpochBuckets = 64;
std::array<std::atomic<uint64_t>, kPassEpochBuckets> g_pass_dtor_epoch{};
std::atomic<bool> g_pass_dtor_hooked{false};
std::atomic<uint64_t> g_companion_cache_gen{1};
std::atomic<uint64_t> g_pass_cache_hits{0};
std::atomic<uint64_t> g_pass_cache_misses{0};
thread_local bool t_in_aux_rtt = false;

size_t PassEpochBucket(const void* pass) noexcept {
    const auto p = reinterpret_cast<uintptr_t>(pass);
    return (static_cast<size_t>(p >> 6) ^ static_cast<size_t>(p >> 14)) & (kPassEpochBuckets - 1);
}

uint64_t LoadPassBucketEpoch(const void* pass) noexcept {
    return g_pass_dtor_epoch[PassEpochBucket(pass)].load(std::memory_order_acquire) + 1ULL;
}

void BumpAllPassBucketEpochs() noexcept {
    for (auto& b : g_pass_dtor_epoch) {
        b.fetch_add(1ULL, std::memory_order_release);
    }
}

void __fastcall HookPassDtor(void* pass) {
    if (pass) {
        g_pass_dtor_epoch[PassEpochBucket(pass)].fetch_add(1ULL, std::memory_order_release);
    }
    if (g_orig_pass_dtor) {
        g_orig_pass_dtor(pass);
    }
}

struct Phase3FrameSnapshot {
    bool valid = false;
    bool is_main_menu = false;
    bool is_warmed_up = false;
    bool is_desert = false;
    bool ssr_enabled = true;
    bool enhance_enabled = true;
    float af_scale = 1.0f;
    float rim_scale = 1.0f;
    float p3_scale = 1.0f;
    float rain_wetness = 0.0f;
    float ibl_sky[4] = {0.235f, 0.310f, 0.395f, 1.0f};
    float curv_params[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    int sp_pct = 100;
    uint64_t present_seq = 1;
};

Phase3FrameSnapshot g_frame_snap{};
std::atomic<uint64_t> g_frame_snap_seq{0};

struct CompanionEntry {
    OgreSharedPtr norm_sp{};
    OgreSharedPtr spec_sp{};
    bool has_norm = false;
    bool has_spec = false;
};

struct ActiveCompanionBinding {
    uintptr_t rs = 0;
    ID3D11ShaderResourceView* srvs[2] = {nullptr, nullptr};
    bool valid = false;
};

std::unordered_map<std::string, CompanionEntry> g_companion_cache;
SRWLOCK g_companion_lock = SRWLOCK_INIT;
ActiveCompanionBinding g_active_companion{};
std::atomic<uint64_t> g_companion_norm_hits{0};
std::atomic<uint64_t> g_companion_spec_hits{0};
std::atomic<uint64_t> g_companion_draw_binds{0};
std::atomic<uint64_t> g_ogre_log_suppressed{0};
std::atomic<int> g_companion_lookup_mode{-1};
std::atomic<int> g_full_ogre_log_mode{-1};

bool IsCompanionLookupEnabled() {
    int mode = g_companion_lookup_mode.load(std::memory_order_relaxed);
    if (mode < 0) {
        char buf[16]{};
        const DWORD n = ::GetEnvironmentVariableA("TL2_COMPANION_MAPS", buf, static_cast<DWORD>(sizeof(buf)));
        mode = (n > 0 && buf[0] == '1') ? 1 : 0;
        g_companion_lookup_mode.store(mode, std::memory_order_relaxed);
    }
    return mode != 0;
}

bool IsFullOgreLogEnabled() {
    int mode = g_full_ogre_log_mode.load(std::memory_order_relaxed);
    if (mode < 0) {
        char buf[16]{};
        const DWORD n = ::GetEnvironmentVariableA("TL2_FULL_OGRE_LOG", buf, static_cast<DWORD>(sizeof(buf)));
        mode = (n > 0 && buf[0] == '1') ? 1 : 0;
        g_full_ogre_log_mode.store(mode, std::memory_order_relaxed);
    }
    return mode != 0;
}

bool StartsWithLiteral(std::string_view sv, std::string_view prefix) {
    return sv.size() >= prefix.size() && sv.compare(0, prefix.size(), prefix) == 0;
}

bool ShouldSuppressVerboseOgreLog(std::string_view sv, int lml) {
    if (sv.empty() || lml >= 3) {
        return false;
    }
    if (sv.find("Error") != std::string_view::npos ||
        sv.find("ERROR") != std::string_view::npos ||
        sv.find("Exception") != std::string_view::npos ||
        sv.find("WARNING") != std::string_view::npos ||
        sv.find("Layout Chunk 0") != std::string_view::npos ||
        sv.find("D3D11") != std::string_view::npos) {
        return false;
    }
    return StartsWithLiteral(sv, "Total sounds loaded:") ||
           StartsWithLiteral(sv, "Skeleton: Loading ") ||
           StartsWithLiteral(sv, "Mesh: Loading ") ||
           StartsWithLiteral(sv, "Texture: ") ||
           StartsWithLiteral(sv, "Parsing script ") ||
           StartsWithLiteral(sv, "Parsing scripts for resource group ") ||
           StartsWithLiteral(sv, "Finished parsing scripts for resource group ") ||
           StartsWithLiteral(sv, "Creating resource group ") ||
           StartsWithLiteral(sv, "Added resource location ") ||
           StartsWithLiteral(sv, "Initialising resource group ") ||
           StartsWithLiteral(sv, "Uncompressed memory size is:");
}

OgreSharedPtr g_shared_per_frame_sp{};
bool g_shared_params_init_done = false;
bool g_shared_params_ready = false;

ExplicitProgramSlot g_slots[9] = {
    {},
    {"TL2/Phase3/DiffPassOpaquePS"},
    {"TL2/Phase3/DiffPassAlphaPS"},
    {"TL2/Phase3/SkinnedDiffOpaquePS"},
    {"TL2/Phase3/SkinnedDiffAlphaPS"},
    {"TL2/Phase3/LightPassPS"},
    {"TL2/Phase3/RimLit2DPS"},
    {"TL2/Phase3/RimLitCubePS"},
    {"TL2/Phase3/RimLit3CubePS"},
};

ActiveExplicitBinding g_active_binding{};
ActiveSoftParticleBinding g_active_soft_particle{};
std::atomic<int> g_last_bound_soft_particle_mode{0};

std::atomic<uint64_t> g_setpass_calls{0};
std::atomic<uint64_t> g_diffpass_opaque_binds{0};
std::atomic<uint64_t> g_diffpass_alpha_binds{0};
std::atomic<uint64_t> g_skinned_diff_binds{0};
std::atomic<uint64_t> g_lightpass_binds{0};
std::atomic<uint64_t> g_rimlit_2d_binds{0};
std::atomic<uint64_t> g_rimlit_cube_binds{0};
std::atomic<uint64_t> g_rimlit_3cube_binds{0};
std::atomic<uint64_t> g_vs_texcoord_injections{0};
std::atomic<uint64_t> g_vs_missing_vcol_fixes{0};
std::atomic<uint64_t> g_ff_explicit_syncs{0};
std::atomic<uint64_t> g_sampler_hook_calls{0};
std::atomic<uint64_t> g_sampler_af_upgrades{0};
std::atomic<uint64_t> g_p1_soft_shader_patches{0};
std::atomic<uint64_t> g_p1_soft_particle_binds{0};
std::atomic<bool> g_hooked{false};
std::atomic<bool> g_sampler_hooked{false};
std::atomic<bool> g_runtime_enhance_enabled{true};
std::atomic<bool> g_f11_enhance_enabled{true};
std::atomic<bool> g_p0_rimlit_enhance_enabled{true};
std::atomic<bool> g_phase3_ibl_wrap_enabled{true};
std::atomic<bool> g_phase3_curvature_enabled{true};
std::atomic<bool> g_frame_water_pass_hint{false};
std::atomic<int> g_p2_filter_preset{1};
std::atomic<int> g_phase3_strength_pct{100};
std::atomic<int> g_f11_point_light_strength_pct{100};
std::atomic<int> g_p0_rimlit_strength_pct{100};
std::atomic<int> g_p2_filter_strength_pct{100};
std::atomic<int> g_phase3_ibl_wrap_strength_pct{100};
std::atomic<int> g_phase3_curv_highlight_pct{100};
std::atomic<int> g_phase3_curv_crevice_pct{100};
std::atomic<uint64_t> g_p2_bloom_last_tick_ms{0};
std::atomic<uint64_t> g_p2_fxaa_last_tick_ms{0};
std::atomic<Phase3PassObserverFn> g_pass_observer{nullptr};

enum class SkipReason : uint8_t {
    Matched = 0,
    HasExplicitFp,
    ExcludedName,
    OtherExplicitVp,
    DisabledToggle,
    Unlit,
    NoDepthWrite,
    TranslucentNoReject,
    ZeroOrMultiTus,
    LightpassTus,
    StageNot2DOrBlank,
    StageTexGen,
    StageAnimated,
    StageTexTransform,
    StageManualBlend,
    Stage0OpMismatch,
    Stage1OpMismatch,
    StageAlphaOpMismatch,
    StageCoordUnsupported,
    UnmatchedName,
};

const char* ArchName(PassArchetype arch) {
    switch (arch) {
        case PassArchetype::DiffPassOpaque: return "DiffOpaque";
        case PassArchetype::DiffPassAlpha: return "DiffAlpha";
        case PassArchetype::SkinnedDiffOpaque: return "SkinnedOpaque";
        case PassArchetype::SkinnedDiffAlpha: return "SkinnedAlpha";
        case PassArchetype::LightPass: return "LightPass";
        case PassArchetype::RimLit2D: return "Rim2D";
        case PassArchetype::RimLitCube: return "RimCube";
        case PassArchetype::RimLit3Cube: return "Rim3Cube";
        default: return "None";
    }
}

const char* SkipReasonName(SkipReason r) {
    switch (r) {
        case SkipReason::Matched: return "ok";
        case SkipReason::HasExplicitFp: return "hasFP";
        case SkipReason::ExcludedName: return "excludedName";
        case SkipReason::OtherExplicitVp: return "otherVP";
        case SkipReason::DisabledToggle: return "disabled";
        case SkipReason::Unlit: return "unlit";
        case SkipReason::NoDepthWrite: return "noDepthWrite";
        case SkipReason::TranslucentNoReject: return "translucentNoAR";
        case SkipReason::ZeroOrMultiTus: return "numTus!=1..3";
        case SkipReason::LightpassTus: return "hasLightpassTus";
        case SkipReason::StageNot2DOrBlank: return "not2DOrBlank";
        case SkipReason::StageTexGen: return "texGen";
        case SkipReason::StageAnimated: return "animTex";
        case SkipReason::StageTexTransform: return "texXform";
        case SkipReason::StageManualBlend: return "manualBlend";
        case SkipReason::Stage0OpMismatch: return "stage0Op";
        case SkipReason::Stage1OpMismatch: return "stage1Op";
        case SkipReason::StageAlphaOpMismatch: return "alphaOp";
        case SkipReason::StageCoordUnsupported: return "coordSet";
        case SkipReason::UnmatchedName: return "unmatchedName";
        default: return "unknown";
    }
}

constexpr size_t kSkipReasonCount = static_cast<size_t>(SkipReason::UnmatchedName) + 1;
constexpr size_t kMaxPassDiagSlots = 512;
constexpr uint32_t kMaxPassDiagEntries = 384;
constexpr size_t kDiagProbeLimit = 16;

struct PassDiagSlot {
    std::atomic<uint64_t> key{0};
    std::atomic<uint64_t> hits{0};
    bool skipped = false;
    char summary[288]{};
};

std::atomic<uint64_t> g_skip_reason_hits[kSkipReasonCount]{};
PassDiagSlot g_diag_slots[kMaxPassDiagSlots]{};
std::atomic<uint32_t> g_diag_used{0};
SRWLOCK g_diag_lock = SRWLOCK_INIT;

void ResetPassDiagSlots() {
    for (auto& cnt : g_skip_reason_hits) {
        cnt.store(0, std::memory_order_relaxed);
    }
    ::AcquireSRWLockExclusive(&g_diag_lock);
    for (auto& slot : g_diag_slots) {
        slot.key.store(0, std::memory_order_relaxed);
        slot.hits.store(0, std::memory_order_relaxed);
        slot.skipped = false;
        slot.summary[0] = '\0';
    }
    g_diag_used.store(0, std::memory_order_relaxed);
    ::ReleaseSRWLockExclusive(&g_diag_lock);
}

uint64_t ComputeQuickPassKey(const void* pass, PassArchetype arch, SkipReason reason, uint16_t num_tus) {
    uint64_t h = 14695981039346656037ULL ^ reinterpret_cast<uintptr_t>(pass);
    h = (h * 1099511628211ULL) ^ static_cast<uint64_t>(arch);
    h = (h * 1099511628211ULL) ^ (static_cast<uint64_t>(reason) << 8) ^ static_cast<uint64_t>(num_tus);
    return h ? h : 1;
}

void FormatPassDiagSummary(
    const void* pass,
    PassArchetype arch,
    SkipReason reason,
    char* out,
    size_t out_cap) {
    const std::string empty;
    const std::string& p_name = (pass && g_api.pass_get_name) ? g_api.pass_get_name(pass) : empty;
    const bool has_vp = (pass && g_api.pass_has_vp) ? g_api.pass_has_vp(pass) : false;
    const bool has_fp = (pass && g_api.pass_has_fp) ? g_api.pass_has_fp(pass) : false;
    const std::string& vp_name = (has_vp && g_api.pass_get_vp_name) ? g_api.pass_get_vp_name(pass) : empty;
    const std::string& fp_name = (has_fp && g_api.pass_get_fp_name) ? g_api.pass_get_fp_name(pass) : empty;
    const int lit = (pass && g_api.pass_get_lighting_enabled) ? (g_api.pass_get_lighting_enabled(pass) ? 1 : 0) : -1;
    const int dw = (pass && g_api.pass_get_depth_write_enabled) ? (g_api.pass_get_depth_write_enabled(pass) ? 1 : 0) : -1;
    const int tr = (pass && g_api.pass_is_transparent) ? (g_api.pass_is_transparent(pass) ? 1 : 0) : -1;
    const int ar = (pass && g_api.pass_get_alpha_reject_func) ? g_api.pass_get_alpha_reject_func(pass) : -1;
    const uint16_t num_tus = (pass && g_api.pass_get_num_tus) ? g_api.pass_get_num_tus(pass) : 0;

    int pos = std::snprintf(
        out,
        out_cap,
        "arch=%s skip=%s pass=\"%s\" vp=%d:\"%s\" fp=%d:\"%s\" lit=%d dw=%d tr=%d ar=%d tus=%u",
        ArchName(arch),
        SkipReasonName(reason),
        p_name.c_str(),
        has_vp ? 1 : 0,
        vp_name.c_str(),
        has_fp ? 1 : 0,
        fp_name.c_str(),
        lit,
        dw,
        tr,
        ar,
        static_cast<unsigned>(num_tus));

    const uint16_t show_tus = (num_tus < 3) ? num_tus : 3;
    for (uint16_t i = 0; i < show_tus && pos > 0 && static_cast<size_t>(pos) + 16 < out_cap; ++i) {
        const void* tus = g_api.pass_get_tus ? g_api.pass_get_tus(pass, i) : nullptr;
        if (!tus) {
            continue;
        }
        const std::string& t_name = g_api.tus_get_name ? g_api.tus_get_name(tus) : empty;
        const std::string& tex_name = g_api.tus_get_texture_name ? g_api.tus_get_texture_name(tus) : empty;
        const int col_op = g_api.tus_get_colour_blend ? static_cast<int>(g_api.tus_get_colour_blend(tus).operation) : -1;
        const int src1 = g_api.tus_get_colour_blend ? static_cast<int>(g_api.tus_get_colour_blend(tus).source1) : -1;
        const int src2 = g_api.tus_get_colour_blend ? static_cast<int>(g_api.tus_get_colour_blend(tus).source2) : -1;
        pos += std::snprintf(
            out + pos,
            out_cap - static_cast<size_t>(pos),
            " t%u=\"%s\"(%s,op=%d,s=%d/%d)",
            static_cast<unsigned>(i),
            t_name.c_str(),
            tex_name.c_str(),
            col_op,
            src1,
            src2);
    }
}

void RecordPassDiag(const void* pass, PassArchetype arch, SkipReason reason) {
    const size_t reason_idx = static_cast<size_t>(reason);
    if (reason_idx < kSkipReasonCount) {
        g_skip_reason_hits[reason_idx].fetch_add(1, std::memory_order_relaxed);
    }

    const uint16_t num_tus = (pass && g_api.pass_get_num_tus) ? g_api.pass_get_num_tus(pass) : 0;
    const uint64_t key = ComputeQuickPassKey(pass, arch, reason, num_tus);
    const size_t mask = kMaxPassDiagSlots - 1;
    size_t idx = static_cast<size_t>(key) & mask;

    for (size_t probe = 0; probe < kDiagProbeLimit; ++probe) {
        const size_t slot_idx = (idx + probe) & mask;
        const uint64_t existing = g_diag_slots[slot_idx].key.load(std::memory_order_acquire);
        if (existing == key) {
            g_diag_slots[slot_idx].hits.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (existing == 0) {
            break;
        }
    }

    if (g_diag_used.load(std::memory_order_relaxed) >= kMaxPassDiagEntries) {
        return;
    }

    ::AcquireSRWLockExclusive(&g_diag_lock);
    for (size_t probe = 0; probe < kDiagProbeLimit; ++probe) {
        const size_t slot_idx = (idx + probe) & mask;
        const uint64_t existing = g_diag_slots[slot_idx].key.load(std::memory_order_relaxed);
        if (existing == key) {
            g_diag_slots[slot_idx].hits.fetch_add(1, std::memory_order_relaxed);
            ::ReleaseSRWLockExclusive(&g_diag_lock);
            return;
        }
        if (existing == 0) {
            if (g_diag_used.load(std::memory_order_relaxed) < kMaxPassDiagEntries) {
                FormatPassDiagSummary(pass, arch, reason, g_diag_slots[slot_idx].summary, sizeof(g_diag_slots[slot_idx].summary));
                g_diag_slots[slot_idx].skipped = (arch == PassArchetype::None);
                g_diag_slots[slot_idx].hits.store(1, std::memory_order_relaxed);
                g_diag_slots[slot_idx].key.store(key, std::memory_order_release);
                g_diag_used.fetch_add(1, std::memory_order_relaxed);
            }
            ::ReleaseSRWLockExclusive(&g_diag_lock);
            return;
        }
    }
    ::ReleaseSRWLockExclusive(&g_diag_lock);
}

void ReleaseOgreSharedPtr(OgreSharedPtr& sp) {
    if (sp.use_count && ::InterlockedDecrement(sp.use_count) == 0) {
        auto** vtbl = static_cast<void(**)(void*)>(sp.vftable);
        if (vtbl && vtbl[1]) {
            vtbl[1](&sp);
        }
    }
    sp = {};
}

bool EnvFlagIsOne(const char* name) {
    char buf[8] = {};
    const DWORD len = ::GetEnvironmentVariableA(name, buf, static_cast<DWORD>(sizeof(buf)));
    return len > 0 && buf[0] == '1';
}

int ResolveInitialP2Preset() {
    char buf[16] = {};
    const DWORD len = ::GetEnvironmentVariableA("TL2_P2_FILTER_MODE", buf, static_cast<DWORD>(sizeof(buf)));
    if (len == 0) {
        return 1;
    }
    if (buf[0] == '0' || _stricmp(buf, "off") == 0) {
        return 0;
    }
    if (buf[0] == '2' || _stricmp(buf, "drk") == 0 || _stricmp(buf, "dark") == 0) {
        return 2;
    }
    return 1;
}

void MaybeApplyP2FilterUniformsToPass(const void* pass) {
    if (!pass || !g_api.pass_has_fp || !g_api.pass_get_fp_name || !g_api.pass_get_fp_params) {
        return;
    }
    if (!g_api.pass_has_fp(pass)) {
        return;
    }
    const std::string& fp_name = g_api.pass_get_fp_name(pass);
    const bool is_bright_bloom = (fp_name.find("BrightBloom2_ps") != std::string::npos);
    const bool is_bloom_blend = (!is_bright_bloom && fp_name.find("Bloom2_ps") != std::string::npos);
    const bool is_fxaa = (fp_name.rfind("TL2/FxaaPS", 0) == 0);
    if (!is_bright_bloom && !is_bloom_blend && !is_fxaa) {
        return;
    }

    const uint64_t now_ms = ::GetTickCount64();
    if (is_bright_bloom || is_bloom_blend) {
        g_p2_bloom_last_tick_ms.store(now_ms, std::memory_order_relaxed);
    } else {
        g_p2_fxaa_last_tick_ms.store(now_ms, std::memory_order_relaxed);
    }

    const uint64_t bloom_ms = g_p2_bloom_last_tick_ms.load(std::memory_order_relaxed);
    const bool bloom_recent = (bloom_ms != 0 && (now_ms - bloom_ms) < 250ULL);
    const float apply_tonemap = (is_bright_bloom || is_bloom_blend || !bloom_recent) ? 1.0f : 0.0f;
    const float vig_scale =
        (is_fxaa && IsP2AerialVignetteEnabled())
            ? (static_cast<float>(GetP2AerialVignetteStrengthPct()) * 0.01f)
            : 0.0f;
    const float filter_scale =
        static_cast<float>((std::clamp)(g_p2_filter_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f;
    const float params[4] = {
        static_cast<float>(g_p2_filter_preset.load(std::memory_order_relaxed)),
        apply_tonemap,
        vig_scale,
        filter_scale,
    };

    OgreSharedPtr fp_params_sp{};
    try {
        g_api.pass_get_fp_params(pass, &fp_params_sp);
        if (fp_params_sp.rep) {
            static const std::string kP2FilterKey = "p2FilterParams";
            WriteCachedFloatParamByMsvcStr(
                reinterpret_cast<uintptr_t>(fp_params_sp.rep), &kP2FilterKey, params, sizeof(params));
        }
    } catch (...) {
    }
    ReleaseOgreSharedPtr(fp_params_sp);
}

bool ContainsAsciiInsensitive(std::string_view haystack, std::string_view needle) {
    if (needle.empty() || haystack.size() < needle.size()) {
        return false;
    }
    auto it = std::search(
        haystack.begin(),
        haystack.end(),
        needle.begin(),
        needle.end(),
        [](char a, char b) {
            return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
        });
    return it != haystack.end();
}

bool EqualsAsciiInsensitive(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool HasWaterSurfaceKeyword(std::string_view tex_name) {
    if (tex_name.empty()) {
        return false;
    }

    // 0. Path-level directory blacklist (particles, effects, UI, skills, projectiles)
    if (ContainsAsciiInsensitive(tex_name, "particles/") ||
        ContainsAsciiInsensitive(tex_name, "particles\\") ||
        ContainsAsciiInsensitive(tex_name, "effects/") ||
        ContainsAsciiInsensitive(tex_name, "effects\\") ||
        ContainsAsciiInsensitive(tex_name, "/fx/") ||
        ContainsAsciiInsensitive(tex_name, "\\fx\\") ||
        ContainsAsciiInsensitive(tex_name, "/ui/") ||
        ContainsAsciiInsensitive(tex_name, "\\ui\\") ||
        ContainsAsciiInsensitive(tex_name, "/gui/") ||
        ContainsAsciiInsensitive(tex_name, "\\gui\\") ||
        ContainsAsciiInsensitive(tex_name, "skills/") ||
        ContainsAsciiInsensitive(tex_name, "skills\\") ||
        ContainsAsciiInsensitive(tex_name, "projectiles/") ||
        ContainsAsciiInsensitive(tex_name, "projectiles\\")) {
        return false;
    }

    const size_t last_slash = tex_name.find_last_of("/\\");
    const std::string_view fname = (last_slash != std::string_view::npos) ? tex_name.substr(last_slash + 1) : tex_name;

    // 1. Explicit Non-Water Negative Keywords (props, dry ground, monsters, waterfalls, particles)
    if (ContainsAsciiInsensitive(fname, "lava") ||
        ContainsAsciiInsensitive(fname, "magma") ||
        ContainsAsciiInsensitive(fname, "fire") ||
        ContainsAsciiInsensitive(fname, "smoke") ||
        ContainsAsciiInsensitive(fname, "blood") ||
        ContainsAsciiInsensitive(fname, "icon") ||
        ContainsAsciiInsensitive(fname, "ui") ||
        ContainsAsciiInsensitive(fname, "particle") ||
        ContainsAsciiInsensitive(fname, "glow") ||
        ContainsAsciiInsensitive(fname, "lightpool") ||
        ContainsAsciiInsensitive(fname, "splash") ||
        ContainsAsciiInsensitive(fname, "foam") ||
        ContainsAsciiInsensitive(fname, "mist") ||
        ContainsAsciiInsensitive(fname, "spray") ||
        ContainsAsciiInsensitive(fname, "rain") ||
        ContainsAsciiInsensitive(fname, "fx") ||
        ContainsAsciiInsensitive(fname, "waterfall") ||
        ContainsAsciiInsensitive(fname, "cascade") ||
        ContainsAsciiInsensitive(fname, "caustic") ||
        ContainsAsciiInsensitive(fname, "bed") ||        // riverbed, lakebed (dry ground)
        ContainsAsciiInsensitive(fname, "ship") ||       // lake_shipwreck, lake_ship_ribs
        ContainsAsciiInsensitive(fname, "wreck") ||
        ContainsAsciiInsensitive(fname, "boat") ||
        ContainsAsciiInsensitive(fname, "dinghy") ||
        ContainsAsciiInsensitive(fname, "tent") ||
        ContainsAsciiInsensitive(fname, "rib") ||
        ContainsAsciiInsensitive(fname, "rock") ||
        ContainsAsciiInsensitive(fname, "stone") ||
        ContainsAsciiInsensitive(fname, "cliff") ||
        ContainsAsciiInsensitive(fname, "wall") ||
        ContainsAsciiInsensitive(fname, "dock") ||
        ContainsAsciiInsensitive(fname, "plant") ||
        ContainsAsciiInsensitive(fname, "scum") ||
        ContainsAsciiInsensitive(fname, "bump") ||
        ContainsAsciiInsensitive(fname, "guardian") ||   // water_guardian monster
        ContainsAsciiInsensitive(fname, "mon") ||
        ContainsAsciiInsensitive(fname, "troll") ||      // swamp trolls
        ContainsAsciiInsensitive(fname, "skel") ||       // swamp skeletons
        ContainsAsciiInsensitive(fname, "zombie") ||     // swamp zombies
        ContainsAsciiInsensitive(fname, "tree") ||
        ContainsAsciiInsensitive(fname, "statue") ||
        ContainsAsciiInsensitive(fname, "crystal") ||    // oasis crystals
        ContainsAsciiInsensitive(fname, "shrine") ||
        ContainsAsciiInsensitive(fname, "pedestal") ||
        ContainsAsciiInsensitive(fname, "entrance") ||
        ContainsAsciiInsensitive(fname, "wake") ||       // waterwake particle/ray
        ContainsAsciiInsensitive(fname, "ray") ||
        ContainsAsciiInsensitive(fname, "trail") ||
        ContainsAsciiInsensitive(fname, "shot") ||
        ContainsAsciiInsensitive(fname, "debri")) {
        return false;
    }

    // 2. Real Water Surface Keywords
    return ContainsAsciiInsensitive(fname, "water") ||
           ContainsAsciiInsensitive(fname, "river") ||
           ContainsAsciiInsensitive(fname, "pond") ||
           ContainsAsciiInsensitive(fname, "lake") ||
           ContainsAsciiInsensitive(fname, "pool") ||
           ContainsAsciiInsensitive(fname, "puddle") ||
           ContainsAsciiInsensitive(fname, "stream") ||
           ContainsAsciiInsensitive(fname, "fountain") ||
           ContainsAsciiInsensitive(fname, "marsh") ||
           ContainsAsciiInsensitive(fname, "swamp") ||
           ContainsAsciiInsensitive(fname, "canal") ||
           ContainsAsciiInsensitive(fname, "basin") ||
           ContainsAsciiInsensitive(fname, "brook") ||
           ContainsAsciiInsensitive(fname, "creek") ||
           ContainsAsciiInsensitive(fname, "moat") ||
           ContainsAsciiInsensitive(fname, "oasis");
}

bool IsWaterSurfacePass(const void* pass) {
    if (!pass || !IsP2SsrEnabled()) {
        return false;
    }
    if (!g_api.pass_get_num_tus || !g_api.pass_get_tus || !g_api.tus_get_texture_name) {
        return false;
    }
    const uint16_t num_tus = g_api.pass_get_num_tus(pass);
    const uint16_t max_check = (num_tus < 4) ? num_tus : 4;
    for (uint16_t i = 0; i < max_check; ++i) {
        const void* tus = g_api.pass_get_tus(pass, i);
        if (!tus) {
            continue;
        }
        const std::string& tex_name = g_api.tus_get_texture_name(tus);
        if (HasWaterSurfaceKeyword(tex_name)) {
            return true;
        }
    }
    return false;
}

enum class RainParticleType {
    None,
    Ripple,
    Drop
};

RainParticleType ClassifyRainParticleTexture(std::string_view tex_name) {
    if (tex_name.empty()) {
        return RainParticleType::None;
    }
    // Must be in particles/ or effects/ directory (Expert Advice 20)
    if (!ContainsAsciiInsensitive(tex_name, "particles") &&
        !ContainsAsciiInsensitive(tex_name, "effects")) {
        return RainParticleType::None;
    }

    const size_t last_slash = tex_name.find_last_of("/\\");
    const std::string_view fname = (last_slash != std::string_view::npos) ? tex_name.substr(last_slash + 1) : tex_name;

    // 1. Weather ripple on ground: definitive weather rain indicator (puddle_single_additive / puddle_single_multiply)
    if (EqualsAsciiInsensitive(fname, "puddle_single_additive.dds") ||
        EqualsAsciiInsensitive(fname, "puddle_single_multiply.dds") ||
        EqualsAsciiInsensitive(fname, "puddle_single_additive") ||
        EqualsAsciiInsensitive(fname, "puddle_single_multiply")) {
        return RainParticleType::Ripple;
    }

    // 2. Weather rain drop falling particles: drips.dds or drops.dds
    if (EqualsAsciiInsensitive(fname, "drips.dds") ||
        EqualsAsciiInsensitive(fname, "drops.dds") ||
        EqualsAsciiInsensitive(fname, "drips") ||
        EqualsAsciiInsensitive(fname, "drops")) {
        return RainParticleType::Drop;
    }

    // 3. Fallback for rain particle textures with "rain" in filename
    if (ContainsAsciiInsensitive(fname, "rain")) {
        if (ContainsAsciiInsensitive(fname, "drain") ||
            ContainsAsciiInsensitive(fname, "brain") ||
            ContainsAsciiInsensitive(fname, "terrain") ||
            ContainsAsciiInsensitive(fname, "grain") ||
            ContainsAsciiInsensitive(fname, "train") ||
            ContainsAsciiInsensitive(fname, "rainbow") ||
            ContainsAsciiInsensitive(fname, "poison") ||
            ContainsAsciiInsensitive(fname, "blood") ||
            ContainsAsciiInsensitive(fname, "acid") ||
            ContainsAsciiInsensitive(fname, "fire")) {
            return RainParticleType::None;
        }
        return RainParticleType::Drop;
    }

    return RainParticleType::None;
}

std::atomic<uint64_t> g_last_rain_confirmed_ms{0};
std::atomic<bool> g_level_rain_latched{false};
std::atomic<uint32_t> g_frame_rain_hits{0};
std::atomic<uint64_t> g_recent_drop_window_ms{0};
std::atomic<uint32_t> g_recent_drop_count{0};
std::atomic<uint64_t> g_last_desert_tex_tick_ms{0};
std::atomic<uint64_t> g_main_present_seq{1};
std::atomic<uint64_t> g_last_main_menu_present_seq{0};
std::atomic<bool> g_ogre_log_hooked{false};
std::atomic<int> g_active_layout_kind{static_cast<int>(ActiveLayoutKind::Unknown)};
std::atomic<uintptr_t> g_warmup_level_ptr{0};
std::atomic<uint32_t> g_warmup_presents{0};
std::atomic<float> g_effective_rain_strength{0.0f};

struct OgreLogStringRaw {
    union {
        char buf[16];
        const char* ptr;
    } u;
    size_t size;
    size_t res;

    std::string_view View() const {
        if (size == 0 || size > 4096U || res < size) {
            return {};
        }
        const char* p = (res > 0xFULL) ? u.ptr : u.buf;
        return p ? std::string_view(p, size) : std::string_view{};
    }
};
static_assert(sizeof(OgreLogStringRaw) == 32, "MSVC x64 std::string must be 32 bytes");

void __fastcall HookOgreLogMessage(void* self, const void* msvc_str_msg, int lml, uint8_t mask_debug) {
    const uint64_t t0 = ProfilerNowTicks();
    bool suppress = false;
    if (msvc_str_msg) {
        const auto* raw = reinterpret_cast<const OgreLogStringRaw*>(msvc_str_msg);
        const std::string_view sv = raw->View();
        if (!sv.empty()) {
            const ActiveLayoutKind kind = ClassifyOgreLayoutLogMessage(sv);
            if (kind != ActiveLayoutKind::Unknown) {
                g_active_layout_kind.store(static_cast<int>(kind), std::memory_order_relaxed);
            } else if (!IsFullOgreLogEnabled() && ShouldSuppressVerboseOgreLog(sv, lml)) {
                suppress = true;
            }
        }
    }
    if (suppress) {
        g_ogre_log_suppressed.fetch_add(1, std::memory_order_relaxed);
        ProfilerAddOgreLogTicks(ProfilerNowTicks() - t0);
        return;
    }
    if (g_orig_ogre_log) {
        g_orig_ogre_log(self, msvc_str_msg, lml, mask_debug);
    }
    ProfilerAddOgreLogTicks(ProfilerNowTicks() - t0);
}

void RecordRainParticleType(RainParticleType type) {
    if (type == RainParticleType::None) {
        return;
    }

    g_frame_rain_hits.fetch_add(1, std::memory_order_relaxed);
    const uint64_t now = ::GetTickCount64();
    if (type == RainParticleType::Ripple) {
        // puddle_single_additive / puddle_single_multiply: definitive ground weather ripple
        g_last_rain_confirmed_ms.store(now, std::memory_order_relaxed);
        g_level_rain_latched.store(true, std::memory_order_relaxed);
        return;
    }

    if (type == RainParticleType::Drop) {
        // drips / drops: require >= 3 hits within a 1-second rolling window to prevent cave single-drip false positives
        const uint64_t win = g_recent_drop_window_ms.load(std::memory_order_relaxed);
        if (now < win || (now - win) > 1000ULL) {
            g_recent_drop_window_ms.store(now, std::memory_order_relaxed);
            g_recent_drop_count.store(1, std::memory_order_relaxed);
        } else {
            const uint32_t cnt = g_recent_drop_count.fetch_add(1, std::memory_order_relaxed) + 1;
            if (cnt >= 3) {
                g_last_rain_confirmed_ms.store(now, std::memory_order_relaxed);
                g_level_rain_latched.store(true, std::memory_order_relaxed);
            }
        }
    }
}

void RecordRainParticleObservation(std::string_view tex_name) {
    RecordRainParticleType(ClassifyRainParticleTexture(tex_name));
}

bool IsDesertEnvironmentTexture(std::string_view tex_name) {
    if (tex_name.empty()) {
        return false;
    }
    return ContainsAsciiInsensitive(tex_name, "z2desert") ||
           ContainsAsciiInsensitive(tex_name, "ossean") ||
           ContainsAsciiInsensitive(tex_name, "lakebed");
}

bool IsMainMenuEnvironmentTexture(std::string_view tex_name) {
    if (tex_name.empty()) {
        return false;
    }
    return ContainsAsciiInsensitive(tex_name, "mainmenu");
}

int MapOgreBlendOpToShader(int ogre_lbx_op) {
    // Ogre LayerBlendOperationEx: 2=MODULATE, 3=MODULATE_X2, 4=MODULATE_X4, 5=ADD, 9..11=BLEND_*_ALPHA
    switch (ogre_lbx_op) {
        case kLbxModulate:
            return 1;
        case kLbxAdd:
            return 2;
        case 9:
        case kLbxBlendTextureAlpha:
        case 11:
            return 3;
        case kLbxModulateX2:
            return 4;
        case kLbxModulateX4:
            return 5;
        default:
            return 0;
    }
}

void EnsureSharedPerFrameLighting() {
    if (g_shared_params_init_done) {
        return;
    }
    if (!g_api.gpu_mgr_singleton || !g_api.create_shared_params || !g_api.get_shared_params || !g_api.add_shared_const_def) {
        g_shared_params_init_done = true;
        return;
    }
    const uintptr_t mgr = g_api.gpu_mgr_singleton();
    if (!mgr) {
        return;
    }

    g_shared_params_init_done = true;
    const std::string set_name = "TL2PerFrameLighting";
    bool newly_created = false;
    try {
        g_api.create_shared_params(mgr, &g_shared_per_frame_sp, set_name);
        newly_created = (g_shared_per_frame_sp.rep != nullptr);
    } catch (const std::exception&) {
        g_shared_per_frame_sp = {};
    } catch (...) {
        g_shared_per_frame_sp = {};
    }

    if (!g_shared_per_frame_sp.rep) {
        try {
            g_api.get_shared_params(mgr, &g_shared_per_frame_sp, set_name);
        } catch (const std::exception& ex) {
            g_shared_per_frame_sp = {};
            if (g_log) {
                g_log("[RouteB][Phase3] getSharedParameters fallback failed: %s", ex.what());
            }
        } catch (...) {
            g_shared_per_frame_sp = {};
        }
    }

    if (g_shared_per_frame_sp.rep) {
        const uintptr_t sp_ptr = reinterpret_cast<uintptr_t>(g_shared_per_frame_sp.rep);
        const std::string kSunDir = "tl2SunViewDir";
        const std::string kSunCol = "tl2SunColor";
        const std::string kAmbCol = "tl2AmbientColor";
        const std::string kEnvParams = "tl2Phase3Env";
        if (newly_created) {
            // GCT_FLOAT4 = 4
            for (const std::string* param_name : {&kSunDir, &kSunCol, &kAmbCol, &kEnvParams}) {
                try {
                    g_api.add_shared_const_def(sp_ptr, *param_name, 4, 1);
                } catch (const std::exception&) {
                } catch (...) {
                }
            }
        }
        g_shared_params_ready = true;
        if (g_log) {
            g_log("[RouteB][Phase3] Registered Ogre GpuSharedParameters 'TL2PerFrameLighting' (created=%d)",
                  newly_created ? 1 : 0);
        }
    }
}

bool EnsureSlotReady(PassArchetype arch) {
    const size_t idx = static_cast<size_t>(arch);
    if (idx == 0 || idx >= std::size(g_slots)) {
        return false;
    }
    ExplicitProgramSlot& slot = g_slots[idx];
    if (slot.ready) {
        return true;
    }
    if (slot.attempted || !slot.program_name || !g_api.gpu_mgr_singleton || !g_api.gpu_mgr_get_by_name) {
        return false;
    }
    const uintptr_t mgr = g_api.gpu_mgr_singleton();
    if (!mgr) {
        return false;
    }

    slot.attempted = true;
    try {
        const std::string prog_name(slot.program_name);
        g_api.gpu_mgr_get_by_name(mgr, &slot.resource_sp, prog_name, true);
        if (!slot.resource_sp.rep) {
            if (g_log) {
                g_log("[RouteB][Phase3] Program '%s' not found in GpuProgramManager", slot.program_name);
            }
            return false;
        }

        auto* prog_vtbl = *reinterpret_cast<uintptr_t**>(slot.resource_sp.rep);
        using LoadFn = void(__fastcall*)(void*, bool);
        using GetDelegateFn = uintptr_t(__fastcall*)(void*);
        using CreateParamsFn = void(__fastcall*)(void*, OgreSharedPtr*);

        reinterpret_cast<LoadFn>(prog_vtbl[kGpuProgVtblLoad])(slot.resource_sp.rep, false);
        slot.delegate = reinterpret_cast<GetDelegateFn>(prog_vtbl[kGpuProgVtblBindingDelegate])(slot.resource_sp.rep);
        reinterpret_cast<CreateParamsFn>(prog_vtbl[kGpuProgVtblCreateParameters])(slot.resource_sp.rep, &slot.params_sp);

        slot.ready = (slot.delegate != 0 && slot.params_sp.rep != nullptr);
        if (slot.ready) {
            const uintptr_t p = reinterpret_cast<uintptr_t>(slot.params_sp.rep);
            slot.offsets.p3_flags = ResolveFloatParamByteOffset(p, "p3Flags");
            slot.offsets.p3_flags2 = ResolveFloatParamByteOffset(p, "p3Flags2");
            slot.offsets.p3_enhance = ResolveFloatParamByteOffset(p, "p3EnhanceFlags");
            slot.offsets.p3_ibl_sky = ResolveFloatParamByteOffset(p, "p3IblSky");
            slot.offsets.p3_curvature = ResolveFloatParamByteOffset(p, "p3CurvatureParams");
            slot.offsets.fog_color = ResolveFloatParamByteOffset(p, "FogColor");
            slot.offsets.fog_start = ResolveFloatParamByteOffset(p, "FogStart");
            slot.offsets.fog_end = ResolveFloatParamByteOffset(p, "FogEnd");
            slot.offsets.fog_density = ResolveFloatParamByteOffset(p, "FogDensity");
            slot.offsets.alpha_reject = ResolveFloatParamByteOffset(p, "AlphaRejectValue");
            slot.offsets.resolved = true;
        }
        if (g_log) {
            g_log("[RouteB][Phase3] Loaded explicit SM4.0 shader '%s' (ready=%d)", slot.program_name, slot.ready ? 1 : 0);
        }
    } catch (const std::exception& ex) {
        slot.ready = false;
        if (g_log) {
            g_log("[RouteB][Phase3] Exception loading '%s': %s", slot.program_name, ex.what());
        }
    } catch (...) {
        slot.ready = false;
    }
    return slot.ready;
}

bool IsIdentityMatrix4(const OgreMatrix4Raw& mat) {
    static constexpr float kIdentity[4][4] = {
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 1.0f},
    };
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            if (std::fabs(mat.m[r][c] - kIdentity[r][c]) > 1e-4f) {
                return false;
            }
        }
    }
    return true;
}

bool UsesManualBlend(const OgreLayerBlendModeExRaw& blend) {
    return blend.operation == kLayerBlendOpManual ||
           blend.source1 == kLayerBlendSrcManual ||
           blend.source2 == kLayerBlendSrcManual;
}

bool IsCommutativeCurrentAndTexture(const OgreLayerBlendModeExRaw& col) {
    return (col.source1 == kLbsCurrent && col.source2 == kLbsTexture) ||
           (col.source1 == kLbsTexture && col.source2 == kLbsCurrent);
}

bool MapDiffOverlayStageOp(const OgreLayerBlendModeExRaw& col, int* out_shader_op) {
    if (col.operation == kLbxBlendTextureAlpha) {
        if (col.source1 == kLbsTexture && col.source2 == kLbsCurrent) {
            *out_shader_op = 3;
            return true;
        }
        *out_shader_op = 0;
        return false;
    }
    if (col.operation == kLbxModulate ||
        col.operation == kLbxModulateX2 ||
        col.operation == kLbxModulateX4 ||
        col.operation == kLbxAdd) {
        if (IsCommutativeCurrentAndTexture(col)) {
            *out_shader_op = MapOgreBlendOpToShader(static_cast<int>(col.operation));
            return (*out_shader_op != 0);
        }
    }
    *out_shader_op = 0;
    return false;
}

bool PreservesPreviousAlpha(const OgreLayerBlendModeExRaw& alpha) {
    return (alpha.operation == kLbxSource1 && alpha.source1 == kLbsCurrent) ||
           (alpha.operation == kLbxSource2 && alpha.source2 == kLbsCurrent);
}

bool IsStage0AlphaValid(const OgreLayerBlendModeExRaw& alpha, bool transparent, bool has_alpha_reject) {
    if (!transparent && !has_alpha_reject) {
        return true;
    }
    if (alpha.operation == kLbxModulate) {
        const bool tex_cur = (alpha.source1 == kLbsTexture && (alpha.source2 == kLbsCurrent || alpha.source2 == kLbsDiffuse)) ||
                             (alpha.source2 == kLbsTexture && (alpha.source1 == kLbsCurrent || alpha.source1 == kLbsDiffuse));
        if (tex_cur) {
            return true;
        }
    }
    return (alpha.operation == kLbxSource1 && alpha.source1 == kLbsTexture) ||
           (alpha.operation == kLbxSource2 && alpha.source2 == kLbsTexture);
}

bool CanUseSafeDiffPass(
    const void* pass,
    uint16_t num_tus,
    bool has_alpha_reject,
    bool has_lightpass_tus,
    float out_flags[4],
    float out_flags2[4],
    SkipReason* out_reason) {
    if (!g_toggles.diff_pass) {
        *out_reason = SkipReason::DisabledToggle;
        return false;
    }
    if (!g_api.pass_get_lighting_enabled || !g_api.pass_get_lighting_enabled(pass)) {
        *out_reason = SkipReason::Unlit;
        return false;
    }
    const bool dw_enabled = g_api.pass_get_depth_write_enabled ? g_api.pass_get_depth_write_enabled(pass) : false;
    if (!dw_enabled && !has_alpha_reject && !has_lightpass_tus) {
        *out_reason = SkipReason::NoDepthWrite;
        return false;
    }
    const bool transparent = g_api.pass_is_transparent ? g_api.pass_is_transparent(pass) : false;
    if (transparent && !has_alpha_reject && !has_lightpass_tus) {
        *out_reason = SkipReason::TranslucentNoReject;
        return false;
    }
    if (num_tus == 0 || num_tus > 3) {
        *out_reason = SkipReason::ZeroOrMultiTus;
        return false;
    }

    out_flags[0] = 0.0f;
    out_flags[3] = 0.0f;
    out_flags2[0] = 0.0f;
    out_flags2[1] = 0.0f;

    for (uint16_t i = 0; i < num_tus; ++i) {
        const void* tus = g_api.pass_get_tus ? g_api.pass_get_tus(pass, i) : nullptr;
        if (!tus) {
            *out_reason = SkipReason::StageNot2DOrBlank;
            return false;
        }
        const bool is_lightpass = (g_api.tus_get_name && g_api.tus_get_name(tus) == "LIGHTPASS");
        const int tex_type = g_api.tus_get_tex_type ? g_api.tus_get_tex_type(tus) : kTexType2D;
        const bool is_blank = g_api.tus_is_blank ? g_api.tus_is_blank(tus) : false;
        if (tex_type != kTexType2D || is_blank) {
            *out_reason = SkipReason::StageNot2DOrBlank;
            return false;
        }
        if (g_api.tus_get_num_frames && g_api.tus_get_num_frames(tus) > 1) {
            *out_reason = SkipReason::StageAnimated;
            return false;
        }

        const bool has_texgen = g_api.tus_has_view_rel_texgen ? g_api.tus_has_view_rel_texgen(tus) : false;
        if ((i == 0 || !is_lightpass) && has_texgen) {
            *out_reason = SkipReason::StageTexGen;
            return false;
        }
        if ((i == 0 || !is_lightpass) && g_api.tus_get_tex_transform && !IsIdentityMatrix4(g_api.tus_get_tex_transform(tus))) {
            *out_reason = SkipReason::StageTexTransform;
            return false;
        }

        const OgreLayerBlendModeExRaw& col = g_api.tus_get_colour_blend(tus);
        if (UsesManualBlend(col)) {
            *out_reason = SkipReason::StageManualBlend;
            return false;
        }
        const OgreLayerBlendModeExRaw* alpha = g_api.tus_get_alpha_blend ? &g_api.tus_get_alpha_blend(tus) : nullptr;
        if (alpha && UsesManualBlend(*alpha)) {
            *out_reason = SkipReason::StageManualBlend;
            return false;
        }

        const uint32_t coord_set = g_api.tus_get_coord_set ? g_api.tus_get_coord_set(tus) : 0;
        if (i == 0) {
            if (coord_set != 0) {
                *out_reason = SkipReason::StageCoordUnsupported;
                return false;
            }
            if (col.operation != kLbxModulate ||
                !((col.source1 == kLbsTexture && (col.source2 == kLbsCurrent || col.source2 == kLbsDiffuse)) ||
                  (col.source2 == kLbsTexture && (col.source1 == kLbsCurrent || col.source1 == kLbsDiffuse)))) {
                *out_reason = SkipReason::Stage0OpMismatch;
                return false;
            }
            if (alpha && !IsStage0AlphaValid(*alpha, transparent, has_alpha_reject)) {
                *out_reason = SkipReason::StageAlphaOpMismatch;
                return false;
            }
        } else {
            if (coord_set > 2) {
                *out_reason = SkipReason::StageCoordUnsupported;
                return false;
            }
            int shader_op = 0;
            if (!MapDiffOverlayStageOp(col, &shader_op)) {
                *out_reason = SkipReason::Stage1OpMismatch;
                return false;
            }
            if (alpha && !is_lightpass && (transparent || has_alpha_reject) && !PreservesPreviousAlpha(*alpha)) {
                *out_reason = SkipReason::StageAlphaOpMismatch;
                return false;
            }
            const float proj_flag = (is_lightpass && has_texgen) ? 1.0f : 0.0f;
            if (i == 1) {
                out_flags[0] = static_cast<float>(shader_op);
                out_flags[3] = proj_flag;
            } else {
                out_flags2[0] = static_cast<float>(shader_op);
                out_flags2[1] = proj_flag;
            }
        }
    }

    *out_reason = SkipReason::Matched;
    return true;
}

PassArchetype ClassifyPass(
    const void* pass,
    float out_flags[4],
    float out_flags2[4],
    bool* out_is_fixed_func_vs,
    SkipReason* out_reason) {
    out_flags[0] = 0.0f;
    out_flags[1] = 1.0f;
    out_flags[2] = 0.0f;
    out_flags[3] = 1.0f;
    out_flags2[0] = 0.0f;
    out_flags2[1] = 0.0f;
    out_flags2[2] = 0.0f;
    out_flags2[3] = 0.0f;
    *out_is_fixed_func_vs = false;
    *out_reason = SkipReason::Matched;

    if (!pass || !g_api.pass_has_fp || g_api.pass_has_fp(pass)) {
        *out_reason = SkipReason::HasExplicitFp;
        return PassArchetype::None;
    }

    const std::string& pass_name = g_api.pass_get_name(pass);
    if (ContainsAsciiInsensitive(pass_name, "Behind") ||
        ContainsAsciiInsensitive(pass_name, "Shadow") ||
        ContainsAsciiInsensitive(pass_name, "Caster")) {
        *out_reason = SkipReason::ExcludedName;
        return PassArchetype::None;
    }

    const uint16_t num_tus = g_api.pass_get_num_tus(pass);
    const void* tus0 = (num_tus >= 1 && g_api.pass_get_tus) ? g_api.pass_get_tus(pass, 0) : nullptr;
    const void* tus1 = (num_tus >= 2 && g_api.pass_get_tus) ? g_api.pass_get_tus(pass, 1) : nullptr;
    const void* tus2 = (num_tus >= 3 && g_api.pass_get_tus) ? g_api.pass_get_tus(pass, 2) : nullptr;
    const int tex1_type = (tus1 && g_api.tus_get_tex_type) ? g_api.tus_get_tex_type(tus1) : kTexType2D;
    const int tex2_type = (tus2 && g_api.tus_get_tex_type) ? g_api.tus_get_tex_type(tus2) : kTexType2D;

    const int reject_func = g_api.pass_get_alpha_reject_func(pass);
    const bool has_alpha_reject = (reject_func != kCmpAlwaysPass);
    out_flags[1] = static_cast<float>(reject_func);

    if (tus1 && g_api.tus_get_colour_blend && tex1_type != kTexTypeCubeMap) {
        const auto& blend = g_api.tus_get_colour_blend(tus1);
        out_flags[0] = static_cast<float>(MapOgreBlendOpToShader(static_cast<int>(blend.operation)));
        const uint32_t coord_set = g_api.tus_get_coord_set ? g_api.tus_get_coord_set(tus1) : 1;
        out_flags[3] = static_cast<float>((coord_set >= 2) ? 2 : coord_set);
    }

    auto classify_rimlit3_cube = [&](bool enviro_swap) -> PassArchetype {
        if (!g_toggles.rim_lit) {
            *out_reason = SkipReason::DisabledToggle;
            return PassArchetype::None;
        }
        if (!tus0 || !tus1 || !tus2 ||
            (g_api.tus_is_blank && (g_api.tus_is_blank(tus0) || g_api.tus_is_blank(tus1) || g_api.tus_is_blank(tus2))) ||
            (g_api.tus_get_tex_type && g_api.tus_get_tex_type(tus0) != kTexType2D) ||
            tex1_type != kTexType2D ||
            tex2_type != kTexTypeCubeMap) {
            *out_reason = SkipReason::StageNot2DOrBlank;
            return PassArchetype::None;
        }
        if (g_api.tus_get_num_frames && g_api.tus_get_num_frames(tus1) > 1) {
            *out_reason = SkipReason::StageAnimated;
            return PassArchetype::None;
        }
        int stage1_op = 1;
        int rim_op = 2;
        if (g_api.tus_get_colour_blend) {
            const auto& b1 = g_api.tus_get_colour_blend(tus1);
            const auto& b2 = g_api.tus_get_colour_blend(tus2);
            if (UsesManualBlend(b1) || UsesManualBlend(b2)) {
                *out_reason = SkipReason::StageManualBlend;
                return PassArchetype::None;
            }
            stage1_op = MapOgreBlendOpToShader(static_cast<int>(b1.operation));
            rim_op = MapOgreBlendOpToShader(static_cast<int>(b2.operation));
            if (stage1_op <= 0 || rim_op <= 0) {
                *out_reason = SkipReason::Stage1OpMismatch;
                return PassArchetype::None;
            }
        }
        out_flags[0] = static_cast<float>(rim_op);
        out_flags2[0] = static_cast<float>(stage1_op);
        out_flags2[1] = enviro_swap ? 1.0f : 0.0f;
        return PassArchetype::RimLit3Cube;
    };

    if (g_api.pass_has_vp(pass)) {
        const std::string& vp_name = g_api.pass_get_vp_name(pass);
        if (ContainsAsciiInsensitive(vp_name, "Behind") ||
            ContainsAsciiInsensitive(vp_name, "Shadow") ||
            ContainsAsciiInsensitive(vp_name, "Caster")) {
            *out_reason = SkipReason::ExcludedName;
            return PassArchetype::None;
        }
        if (vp_name.find("HardwareSkinning") != std::string::npos) {
            if (num_tus == 2 && tex1_type == kTexTypeCubeMap) {
                if (!g_toggles.rim_lit) {
                    *out_reason = SkipReason::DisabledToggle;
                    return PassArchetype::None;
                }
                if (!tus1 || (g_api.tus_is_blank && g_api.tus_is_blank(tus1))) {
                    *out_reason = SkipReason::ZeroOrMultiTus;
                    return PassArchetype::None;
                }
                if (g_api.tus_get_colour_blend) {
                    const auto& blend = g_api.tus_get_colour_blend(tus1);
                    if (UsesManualBlend(blend)) {
                        *out_reason = SkipReason::StageManualBlend;
                        return PassArchetype::None;
                    }
                    const int mapped = MapOgreBlendOpToShader(static_cast<int>(blend.operation));
                    if (mapped <= 0) {
                        *out_reason = SkipReason::Stage1OpMismatch;
                        return PassArchetype::None;
                    }
                    out_flags[0] = static_cast<float>(mapped);
                } else {
                    out_flags[0] = 2.0f;
                }
                return PassArchetype::RimLitCube;
            }
            if (num_tus == 3 && tex2_type == kTexTypeCubeMap) {
                const bool is_enviro = (vp_name.find("Enviro") != std::string::npos);
                return classify_rimlit3_cube(is_enviro);
            }
            if (!g_toggles.skinned_diff) {
                *out_reason = SkipReason::DisabledToggle;
                return PassArchetype::None;
            }
            if (num_tus == 0 || num_tus > 2) {
                *out_reason = SkipReason::ZeroOrMultiTus;
                return PassArchetype::None;
            }
            if (!tus0 ||
                (g_api.tus_get_tex_type && g_api.tus_get_tex_type(tus0) != kTexType2D) ||
                (g_api.tus_is_blank && g_api.tus_is_blank(tus0))) {
                *out_reason = SkipReason::StageNot2DOrBlank;
                return PassArchetype::None;
            }
            if (num_tus >= 2) {
                if (!tus1 ||
                    (g_api.tus_get_tex_type && g_api.tus_get_tex_type(tus1) != kTexType2D) ||
                    (g_api.tus_is_blank && g_api.tus_is_blank(tus1))) {
                    *out_reason = SkipReason::StageNot2DOrBlank;
                    return PassArchetype::None;
                }
                if (g_api.tus_get_num_frames && g_api.tus_get_num_frames(tus1) > 1) {
                    *out_reason = SkipReason::StageAnimated;
                    return PassArchetype::None;
                }
                if (g_api.tus_get_colour_blend) {
                    const auto& blend = g_api.tus_get_colour_blend(tus1);
                    if (UsesManualBlend(blend)) {
                        *out_reason = SkipReason::StageManualBlend;
                        return PassArchetype::None;
                    }
                    if (MapOgreBlendOpToShader(static_cast<int>(blend.operation)) <= 0) {
                        *out_reason = SkipReason::Stage1OpMismatch;
                        return PassArchetype::None;
                    }
                }
                const bool is_enviro = (vp_name.find("Enviro") != std::string::npos);
                const bool is_secondary = (vp_name.find("Secondary") != std::string::npos);
                const bool is_lightpass = (g_api.tus_get_name && g_api.tus_get_name(tus1) == "LIGHTPASS");
                const bool has_texgen = (g_api.tus_has_view_rel_texgen && g_api.tus_has_view_rel_texgen(tus1));
                if (!is_enviro && !is_lightpass && !has_texgen &&
                    g_api.tus_get_tex_transform && !IsIdentityMatrix4(g_api.tus_get_tex_transform(tus1))) {
                    *out_reason = SkipReason::StageTexTransform;
                    return PassArchetype::None;
                }
                if (is_enviro || is_lightpass || has_texgen) {
                    out_flags[3] = 1.0f;
                } else {
                    const uint32_t coord_set = g_api.tus_get_coord_set ? g_api.tus_get_coord_set(tus1) : 0;
                    if (coord_set >= 1 && is_secondary) {
                        out_flags[3] = 2.0f;
                    } else {
                        out_flags[3] = 0.0f;
                    }
                }
            }
            out_flags2[0] = 0.0f;
            out_flags2[1] = 0.0f;
            out_flags2[2] = 0.0f;
            out_flags2[3] = 0.0f;
            return has_alpha_reject ? PassArchetype::SkinnedDiffAlpha : PassArchetype::SkinnedDiffOpaque;
        }
        *out_reason = SkipReason::OtherExplicitVp;
        return PassArchetype::None;
    }

    *out_is_fixed_func_vs = true;

    bool has_rimlit_tus = false;
    bool has_lightpass_tus = false;
    if (g_api.tus_get_name) {
        for (uint16_t i = 0; i < num_tus; ++i) {
            if (const void* tus = g_api.pass_get_tus(pass, i)) {
                const std::string& tn = g_api.tus_get_name(tus);
                if (tn == "RIMLIT") {
                    has_rimlit_tus = true;
                } else if (tn == "LIGHTPASS") {
                    has_lightpass_tus = true;
                }
            }
        }
    }

    if (pass_name == "RIMLIT" || has_rimlit_tus) {
        if (num_tus == 3 && tex2_type == kTexTypeCubeMap) {
            return classify_rimlit3_cube(false);
        }
        if (!g_toggles.rim_lit || !tus1) {
            *out_reason = SkipReason::DisabledToggle;
            return PassArchetype::None;
        }
        if (num_tus != 2) {
            *out_reason = SkipReason::ZeroOrMultiTus;
            return PassArchetype::None;
        }
        if (g_api.tus_get_colour_blend) {
            const auto& blend = g_api.tus_get_colour_blend(tus1);
            const int mapped = MapOgreBlendOpToShader(static_cast<int>(blend.operation));
            out_flags[0] = static_cast<float>(mapped > 0 ? mapped : 2);
        } else {
            out_flags[0] = 2.0f;
        }
        return (tex1_type == kTexTypeCubeMap) ? PassArchetype::RimLitCube : PassArchetype::RimLit2D;
    }

    if (pass_name == "LIGHTPASS") {
        if (!g_toggles.light_pass) {
            *out_reason = SkipReason::DisabledToggle;
            return PassArchetype::None;
        }
        out_flags[3] = (tus1 && g_api.tus_has_view_rel_texgen && g_api.tus_has_view_rel_texgen(tus1)) ? 1.0f : 0.0f;
        return PassArchetype::LightPass;
    }

    if (pass_name == "DIFFPASS" || pass_name == "0" || pass_name.empty()) {
        if (!CanUseSafeDiffPass(pass, num_tus, has_alpha_reject, has_lightpass_tus, out_flags, out_flags2, out_reason)) {
            return PassArchetype::None;
        }
        return has_alpha_reject ? PassArchetype::DiffPassAlpha : PassArchetype::DiffPassOpaque;
    }

    *out_reason = SkipReason::UnmatchedName;
    return PassArchetype::None;
}

void ApplyPassFogAndAlphaToExplicitPs(
    uintptr_t scene_mgr,
    const void* pass,
    PassArchetype arch,
    bool is_ff_vs,
    const ExplicitProgramSlot& slot,
    uintptr_t ps_params,
    float flags[4],
    const float flags2[4],
    float cached_alpha_val) {
    int fog_mode = 0;
    OgreColourValue fog_color{};
    float fog_start = 0.0f;
    float fog_end = 1.0f;
    float fog_density = 0.0f;

    if (g_api.pass_get_fog_override && g_api.pass_get_fog_override(pass)) {
        fog_mode = g_api.pass_get_fog_mode(pass);
        fog_color = g_api.pass_get_fog_colour(pass);
        fog_start = g_api.pass_get_fog_start(pass);
        fog_end = g_api.pass_get_fog_end(pass);
        fog_density = g_api.pass_get_fog_density(pass);
    } else if (g_api.sm_get_fog_mode) {
        fog_mode = g_api.sm_get_fog_mode(scene_mgr);
        fog_color = g_api.sm_get_fog_colour(scene_mgr);
        fog_start = g_api.sm_get_fog_start(scene_mgr);
        fog_end = g_api.sm_get_fog_end(scene_mgr);
        fog_density = g_api.sm_get_fog_density(scene_mgr);
    }

    const Phase3FrameSnapshot& snap = g_frame_snap;
    const ExplicitPsOffsets& off = slot.offsets;
    flags[2] = static_cast<float>(fog_mode);
    if (off.resolved) {
        WriteFloatParamAtByteOffset(ps_params, off.p3_flags, flags, sizeof(float) * 4);
    } else {
        WriteExplicitPsNamedFloat4(ps_params, "p3Flags", flags);
    }

    if (arch == PassArchetype::DiffPassOpaque ||
        arch == PassArchetype::DiffPassAlpha ||
        arch == PassArchetype::SkinnedDiffOpaque ||
        arch == PassArchetype::SkinnedDiffAlpha ||
        arch == PassArchetype::RimLit2D ||
        arch == PassArchetype::RimLitCube ||
        arch == PassArchetype::RimLit3Cube) {
        const bool is_rim =
            (arch == PassArchetype::RimLit2D || arch == PassArchetype::RimLitCube || arch == PassArchetype::RimLit3Cube);
        const float synced_flags2[4] = {
            flags2[0],
            flags2[1],
            is_rim ? ((flags2[2] > 0.5f ? 1.0f : 0.0f) + (flags2[3] > 0.5f ? 2.0f : 0.0f)) : flags2[2],
            is_rim ? (is_ff_vs ? 0.0f : 1.0f) : flags2[3],
        };
        float enhance_flags[4]{};
        float ibl_sky_param[4]{};
        float curv_params[4]{};
        if (snap.valid) {
            enhance_flags[0] = snap.af_scale;
            enhance_flags[1] = snap.rim_scale;
            enhance_flags[2] = snap.p3_scale;
            enhance_flags[3] = snap.rain_wetness;
            std::memcpy(ibl_sky_param, snap.ibl_sky, sizeof(ibl_sky_param));
            std::memcpy(curv_params, snap.curv_params, sizeof(curv_params));
        } else {
            enhance_flags[0] = g_f11_enhance_enabled.load(std::memory_order_relaxed)
                ? (static_cast<float>((std::clamp)(g_f11_point_light_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
                : 0.0f;
            enhance_flags[1] = g_p0_rimlit_enhance_enabled.load(std::memory_order_relaxed)
                ? (static_cast<float>((std::clamp)(g_p0_rimlit_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
                : 0.0f;
            enhance_flags[2] = static_cast<float>((std::clamp)(g_phase3_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f;
            enhance_flags[3] = GetEffectiveRainStrength();
            const bool is_menu = IsMainMenuActive();
            const float ibl_scale = (g_phase3_ibl_wrap_enabled.load(std::memory_order_relaxed) && !is_menu)
                ? (static_cast<float>((std::clamp)(g_phase3_ibl_wrap_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
                : 0.0f;
            float tod_sky[3]{};
            ComputeContinuousTodSkyRgb(GetEffectiveTimeOfDayFloat(), IsDesertSceneActive(), GetP2FilterPreset() == 2, tod_sky);
            ibl_sky_param[0] = tod_sky[0];
            ibl_sky_param[1] = tod_sky[1];
            ibl_sky_param[2] = tod_sky[2];
            ibl_sky_param[3] = ibl_scale;
            const bool curv_active = g_phase3_curvature_enabled.load(std::memory_order_relaxed) &&
                                     IsCurrentLevelWarmedUp() && !is_menu;
            curv_params[0] = curv_active
                ? (static_cast<float>((std::clamp)(g_phase3_curv_highlight_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
                : 0.0f;
            curv_params[1] = curv_active
                ? (static_cast<float>((std::clamp)(g_phase3_curv_crevice_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
                : 0.0f;
            curv_params[2] = curv_active ? 1.0f : 0.0f;
            curv_params[3] = 0.0f;
        }

        if (off.resolved) {
            WriteFloatParamAtByteOffset(ps_params, off.p3_flags2, synced_flags2, sizeof(synced_flags2));
            WriteFloatParamAtByteOffset(ps_params, off.p3_enhance, enhance_flags, sizeof(enhance_flags));
            WriteFloatParamAtByteOffset(ps_params, off.p3_ibl_sky, ibl_sky_param, sizeof(ibl_sky_param));
            WriteFloatParamAtByteOffset(ps_params, off.p3_curvature, curv_params, sizeof(curv_params));
        } else {
            WriteExplicitPsNamedFloat4(ps_params, "p3Flags2", synced_flags2);
            WriteExplicitPsNamedFloat4(ps_params, "p3EnhanceFlags", enhance_flags);
            WriteExplicitPsNamedFloat4(ps_params, "p3IblSky", ibl_sky_param);
            WriteExplicitPsNamedFloat4(ps_params, "p3CurvatureParams", curv_params);
        }
    }

    const float fc[4] = {fog_color.r, fog_color.g, fog_color.b, fog_color.a};
    const float alpha_val = (cached_alpha_val >= 0.0f)
        ? cached_alpha_val
        : (static_cast<float>(g_api.pass_get_alpha_reject_val(pass)) / 255.0f);
    if (off.resolved) {
        WriteFloatParamAtByteOffset(ps_params, off.fog_color, fc, sizeof(fc));
        WriteFloatParamAtByteOffset(ps_params, off.fog_start, &fog_start, sizeof(fog_start));
        WriteFloatParamAtByteOffset(ps_params, off.fog_end, &fog_end, sizeof(fog_end));
        WriteFloatParamAtByteOffset(ps_params, off.fog_density, &fog_density, sizeof(fog_density));
        WriteFloatParamAtByteOffset(ps_params, off.alpha_reject, &alpha_val, sizeof(alpha_val));
    } else {
        WriteExplicitPsNamedFloat4(ps_params, "FogColor", fc);
        WriteExplicitPsNamedFloat(ps_params, "FogStart", fog_start);
        WriteExplicitPsNamedFloat(ps_params, "FogEnd", fog_end);
        WriteExplicitPsNamedFloat(ps_params, "FogDensity", fog_density);
        WriteExplicitPsNamedFloat(ps_params, "AlphaRejectValue", alpha_val);
    }
}

void BindExplicitPsParametersByValue(uintptr_t rs, const OgreSharedPtr& params_sp) {
    if (!rs || !params_sp.rep) {
        return;
    }
    // D3D11RenderSystem::bindGpuProgramParameters takes GpuProgramParametersSharedPtr by value;
    // MSVC x64 ABI passes the caller's copy by address and destroys it inside the callee.
    OgreSharedPtr by_val_copy = params_sp;
    if (by_val_copy.use_count) {
        ::InterlockedIncrement(by_val_copy.use_count);
    }
    auto* rs_vtbl = *reinterpret_cast<uintptr_t**>(rs);
    using BindParamsFn = void(__fastcall*)(uintptr_t, int, OgreSharedPtr*, uint16_t);
    reinterpret_cast<BindParamsFn>(rs_vtbl[kRsVtblBindGpuProgramParameters])(
        rs, 1 /*GPT_FRAGMENT_PROGRAM*/, &by_val_copy, 0xFFFF);
}

void BindExplicitPsToRenderSystem(uintptr_t rs, uintptr_t ps_delegate, const OgreSharedPtr* params_sp) {
    if (!rs || !params_sp) {
        return;
    }
    auto* rs_vtbl = *reinterpret_cast<uintptr_t**>(rs);
    using BindProgFn = void(__fastcall*)(uintptr_t, uintptr_t);
    reinterpret_cast<BindProgFn>(rs_vtbl[kRsVtblBindGpuProgram])(rs, ps_delegate);
    BindExplicitPsParametersByValue(rs, *params_sp);
}

void RecordBindStat(PassArchetype arch) {
    switch (arch) {
        case PassArchetype::DiffPassOpaque:
            g_diffpass_opaque_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        case PassArchetype::DiffPassAlpha:
            g_diffpass_alpha_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        case PassArchetype::SkinnedDiffOpaque:
        case PassArchetype::SkinnedDiffAlpha:
            g_skinned_diff_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        case PassArchetype::LightPass:
            g_lightpass_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        case PassArchetype::RimLit2D:
            g_rimlit_2d_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        case PassArchetype::RimLitCube:
            g_rimlit_cube_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        case PassArchetype::RimLit3Cube:
            g_rimlit_3cube_binds.fetch_add(1, std::memory_order_relaxed);
            break;
        default:
            break;
    }
}

bool IsEligibleCompanionSourceName(std::string_view lower_name) {
    if (lower_name.empty()) {
        return false;
    }
    const size_t dot = lower_name.rfind('.');
    const size_t slash = lower_name.rfind('/');
    const std::string_view no_ext = (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash))
                                        ? lower_name.substr(0, dot)
                                        : lower_name;
    const size_t base_start = (slash == std::string_view::npos) ? 0 : (slash + 1);
    const std::string_view base = no_ext.substr(base_start);
    if (base.empty()) {
        return false;
    }
    static constexpr const char* kSkipTags[] = {
        "_glow", "_illum", "_spec", "_mask", "_shadow", "_fog", "_alphatop", "_tl2n", "_tl2s", "_norm", "_nrm",
    };
    for (const char* tag : kSkipTags) {
        if (base.find(tag) != std::string_view::npos) {
            return false;
        }
    }
    if (base == "black" || base == "white" || base == "gradient" || base == "alphatop" ||
        base == "fogbank" || base == "fogbankmask" || base == "noise" || base == "alpha" ||
        base.rfind("alpha_", 0) == 0) {
        return false;
    }
    static constexpr const char* kSkipDirs[] = {
        "/ui/", "/particles/", "/townsplash/", "/paperdoll/", "/cursors/", "/fonts/", "/icons/", "/sky/",
    };
    for (const char* dir : kSkipDirs) {
        if (lower_name.find(dir) != std::string_view::npos) {
            return false;
        }
    }
    return true;
}

bool TryLoadOgreCompanionTexture(const std::string& tex_name, OgreSharedPtr* out_sp) {
    if (!out_sp || !g_api.rgm_singleton_ptr || !*g_api.rgm_singleton_ptr ||
        !g_api.tex_mgr_singleton_ptr || !*g_api.tex_mgr_singleton_ptr ||
        !g_api.rgm_exists_any || !g_api.rgm_find_group || !g_api.tex_mgr_load) {
        return false;
    }
    void* rgm = *g_api.rgm_singleton_ptr;
    void* tex_mgr = *g_api.tex_mgr_singleton_ptr;
    try {
        if (!g_api.rgm_exists_any(rgm, tex_name)) {
            return false;
        }
        const std::string& group = g_api.rgm_find_group(rgm, tex_name);
        OgreSharedPtr loaded{};
        g_api.tex_mgr_load(tex_mgr, &loaded, tex_name, group, kTexType2D, -1, 1.0f, false, 0, false);
        if (!loaded.rep) {
            return false;
        }
        *out_sp = loaded;
        return true;
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

ID3D11ShaderResourceView* ExtractD3D11TextureSrv(const OgreSharedPtr& sp) {
    if (!sp.rep) {
        return nullptr;
    }
    auto* vtbl = *reinterpret_cast<uintptr_t**>(sp.rep);
    if (!vtbl) {
        return nullptr;
    }
    using IsLoadedFn = bool(__fastcall*)(void*);
    using LoadFn = void(__fastcall*)(void*, bool);
    if (!reinterpret_cast<IsLoadedFn>(vtbl[kResVtblIsLoaded])(sp.rep)) {
        try {
            reinterpret_cast<LoadFn>(vtbl[kResVtblLoad])(sp.rep, false);
        } catch (...) {
            return nullptr;
        }
    }
    return *reinterpret_cast<ID3D11ShaderResourceView* const*>(
        reinterpret_cast<const uint8_t*>(sp.rep) + kD3D11TexOffSrv);
}

void ResolveCompanionMapsForPass(
    uintptr_t rs,
    const void* pass,
    PassArchetype arch,
    float flags2[4],
    ActiveCompanionBinding* out_comp) {
    flags2[2] = 0.0f;
    flags2[3] = 0.0f;
    *out_comp = {};

    // Why NOT: do not re-enable unconditional rgm_exists_any per texture —
    // Ogre scans 200+ ResourceGroups/PAKs on every cache miss, causing 22..217ms main-thread
    // spikes whenever new meshes/drops appear; opt-in only via TL2_COMPANION_MAPS=1.
    if (!IsCompanionLookupEnabled()) {
        return;
    }

    const bool supports_companion =
        (arch == PassArchetype::DiffPassOpaque || arch == PassArchetype::DiffPassAlpha ||
         arch == PassArchetype::SkinnedDiffOpaque || arch == PassArchetype::SkinnedDiffAlpha ||
         arch == PassArchetype::RimLit2D || arch == PassArchetype::RimLitCube || arch == PassArchetype::RimLit3Cube);
    if (!supports_companion || !pass || !g_api.pass_get_tus || !g_api.tus_get_texture_name) {
        return;
    }
    const void* tus0 = g_api.pass_get_tus(pass, 0);
    if (!tus0 || (g_api.tus_is_blank && g_api.tus_is_blank(tus0)) ||
        (g_api.tus_get_num_frames && g_api.tus_get_num_frames(tus0) > 1)) {
        return;
    }

    const std::string& raw_name = g_api.tus_get_texture_name(tus0);
    if (raw_name.empty()) {
        return;
    }

    std::string norm_key = raw_name;
    for (char& ch : norm_key) {
        if (ch == '\\') {
            ch = '/';
        } else {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
    }

    OgreSharedPtr norm_sp{};
    OgreSharedPtr spec_sp{};
    bool found_in_cache = false;

    ::AcquireSRWLockShared(&g_companion_lock);
    auto it = g_companion_cache.find(norm_key);
    if (it != g_companion_cache.end()) {
        norm_sp = it->second.norm_sp;
        spec_sp = it->second.spec_sp;
        found_in_cache = true;
    }
    ::ReleaseSRWLockShared(&g_companion_lock);

    if (!found_in_cache) {
        CompanionEntry entry{};
        if (IsEligibleCompanionSourceName(norm_key)) {
            std::string canonical_orig = raw_name;
            for (char& ch : canonical_orig) {
                if (ch == '\\') {
                    ch = '/';
                }
            }
            const size_t dot = canonical_orig.rfind('.');
            const size_t slash = canonical_orig.rfind('/');
            const std::string stem = (dot != std::string::npos && (slash == std::string::npos || dot > slash))
                                         ? canonical_orig.substr(0, dot)
                                         : canonical_orig;
            if (!stem.empty()) {
                entry.has_norm = TryLoadOgreCompanionTexture(stem + "_tl2n.dds", &entry.norm_sp);
                entry.has_spec = TryLoadOgreCompanionTexture(stem + "_tl2s.dds", &entry.spec_sp);
            }
        }
        ::AcquireSRWLockExclusive(&g_companion_lock);
        auto [ins_it, inserted] = g_companion_cache.emplace(norm_key, entry);
        if (!inserted) {
            ReleaseOgreSharedPtr(entry.norm_sp);
            ReleaseOgreSharedPtr(entry.spec_sp);
        }
        norm_sp = ins_it->second.norm_sp;
        spec_sp = ins_it->second.spec_sp;
        ::ReleaseSRWLockExclusive(&g_companion_lock);
    }

    ID3D11ShaderResourceView* norm_srv = norm_sp.rep ? ExtractD3D11TextureSrv(norm_sp) : nullptr;
    ID3D11ShaderResourceView* spec_srv = spec_sp.rep ? ExtractD3D11TextureSrv(spec_sp) : nullptr;
    if (norm_srv) {
        flags2[2] = 1.0f;
        g_companion_norm_hits.fetch_add(1, std::memory_order_relaxed);
    }
    if (spec_srv) {
        flags2[3] = 1.0f;
        g_companion_spec_hits.fetch_add(1, std::memory_order_relaxed);
    }
    if (norm_srv || spec_srv) {
        out_comp->rs = rs;
        out_comp->srvs[0] = norm_srv;
        out_comp->srvs[1] = spec_srv;
        out_comp->valid = true;
    }
}

void __fastcall BindActiveCompanionSrvs(uintptr_t rs) {
    auto* ctx = *reinterpret_cast<ID3D11DeviceContext* const*>(rs + kRsOffDeviceContext);
    if (g_active_companion.valid && rs == g_active_companion.rs && ctx) {
        ctx->PSSetShaderResources(3, 2, g_active_companion.srvs);
        g_companion_draw_binds.fetch_add(1, std::memory_order_relaxed);
    }

    const int prev_mode = g_last_bound_soft_particle_mode.load(std::memory_order_relaxed);
    int want_mode = (g_active_soft_particle.valid && rs == g_active_soft_particle.rs &&
                     IsRouteCWorldDepthReadyForParticles())
                        ? g_active_soft_particle.soft_mode
                        : 0;
    if (want_mode > 0 && ctx) {
        // Same-frame pointer cache avoids calling D3D11 GetDesc() dozens of times per frame on repeated particle states.
        struct CachedDssEntry {
            uint64_t seq = 0;
            const ID3D11DepthStencilState* ptr = nullptr;
            bool ok = false;
        };
        struct CachedBsEntry {
            uint64_t seq = 0;
            const ID3D11BlendState* ptr = nullptr;
            int mode = 0;
        };
        thread_local CachedDssEntry tls_dss[4]{};
        thread_local CachedBsEntry tls_bs[4]{};
        const uint64_t frame_seq = g_main_present_seq.load(std::memory_order_relaxed);

        ID3D11DepthStencilState* dss = nullptr;
        UINT sref = 0;
        ctx->OMGetDepthStencilState(&dss, &sref);
        if (dss) {
            bool depth_ok = false;
            bool hit = false;
            for (const auto& e : tls_dss) {
                if (e.seq == frame_seq && e.ptr == dss) {
                    depth_ok = e.ok;
                    hit = true;
                    break;
                }
            }
            if (!hit) {
                D3D11_DEPTH_STENCIL_DESC ds_desc{};
                dss->GetDesc(&ds_desc);
                depth_ok = (ds_desc.DepthEnable != FALSE && ds_desc.DepthFunc != D3D11_COMPARISON_ALWAYS);
                const size_t slot = (reinterpret_cast<uintptr_t>(dss) >> 4) & 3U;
                tls_dss[slot] = {frame_seq, dss, depth_ok};
            }
            dss->Release();
            if (!depth_ok) {
                want_mode = 0;
            }
        }
        if (want_mode > 0) {
            ID3D11BlendState* bs = nullptr;
            FLOAT bfactor[4]{};
            UINT smask = 0;
            ctx->OMGetBlendState(&bs, bfactor, &smask);
            if (bs) {
                int resolved_mode = want_mode;
                bool hit = false;
                for (const auto& e : tls_bs) {
                    if (e.seq == frame_seq && e.ptr == bs) {
                        resolved_mode = e.mode;
                        hit = true;
                        break;
                    }
                }
                if (!hit) {
                    D3D11_BLEND_DESC bdesc{};
                    bs->GetDesc(&bdesc);
                    const auto& rt0 = bdesc.RenderTarget[0];
                    if (!rt0.BlendEnable) {
                        resolved_mode = 0;
                    } else if (rt0.BlendOp == D3D11_BLEND_OP_ADD) {
                        if (rt0.DestBlend == D3D11_BLEND_ONE || rt0.DestBlend == D3D11_BLEND_INV_SRC_COLOR) {
                            resolved_mode = (rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA) ? 3 : 2;
                        } else if (rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA &&
                                   rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA) {
                            resolved_mode = 1;
                        } else {
                            resolved_mode = 0;
                        }
                    } else {
                        resolved_mode = -1;  // keep existing want_mode
                    }
                    const size_t slot = (reinterpret_cast<uintptr_t>(bs) >> 4) & 3U;
                    tls_bs[slot] = {frame_seq, bs, resolved_mode};
                }
                bs->Release();
                if (resolved_mode >= 0) {
                    want_mode = resolved_mode;
                }
            }
        }
    }
    if (want_mode > 0) {
        if (ctx) {
            RouteCParticleDepthSnapshot snap{};
            if (GetRouteCParticleDepthSnapshot(&snap) &&
                BindRouteCParticleState(ctx, want_mode, g_active_soft_particle.inv_soft_range, &snap)) {
                g_last_bound_soft_particle_mode.store(want_mode, std::memory_order_relaxed);
                g_p1_soft_particle_binds.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (prev_mode != 0) {
                BindRouteCParticleState(ctx, 0, 0.0f, nullptr);
                g_last_bound_soft_particle_mode.store(0, std::memory_order_relaxed);
            }
        }
    } else if (prev_mode != 0) {
        if (ctx) {
            BindRouteCParticleState(ctx, 0, 0.0f, nullptr);
        }
        g_last_bound_soft_particle_mode.store(0, std::memory_order_relaxed);
    }
}

int ClassifySoftParticleMode(const void* pass) {
    if (!pass || !g_api.pass_has_fp || !g_api.pass_get_lighting_enabled ||
        !g_api.pass_get_depth_write_enabled || !g_api.pass_get_depth_check_enabled ||
        !g_api.pass_is_transparent || !g_api.pass_get_alpha_reject_func ||
        !g_api.pass_get_src_blend || !g_api.pass_get_dst_blend) {
        return 0;
    }
    if (g_api.pass_has_fp(pass) || g_api.pass_get_lighting_enabled(pass) ||
        g_api.pass_get_depth_write_enabled(pass) || !g_api.pass_get_depth_check_enabled(pass) ||
        (g_api.pass_get_depth_func && g_api.pass_get_depth_func(pass) == kCmpAlwaysPass) ||
        !g_api.pass_is_transparent(pass) ||
        g_api.pass_get_alpha_reject_func(pass) != kCmpAlwaysPass) {
        return 0;
    }
    if (g_api.pass_get_name) {
        const std::string& pname = g_api.pass_get_name(pass);
        if (ContainsAsciiInsensitive(pname, "Behind") ||
            ContainsAsciiInsensitive(pname, "Shadow") ||
            ContainsAsciiInsensitive(pname, "Caster")) {
            return 0;
        }
    }
    const uint16_t num_tus = g_api.pass_get_num_tus ? g_api.pass_get_num_tus(pass) : 0;
    if (num_tus == 0 || num_tus > 6) {
        return 0;
    }
    for (uint16_t i = 0; i < num_tus; ++i) {
        const void* tus = g_api.pass_get_tus ? g_api.pass_get_tus(pass, i) : nullptr;
        if (!tus) {
            continue;
        }
        if (g_api.tus_has_view_rel_texgen && g_api.tus_has_view_rel_texgen(tus)) {
            return 0;
        }
        if (g_api.tus_get_name) {
            const std::string& tname = g_api.tus_get_name(tus);
            if (ContainsAsciiInsensitive(tname, "LIGHTPASS") ||
                ContainsAsciiInsensitive(tname, "RIMLIT")) {
                return 0;
            }
        }
    }

    // Verified Ogre::SceneBlendFactor enum from OgreMain Pass::_getBlendFlags:
    // 0=ONE, 1=ZERO, 2=DEST_COLOUR, 3=SOURCE_COLOUR, 4=ONE_MINUS_DEST_COLOUR, 5=ONE_MINUS_SOURCE_COLOUR,
    // 6=DEST_ALPHA, 7=SOURCE_ALPHA, 8=ONE_MINUS_DEST_ALPHA, 9=ONE_MINUS_SOURCE_ALPHA
    const int src = g_api.pass_get_src_blend(pass);
    const int dst = g_api.pass_get_dst_blend(pass);
    if (src == 7 && dst == 9) {
        return 1;  // standard alpha blend (smoke, dust, clouds: result.a *= p1Soft)
    }
    if (src == 7 && dst == 0) {
        return 3;  // SRC_ALPHA + ONE: additive glow with alpha weight (lanterns, magic auras)
    }
    if ((src == 0 && dst == 0) ||
        (src == 3 && (dst == 5 || dst == 0)) ||
        (src == 2 && dst == 0) ||
        (src == 0 && dst == 5)) {
        return 2;  // additive / colour-blended glow (result.rgb *= p1Soft with min floor)
    }
    return 0;
}

void AppendAbsJmpBytes(std::vector<uint8_t>& out, uint64_t addr) {
    const uint8_t jmp[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    out.insert(out.end(), jmp, jmp + 6);
    const auto* p = reinterpret_cast<const uint8_t*>(&addr);
    out.insert(out.end(), p, p + 8);
}

void AppendMovRaxImm64CallBytes(std::vector<uint8_t>& out, uint64_t addr) {
    const uint8_t rex_b8[2] = {0x48, 0xB8};
    out.insert(out.end(), rex_b8, rex_b8 + 2);
    const auto* p = reinterpret_cast<const uint8_t*>(&addr);
    out.insert(out.end(), p, p + 8);
    out.push_back(0xFF);
    out.push_back(0xD0);
}

bool InstallRenderBindSrvsStub(void* d3d11_base) {
    auto* target = static_cast<uint8_t*>(ResolveCodeTarget(
        d3d11_base, kRvaRenderBindSrvs, kExpectedRenderBindSrvs, sizeof(kExpectedRenderBindSrvs),
        kExpectedRenderBindSrvs, nullptr, sizeof(kExpectedRenderBindSrvs)));
    if (!target) {
        return false;
    }

    std::vector<uint8_t> stub = {
        0x48, 0x83, 0xEC, 0x20,  // sub rsp, 20h
        0x49, 0x8B, 0xCF,        // mov rcx, r15 (D3D11RenderSystem*)
    };
    AppendMovRaxImm64CallBytes(stub, reinterpret_cast<uint64_t>(&BindActiveCompanionSrvs));
    const uint8_t post_call[20] = {
        0x48, 0x83, 0xC4, 0x20,                    // add rsp, 20h
        0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00,  // mov rcx, [r15+3D0h]
        0x48, 0x8B, 0x01,                          // mov rax, [rcx]
        0x45, 0x33, 0xC9,                          // xor r9d, r9d
        0x45, 0x33, 0xC0,                          // xor r8d, r8d
    };
    stub.insert(stub.end(), post_call, post_call + sizeof(post_call));
    AppendAbsJmpBytes(stub, reinterpret_cast<uint64_t>(target + sizeof(kExpectedRenderBindSrvs)));
    return g_patch_render_bind_srvs.InstallJumpToAllocatedStub(
        target,
        kExpectedRenderBindSrvs,
        sizeof(kExpectedRenderBindSrvs),
        stub);
}

bool InstallRenderDrawStubs(void* d3d11_base) {
    auto* indexed_target = static_cast<uint8_t*>(ResolveCodeTarget(
        d3d11_base, kRvaRenderDrawIndexed, kExpectedRenderDrawIndexed, sizeof(kExpectedRenderDrawIndexed),
        kExpectedRenderDrawIndexed, nullptr, sizeof(kExpectedRenderDrawIndexed)));
    auto* draw_target = static_cast<uint8_t*>(ResolveCodeTarget(
        d3d11_base, kRvaRenderDraw, kExpectedRenderDraw, sizeof(kExpectedRenderDraw),
        kExpectedRenderDraw, nullptr, sizeof(kExpectedRenderDraw)));
    if (!indexed_target || !draw_target) {
        return false;
    }

    std::vector<uint8_t> indexed_stub = {
        0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00,  // mov rcx, [r15+3D0h]
        0x49, 0x8B, 0x54, 0x24, 0x10,              // mov rdx, [r12+10h]
        0x4D, 0x8B, 0x0C, 0x24,                    // mov r9,  [r12]
        0x45, 0x8B, 0x49, 0x20,                    // mov r9d, [r9+20h]
        0x44, 0x8B, 0x42, 0x20,                    // mov r8d, [rdx+20h]
        0x8B, 0x52, 0x28,                          // mov edx, [rdx+28h]
        0x48, 0x83, 0xEC, 0x20,                    // sub rsp, 20h
    };
    AppendMovRaxImm64CallBytes(indexed_stub, reinterpret_cast<uint64_t>(&OnRenderSystemDrawIndexed));
    const uint8_t post_call[4] = {0x48, 0x83, 0xC4, 0x20};  // add rsp, 20h
    indexed_stub.insert(indexed_stub.end(), post_call, post_call + sizeof(post_call));
    AppendAbsJmpBytes(indexed_stub, reinterpret_cast<uint64_t>(indexed_target + sizeof(kExpectedRenderDrawIndexed)));

    if (!g_patch_render_draw_indexed.InstallJumpToAllocatedStub(
            indexed_target,
            kExpectedRenderDrawIndexed,
            sizeof(kExpectedRenderDrawIndexed),
            indexed_stub)) {
        return false;
    }

    std::vector<uint8_t> draw_stub = {
        0x49, 0x8B, 0x8F, 0xD0, 0x03, 0x00, 0x00,  // mov rcx, [r15+3D0h]
        0x49, 0x8B, 0x14, 0x24,                    // mov rdx, [r12]
        0x44, 0x8B, 0x42, 0x20,                    // mov r8d, [rdx+20h]
        0x8B, 0x52, 0x28,                          // mov edx, [rdx+28h]
        0x48, 0x83, 0xEC, 0x20,                    // sub rsp, 20h
    };
    AppendMovRaxImm64CallBytes(draw_stub, reinterpret_cast<uint64_t>(&OnRenderSystemDraw));
    draw_stub.insert(draw_stub.end(), post_call, post_call + sizeof(post_call));
    AppendAbsJmpBytes(draw_stub, reinterpret_cast<uint64_t>(draw_target + sizeof(kExpectedRenderDraw)));

    if (!g_patch_render_draw.InstallJumpToAllocatedStub(
            draw_target,
            kExpectedRenderDraw,
            sizeof(kExpectedRenderDraw),
            draw_stub)) {
        g_patch_render_draw_indexed.Remove();
        return false;
    }
    return true;
}

void ClearCompanionCache() {
    g_active_companion = {};
    g_companion_cache_gen.fetch_add(1ULL, std::memory_order_release);
    ::AcquireSRWLockExclusive(&g_companion_lock);
    for (auto& kv : g_companion_cache) {
        ReleaseOgreSharedPtr(kv.second.norm_sp);
        ReleaseOgreSharedPtr(kv.second.spec_sp);
    }
    g_companion_cache.clear();
    ::ReleaseSRWLockExclusive(&g_companion_lock);
}

struct CachedPassInfo {
    const void* pass = nullptr;
    uint64_t dtor_epoch = 0;
    uint64_t comp_gen = 0;
    uint32_t pass_hash = 0;
    uint16_t num_tus = 0;
    const char* tus0_ptr = nullptr;
    size_t tus0_size = 0;

    PassArchetype arch = PassArchetype::None;
    SkipReason skip_reason = SkipReason::Matched;
    float flags[4]{};
    float flags2[4]{};
    bool is_ff_vs = false;
    bool is_water = false;
    int soft_particle_mode = 0;
    RainParticleType rain_type = RainParticleType::None;
    bool is_desert = false;
    bool is_main_menu = false;
    bool lit = false;
    bool dw = false;
    bool trans = false;
    bool ar = false;
    bool has_vp = false;
    bool has_fp = false;
    float alpha_reject_val = 0.0f;
    ID3D11ShaderResourceView* comp_norm_srv = nullptr;
    ID3D11ShaderResourceView* comp_spec_srv = nullptr;
};

constexpr size_t kPassCacheSlots = 2048;

size_t PassCacheSlotIndex(const void* pass) noexcept {
    const auto p = reinterpret_cast<uintptr_t>(pass);
    return (static_cast<size_t>(p >> 5) ^ static_cast<size_t>(p >> 16)) & (kPassCacheSlots - 1);
}

bool HasWaterSurfaceKeywordOnPass(const void* pass, uint16_t num_tus) {
    if (!pass || !g_api.pass_get_tus || !g_api.tus_get_texture_name) {
        return false;
    }
    const uint16_t max_check = (num_tus < 4) ? num_tus : 4;
    for (uint16_t i = 0; i < max_check; ++i) {
        const void* tus = g_api.pass_get_tus(pass, i);
        if (!tus) {
            continue;
        }
        const std::string& tex_name = g_api.tus_get_texture_name(tus);
        if (HasWaterSurfaceKeyword(tex_name)) {
            return true;
        }
    }
    return false;
}

const void* __fastcall HookSceneManagerSetPass(
    uintptr_t scene_mgr,
    const void* pass,
    bool even_if_suppressed,
    bool shadow_derivation) {
    const uint64_t t_start = ProfilerNowTicks();
    g_setpass_calls.fetch_add(1, std::memory_order_relaxed);
    SetWaterPassActive(false);
    SetActiveExplicitPsForwardTarget(0);
    g_active_binding = {};
    g_active_companion = {};
    g_active_soft_particle = {};

    if (scene_mgr && pass) {
        const bool pre_suppressed = (*reinterpret_cast<const uint8_t*>(scene_mgr + kSmOffSuppressRenderState) != 0);
        if (!pre_suppressed || even_if_suppressed) {
            MaybeApplyP2FilterUniformsToPass(pass);
        }
    }

    const uint64_t t_orig0 = ProfilerNowTicks();
    const void* used_pass = g_orig_set_pass(scene_mgr, pass, even_if_suppressed, shadow_derivation);
    const uint64_t orig_ticks = ProfilerNowTicks() - t_orig0;

    if (!scene_mgr || !used_pass) {
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }

    // Auxiliary RTT passes (ProjectorRTT shadow/light maps, compositor blur scratch RTs) never need
    // Phase 3 explicit world shaders, water SSR replay, or rain/desert scans.
    if (t_in_aux_rtt) {
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }

    const bool suppressed = (*reinterpret_cast<const uint8_t*>(scene_mgr + kSmOffSuppressRenderState) != 0);
    if (suppressed && !even_if_suppressed) {
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }

    const uintptr_t rs = *reinterpret_cast<const uintptr_t*>(scene_mgr + kSmOffDestRenderSystem);
    if (!rs) {
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }

    EnsureSharedPerFrameLighting();

    const Phase3FrameSnapshot& snap = g_frame_snap;
    const bool ssr_on = snap.valid ? snap.ssr_enabled : IsP2SsrEnabled();
    const bool is_menu = snap.valid ? snap.is_main_menu : IsMainMenuActive();
    const uint64_t cur_pres_seq = snap.valid ? snap.present_seq : g_main_present_seq.load(std::memory_order_relaxed);

    CachedPassInfo local_info{};
    const CachedPassInfo* info_ptr = nullptr;

    const bool can_cache = g_pass_dtor_hooked.load(std::memory_order_acquire) && g_api.pass_get_num_tus != nullptr;
    if (can_cache) {
        thread_local CachedPassInfo tls_pass_cache[kPassCacheSlots]{};
        CachedPassInfo& slot = tls_pass_cache[PassCacheSlotIndex(used_pass)];
        const uint64_t cur_epoch = LoadPassBucketEpoch(used_pass);
        const uint64_t cur_comp_gen = g_companion_cache_gen.load(std::memory_order_acquire);
        const uint16_t cur_num_tus = g_api.pass_get_num_tus(used_pass);
        const uint32_t cur_hash = g_api.pass_get_hash ? g_api.pass_get_hash(used_pass) : 0U;
        const char* cur_tus0_ptr = nullptr;
        size_t cur_tus0_size = 0;
        if (cur_num_tus > 0 && g_api.pass_get_tus && g_api.tus_get_texture_name) {
            if (const void* t0 = g_api.pass_get_tus(used_pass, 0)) {
                const std::string& tn = g_api.tus_get_texture_name(t0);
                cur_tus0_ptr = tn.data();
                cur_tus0_size = tn.size();
            }
        }

        if (slot.pass == used_pass &&
            slot.dtor_epoch == cur_epoch &&
            slot.comp_gen == cur_comp_gen &&
            slot.pass_hash == cur_hash &&
            slot.num_tus == cur_num_tus &&
            slot.tus0_ptr == cur_tus0_ptr &&
            slot.tus0_size == cur_tus0_size) {
            g_pass_cache_hits.fetch_add(1, std::memory_order_relaxed);
            info_ptr = &slot;
        } else {
            g_pass_cache_misses.fetch_add(1, std::memory_order_relaxed);
            CachedPassInfo built{};
            built.pass = used_pass;
            built.dtor_epoch = cur_epoch;
            built.comp_gen = cur_comp_gen;
            built.pass_hash = cur_hash;
            built.num_tus = cur_num_tus;
            built.tus0_ptr = cur_tus0_ptr;
            built.tus0_size = cur_tus0_size;

            built.arch = ClassifyPass(used_pass, built.flags, built.flags2, &built.is_ff_vs, &built.skip_reason);
            built.is_water = HasWaterSurfaceKeywordOnPass(used_pass, cur_num_tus);
            built.soft_particle_mode = (built.arch == PassArchetype::None) ? ClassifySoftParticleMode(used_pass) : 0;

            if (g_api.pass_get_tus && g_api.tus_get_texture_name) {
                const uint16_t max_check = (cur_num_tus < 4) ? cur_num_tus : 4;
                for (uint16_t i = 0; i < max_check; ++i) {
                    const void* tus = g_api.pass_get_tus(used_pass, i);
                    if (!tus) continue;
                    const std::string& tex_name = g_api.tus_get_texture_name(tus);
                    if (tex_name.empty()) continue;

                    const RainParticleType rt = ClassifyRainParticleTexture(tex_name);
                    if (rt == RainParticleType::Ripple ||
                        (rt == RainParticleType::Drop && built.rain_type == RainParticleType::None)) {
                        built.rain_type = rt;
                    }
                    if (!built.is_desert && IsDesertEnvironmentTexture(tex_name)) {
                        built.is_desert = true;
                    }
                    if (!built.is_main_menu && IsMainMenuEnvironmentTexture(tex_name)) {
                        built.is_main_menu = true;
                    }
                }
            }

            built.lit = g_api.pass_get_lighting_enabled ? g_api.pass_get_lighting_enabled(used_pass) : false;
            built.dw = g_api.pass_get_depth_write_enabled ? g_api.pass_get_depth_write_enabled(used_pass) : false;
            built.trans = g_api.pass_is_transparent ? g_api.pass_is_transparent(used_pass) : false;
            built.ar = g_api.pass_get_alpha_reject_func ? (g_api.pass_get_alpha_reject_func(used_pass) != kCmpAlwaysPass) : false;
            built.has_vp = g_api.pass_has_vp ? g_api.pass_has_vp(used_pass) : false;
            built.has_fp = g_api.pass_has_fp ? g_api.pass_has_fp(used_pass) : false;
            built.alpha_reject_val = g_api.pass_get_alpha_reject_val
                ? (static_cast<float>(g_api.pass_get_alpha_reject_val(used_pass)) / 255.0f)
                : 0.0f;

            if (built.arch != PassArchetype::None) {
                ActiveCompanionBinding comp{};
                ResolveCompanionMapsForPass(rs, used_pass, built.arch, built.flags2, &comp);
                built.comp_norm_srv = comp.srvs[0];
                built.comp_spec_srv = comp.srvs[1];
            }

            slot = built;
            info_ptr = &slot;
        }
    } else {
        local_info.arch = ClassifyPass(used_pass, local_info.flags, local_info.flags2, &local_info.is_ff_vs, &local_info.skip_reason);
        local_info.is_water = IsWaterSurfacePass(used_pass);
        if (g_api.pass_get_num_tus && g_api.pass_get_tus && g_api.tus_get_texture_name) {
            const uint16_t num_tus = g_api.pass_get_num_tus(used_pass);
            const uint16_t max_check = (num_tus < 4) ? num_tus : 4;
            for (uint16_t i = 0; i < max_check; ++i) {
                const void* tus = g_api.pass_get_tus(used_pass, i);
                if (!tus) continue;
                const std::string& tex_name = g_api.tus_get_texture_name(tus);
                if (tex_name.empty()) continue;
                const RainParticleType rt = ClassifyRainParticleTexture(tex_name);
                if (rt == RainParticleType::Ripple ||
                    (rt == RainParticleType::Drop && local_info.rain_type == RainParticleType::None)) {
                    local_info.rain_type = rt;
                }
                if (!local_info.is_desert && IsDesertEnvironmentTexture(tex_name)) local_info.is_desert = true;
                if (!local_info.is_main_menu && IsMainMenuEnvironmentTexture(tex_name)) local_info.is_main_menu = true;
            }
        }
        local_info.lit = g_api.pass_get_lighting_enabled ? g_api.pass_get_lighting_enabled(used_pass) : false;
        local_info.dw = g_api.pass_get_depth_write_enabled ? g_api.pass_get_depth_write_enabled(used_pass) : false;
        local_info.trans = g_api.pass_is_transparent ? g_api.pass_is_transparent(used_pass) : false;
        local_info.ar = g_api.pass_get_alpha_reject_func ? (g_api.pass_get_alpha_reject_func(used_pass) != kCmpAlwaysPass) : false;
        local_info.has_vp = g_api.pass_has_vp ? g_api.pass_has_vp(used_pass) : false;
        local_info.has_fp = g_api.pass_has_fp ? g_api.pass_has_fp(used_pass) : false;
        local_info.alpha_reject_val = -1.0f;
        local_info.soft_particle_mode = (local_info.arch == PassArchetype::None) ? ClassifySoftParticleMode(used_pass) : 0;
        if (local_info.arch != PassArchetype::None) {
            ActiveCompanionBinding comp{};
            ResolveCompanionMapsForPass(rs, used_pass, local_info.arch, local_info.flags2, &comp);
            local_info.comp_norm_srv = comp.srvs[0];
            local_info.comp_spec_srv = comp.srvs[1];
        }
        info_ptr = &local_info;
    }

    const CachedPassInfo& ci = *info_ptr;
    const bool allow_water = ci.is_water && ssr_on && !is_menu;
    SetWaterPassActive(allow_water);
    if (allow_water) {
        g_water_funnel_set_pass.fetch_add(1, std::memory_order_relaxed);
        g_frame_water_pass_hint.store(true, std::memory_order_relaxed);
    }
    if (ci.rain_type != RainParticleType::None) {
        RecordRainParticleType(ci.rain_type);
    }
    if (ci.is_desert) {
        g_last_desert_tex_tick_ms.store(::GetTickCount64(), std::memory_order_relaxed);
    }
    if (ci.is_main_menu) {
        g_last_main_menu_present_seq.store(cur_pres_seq, std::memory_order_relaxed);
    }

    RecordPassDiag(used_pass, ci.arch, ci.skip_reason);
    if (Phase3PassObserverFn observer = g_pass_observer.load(std::memory_order_acquire)) {
        const char* pass_name = g_api.pass_get_name ? g_api.pass_get_name(used_pass).c_str() : "";
        observer(pass_name, ci.lit, ci.dw, ci.trans, ci.ar, ci.has_vp, ci.has_fp);
    }
    if (!g_runtime_enhance_enabled.load(std::memory_order_relaxed)) {
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }
    if (ci.arch == PassArchetype::None) {
        if (ci.soft_particle_mode > 0 && IsRouteCWorldDepthReadyForParticles()) {
            const int sp_pct = snap.valid ? snap.sp_pct : GetP1SoftParticlesStrengthPct();
            if (sp_pct > 0) {
                const float sp_scale = (std::max)(0.05f, static_cast<float>(sp_pct) * 0.01f);
                const float base_inv = 1.0f / 0.65f;
                g_active_soft_particle.rs = rs;
                g_active_soft_particle.soft_mode = ci.soft_particle_mode;
                g_active_soft_particle.inv_soft_range = base_inv / sp_scale;
                g_active_soft_particle.valid = true;
            }
        }
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }

    if (!EnsureSlotReady(ci.arch)) {
        ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
        return used_pass;
    }

    const ExplicitProgramSlot& slot = g_slots[static_cast<size_t>(ci.arch)];
    const uintptr_t ps_params_raw = reinterpret_cast<uintptr_t>(slot.params_sp.rep);
    if (ci.comp_norm_srv || ci.comp_spec_srv) {
        g_active_companion.rs = rs;
        g_active_companion.srvs[0] = ci.comp_norm_srv;
        g_active_companion.srvs[1] = ci.comp_spec_srv;
        g_active_companion.valid = true;
        if (ci.comp_norm_srv) g_companion_norm_hits.fetch_add(1, std::memory_order_relaxed);
        if (ci.comp_spec_srv) g_companion_spec_hits.fetch_add(1, std::memory_order_relaxed);
    }
    float flags[4] = {ci.flags[0], ci.flags[1], ci.flags[2], ci.flags[3]};
    ApplyPassFogAndAlphaToExplicitPs(
        scene_mgr, used_pass, ci.arch, ci.is_ff_vs, slot, ps_params_raw, flags, ci.flags2, ci.alpha_reject_val);
    BindExplicitPsToRenderSystem(rs, slot.delegate, &slot.params_sp);
    RecordBindStat(ci.arch);

    if (ci.is_ff_vs) {
        SetActiveExplicitPsForwardTarget(ps_params_raw);
        g_active_binding.rs = rs;
        g_active_binding.ps_delegate = slot.delegate;
        g_active_binding.params_sp = &slot.params_sp;
        g_active_binding.params_raw = ps_params_raw;
        g_active_binding.is_fixed_func_vs = true;
    }

    ProfilerAddSetPassTicks(ProfilerNowTicks() - t_start, orig_ticks);
    return used_pass;
}

void* __fastcall HookGetFixedFuncShaderSource(
    uintptr_t self,
    std::string* out_src,
    const void* vert_entry,
    const void* frag_entry,
    const void* vdecl,
    const void* ff_state) {
    BeginFixedFuncManualShaderGen();
    void* ret = g_orig_get_shader_src(self, out_src, vert_entry, frag_entry, vdecl, ff_state);
    EndFixedFuncManualShaderGen(out_src);
    if (!out_src) {
        return ret;
    }

    if (PatchFixedFuncMissingVertexColour(*out_src)) {
        g_vs_missing_vcol_fixes.fetch_add(1, std::memory_order_relaxed);
    }
    if (PatchFixedFuncSoftParticles(*out_src)) {
        g_p1_soft_shader_patches.fetch_add(1, std::memory_order_relaxed);
    }

    const size_t fog_pos = out_src->find("output.fogDist=");
    if (fog_pos == std::string::npos) {
        return ret;
    }
    // Check assignment targets rather than "Texcoord6" (struct VS_OUTPUT always declares Texcoord6..7).
    if (out_src->find("output.Texcoord6") != std::string::npos ||
        out_src->find("output.Texcoord7") != std::string::npos) {
        return ret;
    }

    const bool has_normal = (out_src->find("input.Normal0") != std::string::npos);
    const bool has_cam = (out_src->find("cameraPos") != std::string::npos);

    std::string inject = "\noutput.Texcoord6=";
    inject += has_normal ? "float4(N,1)" : "float4(0,0,1,0)";
    inject += ";\noutput.Texcoord7=";
    inject += has_cam
        ? "float4(-cameraPos.xyz,1)"
        : "float4(0,0,1,1)";
    inject += ";\n";

    out_src->insert(fog_pos, inject);
    g_vs_texcoord_injections.fetch_add(1, std::memory_order_relaxed);
    return ret;
}

bool IsEligibleSceneSamplerForAniso(const D3D11_SAMPLER_DESC& d) {
    const bool is_linear =
        (d.Filter == D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT ||
         d.Filter == D3D11_FILTER_MIN_MAG_MIP_LINEAR ||
         d.Filter == D3D11_FILTER_ANISOTROPIC);
    if (!is_linear) {
        return false;
    }
    const bool wrap_or_mirror_u =
        (d.AddressU == D3D11_TEXTURE_ADDRESS_WRAP || d.AddressU == D3D11_TEXTURE_ADDRESS_MIRROR);
    const bool wrap_or_mirror_v =
        (d.AddressV == D3D11_TEXTURE_ADDRESS_WRAP || d.AddressV == D3D11_TEXTURE_ADDRESS_MIRROR);
    return wrap_or_mirror_u && wrap_or_mirror_v;
}

HRESULT __fastcall HookD3D11GetOrCreateSamplerState(
    void* cached_slot,
    ID3D11Device* device,
    const D3D11_SAMPLER_DESC* desc,
    ID3D11SamplerState** out_sampler) {
    g_sampler_hook_calls.fetch_add(1, std::memory_order_relaxed);
    if (!g_orig_get_sampler) {
        return E_FAIL;
    }
    if (!desc) {
        return g_orig_get_sampler(cached_slot, device, desc, out_sampler);
    }
    if (g_f11_enhance_enabled.load(std::memory_order_relaxed) &&
        IsEligibleSceneSamplerForAniso(*desc)) {
        D3D11_SAMPLER_DESC upgraded = *desc;
        upgraded.Filter = D3D11_FILTER_ANISOTROPIC;
        upgraded.MaxAnisotropy = (std::max)(upgraded.MaxAnisotropy, 16U);
        upgraded.MipLODBias = (std::clamp)(upgraded.MipLODBias - 0.30f, -16.0f, 15.99f);
        g_sampler_af_upgrades.fetch_add(1, std::memory_order_relaxed);
        return g_orig_get_sampler(cached_slot, device, &upgraded, out_sampler);
    }
    return g_orig_get_sampler(cached_slot, device, desc, out_sampler);
}

void __fastcall HookSetFixedFuncProgramsParameters(uintptr_t ff_progs, uintptr_t ff_state) {
    const ActiveExplicitBinding binding = g_active_binding;
    const bool sync_explicit =
        binding.is_fixed_func_vs &&
        binding.rs != 0 &&
        binding.params_raw != 0 &&
        binding.params_sp != nullptr &&
        (*reinterpret_cast<const uintptr_t*>(binding.rs + kRsOffBoundFragmentProgram) == binding.ps_delegate);

    if (sync_explicit) {
        SetActiveExplicitPsForwardTarget(binding.params_raw);
        ResetExplicitPsLightingScratch(binding.params_raw);
    } else {
        SetActiveExplicitPsForwardTarget(0);
    }

    g_orig_set_ff_params(ff_progs, ff_state);

    if (sync_explicit) {
        BindExplicitPsParametersByValue(binding.rs, *binding.params_sp);
        g_ff_explicit_syncs.fetch_add(1, std::memory_order_relaxed);
    }
    ApplyFixedFuncManualUniforms(sync_explicit ? 0 : ff_progs);
}

template <typename Fn>
bool ResolveExport(HMODULE mod, const char* symbol, Fn& out_fn) {
    out_fn = reinterpret_cast<Fn>(::GetProcAddress(mod, symbol));
    return out_fn != nullptr;
}

bool ResolveAllOgreExports(HMODULE ogre_mod) {
    bool ok = true;
    ok &= ResolveExport(ogre_mod, "?getSingletonPtr@?$Singleton@VHighLevelGpuProgramManager@Ogre@@@Ogre@@SAPEAVHighLevelGpuProgramManager@2@XZ", g_api.hl_mgr_singleton);
    ok &= ResolveExport(ogre_mod, "?getSingletonPtr@?$Singleton@VGpuProgramManager@Ogre@@@Ogre@@SAPEAVGpuProgramManager@2@XZ", g_api.gpu_mgr_singleton);
    ok &= ResolveExport(ogre_mod, "?getByName@GpuProgramManager@Ogre@@QEAA?AV?$SharedPtr@VResource@Ogre@@@2@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@_N@Z", g_api.gpu_mgr_get_by_name);
    ok &= ResolveExport(ogre_mod, "?createSharedParameters@GpuProgramManager@Ogre@@UEAA?AV?$SharedPtr@VGpuSharedParameters@Ogre@@@2@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z", g_api.create_shared_params);
    ok &= ResolveExport(ogre_mod, "?getSharedParameters@GpuProgramManager@Ogre@@UEBA?AV?$SharedPtr@VGpuSharedParameters@Ogre@@@2@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z", g_api.get_shared_params);
    ok &= ResolveExport(ogre_mod, "?addConstantDefinition@GpuSharedParameters@Ogre@@QEAAXAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@W4GpuConstantType@2@_K@Z", g_api.add_shared_const_def);

    ok &= ResolveExport(ogre_mod, "?getName@Pass@Ogre@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ", g_api.pass_get_name);
    ok &= ResolveExport(ogre_mod, "?hasVertexProgram@Pass@Ogre@@QEBA_NXZ", g_api.pass_has_vp);
    ok &= ResolveExport(ogre_mod, "?hasFragmentProgram@Pass@Ogre@@QEBA_NXZ", g_api.pass_has_fp);
    ok &= ResolveExport(ogre_mod, "?getVertexProgramName@Pass@Ogre@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ", g_api.pass_get_vp_name);
    ok &= ResolveExport(ogre_mod, "?getFragmentProgramName@Pass@Ogre@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ", g_api.pass_get_fp_name);
    ok &= ResolveExport(ogre_mod, "?getNumTextureUnitStates@Pass@Ogre@@QEBAGXZ", g_api.pass_get_num_tus);
    ok &= ResolveExport(ogre_mod, "?getTextureUnitState@Pass@Ogre@@QEBAPEBVTextureUnitState@2@G@Z", g_api.pass_get_tus);
    ok &= ResolveExport(ogre_mod, "?getAlphaRejectFunction@Pass@Ogre@@QEBA?AW4CompareFunction@2@XZ", g_api.pass_get_alpha_reject_func);
    ok &= ResolveExport(ogre_mod, "?getAlphaRejectValue@Pass@Ogre@@QEBAEXZ", g_api.pass_get_alpha_reject_val);
    ok &= ResolveExport(ogre_mod, "?getLightingEnabled@Pass@Ogre@@QEBA_NXZ", g_api.pass_get_lighting_enabled);
    ok &= ResolveExport(ogre_mod, "?getDepthWriteEnabled@Pass@Ogre@@QEBA_NXZ", g_api.pass_get_depth_write_enabled);
    ok &= ResolveExport(ogre_mod, "?isTransparent@Pass@Ogre@@QEBA_NXZ", g_api.pass_is_transparent);
    ok &= ResolveExport(ogre_mod, "?getFogOverride@Pass@Ogre@@QEBA_NXZ", g_api.pass_get_fog_override);
    ok &= ResolveExport(ogre_mod, "?getFogMode@Pass@Ogre@@QEBA?AW4FogMode@2@XZ", g_api.pass_get_fog_mode);
    ok &= ResolveExport(ogre_mod, "?getFogColour@Pass@Ogre@@QEBAAEBVColourValue@2@XZ", g_api.pass_get_fog_colour);
    ok &= ResolveExport(ogre_mod, "?getFogStart@Pass@Ogre@@QEBAMXZ", g_api.pass_get_fog_start);
    ok &= ResolveExport(ogre_mod, "?getFogEnd@Pass@Ogre@@QEBAMXZ", g_api.pass_get_fog_end);
    ok &= ResolveExport(ogre_mod, "?getFogDensity@Pass@Ogre@@QEBAMXZ", g_api.pass_get_fog_density);

    ok &= ResolveExport(ogre_mod, "?getFogMode@SceneManager@Ogre@@UEBA?AW4FogMode@2@XZ", g_api.sm_get_fog_mode);
    ok &= ResolveExport(ogre_mod, "?getFogColour@SceneManager@Ogre@@UEBAAEBVColourValue@2@XZ", g_api.sm_get_fog_colour);
    ok &= ResolveExport(ogre_mod, "?getFogStart@SceneManager@Ogre@@UEBAMXZ", g_api.sm_get_fog_start);
    ok &= ResolveExport(ogre_mod, "?getFogEnd@SceneManager@Ogre@@UEBAMXZ", g_api.sm_get_fog_end);
    ok &= ResolveExport(ogre_mod, "?getFogDensity@SceneManager@Ogre@@UEBAMXZ", g_api.sm_get_fog_density);

    ok &= ResolveExport(ogre_mod, "?getName@TextureUnitState@Ogre@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ", g_api.tus_get_name);
    ok &= ResolveExport(ogre_mod, "?getTextureName@TextureUnitState@Ogre@@QEBAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@XZ", g_api.tus_get_texture_name);
    ok &= ResolveExport(ogre_mod, "?getTextureType@TextureUnitState@Ogre@@QEBA?AW4TextureType@2@XZ", g_api.tus_get_tex_type);
    ok &= ResolveExport(ogre_mod, "?getTextureCoordSet@TextureUnitState@Ogre@@QEBAIXZ", g_api.tus_get_coord_set);
    ok &= ResolveExport(ogre_mod, "?getNumFrames@TextureUnitState@Ogre@@QEBAIXZ", g_api.tus_get_num_frames);
    ok &= ResolveExport(ogre_mod, "?isBlank@TextureUnitState@Ogre@@QEBA_NXZ", g_api.tus_is_blank);
    ok &= ResolveExport(ogre_mod, "?hasViewRelativeTextureCoordinateGeneration@TextureUnitState@Ogre@@QEBA_NXZ", g_api.tus_has_view_rel_texgen);
    ok &= ResolveExport(ogre_mod, "?getTextureTransform@TextureUnitState@Ogre@@QEBAAEBVMatrix4@2@XZ", g_api.tus_get_tex_transform);
    ok &= ResolveExport(ogre_mod, "?getColourBlendMode@TextureUnitState@Ogre@@QEBAAEBVLayerBlendModeEx@2@XZ", g_api.tus_get_colour_blend);
    ok &= ResolveExport(ogre_mod, "?getAlphaBlendMode@TextureUnitState@Ogre@@QEBAAEBVLayerBlendModeEx@2@XZ", g_api.tus_get_alpha_blend);

    // Optional pass FP parameter + soft-particle blend/depth + companion texture resolution exports (don't fail Phase 3 if absent).
    ResolveExport(ogre_mod, kSymPassGetHash, g_api.pass_get_hash);
    ResolveExport(ogre_mod, "?getDepthCheckEnabled@Pass@Ogre@@QEBA_NXZ", g_api.pass_get_depth_check_enabled);
    ResolveExport(ogre_mod, "?getDepthFunction@Pass@Ogre@@QEBA?AW4CompareFunction@2@XZ", g_api.pass_get_depth_func);
    ResolveExport(ogre_mod, "?getSourceBlendFactor@Pass@Ogre@@QEBA?AW4SceneBlendFactor@2@XZ", g_api.pass_get_src_blend);
    ResolveExport(ogre_mod, "?getDestBlendFactor@Pass@Ogre@@QEBA?AW4SceneBlendFactor@2@XZ", g_api.pass_get_dst_blend);
    ResolveExport(ogre_mod, "?getFragmentProgramParameters@Pass@Ogre@@QEBA?AV?$SharedPtr@VGpuProgramParameters@Ogre@@@2@XZ", g_api.pass_get_fp_params);
    ResolveExport(ogre_mod, "?ms_Singleton@?$Singleton@VResourceGroupManager@Ogre@@@Ogre@@1PEAVResourceGroupManager@2@EA", g_api.rgm_singleton_ptr);
    ResolveExport(ogre_mod, "?ms_Singleton@?$Singleton@VTextureManager@Ogre@@@Ogre@@1PEAVTextureManager@2@EA", g_api.tex_mgr_singleton_ptr);
    ResolveExport(ogre_mod, "?resourceExistsInAnyGroup@ResourceGroupManager@Ogre@@QEAA_NAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z", g_api.rgm_exists_any);
    ResolveExport(ogre_mod, "?findGroupContainingResource@ResourceGroupManager@Ogre@@QEAAAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@AEBV34@@Z", g_api.rgm_find_group);
    ResolveExport(ogre_mod, "?load@TextureManager@Ogre@@UEAA?AVTexturePtr@2@AEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@0W4TextureType@2@HM_NW4PixelFormat@2@2@Z", g_api.tex_mgr_load);
    return ok;
}

}  // namespace

bool IsDynamicRainRecentlyObserved() {
    return g_level_rain_latched.load(std::memory_order_relaxed);
}

bool IsDesertSceneActive() {
    const uint64_t last = g_last_desert_tex_tick_ms.load(std::memory_order_relaxed);
    if (last == 0) return false;
    const uint64_t now = ::GetTickCount64();
    return (now >= last && (now - last) <= 3500ULL);
}

void NotifyMainSwapBuffersPresented() {
    g_main_present_seq.fetch_add(1ULL, std::memory_order_relaxed);
    const uintptr_t cur_level = GetActiveGameLevelPtr();
    uintptr_t tracked = g_warmup_level_ptr.load(std::memory_order_relaxed);
    uint32_t presents = g_warmup_presents.load(std::memory_order_relaxed);
    UpdateLevelPresentWarmup(cur_level, tracked, presents);
    g_warmup_level_ptr.store(tracked, std::memory_order_relaxed);
    g_warmup_presents.store(presents, std::memory_order_relaxed);
    RefreshPhase3FrameSnapshot();
}

void RefreshPhase3FrameSnapshot() {
    Phase3FrameSnapshot s{};
    s.valid = true;
    s.is_main_menu = IsMainMenuActive();
    s.is_warmed_up = IsCurrentLevelWarmedUp();
    s.is_desert = IsDesertSceneActive();
    s.ssr_enabled = IsP2SsrEnabled();
    s.enhance_enabled = g_runtime_enhance_enabled.load(std::memory_order_relaxed);
    s.af_scale = g_f11_enhance_enabled.load(std::memory_order_relaxed)
        ? (static_cast<float>((std::clamp)(g_f11_point_light_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
        : 0.0f;
    s.rim_scale = g_p0_rimlit_enhance_enabled.load(std::memory_order_relaxed)
        ? (static_cast<float>((std::clamp)(g_p0_rimlit_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
        : 0.0f;
    s.p3_scale = static_cast<float>((std::clamp)(g_phase3_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f;
    s.rain_wetness = GetEffectiveRainStrength();

    const float ibl_scale = (g_phase3_ibl_wrap_enabled.load(std::memory_order_relaxed) && !s.is_main_menu)
        ? (static_cast<float>((std::clamp)(g_phase3_ibl_wrap_strength_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
        : 0.0f;
    float tod_sky[3]{};
    ComputeContinuousTodSkyRgb(GetEffectiveTimeOfDayFloat(), s.is_desert, GetP2FilterPreset() == 2, tod_sky);
    s.ibl_sky[0] = tod_sky[0];
    s.ibl_sky[1] = tod_sky[1];
    s.ibl_sky[2] = tod_sky[2];
    s.ibl_sky[3] = ibl_scale;

    const bool curv_active = g_phase3_curvature_enabled.load(std::memory_order_relaxed) &&
                             s.is_warmed_up && !s.is_main_menu;
    s.curv_params[0] = curv_active
        ? (static_cast<float>((std::clamp)(g_phase3_curv_highlight_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
        : 0.0f;
    s.curv_params[1] = curv_active
        ? (static_cast<float>((std::clamp)(g_phase3_curv_crevice_pct.load(std::memory_order_relaxed), 0, 200)) * 0.01f)
        : 0.0f;
    s.curv_params[2] = curv_active ? 1.0f : 0.0f;
    s.curv_params[3] = 0.0f;
    s.sp_pct = GetP1SoftParticlesStrengthPct();
    s.present_seq = g_main_present_seq.load(std::memory_order_relaxed);

    g_frame_snap = s;
    g_frame_snap_seq.fetch_add(1ULL, std::memory_order_release);
}

void SetPhase3AuxRttScope(bool active) {
    t_in_aux_rtt = active;
}

bool IsCurrentLevelWarmedUp() {
    const uintptr_t cur_level = GetActiveGameLevelPtr();
    const uintptr_t tracked = g_warmup_level_ptr.load(std::memory_order_relaxed);
    const uint32_t presents = g_warmup_presents.load(std::memory_order_relaxed);
    return IsLevelPresentWarmupReady(cur_level, tracked, presents);
}

ActiveLayoutKind GetActiveLayoutKind() {
    return static_cast<ActiveLayoutKind>(g_active_layout_kind.load(std::memory_order_relaxed));
}

uint64_t GetMainPresentSeq() {
    return g_main_present_seq.load(std::memory_order_relaxed);
}

uint64_t GetLastMainMenuPresentSeq() {
    return g_last_main_menu_present_seq.load(std::memory_order_relaxed);
}

bool IsMainMenuActive() {
    const uintptr_t cur_level = GetActiveGameLevelPtr();
    const bool log_hooked = g_ogre_log_hooked.load(std::memory_order_relaxed);
    const ActiveLayoutKind layout_kind = GetActiveLayoutKind();
    const uint64_t cur_seq = g_main_present_seq.load(std::memory_order_relaxed);
    const uint64_t last_menu_seq = g_last_main_menu_present_seq.load(std::memory_order_relaxed);
    return EvaluateMainMenuActiveState(cur_level, log_hooked, layout_kind, cur_seq, last_menu_seq);
}

float UpdateRainWetnessPerFrame() {
    static uintptr_t s_last_level = 0;
    static float s_wetness = 0.0f;
    static auto s_last_frame = std::chrono::steady_clock::now();

    const auto now = std::chrono::steady_clock::now();
    float dt = std::chrono::duration<float>(now - s_last_frame).count();
    s_last_frame = now;
    dt = (std::clamp)(dt, 0.0f, 0.1f);

    const uintptr_t cur_level_ptr = GetActiveGameLevelPtr();
    const bool is_desert_or_menu = IsDesertSceneActive() || IsMainMenuActive();
    const bool ui_enabled = IsWeatherRainEnabled();

    // 1. 切图 / 进沙漠 / 主菜单 / 关闭开关 -> 瞬间清零，绝不把雨带进干燥地牢！
    if (!ui_enabled || is_desert_or_menu || cur_level_ptr == 0 || cur_level_ptr != s_last_level) {
        s_last_level = cur_level_ptr;
        s_wetness = 0.0f;
        g_level_rain_latched.store(false, std::memory_order_relaxed);
        g_last_rain_confirmed_ms.store(0, std::memory_order_relaxed);
        g_frame_rain_hits.store(0, std::memory_order_relaxed);
        g_effective_rain_strength.store(0.0f, std::memory_order_relaxed);
        return 0.0f;
    }

    // 2. 严进确认下雨：
    //    一旦在当前关卡确认过下雨（通过严格门槛写入 g_last_rain_confirmed_ms，或已有雨且抓到帧粒子），
    //    立刻将当前关卡锁定为下雨关卡！
    const uint32_t frame_hits = g_frame_rain_hits.exchange(0, std::memory_order_relaxed);
    const uint64_t last_ms = g_last_rain_confirmed_ms.load(std::memory_order_relaxed);

    if (last_ms > 0 || (s_wetness > 0.1f && frame_hits >= 1)) {
        g_level_rain_latched.store(true, std::memory_order_relaxed);
    }

    // 3. 同图锁定状态（彻底解决火炬2移动时引擎静默掐断雨滴粒子发射导致水坑消失的问题）：
    //    只要当前关卡锁定了下雨，人物奔跑移动时绝不超时消失，平滑积水到满值 (1.0f)；
    //    换图/进洞穴/进沙漠/退主菜单时由上方第 1 步直接 0ms 瞬间清零。
    if (g_level_rain_latched.load(std::memory_order_relaxed)) {
        s_wetness = (std::min)(1.0f, s_wetness + dt * 0.33f);  // ~3 秒慢慢积水
    } else {
        s_wetness = (std::max)(0.0f, s_wetness - dt * 0.125f); // ~8 秒柔和蒸发
    }

    // 缩放到用户滑条强度 (0..200%)
    const float strength_pct = static_cast<float>(GetWeatherRainStrengthPct());
    const float eff = s_wetness * ((std::clamp)(strength_pct * 0.01f, 0.0f, 2.0f));
    g_effective_rain_strength.store(eff, std::memory_order_relaxed);
    return eff;
}

float GetEffectiveRainStrength() {
    return g_effective_rain_strength.load(std::memory_order_relaxed);
}

bool InstallPhase3ScenePipeline(void* d3d11_base, void* ogre_main_base, Phase3LogFn logger) {
    g_log = logger;
    if (!d3d11_base || !ogre_main_base) {
        return false;
    }
    ResetPassDiagSlots();

    g_toggles.diff_pass = !EnvFlagIsOne("TL2_P3_DISABLE_DIFF");
    g_toggles.skinned_diff = !EnvFlagIsOne("TL2_P3_DISABLE_SKIN");
    g_toggles.light_pass = !EnvFlagIsOne("TL2_P3_DISABLE_LIGHT");
    g_toggles.rim_lit = !EnvFlagIsOne("TL2_P3_DISABLE_RIM");
    g_runtime_enhance_enabled.store(!EnvFlagIsOne("TL2_B_DISABLE_ENHANCE"), std::memory_order_relaxed);
    g_f11_enhance_enabled.store(!EnvFlagIsOne("TL2_B_DISABLE_F11"), std::memory_order_relaxed);
    g_p2_filter_preset.store(ResolveInitialP2Preset(), std::memory_order_relaxed);
    g_p2_bloom_last_tick_ms.store(0, std::memory_order_relaxed);
    g_p2_fxaa_last_tick_ms.store(0, std::memory_order_relaxed);

    auto* ogre_mod = static_cast<HMODULE>(ogre_main_base);
    const bool ogre_exports_ok = ResolveAllOgreExports(ogre_mod);
    if (!ogre_exports_ok && g_log) {
        g_log("[RouteB][Phase3] FAILED resolving one or more OgreMain.dll exports; keeping D3D11 FixedFunc repairs active");
    }

    // Install D3D11 FixedFunc shader repairs (missing COLOR0 vCol fix, soft particles, manual blend
    // uniforms) independently of SceneManager::_setPass so vanilla D3D11 UI defects never re-emerge
    // even if an Ogre-side hook fails on a future update.
    void* shader_src_target = ResolveCodeTarget(
        d3d11_base, kRvaGetFixedFuncShaderSource, kExpectedGetShaderSource, sizeof(kExpectedGetShaderSource),
        kScanGetShaderSource, nullptr, sizeof(kScanGetShaderSource));
    void* orig_shader_src = nullptr;
    const bool shader_src_ok = shader_src_target && g_detour_get_shader_src.Install(
        shader_src_target,
        kExpectedGetShaderSource,
        sizeof(kExpectedGetShaderSource),
        reinterpret_cast<void*>(&HookGetFixedFuncShaderSource),
        &orig_shader_src);
    if (shader_src_ok) {
        g_orig_get_shader_src = reinterpret_cast<GetFfShaderSourceFn>(orig_shader_src);
    } else if (g_log) {
        g_log("[RouteB][Phase3] FAILED detour on Hlsl4FixedFuncEmuShaderGenerator::getShaderSource");
    }

    const bool ff_manual_ok = InstallFixedFuncManualUniforms(d3d11_base, g_log);

    void* set_ff_target = ResolveCodeTarget(
        d3d11_base, kRvaSetFixedFuncParams, kExpectedSetFfParams, sizeof(kExpectedSetFfParams),
        kScanSetFfParams, nullptr, sizeof(kScanSetFfParams));
    void* orig_ff_params = nullptr;
    const bool set_ff_ok = set_ff_target && g_detour_set_ff_params.Install(
        set_ff_target,
        kExpectedSetFfParams,
        sizeof(kExpectedSetFfParams),
        reinterpret_cast<void*>(&HookSetFixedFuncProgramsParameters),
        &orig_ff_params);
    if (set_ff_ok) {
        g_orig_set_ff_params = reinterpret_cast<SetFfProgramsParamsFn>(orig_ff_params);
    } else if (g_log) {
        g_log("[RouteB][Phase3] FAILED detour on setFixedFuncProgramsParameters");
    }

    void* sampler_target = ResolveCodeTarget(
        d3d11_base, kRvaGetOrCreateSamplerState, kExpectedGetSamplerState, sizeof(kExpectedGetSamplerState),
        kScanGetSamplerState, nullptr, sizeof(kScanGetSamplerState));
    void* orig_get_sampler = nullptr;
    const bool sampler_hook_ok = sampler_target && g_detour_get_sampler.Install(
        sampler_target,
        kExpectedGetSamplerState,
        sizeof(kExpectedGetSamplerState),
        reinterpret_cast<void*>(&HookD3D11GetOrCreateSamplerState),
        &orig_get_sampler);
    if (sampler_hook_ok) {
        g_orig_get_sampler = reinterpret_cast<GetOrCreateSamplerStateFn>(orig_get_sampler);
    } else if (g_log) {
        g_log("[RouteB][Phase3] WARNING: Failed detour on D3D11 sampler cache; 16x AF disabled.");
    }
    g_sampler_hooked.store(sampler_hook_ok, std::memory_order_relaxed);

    const bool srv_hook_ok = InstallRenderBindSrvsStub(d3d11_base);
    const bool water_draw_ok = InstallRenderDrawStubs(d3d11_base);
    if (!water_draw_ok && g_log) {
        g_log("[RouteB][Phase3] WARNING: Failed inline patch on D3D11RenderSystem::_render draw calls; water SSR depth disabled.");
    }

    bool set_pass_ok = false;
    if (ogre_exports_ok && shader_src_ok && set_ff_ok) {
        void* set_pass_target = reinterpret_cast<void*>(::GetProcAddress(ogre_mod, kSymSceneMgrSetPass));
        void* orig_set_pass = nullptr;
        set_pass_ok = set_pass_target && g_detour_set_pass.Install(
            set_pass_target,
            kExpectedSetPass,
            sizeof(kExpectedSetPass),
            reinterpret_cast<void*>(&HookSceneManagerSetPass),
            &orig_set_pass);
        if (set_pass_ok) {
            g_orig_set_pass = reinterpret_cast<SceneMgrSetPassFn>(orig_set_pass);
            EnsureSharedPerFrameLighting();
        } else if (g_log) {
            g_log("[RouteB][Phase3] FAILED detour on Ogre::SceneManager::_setPass (addr=%p)", set_pass_target);
        }
    }

    void* ogre_log_target = reinterpret_cast<void*>(::GetProcAddress(ogre_mod, kSymOgreLogMessage));
    void* orig_ogre_log = nullptr;
    const bool ogre_log_ok = ogre_log_target && g_detour_ogre_log.Install(
        ogre_log_target,
        kExpectedOgreLogMessage,
        sizeof(kExpectedOgreLogMessage),
        reinterpret_cast<void*>(&HookOgreLogMessage),
        &orig_ogre_log);
    if (ogre_log_ok) {
        g_orig_ogre_log = reinterpret_cast<OgreLogMessageFn>(orig_ogre_log);
    } else if (g_log) {
        g_log("[RouteB][Phase3] WARNING: Failed detour on Ogre::Log::logMessage (addr=%p); falling back to present-seq menu detection.", ogre_log_target);
    }
    g_ogre_log_hooked.store(ogre_log_ok, std::memory_order_relaxed);

    void* pass_dtor_target = reinterpret_cast<void*>(::GetProcAddress(ogre_mod, kSymPassDtor));
    void* orig_pass_dtor = nullptr;
    const bool pass_dtor_ok = pass_dtor_target && g_detour_pass_dtor.Install(
        pass_dtor_target,
        kExpectedPassDtor,
        sizeof(kExpectedPassDtor),
        reinterpret_cast<void*>(&HookPassDtor),
        &orig_pass_dtor);
    if (pass_dtor_ok) {
        g_orig_pass_dtor = reinterpret_cast<PassDtorFn>(orig_pass_dtor);
    } else if (g_log) {
        g_log("[RouteB][Phase3] WARNING: Failed detour on Ogre::Pass::~Pass (addr=%p); PassFastCache disabled.", pass_dtor_target);
    }
    g_pass_dtor_hooked.store(pass_dtor_ok, std::memory_order_release);

    g_hooked.store(set_pass_ok, std::memory_order_relaxed);
    if (g_log) {
        g_log(
            "[RouteB][Phase3] Scene pipeline status (setPass=%d passCache=%d ogreLog=%d getSrc=%d setFF=%d ffManual=%d normSpecSrv=%d waterDraw=%d samplerAF=%d diff=%d skin=%d light=%d rim=%d f11=%s)",
            set_pass_ok ? 1 : 0,
            pass_dtor_ok ? 1 : 0,
            ogre_log_ok ? 1 : 0,
            shader_src_ok ? 1 : 0,
            set_ff_ok ? 1 : 0,
            ff_manual_ok ? 1 : 0,
            srv_hook_ok ? 1 : 0,
            water_draw_ok ? 1 : 0,
            sampler_hook_ok ? 1 : 0,
            g_toggles.diff_pass ? 1 : 0,
            g_toggles.skinned_diff ? 1 : 0,
            g_toggles.light_pass ? 1 : 0,
            g_toggles.rim_lit ? 1 : 0,
            g_f11_enhance_enabled.load(std::memory_order_relaxed) ? "ON" : "OFF");
    }
    return set_pass_ok;
}

void RemovePhase3ScenePipeline() {
    g_pass_observer.store(nullptr, std::memory_order_release);
    g_hooked.store(false, std::memory_order_relaxed);
    g_sampler_hooked.store(false, std::memory_order_relaxed);
    g_ogre_log_hooked.store(false, std::memory_order_relaxed);
    g_pass_dtor_hooked.store(false, std::memory_order_release);
    BumpAllPassBucketEpochs();
    g_frame_snap = {};
    t_in_aux_rtt = false;
    g_active_layout_kind.store(static_cast<int>(ActiveLayoutKind::Unknown), std::memory_order_relaxed);
    g_main_present_seq.store(1ULL, std::memory_order_relaxed);
    g_last_main_menu_present_seq.store(0ULL, std::memory_order_relaxed);
    g_warmup_level_ptr.store(0, std::memory_order_relaxed);
    g_warmup_presents.store(0, std::memory_order_relaxed);
    SetActiveExplicitPsForwardTarget(0);
    g_active_binding = {};

    g_detour_get_sampler.Remove();
    g_orig_get_sampler = nullptr;
    g_patch_render_draw.Remove();
    g_patch_render_draw_indexed.Remove();
    g_patch_render_bind_srvs.Remove();
    g_active_soft_particle = {};
    g_last_bound_soft_particle_mode.store(0, std::memory_order_relaxed);
    ClearCompanionCache();
    RemoveFixedFuncManualUniforms();
    g_detour_set_ff_params.Remove();
    g_detour_get_shader_src.Remove();
    g_detour_ogre_log.Remove();
    g_orig_ogre_log = nullptr;
    g_detour_pass_dtor.Remove();
    g_orig_pass_dtor = nullptr;
    g_detour_set_pass.Remove();

    for (auto& slot : g_slots) {
        ReleaseOgreSharedPtr(slot.params_sp);
        ReleaseOgreSharedPtr(slot.resource_sp);
        slot.delegate = 0;
        slot.offsets = {};
        slot.ready = false;
        slot.attempted = false;
    }
    ReleaseOgreSharedPtr(g_shared_per_frame_sp);
    g_shared_params_init_done = false;
    g_shared_params_ready = false;
}

Phase3Stats GetPhase3Stats() {
    Phase3Stats s{};
    s.setpass_calls = g_setpass_calls.load(std::memory_order_relaxed);
    s.diffpass_opaque_binds = g_diffpass_opaque_binds.load(std::memory_order_relaxed);
    s.diffpass_alpha_binds = g_diffpass_alpha_binds.load(std::memory_order_relaxed);
    s.skinned_diff_binds = g_skinned_diff_binds.load(std::memory_order_relaxed);
    s.lightpass_binds = g_lightpass_binds.load(std::memory_order_relaxed);
    s.rimlit_2d_binds = g_rimlit_2d_binds.load(std::memory_order_relaxed);
    s.rimlit_cube_binds = g_rimlit_cube_binds.load(std::memory_order_relaxed);
    s.rimlit_3cube_binds = g_rimlit_3cube_binds.load(std::memory_order_relaxed);
    s.vs_texcoord_injections = g_vs_texcoord_injections.load(std::memory_order_relaxed);
    s.vs_missing_vcol_fixes = g_vs_missing_vcol_fixes.load(std::memory_order_relaxed);
    s.ff_explicit_syncs = g_ff_explicit_syncs.load(std::memory_order_relaxed);
    s.sampler_hook_calls = g_sampler_hook_calls.load(std::memory_order_relaxed);
    s.sampler_af_upgrades = g_sampler_af_upgrades.load(std::memory_order_relaxed);
    s.p1_soft_shader_patches = g_p1_soft_shader_patches.load(std::memory_order_relaxed);
    s.p1_soft_particle_binds = g_p1_soft_particle_binds.load(std::memory_order_relaxed);
    s.pass_cache_hits = g_pass_cache_hits.load(std::memory_order_relaxed);
    s.pass_cache_misses = g_pass_cache_misses.load(std::memory_order_relaxed);
    s.hooked = g_hooked.load(std::memory_order_relaxed);
    s.sampler_hooked = g_sampler_hooked.load(std::memory_order_relaxed);
    s.shared_params_ready = g_shared_params_ready;
    return s;
}

void LogPhase3PassDiagnostics(Phase3LogFn logger) {
    if (!logger) {
        return;
    }

    struct SkipEntry {
        uint64_t hits = 0;
        const char* name = nullptr;
    };
    SkipEntry skip_entries[kSkipReasonCount]{};
    size_t skip_entry_count = 0;
    uint64_t matched_hits = g_skip_reason_hits[0].load(std::memory_order_relaxed);
    for (size_t i = 1; i < kSkipReasonCount; ++i) {
        const uint64_t h = g_skip_reason_hits[i].load(std::memory_order_relaxed);
        if (h > 0) {
            skip_entries[skip_entry_count++] = {h, SkipReasonName(static_cast<SkipReason>(i))};
        }
    }
    std::sort(skip_entries, skip_entries + skip_entry_count, [](const SkipEntry& a, const SkipEntry& b) {
        return a.hits > b.hits;
    });

    char summary_buf[768]{};
    int pos = std::snprintf(
        summary_buf,
        sizeof(summary_buf),
        "ok=%llu",
        static_cast<unsigned long long>(matched_hits));
    for (size_t i = 0; i < skip_entry_count && pos > 0 && static_cast<size_t>(pos) + 32 < sizeof(summary_buf); ++i) {
        pos += std::snprintf(
            summary_buf + pos,
            sizeof(summary_buf) - static_cast<size_t>(pos),
            " %s=%llu",
            skip_entries[i].name,
            static_cast<unsigned long long>(skip_entries[i].hits));
    }
    logger("[RouteB][Phase3][SkipSummary] %s", summary_buf);
    logger("[RouteB][Phase3][Companion] enabled=%d cache=%zu normHits=%llu specHits=%llu drawBinds=%llu ogreLogSkip=%llu",
           IsCompanionLookupEnabled() ? 1 : 0,
           g_companion_cache.size(),
           static_cast<unsigned long long>(g_companion_norm_hits.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_companion_spec_hits.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_companion_draw_binds.load(std::memory_order_relaxed)),
           static_cast<unsigned long long>(g_ogre_log_suppressed.load(std::memory_order_relaxed)));

    struct Row {
        uint64_t hits = 0;
        bool skipped = false;
        const char* summary = nullptr;
    };
    Row rows[kMaxPassDiagSlots]{};
    size_t count = 0;

    ::AcquireSRWLockShared(&g_diag_lock);
    for (const auto& slot : g_diag_slots) {
        const uint64_t h = slot.hits.load(std::memory_order_relaxed);
        if (slot.key.load(std::memory_order_relaxed) != 0 && h > 0 && slot.summary[0] != '\0') {
            rows[count++] = {h, slot.skipped, slot.summary};
        }
    }
    std::sort(rows, rows + count, [](const Row& a, const Row& b) { return a.hits > b.hits; });

    size_t matched_logged = 0;
    size_t skipped_logged = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!rows[i].skipped && matched_logged < 16) {
            logger("[RouteB][Phase3][PassDiag] hits=%llu %s",
                   static_cast<unsigned long long>(rows[i].hits),
                   rows[i].summary);
            ++matched_logged;
        } else if (rows[i].skipped && skipped_logged < 32) {
            logger("[RouteB][Phase3][PassDiag] hits=%llu %s",
                   static_cast<unsigned long long>(rows[i].hits),
                   rows[i].summary);
            ++skipped_logged;
        }
        if (matched_logged >= 16 && skipped_logged >= 32) {
            break;
        }
    }
    ::ReleaseSRWLockShared(&g_diag_lock);
}

void SetPhase3RuntimeEnhanceEnabled(bool enabled) {
    g_runtime_enhance_enabled.store(enabled, std::memory_order_relaxed);
}

bool IsPhase3RuntimeEnhanceEnabled() {
    return g_runtime_enhance_enabled.load(std::memory_order_relaxed);
}

bool TogglePhase3RuntimeEnhance() {
    bool expected = g_runtime_enhance_enabled.load(std::memory_order_relaxed);
    while (!g_runtime_enhance_enabled.compare_exchange_weak(expected, !expected, std::memory_order_relaxed)) {
    }
    return !expected;
}

void SetF11VisualEnhanceEnabled(bool enabled) {
    g_f11_enhance_enabled.store(enabled, std::memory_order_relaxed);
}

bool IsF11VisualEnhanceEnabled() {
    return g_f11_enhance_enabled.load(std::memory_order_relaxed);
}

bool ToggleF11VisualEnhance() {
    bool expected = g_f11_enhance_enabled.load(std::memory_order_relaxed);
    while (!g_f11_enhance_enabled.compare_exchange_weak(expected, !expected, std::memory_order_relaxed)) {
    }
    return !expected;
}

void SetP0RimLitEnhanceEnabled(bool enabled) {
    g_p0_rimlit_enhance_enabled.store(enabled, std::memory_order_relaxed);
}

bool IsP0RimLitEnhanceEnabled() {
    return g_p0_rimlit_enhance_enabled.load(std::memory_order_relaxed);
}

bool ToggleP0RimLitEnhance() {
    bool expected = g_p0_rimlit_enhance_enabled.load(std::memory_order_relaxed);
    while (!g_p0_rimlit_enhance_enabled.compare_exchange_weak(expected, !expected, std::memory_order_relaxed)) {
    }
    return !expected;
}

void SetP2FilterPreset(int preset) {
    const int clamped = (preset < 0 || preset > 2) ? 0 : preset;
    g_p2_filter_preset.store(clamped, std::memory_order_relaxed);
}

int GetP2FilterPreset() {
    return g_p2_filter_preset.load(std::memory_order_relaxed);
}

int CycleP2FilterPreset() {
    int cur = g_p2_filter_preset.load(std::memory_order_relaxed);
    int next = 0;
    do {
        next = (cur + 1) % 3;
    } while (!g_p2_filter_preset.compare_exchange_weak(cur, next, std::memory_order_relaxed));
    return next;
}

const char* P2FilterPresetName(int preset) {
    switch (preset) {
        case 1: return "HOB";
        case 2: return "DRK";
        default: return "OFF";
    }
}

void SetPhase3StrengthPct(int pct) {
    g_phase3_strength_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetPhase3StrengthPct() {
    return (std::clamp)(g_phase3_strength_pct.load(std::memory_order_relaxed), 0, 200);
}

void SetF11PointLightStrengthPct(int pct) {
    g_f11_point_light_strength_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetF11PointLightStrengthPct() {
    return (std::clamp)(g_f11_point_light_strength_pct.load(std::memory_order_relaxed), 0, 200);
}

void SetP0RimLitStrengthPct(int pct) {
    g_p0_rimlit_strength_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetP0RimLitStrengthPct() {
    return (std::clamp)(g_p0_rimlit_strength_pct.load(std::memory_order_relaxed), 0, 200);
}

void SetP2FilterStrengthPct(int pct) {
    g_p2_filter_strength_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetP2FilterStrengthPct() {
    return (std::clamp)(g_p2_filter_strength_pct.load(std::memory_order_relaxed), 0, 200);
}

void SetPhase3IblWrapEnabled(bool enabled) {
    g_phase3_ibl_wrap_enabled.store(enabled, std::memory_order_relaxed);
}

bool IsPhase3IblWrapEnabled() {
    return g_phase3_ibl_wrap_enabled.load(std::memory_order_relaxed);
}

bool TogglePhase3IblWrap() {
    bool expected = g_phase3_ibl_wrap_enabled.load(std::memory_order_relaxed);
    while (!g_phase3_ibl_wrap_enabled.compare_exchange_weak(expected, !expected, std::memory_order_relaxed)) {
    }
    return !expected;
}

void SetPhase3IblWrapStrengthPct(int pct) {
    g_phase3_ibl_wrap_strength_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetPhase3IblWrapStrengthPct() {
    return (std::clamp)(g_phase3_ibl_wrap_strength_pct.load(std::memory_order_relaxed), 0, 200);
}

void SetPhase3CurvatureEnabled(bool enabled) {
    g_phase3_curvature_enabled.store(enabled, std::memory_order_relaxed);
}

bool IsPhase3CurvatureEnabled() {
    return g_phase3_curvature_enabled.load(std::memory_order_relaxed);
}

bool TogglePhase3Curvature() {
    bool expected = g_phase3_curvature_enabled.load(std::memory_order_relaxed);
    while (!g_phase3_curvature_enabled.compare_exchange_weak(expected, !expected, std::memory_order_relaxed)) {
    }
    return !expected;
}

void SetPhase3CurvHighlightPct(int pct) {
    g_phase3_curv_highlight_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetPhase3CurvHighlightPct() {
    return (std::clamp)(g_phase3_curv_highlight_pct.load(std::memory_order_relaxed), 0, 200);
}

void SetPhase3CurvCrevicePct(int pct) {
    g_phase3_curv_crevice_pct.store((std::clamp)(pct, 0, 200), std::memory_order_relaxed);
}

int GetPhase3CurvCrevicePct() {
    return (std::clamp)(g_phase3_curv_crevice_pct.load(std::memory_order_relaxed), 0, 200);
}

bool WasP2PostShaderSeenRecently() {
    const uint64_t now_ms = ::GetTickCount64();
    const uint64_t bloom_ms = g_p2_bloom_last_tick_ms.load(std::memory_order_relaxed);
    const uint64_t fxaa_ms = g_p2_fxaa_last_tick_ms.load(std::memory_order_relaxed);
    if (bloom_ms != 0 && (now_ms - bloom_ms) < 250ULL) {
        return true;
    }
    if (fxaa_ms != 0 && (now_ms - fxaa_ms) < 250ULL) {
        return true;
    }
    return false;
}

bool ConsumeFrameWaterPassHint() {
    return g_frame_water_pass_hint.exchange(false, std::memory_order_relaxed);
}

void SetPhase3PassObserver(Phase3PassObserverFn observer) {
    g_pass_observer.store(observer, std::memory_order_release);
}

}  // namespace routeb
