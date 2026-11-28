#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

#include "..\src\route_c_d3d11.h"

namespace {

using PluginFn = void (*)();
using VerifyRouteCShadersFn = bool (*)();
using ConfigPanelSelfTestFn = int (*)();

constexpr uint8_t kExpectedRenderScene[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18};
constexpr uint8_t kExpectedFireQueue[15] = {
    0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x48, 0x89, 0x74, 0x24, 0x20};

static_assert(sizeof(routeb::CbAoParams) == 224, "CbAoParams must be 224 bytes");
static_assert(alignof(routeb::CbAoParams) == 16, "CbAoParams must be 16-byte aligned");
static_assert(offsetof(routeb::CbAoParams, proj_xy) == 0, "b0[0] mismatch");
static_assert(offsetof(routeb::CbAoParams, proj_z_fade) == 16, "b0[1] mismatch");
static_assert(offsetof(routeb::CbAoParams, vp_rect) == 32, "b0[2] mismatch");
static_assert(offsetof(routeb::CbAoParams, vp_clamp) == 48, "b0[3] mismatch");
static_assert(offsetof(routeb::CbAoParams, ao_params) == 64, "b0[4] mismatch");
static_assert(offsetof(routeb::CbAoParams, blur_and_mode) == 80, "b0[5] mismatch");
static_assert(offsetof(routeb::CbAoParams, sscs_params) == 96, "b0[6] mismatch");
static_assert(offsetof(routeb::CbAoParams, sscs_key_and_range) == 112, "b0[7] mismatch");
static_assert(offsetof(routeb::CbAoParams, aerial_fog_params) == 128, "b0[8] mismatch");
static_assert(offsetof(routeb::CbAoParams, view_up_and_water) == 144, "b0[9] mismatch");
static_assert(offsetof(routeb::CbAoParams, inv_view_row0) == 160, "b0[10] mismatch");
static_assert(offsetof(routeb::CbAoParams, inv_view_row2) == 176, "b0[11] mismatch");
static_assert(offsetof(routeb::CbAoParams, ink_params0) == 192, "b0[12] mismatch");
static_assert(offsetof(routeb::CbAoParams, ink_params1) == 208, "b0[13] mismatch");

float RawToLinearDistCpu(float z_ndc, float p22, float p23) {
    const float denom = (std::min)(z_ndc + p22, -1e-6f);
    return p23 / denom;
}

bool TestProjectionMathBoundaries() {
    // Verified TL2 C0 runtime projection parameters (near=1.0, far=99.25).
    const float n = 1.0f;
    const float f = 99.25f;
    const float p00 = 1.8133f;
    const float p11 = 3.1716f;
    const float p02 = 0.0025f;  // include non-zero asymmetric offset test
    const float p12 = -0.0015f;
    const float p22 = -f / (f - n);
    const float p23 = -(f * n) / (f - n);

    const float d_near = RawToLinearDistCpu(0.0f, p22, p23);
    const float d_far = RawToLinearDistCpu(1.0f, p22, p23);
    if (std::fabs(d_near - n) > 1e-4f || std::fabs(d_far - f) > 1e-2f) {
        std::printf("FAILED near/far linearization check: d_near=%.6f d_far=%.6f\n", d_near, d_far);
        return false;
    }

    // Sub-viewport roundtrip with non-zero origin (left=120, top=60, w=1342, h=960).
    const float vp_x = 120.0f, vp_y = 60.0f, vp_w = 1342.0f, vp_h = 960.0f;
    const float px = 713.5f, py = 540.5f;
    const float true_d = 28.5f;
    const float z_ndc = -p22 + p23 / true_d;
    const float u = (px - vp_x) / vp_w;
    const float v = (py - vp_y) / vp_h;
    const float x_ndc = u * 2.0f - 1.0f;
    const float y_ndc = 1.0f - v * 2.0f;

    const float rec_d = RawToLinearDistCpu(z_ndc, p22, p23);
    const float x_vs = rec_d * (x_ndc + p02) / p00;
    const float y_vs = rec_d * (y_ndc + p12) / p11;
    const float z_vs = -rec_d;

    const float reproj_x_ndc = (p00 * x_vs) / (-z_vs) - p02;
    const float reproj_y_ndc = (p11 * y_vs) / (-z_vs) - p12;
    const float reproj_px = vp_x + (0.5f + 0.5f * reproj_x_ndc) * vp_w;
    const float reproj_py = vp_y + (0.5f - 0.5f * reproj_y_ndc) * vp_h;

    if (std::fabs(rec_d - true_d) > 1e-4f ||
        std::fabs(reproj_px - px) > 1e-3f ||
        std::fabs(reproj_py - py) > 1e-3f) {
        std::printf("FAILED asymmetric VS roundtrip: d=%.5f px=%.4f py=%.4f\n", rec_d, reproj_px, reproj_py);
        return false;
    }

    // Infinite far plane clamping check (denom cannot divide by zero or go NaN).
    const float d_inf = RawToLinearDistCpu(1.0f, -1.0f, -1.0f);
    if (!std::isfinite(d_inf) || d_inf <= 0.0f) {
        std::printf("FAILED infinite far clamp: d_inf=%.6f\n", d_inf);
        return false;
    }
    return true;
}

float SmoothstepCpu(float e0, float e1, float x) {
    const float t = (std::clamp)((x - e0) / (std::max)(e1 - e0, 1e-6f), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

bool TestProjectiveInkMath() {
    // Verified TL2 perspective camera parameters (near=1.0, far=99.25)
    const float n = 1.0f;
    const float f = 99.25f;
    const float p22 = -f / (f - n);
    const float p23 = -(f * n) / (f - n);
    const float inv_p23 = 1.0f / std::fabs(p23);

    auto linear_to_ndc = [&](float d) { return -p22 + p23 / d; };
    auto eval_sil = [&](float zA, float zB, float zC, float dC) {
        const float ndc_to_m = dC * dC * inv_p23;
        const float sil_lo = (std::max)(0.11f, 0.0055f * dC);
        const float sil_hi = sil_lo * 2.6f;
        const float r_m = 0.5f * ((zA - zC) + (zB - zC)) * ndc_to_m;
        return SmoothstepCpu(sil_lo, sil_hi, r_m);
    };

    // 1. Flat sloped plane (80 deg grazing wall): projective 2nd-diff MUST be ~0
    {
        const float dC = 25.0f;
        const float inv_dC = 1.0f / dC;
        const float slope_80 = 0.0045f;
        const float sil = eval_sil(
            linear_to_ndc(1.0f / (inv_dC - slope_80)),
            linear_to_ndc(1.0f / (inv_dC + slope_80)),
            linear_to_ndc(dC),
            dC);
        if (sil > 1e-4f) {
            std::printf("FAILED ink sloped-plane invariance: sil=%.4f\n", sil);
            return false;
        }
    }

    // 2. Modular 4cm terrain tile seam rejected; 85cm silhouette hits foreground ONLY (zero double-line)
    {
        const float dC = 25.0f;
        const float seam_sil = eval_sil(linear_to_ndc(dC), linear_to_ndc(dC + 0.04f), linear_to_ndc(dC), dC);
        if (seam_sil > 1e-4f) {
            std::printf("FAILED ink 4cm tile seam rejection: sil=%.4f\n", seam_sil);
            return false;
        }
        const float fg_sil = eval_sil(linear_to_ndc(dC), linear_to_ndc(dC + 0.85f), linear_to_ndc(dC), dC);
        if (fg_sil < 0.85f) {
            std::printf("FAILED ink foreground silhouette: sil=%.4f\n", fg_sil);
            return false;
        }
        const float bg_sil = eval_sil(linear_to_ndc(25.0f), linear_to_ndc(25.85f), linear_to_ndc(25.85f), 25.85f);
        if (bg_sil > 1e-4f) {
            std::printf("FAILED ink background zero-halo: sil=%.4f\n", bg_sil);
            return false;
        }
    }

    // 3. True Dual-Source alpha-blend ink preserves visible hue even on dark/complementary red hood
    {
        auto blend_channel = [](float dst, float ink, float alpha) {
            return dst * (1.0f - alpha) + ink * alpha;
        };
        const float cases[3][7] = {
            // dstR, dstG, dstB, inkR, inkG, inkB, alpha
            {0.70f, 0.12f, 0.10f, 0.07f, 0.18f, 0.40f, 0.95f},  // Red hood + Cool Indigo
            {0.30f, 0.30f, 0.34f, 0.36f, 0.15f, 0.06f, 0.95f},  // Grey steel + Warm Sepia
            {0.70f, 0.12f, 0.10f, 0.03f, 0.03f, 0.04f, 0.95f},  // Red hood + Charcoal
        };
        for (int i = 0; i < 3; ++i) {
            const float out_r = blend_channel(cases[i][0], cases[i][3], cases[i][6]);
            const float out_g = blend_channel(cases[i][1], cases[i][4], cases[i][6]);
            const float out_b = blend_channel(cases[i][2], cases[i][5], cases[i][6]);
            if (i == 0 && (out_b < 0.35f || out_b <= out_r * 2.5f || out_g < 0.15f)) {
                std::printf("FAILED true-color indigo ink blend: out=(%.3f, %.3f, %.3f)\n", out_r, out_g, out_b);
                return false;
            }
            if (i == 1 && (out_r < 0.32f || out_r <= out_b * 3.0f || out_g < 0.14f)) {
                std::printf("FAILED true-color sepia ink blend: out=(%.3f, %.3f, %.3f)\n", out_r, out_g, out_b);
                return false;
            }
            if (i == 2 && (out_r > 0.08f || out_g > 0.05f || out_b > 0.05f)) {
                std::printf("FAILED charcoal ink blend: out=(%.3f, %.3f, %.3f)\n", out_r, out_g, out_b);
                return false;
            }
        }
    }
    return true;
}

std::string ReadWholeLog(const char* path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

}  // namespace

int main() {
    if (!TestProjectionMathBoundaries()) {
        return 10;
    }
    if (!TestProjectiveInkMath()) {
        return 11;
    }

    ::SetDllDirectoryW(LR"(H:\Steam\steamapps\Common\Torchlight II)");
    ::SetCurrentDirectoryW(LR"(J:\Software\TL2-RE\自制2x高清mod 20260705\源文件\mods\tl2_d3d11_route_b\obj)");

    HMODULE ogre = ::LoadLibraryW(L"OgreMain.dll");
    HMODULE gui = ::LoadLibraryW(L"OgreGUIRenderer.dll");
    HMODULE d3d = ::LoadLibraryW(L"RenderSystem_Direct3D11.dll");
    if (!ogre || !gui || !d3d) {
        std::printf("FAILED LoadLibrary game DLLs (err=%lu)\n", ::GetLastError());
        return 1;
    }

    const auto* p_render_scene = reinterpret_cast<const uint8_t*>(::GetProcAddress(
        ogre, "?_renderScene@SceneManager@Ogre@@UEAAXPEAVCamera@2@PEAVViewport@2@_N@Z"));
    const auto* p_q_start = reinterpret_cast<const uint8_t*>(::GetProcAddress(
        ogre, "?fireRenderQueueStarted@SceneManager@Ogre@@MEAA_NEAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"));
    const auto* p_q_end = reinterpret_cast<const uint8_t*>(::GetProcAddress(
        ogre, "?fireRenderQueueEnded@SceneManager@Ogre@@MEAA_NEAEBV?$basic_string@DU?$char_traits@D@std@@V?$allocator@D@2@@std@@@Z"));

    if (!p_render_scene || !p_q_start || !p_q_end) {
        std::printf("FAILED locating OgreMain Route C export targets\n");
        return 2;
    }
    if (std::memcmp(p_render_scene, kExpectedRenderScene, sizeof(kExpectedRenderScene)) != 0 ||
        std::memcmp(p_q_start, kExpectedFireQueue, sizeof(kExpectedFireQueue)) != 0 ||
        std::memcmp(p_q_end, kExpectedFireQueue, sizeof(kExpectedFireQueue)) != 0) {
        std::printf("FAILED pre-hook Route C OgreMain prologue signature mismatch\n");
        return 3;
    }

    HMODULE plugin = ::LoadLibraryW(
        LR"(J:\Software\TL2-RE\自制2x高清mod 20260705\源文件\mods\tl2_d3d11_route_b\bin\Plugin_TL2_DX11_Enhance_SSAO.dll)");
    if (!plugin) {
        std::printf("FAILED LoadLibrary Plugin_TL2_DX11_Enhance_SSAO.dll (err=%lu)\n", ::GetLastError());
        return 4;
    }

    auto start_fn = reinterpret_cast<PluginFn>(::GetProcAddress(plugin, "dllStartPlugin"));
    auto stop_fn = reinterpret_cast<PluginFn>(::GetProcAddress(plugin, "dllStopPlugin"));
    auto verify_shaders_fn = reinterpret_cast<VerifyRouteCShadersFn>(::GetProcAddress(plugin, "RouteB_VerifyRouteCShaders"));
    auto panel_test_fn = reinterpret_cast<ConfigPanelSelfTestFn>(::GetProcAddress(plugin, "RouteB_RunConfigPanelSelfTest"));
    if (!start_fn || !stop_fn || !verify_shaders_fn || !panel_test_fn) {
        std::printf("FAILED resolving Route C plugin exports\n");
        return 5;
    }

    start_fn();

    if (*reinterpret_cast<const uint16_t*>(p_render_scene) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_q_start) != 0x25FF ||
        *reinterpret_cast<const uint16_t*>(p_q_end) != 0x25FF) {
        std::printf("FAILED Route C detours were not patched with FF 25 jmp\n");
        stop_fn();
        return 6;
    }

    if (!verify_shaders_fn()) {
        std::printf("FAILED Route C HLSL shader verification\n");
        stop_fn();
        return 7;
    }

    const int panel_rc = panel_test_fn();
    if (panel_rc != 0) {
        std::printf("FAILED ConfigPanel preset/INI self-test (rc=%d)\n", panel_rc);
        stop_fn();
        return 10;
    }

    stop_fn();

    if (std::memcmp(p_render_scene, kExpectedRenderScene, sizeof(kExpectedRenderScene)) != 0 ||
        std::memcmp(p_q_start, kExpectedFireQueue, sizeof(kExpectedFireQueue)) != 0 ||
        std::memcmp(p_q_end, kExpectedFireQueue, sizeof(kExpectedFireQueue)) != 0) {
        std::printf("FAILED clean unhook restoration of Route C OgreMain prologues\n");
        return 8;
    }

    const std::string log = ReadWholeLog("TL2_RouteB_D3D11.log");
    if (log.find("[RouteC][C2] Hooks installed") == std::string::npos ||
        log.find("[RouteC][C2][Stats]") == std::string::npos) {
        std::printf("FAILED log check: Route C C2 logs missing\n");
        return 9;
    }
    if (log.find("[RouteC][Weather] SetShowWeatherEffects(") != std::string::npos) {
        std::printf("FAILED log check: preset/weather toggle must not invoke native EditorSetShowWeatherEffects\n");
        return 12;
    }

    ::FreeLibrary(plugin);
    ::FreeLibrary(d3d);
    ::FreeLibrary(gui);
    ::FreeLibrary(ogre);

    std::printf("[PASS] Route C verification succeeded (CbAoParams=224B, projection & projective ink math OK, 3 OgreMain detours & clean restore, all HLSL shaders compiled, config panel INI/presets OK)!\n");
    return 0;
}
