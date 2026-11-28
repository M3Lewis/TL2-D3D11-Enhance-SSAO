#include "config_panel.h"

#include "phase3_scene_pipeline.h"
#include "render_hook_manager.h"
#include "game_time_weather.h"
#include "d3d11_post_renderer.h"
#include "d3d11_smaa_pass.h"
#include "d3d11_overlay_pass.h"

#include <d3d11.h>
#include <commctrl.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

namespace routeb {
namespace {

constexpr uint32_t kPanelWidth = 610;
constexpr uint32_t kPanelHeight = 744;
constexpr float kPanelMargin = 16.0f;
constexpr int kTitleBarHeight = 42;
constexpr int kPaddingX = 16;

constexpr int kSliderZoneLeft = 408;
constexpr int kSliderZoneRight = 594;
constexpr int kSliderTrackLeft = 414;
constexpr int kSliderTrackRight = 540;
constexpr int kSliderReadoutLeft = 544;
constexpr int kSliderReadoutRight = 590;
constexpr int kSliderMaxPct = 200;
constexpr int kSliderTimeIndex = 100;

enum class HitTargetKind {
    None = 0,
    TitleDrag,
    CloseButton,
    LangZh,
    LangEn,
    TabLighting,
    TabInkPresets,
    ToggleAllOn,
    ToggleAllOff,
    TogglePhase3,
    ToggleAfPoint,
    ToggleP0RimLit,
    TogglePhase3IblWrap,
    ToggleAo,
    ToggleP0Sscs,
    ToggleP1SoftParticles,
    ToggleP2AerialVignette,
    ToggleP2Ssr,
    FilterOff,
    FilterHob,
    FilterDark,
    LutOff,
    LutTealOrange,
    LutColdNordic,
    LutCustomCube,
    SmaaOff,
    SmaaColor,
    SmaaDepthColor,
    ToggleWeatherRain,
    TimeAuto,
    TimeDawn,
    TimeNoon,
    TimeDusk,
    TimeMidnight,
    SliderTime,
    InkOff,
    InkFine,
    InkStandard,
    InkComicBold,
    InkTintAdaptive,
    InkTintWarm,
    InkTintCool,
    InkTintCharcoal,
    ToggleCurvDryBrush,
    BuiltinFullHd,
    BuiltinDarkDungeon,
    BuiltinVanilla,
    CustomLoad0,
    CustomLoad1,
    CustomLoad2,
    CustomLoad3,
    CustomLoad4,
    CustomLoad5,
    CustomLoad6,
    CustomLoad7,
    CustomLoad8,
    CustomLoad9,
    CustomSave0,
    CustomSave1,
    CustomSave2,
    CustomSave3,
    CustomSave4,
    CustomSave5,
    CustomSave6,
    CustomSave7,
    CustomSave8,
    CustomSave9,
    ResetStrengths,
    Slider0,
    Slider1,
    Slider2,
    Slider3,
    Slider4,
    Slider5,
    Slider6,
    Slider7,
    Slider8,
    Slider9,
    Slider10,
    Slider11,
    Slider12,
    Slider13,
    Slider14,
    Slider15,
};

struct HitZone {
    RECT rect{};
    HitTargetKind kind = HitTargetKind::None;
    const wchar_t* label_zh = L"";
    const wchar_t* label_en = L"";
    int tab = -1;  // -1=shared chrome, 0=Lighting tab, 1=Stylized Ink & Presets tab
};

constexpr const wchar_t* kDefaultStatusZh = L"F8/ESC关闭 · 拖动滑块/滚轮调参数 · 右键滑块归位默认";
constexpr const wchar_t* kDefaultStatusEn = L"F8/ESC Close · Drag/Wheel Adjust · Right-Click Reset";

struct PanelRuntimeState {
    std::mutex mutex;
    bool open = false;
    bool dirty = true;
    int active_tab = 0;  // 0=Lighting & Environment, 1=Stylized Ink & Presets
    bool has_custom_pos = false;
    float pos_x = 80.0f;
    float pos_y = 60.0f;
    float last_vp_w = 1280.0f;
    float last_vp_h = 720.0f;

    bool dragging = false;
    int drag_offset_x = 0;
    int drag_offset_y = 0;
    int active_slider_index = -1;

    int hover_index = -1;
    POINT cursor_panel{-1, -1};
    bool cursor_inside = false;

    UiLanguage language = UiLanguage::ZhCn;
    std::array<PresetSlot, kCustomPresetCount> presets{};
    int active_custom_slot = -1;
    std::wstring ini_path;
    std::wstring status_zh = kDefaultStatusZh;
    std::wstring status_en = kDefaultStatusEn;

    HWND hwnd = nullptr;
    bool swallow_esc_keyup = false;
    bool swallow_f8_keyup = false;

    HDC mem_dc = nullptr;
    HBITMAP dib_bitmap = nullptr;
    HGDIOBJ prev_bitmap = nullptr;
    HFONT font_title = nullptr;
    HFONT font_section = nullptr;
    HFONT font_body = nullptr;
    HFONT font_small = nullptr;
    uint32_t* dib_pixels = nullptr;
};

PanelRuntimeState g_panel;
std::atomic<bool> g_wndproc_attached{false};

bool IsEnglishLocked() {
    return g_panel.language == UiLanguage::EnUs;
}

const wchar_t* PickLang(const wchar_t* zh, const wchar_t* en) {
    return IsEnglishLocked() ? en : zh;
}

const wchar_t* ZoneLabel(const HitZone& z) {
    return IsEnglishLocked() ? z.label_en : z.label_zh;
}

void SetStatusBilingualLocked(const wchar_t* zh, const wchar_t* en) {
    g_panel.status_zh = zh ? zh : kDefaultStatusZh;
    g_panel.status_en = en ? en : kDefaultStatusEn;
}

int ClampFilterPreset(int v) {
    if (v < 0 || v > 2) return 1;
    return v;
}

int ClampLutPreset(int v) {
    if (v < 0 || v > 3) return 0;
    return v;
}

int ClampInkPreset(int v) {
    if (v < 0 || v > 4) return 0;
    return v;
}

int ClampInkTintMode(int v) {
    if (v < 0 || v > 3) return 0;
    return v;
}

int ClampStrengthPct(int v) {
    return (std::clamp)(v, 0, kSliderMaxPct);
}

struct InkPresetRecipe {
    int sil;
    int weight;
    int tint;
};

constexpr std::array<InkPresetRecipe, 3> kInkRecipes = {{
    { 55, 100, 0},  // 1: 精致细线 (Fine Ink, Adaptive Map)
    { 80, 150, 1},  // 2: 手绘标准 (Hand-Drawn, Warm Sepia)
    {100, 200, 3},  // 3: 美漫粗墨 (Comic Bold, Charcoal)
}};

int DetectMatchingInkPreset(int sil, int weight, int tint) {
    for (size_t i = 0; i < kInkRecipes.size(); ++i) {
        const auto& r = kInkRecipes[i];
        if (r.sil == sil && r.weight == weight && r.tint == tint) {
            return static_cast<int>(i) + 1;
        }
    }
    return 4;  // Custom
}

struct EffectSliderSpec {
    const wchar_t* ini_key;
    const wchar_t* label_zh;
    const wchar_t* label_en;
    int VisualConfig::*member;
    void (*set_fn)(int);
    int (*get_fn)();
    int min_val;
    int max_val;
    int default_val;
};

constexpr size_t kLightingSliderCount = 12;
constexpr size_t kEffectSliderCount = 16;
constexpr std::array<EffectSliderSpec, kEffectSliderCount> kSliderSpecs = {{
    {L"Phase3Strength", L"材质法线与边缘光", L"Surface Normals & Rim", &VisualConfig::phase3_strength, &SetPhase3StrengthPct, &GetPhase3StrengthPct, 0, 200, 100},
    {L"AfPointStrength", L"动态点光增强", L"Dynamic Point Lights", &VisualConfig::af_point_strength, &SetF11PointLightStrengthPct, &GetF11PointLightStrengthPct, 0, 200, 100},
    {L"P0RimLitStrength", L"微法线 / 高光 / 自发光", L"Micro-Normals / Specular", &VisualConfig::p0_rimlit_strength, &SetP0RimLitStrengthPct, &GetP0RimLitStrengthPct, 0, 200, 100},
    {L"AoStrength", L"环境光遮蔽 (SSAO)", L"Ambient Occlusion (SSAO)", &VisualConfig::ao_strength, &SetRouteCAoStrengthPct, &GetRouteCAoStrengthPct, 0, 200, 100},
    {L"P0SscsStrength", L"接触阴影 (SSCS) + 冷色调", L"Contact Shadows (SSCS)", &VisualConfig::p0_sscs_strength, &SetRouteCSscsStrengthPct, &GetRouteCSscsStrengthPct, 0, 200, 100},
    {L"P1SoftStrength", L"屏幕空间软粒子", L"Soft Particles", &VisualConfig::p1_soft_strength, &SetP1SoftParticlesStrengthPct, &GetP1SoftParticlesStrengthPct, 0, 200, 100},
    {L"P2AerialStrength", L"空气透视 + 光学暗角", L"Aerial Fog + Vignette", &VisualConfig::p2_aerial_strength, &SetP2AerialVignetteStrengthPct, &GetP2AerialVignetteStrengthPct, 0, 200, 100},
    {L"P2SsrStrength", L"水面反射 (SSR)", L"Water Reflections (SSR)", &VisualConfig::p2_ssr_strength, &SetP2SsrStrengthPct, &GetP2SsrStrengthPct, 0, 200, 100},
    {L"P2FilterStrength", L"画面风格滤镜", L"Style Filter", &VisualConfig::p2_filter_strength, &SetP2FilterStrengthPct, &GetP2FilterStrengthPct, 0, 200, 100},
    {L"P2LutStrength", L"3D LUT 电影调色", L"3D LUT Grading", &VisualConfig::p2_lut_strength, &SetP2LutStrengthPct, &GetP2LutStrengthPct, 0, 200, 100},
    {L"WeatherRainStrength", L"雨天湿地反射", L"Rain & Wet Ground", &VisualConfig::weather_rain_strength, &SetWeatherRainStrengthPct, &GetWeatherRainStrengthPct, 0, 200, 100},
    {L"N5IblWrapStrength", L"昼夜IBL反光与柔光", L"ToD IBL & Cloth Wrap", &VisualConfig::n5_ibl_wrap_strength, &SetPhase3IblWrapStrengthPct, &GetPhase3IblWrapStrengthPct, 0, 200, 100},
    {L"InkSilhouettePct", L"外轮廓墨线强度 (实体剪影)", L"Silhouette Ink (Entity Outline)", &VisualConfig::ink_silhouette_pct, &SetInkSilhouettePct, &GetInkSilhouettePct, 0, 100, 100},
    {L"InkWeightPct", L"笔触粗细与灵敏度 (细笔 ↔ 粗墨)", L"Stroke Weight & Sensitivity", &VisualConfig::ink_weight_pct, &SetInkWeightPct, &GetInkWeightPct, 50, 200, 200},
    {L"CurvHighlightPct", L"凸棱干刷提亮强度", L"Convex Dry-Brush Highlight", &VisualConfig::curv_highlight_pct, &SetPhase3CurvHighlightPct, &GetPhase3CurvHighlightPct, 0, 200, 100},
    {L"CurvCrevicePct", L"微凹槽阴影压暗深度 (甲片接缝 · 折角)", L"Concave Crevice Darkening (Seams & Corners)", &VisualConfig::curv_crevice_pct, &SetPhase3CurvCrevicePct, &GetPhase3CurvCrevicePct, 0, 200, 100},
}};

constexpr std::array<int, 9> kSection1SliderIndices = {0, 1, 2, 11, 3, 4, 5, 6, 7};

int ClampSliderValue(const EffectSliderSpec& spec, int v) {
    return (std::clamp)(v, spec.min_val, spec.max_val);
}

int PctFromTrackXForSlider(int slider_idx, int local_x) {
    if (slider_idx < 0 || static_cast<size_t>(slider_idx) >= kEffectSliderCount) {
        return 100;
    }
    const auto& spec = kSliderSpecs[static_cast<size_t>(slider_idx)];
    const float span = static_cast<float>(kSliderTrackRight - kSliderTrackLeft);
    const float norm = (std::clamp)(static_cast<float>(local_x - kSliderTrackLeft) / span, 0.0f, 1.0f);
    const float raw_val = static_cast<float>(spec.min_val) + norm * static_cast<float>(spec.max_val - spec.min_val);
    const int step5 = static_cast<int>(std::lround(raw_val / 5.0f)) * 5;
    return ClampSliderValue(spec, step5);
}

int HourFromTrackX(int local_x) {
    const float span = static_cast<float>(kSliderTrackRight - kSliderTrackLeft);
    const float norm = (std::clamp)(static_cast<float>(local_x - kSliderTrackLeft) / span, 0.0f, 1.0f);
    const int hour = static_cast<int>(std::lround(norm * 24.0f));
    return (std::clamp)(hour, 0, 24);
}

void ApplyEffectStrengthByIndex(int slider_idx, int pct) {
    if (slider_idx < 0 || static_cast<size_t>(slider_idx) >= kEffectSliderCount) {
        return;
    }
    const auto& spec = kSliderSpecs[static_cast<size_t>(slider_idx)];
    const int clamped = ClampSliderValue(spec, pct);
    spec.set_fn(clamped);
    if (slider_idx == 12 || slider_idx == 13) {
        const int sil = GetInkSilhouettePct();
        const int weight = GetInkWeightPct();
        const int tint = GetInkTintMode();
        if ((GetInkPreset() == 0 && sil > 0) || GetInkPreset() > 0) {
            SetInkPreset(DetectMatchingInkPreset(sil, weight, tint));
        }
    } else if ((slider_idx == 14 || slider_idx == 15) && clamped > 0 && !IsPhase3CurvatureEnabled()) {
        SetPhase3CurvatureEnabled(true);
    }
    wchar_t msg_zh[96] = {};
    wchar_t msg_en[96] = {};
    swprintf_s(msg_zh, L"%ls 已调至: %d%%", spec.label_zh, clamped);
    swprintf_s(msg_en, L"%ls: %d%%", spec.label_en, clamped);
    SetStatusBilingualLocked(msg_zh, msg_en);
    g_panel.active_custom_slot = -1;
    g_panel.dirty = true;
}

int GetEffectStrengthByIndex(int slider_idx) {
    if (slider_idx < 0 || static_cast<size_t>(slider_idx) >= kEffectSliderCount) {
        return 100;
    }
    const auto& spec = kSliderSpecs[static_cast<size_t>(slider_idx)];
    return ClampSliderValue(spec, spec.get_fn());
}

std::wstring GetExecutableDirectory() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD len = ::GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return L".";
    }
    std::wstring path(buf, len);
    const size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) {
        return L".";
    }
    return path.substr(0, slash);
}

void WriteIniInt(const wchar_t* section, const wchar_t* key, int value, const wchar_t* path) {
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%d", value);
    ::WritePrivateProfileStringW(section, key, buf, path);
}

int ReadIniInt(const wchar_t* section, const wchar_t* key, int default_val, const wchar_t* path) {
    return static_cast<int>(::GetPrivateProfileIntW(section, key, default_val, path));
}

int ClampSmaaMode(int mode) {
    return std::clamp(mode, 0, 3);
}

void SaveVisualConfigToSection(const wchar_t* section, const VisualConfig& cfg, const wchar_t* path) {
    WriteIniInt(section, L"Phase3Enhance", cfg.phase3_enhance ? 1 : 0, path);
    WriteIniInt(section, L"AfPointEnhance", cfg.af_point_enhance ? 1 : 0, path);
    WriteIniInt(section, L"P0RimLitEnhance", cfg.p0_rimlit_enhance ? 1 : 0, path);
    WriteIniInt(section, L"AoEnabled", cfg.ao_enabled ? 1 : 0, path);
    WriteIniInt(section, L"P0SscsEnabled", cfg.p0_sscs_enabled ? 1 : 0, path);
    WriteIniInt(section, L"P1SoftParticles", cfg.p1_soft_particles ? 1 : 0, path);
    WriteIniInt(section, L"P2AerialVignette", cfg.p2_aerial_vignette ? 1 : 0, path);
    WriteIniInt(section, L"P2SsrEnabled", cfg.p2_ssr_enabled ? 1 : 0, path);
    WriteIniInt(section, L"N5IblWrapEnabled", cfg.n5_ibl_wrap_enabled ? 1 : 0, path);
    WriteIniInt(section, L"P2FilterPreset", ClampFilterPreset(cfg.p2_filter_preset), path);
    WriteIniInt(section, L"P2LutPreset", ClampLutPreset(cfg.p2_lut_preset), path);
    WriteIniInt(section, L"SmaaMode", ClampSmaaMode(cfg.smaa_mode), path);
    WriteIniInt(section, L"WeatherRainEnabled", cfg.weather_rain_enabled ? 1 : 0, path);
    WriteIniInt(section, L"TimeOfDayHours", cfg.time_of_day_hours, path);
    WriteIniInt(section, L"TimeOfDayLocked", cfg.time_of_day_locked ? 1 : 0, path);
    WriteIniInt(section, L"InkPreset", ClampInkPreset(cfg.ink_preset), path);
    WriteIniInt(section, L"InkTintMode", ClampInkTintMode(cfg.ink_tint_mode), path);
    WriteIniInt(section, L"CurvDryBrushEnabled", cfg.curv_drybrush_enabled ? 1 : 0, path);
    for (const auto& spec : kSliderSpecs) {
        WriteIniInt(section, spec.ini_key, ClampSliderValue(spec, cfg.*(spec.member)), path);
    }
}

VisualConfig LoadVisualConfigFromSection(
    const wchar_t* section,
    const VisualConfig& fallback,
    const wchar_t* path) {
    VisualConfig out;
    out.phase3_enhance = ReadIniInt(section, L"Phase3Enhance", fallback.phase3_enhance ? 1 : 0, path) != 0;
    out.af_point_enhance = ReadIniInt(section, L"AfPointEnhance", fallback.af_point_enhance ? 1 : 0, path) != 0;
    out.p0_rimlit_enhance = ReadIniInt(section, L"P0RimLitEnhance", fallback.p0_rimlit_enhance ? 1 : 0, path) != 0;
    out.ao_enabled = ReadIniInt(section, L"AoEnabled", fallback.ao_enabled ? 1 : 0, path) != 0;
    out.p0_sscs_enabled = ReadIniInt(section, L"P0SscsEnabled", fallback.p0_sscs_enabled ? 1 : 0, path) != 0;
    out.p1_soft_particles = ReadIniInt(section, L"P1SoftParticles", fallback.p1_soft_particles ? 1 : 0, path) != 0;
    out.p2_aerial_vignette = ReadIniInt(section, L"P2AerialVignette", fallback.p2_aerial_vignette ? 1 : 0, path) != 0;
    out.p2_ssr_enabled = ReadIniInt(section, L"P2SsrEnabled", fallback.p2_ssr_enabled ? 1 : 0, path) != 0;
    out.n5_ibl_wrap_enabled = ReadIniInt(section, L"N5IblWrapEnabled", fallback.n5_ibl_wrap_enabled ? 1 : 0, path) != 0;
    out.p2_filter_preset = ClampFilterPreset(
        ReadIniInt(section, L"P2FilterPreset", fallback.p2_filter_preset, path));
    out.p2_lut_preset = ClampLutPreset(
        ReadIniInt(section, L"P2LutPreset", fallback.p2_lut_preset, path));
    out.smaa_mode = ClampSmaaMode(
        ReadIniInt(section, L"SmaaMode", fallback.smaa_mode, path));
    out.weather_rain_enabled = ReadIniInt(section, L"WeatherRainEnabled", fallback.weather_rain_enabled ? 1 : 0, path) != 0;
    out.time_of_day_hours = ReadIniInt(section, L"TimeOfDayHours", fallback.time_of_day_hours, path);
    out.time_of_day_locked = ReadIniInt(section, L"TimeOfDayLocked", fallback.time_of_day_locked ? 1 : 0, path) != 0;
    out.ink_preset = ClampInkPreset(ReadIniInt(section, L"InkPreset", fallback.ink_preset, path));
    out.ink_tint_mode = ClampInkTintMode(ReadIniInt(section, L"InkTintMode", fallback.ink_tint_mode, path));
    out.curv_drybrush_enabled = ReadIniInt(section, L"CurvDryBrushEnabled", fallback.curv_drybrush_enabled ? 1 : 0, path) != 0;
    for (const auto& spec : kSliderSpecs) {
        out.*(spec.member) = ClampSliderValue(
            spec,
            ReadIniInt(section, spec.ini_key, ClampSliderValue(spec, fallback.*(spec.member)), path));
    }
    return out;
}

bool SaveConfigFileLocked(const wchar_t* path_override) {
    const std::wstring target =
        (path_override && path_override[0]) ? std::wstring(path_override)
                                            : (g_panel.ini_path.empty() ? ResolveDefaultConfigIniPath()
                                                                        : g_panel.ini_path);
    g_panel.ini_path = target;
    ::WritePrivateProfileStringW(
        L"Panel", L"Language", IsEnglishLocked() ? L"en" : L"zh", target.c_str());

    const VisualConfig current = CaptureVisualConfigFromEngine();
    SaveVisualConfigToSection(L"Active", current, target.c_str());

    for (int i = 0; i < kCustomPresetCount; ++i) {
        wchar_t sec[32] = {};
        swprintf_s(sec, L"Preset%d", i + 1);
        WriteIniInt(sec, L"Used", g_panel.presets[static_cast<size_t>(i)].used ? 1 : 0, target.c_str());
        SaveVisualConfigToSection(sec, g_panel.presets[static_cast<size_t>(i)].cfg, target.c_str());
    }
    return true;
}

std::wstring FormatPresetSummary(const VisualConfig& cfg, bool english) {
    const wchar_t* filter_str = english ? L"Off" : L"原";
    if (cfg.p2_filter_preset == 1) filter_str = L"Hob";
    else if (cfg.p2_filter_preset == 2) filter_str = english ? L"Dark" : L"暗";

    const wchar_t* lut_str = L"";
    if (cfg.p2_lut_preset == 1) lut_str = english ? L"·Warm" : L"·暖";
    else if (cfg.p2_lut_preset == 2) lut_str = english ? L"·Cold" : L"·冷";
    else if (cfg.p2_lut_preset == 3) lut_str = L"·CUBE";

    const wchar_t* smaa_str = L"";
    if (cfg.smaa_mode == 1) smaa_str = L"·SMAA-C";
    else if (cfg.smaa_mode == 2) smaa_str = L"·SMAA-D";

    const wchar_t* ink_str = L"";
    if (cfg.ink_preset == 1) ink_str = english ? L"·Fine" : L"·细";
    else if (cfg.ink_preset == 2) ink_str = english ? L"·Ink" : L"·绘";
    else if (cfg.ink_preset == 3) ink_str = english ? L"·Comic" : L"·漫";
    else if (cfg.ink_preset == 4) ink_str = english ? L"·Ink*" : L"·描*";

    const wchar_t* curv_str = cfg.curv_drybrush_enabled ? (english ? L"·Edg" : L"·棱") : L"";

    int on_count = 0;
    if (cfg.phase3_enhance) ++on_count;
    if (cfg.af_point_enhance) ++on_count;
    if (cfg.p0_rimlit_enhance) ++on_count;
    if (cfg.ao_enabled) ++on_count;
    if (cfg.p0_sscs_enabled) ++on_count;
    if (cfg.p1_soft_particles) ++on_count;
    if (cfg.p2_aerial_vignette) ++on_count;
    if (cfg.p2_ssr_enabled) ++on_count;
    if (cfg.n5_ibl_wrap_enabled) ++on_count;

    wchar_t buf[64] = {};
    swprintf_s(buf, L"%d/9·%ls%ls%ls%ls%ls", on_count, filter_str, lut_str, smaa_str, ink_str, curv_str);
    return buf;
}

std::vector<HitZone> BuildHitZones() {
    std::vector<HitZone> zones;
    zones.reserve(96);

    // Shared Chrome (tab = -1): Close [X], [中], [EN], TitleDrag, Top 2 Tabs
    zones.push_back({RECT{static_cast<LONG>(kPanelWidth - 38), 7,
                          static_cast<LONG>(kPanelWidth - 10), 35},
                     HitTargetKind::CloseButton, L"×", L"×", -1});
    zones.push_back({RECT{484, 9, 522, 33}, HitTargetKind::LangZh, L"中", L"中", -1});
    zones.push_back({RECT{526, 9, 564, 33}, HitTargetKind::LangEn, L"EN", L"EN", -1});
    zones.push_back({RECT{0, 0, static_cast<LONG>(kPanelWidth), kTitleBarHeight},
                     HitTargetKind::TitleDrag, L"", L"", -1});

    // Top 2-Tab Navigation Bar (y = 46..76)
    zones.push_back({RECT{kPaddingX, 46, 300, 76},
                     HitTargetKind::TabLighting,
                     L"1. 光影 · 滤镜 · 天气", L"1. Lighting · Filter · Weather", -1});
    zones.push_back({RECT{310, 46, 594, 76},
                     HitTargetKind::TabInkPresets,
                     L"2. 手绘描边 · 提边 · 预设", L"2. Ink · Dry-Brush · Presets", -1});

    // ==================== TAB 0: Lighting, Filter, LUT, SMAA, Weather ====================
    zones.push_back({RECT{332, 84, 420, 103}, HitTargetKind::ResetStrengths, L"强度归位", L"Reset 100%", 0});
    zones.push_back({RECT{428, 84, 508, 103}, HitTargetKind::ToggleAllOn, L"全部开启", L"Enable All", 0});
    zones.push_back({RECT{514, 84, 594, 103}, HitTargetKind::ToggleAllOff, L"全部关闭", L"Disable All", 0});

    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
    } kToggles[9] = {
        {HitTargetKind::TogglePhase3, L"材质法线细节与边缘光增强", L"Surface Normals & Rim Lighting"},
        {HitTargetKind::ToggleAfPoint, L"16x 各向异性过滤 + 动态点光增强", L"16x Anisotropic Filter + Point Lights"},
        {HitTargetKind::ToggleP0RimLit, L"微法线细节 / 金属高光 / 纹理自发光", L"Micro-Normals / Specular / Emissive"},
        {HitTargetKind::TogglePhase3IblWrap, L"昼夜解析 IBL 金属反光 + 人物柔光 [N5]", L"ToD Analytical IBL Sheen & Wrap [N5]"},
        {HitTargetKind::ToggleAo, L"屏幕空间环境光遮蔽 (SSAO)", L"Screen-Space Ambient Occlusion (SSAO)"},
        {HitTargetKind::ToggleP0Sscs, L"全分辨率接触阴影 (SSCS) + 冷色调曲线", L"Contact Shadows (SSCS) + Cool Tone"},
        {HitTargetKind::ToggleP1SoftParticles, L"屏幕空间软粒子 (消除火焰/光晕硬切线)", L"Soft Particles (Smooth Glow Edges)"},
        {HitTargetKind::ToggleP2AerialVignette, L"深度空气透视 + 光学暗角 (纵深聚焦)", L"Aerial Perspective + Optical Vignette"},
        {HitTargetKind::ToggleP2Ssr, L"局部水面/湿地屏幕空间反射 (SSR)", L"Water / Puddle Reflections (SSR)"},
    };
    int y = 110;
    for (int i = 0; i < 9; ++i) {
        zones.push_back({RECT{kPaddingX, y, kSliderZoneLeft - 4, y + 27},
                         kToggles[i].kind, kToggles[i].label_zh, kToggles[i].label_en, 0});
        const int slider_idx = kSection1SliderIndices[static_cast<size_t>(i)];
        const auto s_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::Slider0) + slider_idx);
        zones.push_back({RECT{kSliderZoneLeft, y, kSliderZoneRight, y + 27}, s_kind, L"", L"", 0});
        y += 30;
    }

    // Section 2: Style Filter (3 pills + Slider8)
    const int pill_w = 186;
    const int pill_gap = 10;
    zones.push_back({RECT{kSliderZoneLeft, 384, kSliderZoneRight, 406}, HitTargetKind::Slider8, L"", L"", 0});
    y = 412;
    zones.push_back({RECT{kPaddingX, y, kPaddingX + pill_w, y + 28},
                     HitTargetKind::FilterOff, L"关闭滤镜", L"Filter Off", 0});
    zones.push_back({RECT{kPaddingX + (pill_w + pill_gap), y,
                          kPaddingX + (pill_w + pill_gap) + pill_w, y + 28},
                     HitTargetKind::FilterHob, L"Hob 明快", L"Hob Vibrant", 0});
    zones.push_back({RECT{kPaddingX + 2 * (pill_w + pill_gap), y,
                          kPaddingX + 2 * (pill_w + pill_gap) + pill_w, y + 28},
                     HitTargetKind::FilterDark, L"暗黑胶片", L"Dark Film", 0});

    // Section 3: 3D LUT Color Grading (4 pills + Slider9)
    zones.push_back({RECT{kSliderZoneLeft, 446, kSliderZoneRight, 468}, HitTargetKind::Slider9, L"", L"", 0});
    y = 474;
    const int lut_w = 138;
    const int lut_gap = 8;
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
    } kLuts[4] = {
        {HitTargetKind::LutOff, L"关闭调色", L"LUT Off"},
        {HitTargetKind::LutTealOrange, L"映画暖青", L"Teal & Orange"},
        {HitTargetKind::LutColdNordic, L"冷峻史诗", L"Cold Nordic"},
        {HitTargetKind::LutCustomCube, L"外部 .cube", L"Custom .cube"},
    };
    for (int i = 0; i < 4; ++i) {
        const int lx = kPaddingX + i * (lut_w + lut_gap);
        zones.push_back({RECT{lx, y, lx + lut_w, y + 28}, kLuts[i].kind, kLuts[i].label_zh, kLuts[i].label_en, 0});
    }

    // Section 4: SMAA 1x Anti-Aliasing (3 pills)
    y = 536;
    zones.push_back({RECT{kPaddingX, y, kPaddingX + pill_w, y + 28},
                     HitTargetKind::SmaaOff, L"关闭抗锯齿", L"SMAA Off", 0});
    zones.push_back({RECT{kPaddingX + (pill_w + pill_gap), y,
                          kPaddingX + (pill_w + pill_gap) + pill_w, y + 28},
                     HitTargetKind::SmaaColor, L"Color (色彩)", L"Color (Fast)", 0});
    zones.push_back({RECT{kPaddingX + 2 * (pill_w + pill_gap), y,
                          kPaddingX + 2 * (pill_w + pill_gap) + pill_w, y + 28},
                     HitTargetKind::SmaaDepthColor, L"Depth+Color (双检)", L"Depth+Color (Ultra)", 0});

    // Section 5: Weather & Time of Day
    zones.push_back({RECT{kPaddingX, 598, kSliderZoneLeft - 4, 598 + 27},
                     HitTargetKind::ToggleWeatherRain,
                     L"雨天湿地倒影 (地面动态水坑与波纹)",
                     L"Rain & Wet Ground (Puddles & Ripples)", 0});
    zones.push_back({RECT{kSliderZoneLeft, 598, kSliderZoneRight, 598 + 27},
                     HitTargetKind::Slider10, L"", L"", 0});
    zones.push_back({RECT{kSliderZoneLeft, 628, kSliderZoneRight, 628 + 27},
                     HitTargetKind::SliderTime, L"", L"", 0});

    const int five_pill_w = 110;
    const int five_pill_gap = 7;
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
    } kTimePills[5] = {
        {HitTargetKind::TimeAuto, L"自然昼夜", L"Auto Time"},
        {HitTargetKind::TimeDawn, L"清晨 06:00", L"Dawn 06:00"},
        {HitTargetKind::TimeNoon, L"正午 12:00", L"Noon 12:00"},
        {HitTargetKind::TimeDusk, L"黄昏 18:00", L"Dusk 18:00"},
        {HitTargetKind::TimeMidnight, L"午夜 24:00", L"Midnight 24:00"},
    };
    for (int i = 0; i < 5; ++i) {
        const int px = kPaddingX + i * (five_pill_w + five_pill_gap);
        zones.push_back({RECT{px, 660, px + five_pill_w, 660 + 26},
                         kTimePills[i].kind, kTimePills[i].label_zh, kTimePills[i].label_en, 0});
    }

    // ==================== TAB 1: Stylized Ink, 3D Curvature Dry-Brush & Presets ====================
    // Section A: Direction A Silhouette Ink (Row 1: 4 Mode Pills, y = 108..134)
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
    } kInkModes[4] = {
        {HitTargetKind::InkOff, L"关闭描边", L"Ink Off"},
        {HitTargetKind::InkFine, L"精致细线", L"Fine Ink"},
        {HitTargetKind::InkStandard, L"手绘标准", L"Hand-Drawn"},
        {HitTargetKind::InkComicBold, L"美漫粗墨", L"Comic Bold"},
    };
    for (int i = 0; i < 4; ++i) {
        const int lx = kPaddingX + i * (lut_w + lut_gap);
        zones.push_back({RECT{lx, 108, lx + lut_w, 134},
                         kInkModes[i].kind, kInkModes[i].label_zh, kInkModes[i].label_en, 1});
    }

    // Row 2: 4 Ink Tint Pills (y = 140..165)
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
    } kInkTints[4] = {
        {HitTargetKind::InkTintAdaptive, L"自适应地图色", L"Adaptive Map"},
        {HitTargetKind::InkTintWarm, L"暖褐手绘墨", L"Warm Sepia"},
        {HitTargetKind::InkTintCool, L"冷靛墨水", L"Cool Indigo"},
        {HitTargetKind::InkTintCharcoal, L"暗黑炭墨", L"Charcoal"},
    };
    for (int i = 0; i < 4; ++i) {
        const int lx = kPaddingX + i * (lut_w + lut_gap);
        zones.push_back({RECT{lx, 140, lx + lut_w, 165},
                         kInkTints[i].kind, kInkTints[i].label_zh, kInkTints[i].label_en, 1});
    }

    // Rows 3..4: 2 Independent Ink Sliders (Slider12..Slider13, y = 171..225)
    for (int i = 0; i < 2; ++i) {
        const int ry = 171 + i * 29;
        const auto s_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::Slider12) + i);
        const auto& spec = kSliderSpecs[kLightingSliderCount + static_cast<size_t>(i)];
        zones.push_back({RECT{kPaddingX, ry, kSliderZoneRight, ry + 25},
                         s_kind, spec.label_zh, spec.label_en, 1});
    }

    // Section B: Direction B 3D Geometric Curvature Dry-Brush & Specular AA (y = 258..314)
    zones.push_back({RECT{kPaddingX, 258, kSliderZoneLeft - 4, 284},
                     HitTargetKind::ToggleCurvDryBrush,
                     L"凸棱干刷提亮 + 几何高光抗闪烁 (Specular AA)",
                     L"Convex Dry-Brush + Geometric Specular AA", 1});
    zones.push_back({RECT{kSliderZoneLeft, 258, kSliderZoneRight, 284},
                     HitTargetKind::Slider14, L"", L"", 1});
    zones.push_back({RECT{kPaddingX, 288, kSliderZoneRight, 314},
                     HitTargetKind::Slider15,
                     kSliderSpecs[15].label_zh, kSliderSpecs[15].label_en, 1});

    // Section C: Built-in Presets (y = 348..374)
    y = 348;
    zones.push_back({RECT{kPaddingX, y, kPaddingX + pill_w, y + 26},
                     HitTargetKind::BuiltinFullHd, L"全开高清", L"Full HD+", 1});
    zones.push_back({RECT{kPaddingX + (pill_w + pill_gap), y,
                          kPaddingX + (pill_w + pill_gap) + pill_w, y + 26},
                     HitTargetKind::BuiltinDarkDungeon, L"暗黑地牢", L"Dark Dungeon", 1});
    zones.push_back({RECT{kPaddingX + 2 * (pill_w + pill_gap), y,
                          kPaddingX + 2 * (pill_w + pill_gap) + pill_w, y + 26},
                     HitTargetKind::BuiltinVanilla, L"纯原版", L"Vanilla", 1});

    // Section D: 10 Custom Presets (2 columns x 5 rows, y = 408..559)
    const int base_y = 408;
    const int col_w = 284;
    const int col_gap = 10;
    const int save_w = 46;
    const int save_gap = 4;
    const int load_w = col_w - save_w - save_gap;
    for (int i = 0; i < kCustomPresetCount; ++i) {
        const int col = i % 2;
        const int row = i / 2;
        const int cx = kPaddingX + col * (col_w + col_gap);
        const int ry = base_y + row * 31;
        const auto load_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomLoad0) + i);
        const auto save_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomSave0) + i);
        zones.push_back({RECT{cx, ry, cx + load_w, ry + 27}, load_kind, L"", L"", 1});
        zones.push_back({RECT{cx + load_w + save_gap, ry, cx + col_w, ry + 27}, save_kind, L"保存", L"Save", 1});
    }

    return zones;
}

const std::vector<HitZone>& GetHitZones() {
    static const std::vector<HitZone> kZones = BuildHitZones();
    return kZones;
}

size_t ZoneIndexByKind(HitTargetKind kind) {
    const auto& zones = GetHitZones();
    for (size_t i = 0; i < zones.size(); ++i) {
        if (zones[i].kind == kind) {
            return i;
        }
    }
    return 0;
}

int HitTestPanelLocal(int local_x, int local_y) {
    if (local_x < 0 || local_y < 0 ||
        local_x >= static_cast<int>(kPanelWidth) ||
        local_y >= static_cast<int>(kPanelHeight)) {
        return -1;
    }
    const auto& zones = GetHitZones();
    for (size_t i = 0; i < zones.size(); ++i) {
        if (zones[i].tab != -1 && zones[i].tab != g_panel.active_tab) {
            continue;
        }
        const RECT& r = zones[i].rect;
        if (local_x >= r.left && local_x < r.right && local_y >= r.top && local_y < r.bottom) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void ClampPanelPosLocked() {
    const float max_x = (std::max)(kPanelMargin, g_panel.last_vp_w - static_cast<float>(kPanelWidth) - kPanelMargin);
    const float max_y = (std::max)(kPanelMargin, g_panel.last_vp_h - static_cast<float>(kPanelHeight) - kPanelMargin);
    if (!g_panel.has_custom_pos) {
        g_panel.pos_x = (std::max)(kPanelMargin, (g_panel.last_vp_w - static_cast<float>(kPanelWidth)) * 0.5f);
        g_panel.pos_y = (std::max)(kPanelMargin, (g_panel.last_vp_h - static_cast<float>(kPanelHeight)) * 0.5f);
    }
    g_panel.pos_x = (std::clamp)(g_panel.pos_x, kPanelMargin, max_x);
    g_panel.pos_y = (std::clamp)(g_panel.pos_y, kPanelMargin, max_y);
}

bool ClientPointToRenderTarget(HWND hwnd, LPARAM lParam, float& out_x, float& out_y) {
    RECT rc{};
    if (!hwnd || !::GetClientRect(hwnd, &rc)) {
        return false;
    }
    const float client_w = static_cast<float>(rc.right - rc.left);
    const float client_h = static_cast<float>(rc.bottom - rc.top);
    if (client_w <= 1.0f || client_h <= 1.0f) {
        return false;
    }
    const int cx = GET_X_LPARAM(lParam);
    const int cy = GET_Y_LPARAM(lParam);
    out_x = static_cast<float>(cx) * (g_panel.last_vp_w / client_w);
    out_y = static_cast<float>(cy) * (g_panel.last_vp_h / client_h);
    return true;
}

void DestroyGdiSurfaceLocked() {
    if (g_panel.mem_dc && g_panel.prev_bitmap) {
        ::SelectObject(g_panel.mem_dc, g_panel.prev_bitmap);
        g_panel.prev_bitmap = nullptr;
    }
    if (g_panel.dib_bitmap) {
        ::DeleteObject(g_panel.dib_bitmap);
        g_panel.dib_bitmap = nullptr;
        g_panel.dib_pixels = nullptr;
    }
    if (g_panel.font_title) {
        ::DeleteObject(g_panel.font_title);
        g_panel.font_title = nullptr;
    }
    if (g_panel.font_section) {
        ::DeleteObject(g_panel.font_section);
        g_panel.font_section = nullptr;
    }
    if (g_panel.font_body) {
        ::DeleteObject(g_panel.font_body);
        g_panel.font_body = nullptr;
    }
    if (g_panel.font_small) {
        ::DeleteObject(g_panel.font_small);
        g_panel.font_small = nullptr;
    }
    if (g_panel.mem_dc) {
        ::DeleteDC(g_panel.mem_dc);
        g_panel.mem_dc = nullptr;
    }
}

HFONT CreatePanelFont(int height_px, int weight) {
    return ::CreateFontW(
        -height_px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

bool EnsureGdiSurfaceLocked() {
    if (g_panel.mem_dc && g_panel.dib_pixels) {
        return true;
    }
    HDC screen_dc = ::GetDC(nullptr);
    g_panel.mem_dc = ::CreateCompatibleDC(screen_dc);
    ::ReleaseDC(nullptr, screen_dc);
    if (!g_panel.mem_dc) {
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(kPanelWidth);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(kPanelHeight);  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    g_panel.dib_bitmap = ::CreateDIBSection(g_panel.mem_dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!g_panel.dib_bitmap || !bits) {
        DestroyGdiSurfaceLocked();
        return false;
    }
    g_panel.dib_pixels = static_cast<uint32_t*>(bits);
    g_panel.prev_bitmap = ::SelectObject(g_panel.mem_dc, g_panel.dib_bitmap);

    g_panel.font_title = CreatePanelFont(16, FW_BOLD);
    g_panel.font_section = CreatePanelFont(13, FW_BOLD);
    g_panel.font_body = CreatePanelFont(13, FW_NORMAL);
    g_panel.font_small = CreatePanelFont(12, FW_NORMAL);
    ::SetBkMode(g_panel.mem_dc, TRANSPARENT);
    return true;
}

void FillSolidRect(HDC dc, const RECT& r, COLORREF color) {
    HBRUSH br = ::CreateSolidBrush(color);
    ::FillRect(dc, &r, br);
    ::DeleteObject(br);
}

void DrawBorderRect(HDC dc, const RECT& r, COLORREF fill, COLORREF border, int radius = 5) {
    HBRUSH br = ::CreateSolidBrush(fill);
    HPEN pen = ::CreatePen(PS_SOLID, 1, border);
    HGDIOBJ old_br = ::SelectObject(dc, br);
    HGDIOBJ old_pen = ::SelectObject(dc, pen);
    ::RoundRect(dc, r.left, r.top, r.right, r.bottom, radius, radius);
    ::SelectObject(dc, old_pen);
    ::SelectObject(dc, old_br);
    ::DeleteObject(pen);
    ::DeleteObject(br);
}

void DrawTextBox(HDC dc, HFONT font, COLORREF color, const RECT& r, const wchar_t* text, UINT fmt) {
    HGDIOBJ old_f = font ? ::SelectObject(dc, font) : nullptr;
    ::SetTextColor(dc, color);
    RECT copy = r;
    ::DrawTextW(dc, text, -1, &copy, fmt | DT_SINGLELINE | DT_END_ELLIPSIS);
    if (old_f) {
        ::SelectObject(dc, old_f);
    }
}

void DrawSectionHeader(HDC dc, int y, const wchar_t* title) {
    RECT tr{kPaddingX, y, static_cast<LONG>(kPanelWidth - kPaddingX), y + 18};
    DrawTextBox(dc, g_panel.font_section, RGB(126, 200, 255), tr, title, DT_LEFT | DT_VCENTER);
    HPEN pen = ::CreatePen(PS_SOLID, 1, RGB(44, 56, 78));
    HGDIOBJ old_pen = ::SelectObject(dc, pen);
    ::MoveToEx(dc, kPaddingX, y + 19, nullptr);
    ::LineTo(dc, static_cast<int>(kPanelWidth) - kPaddingX, y + 19);
    ::SelectObject(dc, old_pen);
    ::DeleteObject(pen);
}

void DrawIntensitySlider(
    HDC dc,
    const RECT& zone_rect,
    int pct,
    bool effect_active,
    bool hovered,
    bool dragging,
    int min_val = 0,
    int max_val = kSliderMaxPct,
    int baseline_val = 100) {
    const int clamped = (std::clamp)(pct, min_val, max_val);
    const int cy = (zone_rect.top + zone_rect.bottom) / 2;
    const float span_val = static_cast<float>((std::max)(max_val - min_val, 1));
    const float t = static_cast<float>(clamped - min_val) / span_val;
    const int knob_x = kSliderTrackLeft +
                       static_cast<int>(std::lround(t * static_cast<float>(kSliderTrackRight - kSliderTrackLeft)));

    // Track groove
    const RECT track_r{kSliderTrackLeft, cy - 3, kSliderTrackRight, cy + 3};
    DrawBorderRect(dc, track_r, RGB(16, 20, 30),
                   (hovered || dragging) ? RGB(92, 146, 212) : RGB(46, 56, 76), 4);

    // Baseline notch (e.g. 100% for 0..200 or 50..200 sliders)
    if (baseline_val > min_val && baseline_val < max_val) {
        const float bt = static_cast<float>(baseline_val - min_val) / span_val;
        const int base_x = kSliderTrackLeft +
                           static_cast<int>(std::lround(bt * static_cast<float>(kSliderTrackRight - kSliderTrackLeft)));
        HPEN notch_pen = ::CreatePen(PS_SOLID, 1, RGB(84, 98, 124));
        HGDIOBJ old_pen = ::SelectObject(dc, notch_pen);
        ::MoveToEx(dc, base_x, cy - 6, nullptr);
        ::LineTo(dc, base_x, cy + 7);
        ::SelectObject(dc, old_pen);
        ::DeleteObject(notch_pen);
    }

    // Filled active bar
    if (knob_x > kSliderTrackLeft + 1) {
        const COLORREF fill_col = !effect_active ? RGB(66, 76, 94)
                                                 : (clamped > baseline_val ? RGB(236, 168, 72) : RGB(64, 186, 148));
        const RECT fill_r{kSliderTrackLeft + 1, cy - 2, knob_x, cy + 2};
        FillSolidRect(dc, fill_r, fill_col);
    }

    // Thumb knob
    const RECT knob_r{knob_x - 4, cy - 7, knob_x + 4, cy + 7};
    const COLORREF knob_fill = dragging ? RGB(246, 250, 255)
                                        : (hovered ? RGB(204, 228, 255)
                                                   : (effect_active ? RGB(154, 218, 245) : RGB(118, 128, 148)));
    const COLORREF knob_border = (dragging || hovered) ? RGB(114, 194, 255) : RGB(42, 64, 92);
    DrawBorderRect(dc, knob_r, knob_fill, knob_border, 4);

    // Numeric percentage readout
    wchar_t pct_buf[16] = {};
    swprintf_s(pct_buf, L"%d%%", clamped);
    const COLORREF txt_col = !effect_active
                                 ? RGB(112, 120, 138)
                                 : (clamped == baseline_val ? RGB(172, 224, 200)
                                                            : (clamped > baseline_val ? RGB(248, 198, 110) : RGB(152, 204, 248)));
    const RECT read_r{kSliderReadoutLeft, zone_rect.top, kSliderReadoutRight, zone_rect.bottom};
    DrawTextBox(dc, g_panel.font_small, txt_col, read_r, pct_buf, DT_RIGHT | DT_VCENTER);
}

void DrawTimeSlider(
    HDC dc,
    const RECT& zone_rect,
    int hours,
    bool locked,
    bool hovered,
    bool dragging) {
    const int effective_hour = (hours >= 0) ? hours : GetTimeOfDayHours();
    const int clamped_hour = (std::clamp)(effective_hour, 0, 24);
    const int cy = (zone_rect.top + zone_rect.bottom) / 2;
    const float t = static_cast<float>(clamped_hour) / 24.0f;
    const int knob_x = kSliderTrackLeft +
                       static_cast<int>(std::lround(t * static_cast<float>(kSliderTrackRight - kSliderTrackLeft)));

    // Track groove
    const RECT track_r{kSliderTrackLeft, cy - 3, kSliderTrackRight, cy + 3};
    DrawBorderRect(dc, track_r, RGB(16, 20, 30),
                   (hovered || dragging) ? RGB(92, 146, 212) : RGB(46, 56, 76), 4);

    // 06:00, 12:00, 18:00 ticks
    HPEN tick_pen = ::CreatePen(PS_SOLID, 1, RGB(84, 98, 124));
    HGDIOBJ old_pen = ::SelectObject(dc, tick_pen);
    const int span = kSliderTrackRight - kSliderTrackLeft;
    const int dawn_x = kSliderTrackLeft + span / 4;
    const int noon_x = kSliderTrackLeft + span / 2;
    const int dusk_x = kSliderTrackLeft + (span * 3) / 4;
    ::MoveToEx(dc, dawn_x, cy - 4, nullptr); ::LineTo(dc, dawn_x, cy + 5);
    ::MoveToEx(dc, noon_x, cy - 6, nullptr); ::LineTo(dc, noon_x, cy + 7);
    ::MoveToEx(dc, dusk_x, cy - 4, nullptr); ::LineTo(dc, dusk_x, cy + 5);
    ::SelectObject(dc, old_pen);
    ::DeleteObject(tick_pen);

    // Filled active bar
    if (knob_x > kSliderTrackLeft + 1) {
        const COLORREF fill_col = locked ? RGB(236, 168, 72) : RGB(86, 112, 144);
        const RECT fill_r{kSliderTrackLeft + 1, cy - 2, knob_x, cy + 2};
        FillSolidRect(dc, fill_r, fill_col);
    }

    // Thumb knob
    const RECT knob_r{knob_x - 4, cy - 7, knob_x + 4, cy + 7};
    const COLORREF knob_fill = dragging ? RGB(255, 250, 230)
                                        : (hovered ? RGB(255, 228, 170)
                                                   : (locked ? RGB(248, 198, 110) : RGB(148, 162, 182)));
    const COLORREF knob_border = (dragging || hovered) ? RGB(255, 214, 114) : RGB(64, 82, 110);
    DrawBorderRect(dc, knob_r, knob_fill, knob_border, 4);

    // Numeric hour readout
    wchar_t time_buf[16] = {};
    if (locked && hours >= 0) {
        swprintf_s(time_buf, L"%02d:00", clamped_hour);
    } else {
        swprintf_s(time_buf, PickLang(L"自然(%02d)", L"Auto(%02d)"), clamped_hour);
    }
    const COLORREF txt_col = locked ? RGB(248, 204, 118) : RGB(164, 184, 212);
    const RECT read_r{kSliderReadoutLeft, zone_rect.top, kSliderReadoutRight, zone_rect.bottom};
    DrawTextBox(dc, g_panel.font_small, txt_col, read_r, time_buf, DT_RIGHT | DT_VCENTER);
}

void PaintPanelToDibLocked() {
    if (!EnsureGdiSurfaceLocked()) {
        return;
    }
    HDC dc = g_panel.mem_dc;
    const VisualConfig cfg = CaptureVisualConfigFromEngine();
    const auto& zones = GetHitZones();

    // Base dark slate background
    FillSolidRect(dc, RECT{0, 0, static_cast<LONG>(kPanelWidth), static_cast<LONG>(kPanelHeight)},
                  RGB(18, 22, 31));
    // Title bar gradient-like solid strip
    FillSolidRect(dc, RECT{0, 0, static_cast<LONG>(kPanelWidth), kTitleBarHeight}, RGB(25, 32, 46));
    HPEN sep = ::CreatePen(PS_SOLID, 1, RGB(58, 86, 128));
    HGDIOBJ old_sep = ::SelectObject(dc, sep);
    ::MoveToEx(dc, 0, kTitleBarHeight, nullptr);
    ::LineTo(dc, static_cast<int>(kPanelWidth), kTitleBarHeight);
    ::SelectObject(dc, old_sep);
    ::DeleteObject(sep);

    const bool en = IsEnglishLocked();
    DrawTextBox(dc, g_panel.font_title, RGB(238, 245, 255),
                RECT{kPaddingX, 0, 476, kTitleBarHeight},
                PickLang(L"TL2 DX11 画质增强面板  [F8]", L"TL2 DX11 Graphics Panel  [F8]"),
                DT_LEFT | DT_VCENTER);

    // Explicit [中] and [EN] language buttons
    {
        const auto draw_lang_btn = [&](HitTargetKind kind, bool active) {
            const size_t idx = ZoneIndexByKind(kind);
            const bool hovered = (g_panel.hover_index == static_cast<int>(idx));
            const COLORREF fill = active ? RGB(42, 112, 186)
                                         : (hovered ? RGB(38, 48, 68) : RGB(24, 30, 44));
            const COLORREF border = active ? RGB(114, 194, 255)
                                           : (hovered ? RGB(92, 136, 198) : RGB(56, 70, 96));
            DrawBorderRect(dc, zones[idx].rect, fill, border, 5);
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_small,
                        active ? RGB(248, 252, 255) : (hovered ? RGB(214, 226, 244) : RGB(156, 170, 194)),
                        zones[idx].rect, ZoneLabel(zones[idx]), DT_CENTER | DT_VCENTER);
        };
        draw_lang_btn(HitTargetKind::LangZh, !en);
        draw_lang_btn(HitTargetKind::LangEn, en);
    }

    // Close [X] button
    {
        const size_t close_idx = ZoneIndexByKind(HitTargetKind::CloseButton);
        const bool hovered = (g_panel.hover_index == static_cast<int>(close_idx));
        DrawBorderRect(dc, zones[close_idx].rect,
                       hovered ? RGB(176, 52, 62) : RGB(44, 52, 68),
                       hovered ? RGB(235, 110, 120) : RGB(78, 92, 118), 5);
        DrawTextBox(dc, g_panel.font_title, RGB(240, 244, 250), zones[close_idx].rect, L"×",
                    DT_CENTER | DT_VCENTER);
    }

    // Top 2-Tab Navigation Bar (Layout A: compact narrow window with tabbed studio)
    {
        const auto draw_tab_btn = [&](HitTargetKind kind, int tab_id, bool badge_on) {
            const size_t idx = ZoneIndexByKind(kind);
            const bool active = (g_panel.active_tab == tab_id);
            const bool hovered = (g_panel.hover_index == static_cast<int>(idx));
            const COLORREF fill = active ? RGB(38, 92, 156)
                                         : (hovered ? RGB(34, 44, 62) : RGB(22, 28, 40));
            const COLORREF border = active ? RGB(114, 196, 255)
                                           : (hovered ? RGB(86, 128, 186) : RGB(48, 58, 78));
            DrawBorderRect(dc, zones[idx].rect, fill, border, 6);
            wchar_t tab_txt[96] = {};
            if (badge_on) {
                swprintf_s(tab_txt, L"%ls  %ls", ZoneLabel(zones[idx]), PickLang(L"[开]", L"[ON]"));
            } else {
                swprintf_s(tab_txt, L"%ls", ZoneLabel(zones[idx]));
            }
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_body,
                        active ? RGB(246, 252, 255) : (badge_on ? RGB(144, 232, 190) : RGB(178, 192, 214)),
                        zones[idx].rect, tab_txt, DT_CENTER | DT_VCENTER);
        };
        draw_tab_btn(HitTargetKind::TabLighting, 0, false);
        draw_tab_btn(HitTargetKind::TabInkPresets, 1, cfg.ink_preset > 0 || cfg.curv_drybrush_enabled);
    }

    if (g_panel.active_tab == 0) {
        // ==================== TAB 0: Lighting, Filter, LUT, SMAA, Weather ====================
        DrawSectionHeader(dc, 86, PickLang(L"实时渲染与画质开关", L"Real-Time Render Toggles"));
        const bool toggle_states[9] = {
            cfg.phase3_enhance,
            cfg.af_point_enhance,
            cfg.p0_rimlit_enhance,
            cfg.n5_ibl_wrap_enabled,
            cfg.ao_enabled,
            cfg.p0_sscs_enabled,
            cfg.p1_soft_particles,
            cfg.p2_aerial_vignette,
            cfg.p2_ssr_enabled,
        };
        const bool all_on = std::all_of(std::begin(toggle_states), std::end(toggle_states), [](bool v) { return v; });
        const bool all_off = std::all_of(std::begin(toggle_states), std::end(toggle_states), [](bool v) { return !v; });
        bool all_default_str = true;
        for (size_t i = 0; i < kLightingSliderCount; ++i) {
            const auto& spec = kSliderSpecs[i];
            if (ClampSliderValue(spec, cfg.*(spec.member)) != spec.default_val) {
                all_default_str = false;
                break;
            }
        }
        {
            const size_t rst_idx = ZoneIndexByKind(HitTargetKind::ResetStrengths);
            const bool h_rst = (g_panel.hover_index == static_cast<int>(rst_idx));
            DrawBorderRect(dc, zones[rst_idx].rect,
                           all_default_str ? RGB(26, 36, 48) : (h_rst ? RGB(58, 86, 128) : RGB(36, 56, 86)),
                           all_default_str ? RGB(58, 74, 98) : (h_rst ? RGB(126, 192, 255) : RGB(94, 152, 220)), 5);
            DrawTextBox(dc, g_panel.font_small,
                        all_default_str ? RGB(156, 176, 204) : RGB(224, 240, 255),
                        zones[rst_idx].rect, ZoneLabel(zones[rst_idx]), DT_CENTER | DT_VCENTER);

            const size_t on_idx = ZoneIndexByKind(HitTargetKind::ToggleAllOn);
            const bool h_on = (g_panel.hover_index == static_cast<int>(on_idx));
            DrawBorderRect(dc, zones[on_idx].rect,
                           all_on ? RGB(36, 120, 88) : (h_on ? RGB(42, 68, 58) : RGB(26, 36, 48)),
                           all_on ? RGB(104, 228, 174) : (h_on ? RGB(92, 186, 142) : RGB(56, 78, 96)), 5);
            DrawTextBox(dc, g_panel.font_small,
                        all_on ? RGB(240, 255, 248) : RGB(178, 224, 198),
                        zones[on_idx].rect, ZoneLabel(zones[on_idx]), DT_CENTER | DT_VCENTER);

            const size_t off_idx = ZoneIndexByKind(HitTargetKind::ToggleAllOff);
            const bool h_off = (g_panel.hover_index == static_cast<int>(off_idx));
            DrawBorderRect(dc, zones[off_idx].rect,
                           all_off ? RGB(126, 52, 58) : (h_off ? RGB(68, 42, 52) : RGB(26, 36, 48)),
                           all_off ? RGB(232, 118, 128) : (h_off ? RGB(188, 98, 108) : RGB(68, 62, 82)), 5);
            DrawTextBox(dc, g_panel.font_small,
                        all_off ? RGB(255, 240, 242) : RGB(224, 182, 188),
                        zones[off_idx].rect, ZoneLabel(zones[off_idx]), DT_CENTER | DT_VCENTER);
        }
        for (int i = 0; i < 9; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::TogglePhase3) + i));
            const int slider_idx = kSection1SliderIndices[static_cast<size_t>(i)];
            const size_t s_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::Slider0) + slider_idx));
            const RECT& tog_r = zones[z_idx].rect;
            const RECT& sld_r = zones[s_idx].rect;
            const RECT row_r{tog_r.left, tog_r.top, sld_r.right, tog_r.bottom};
            const bool tog_hover = (g_panel.hover_index == static_cast<int>(z_idx));
            const bool sld_hover = (g_panel.hover_index == static_cast<int>(s_idx));
            const bool sld_drag = (g_panel.active_slider_index == slider_idx);
            const bool on = toggle_states[i];

            const COLORREF row_fill = (tog_hover || sld_hover || sld_drag) ? RGB(32, 41, 58) : RGB(24, 30, 42);
            const COLORREF row_border = (tog_hover || sld_hover || sld_drag) ? RGB(92, 152, 226)
                                                                             : (on ? RGB(48, 86, 118) : RGB(42, 49, 64));
            DrawBorderRect(dc, row_r, row_fill, row_border, 6);

            const RECT box{tog_r.left + 8, tog_r.top + 5, tog_r.left + 25, tog_r.top + 22};
            DrawBorderRect(dc, box,
                           on ? RGB(42, 168, 116) : RGB(20, 24, 34),
                           on ? RGB(105, 232, 178) : RGB(96, 110, 136), 4);
            if (on) {
                DrawTextBox(dc, g_panel.font_section, RGB(245, 255, 250), box, L"✓",
                            DT_CENTER | DT_VCENTER);
            }

            RECT text_r{tog_r.left + 32, tog_r.top, tog_r.right - 38, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        on ? RGB(232, 240, 250) : RGB(148, 158, 176),
                        text_r, ZoneLabel(zones[z_idx]), DT_LEFT | DT_VCENTER);

            RECT tag_r{tog_r.right - 38, tog_r.top, tog_r.right - 4, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_small,
                        on ? RGB(102, 232, 170) : RGB(128, 134, 150),
                        tag_r, on ? PickLang(L"开启", L"ON") : PickLang(L"关闭", L"OFF"),
                        DT_RIGHT | DT_VCENTER);

            DrawIntensitySlider(dc, sld_r, cfg.*(kSliderSpecs[static_cast<size_t>(slider_idx)].member),
                                on, sld_hover, sld_drag);
        }

        // Section 2: Style Filter pills + strength slider
        DrawSectionHeader(dc, 388, PickLang(L"画面风格滤镜", L"Visual Style Filter"));
        DrawTextBox(dc, g_panel.font_small, RGB(154, 176, 206),
                    RECT{344, 384, 406, 406}, PickLang(L"强度", L"Strength"), DT_RIGHT | DT_VCENTER);
        {
            const size_t s8_idx = ZoneIndexByKind(HitTargetKind::Slider8);
            DrawIntensitySlider(dc, zones[s8_idx].rect, cfg.p2_filter_strength,
                                cfg.p2_filter_preset > 0,
                                g_panel.hover_index == static_cast<int>(s8_idx),
                                g_panel.active_slider_index == 8);
        }
        for (int i = 0; i < 3; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::FilterOff) + i));
            const RECT& r = zones[z_idx].rect;
            const bool active = (cfg.p2_filter_preset == i);
            const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
            const COLORREF fill = active ? RGB(42, 112, 186)
                                         : (hovered ? RGB(38, 48, 68) : RGB(26, 32, 46));
            const COLORREF border = active ? RGB(114, 194, 255)
                                           : (hovered ? RGB(92, 136, 198) : RGB(52, 62, 82));
            DrawBorderRect(dc, r, fill, border, 6);
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_body,
                        active ? RGB(248, 252, 255) : RGB(196, 206, 224),
                        r, ZoneLabel(zones[z_idx]), DT_CENTER | DT_VCENTER);
        }

        // Section 3: 3D LUT Color Grading pills + hint + strength slider
        DrawSectionHeader(dc, 450, PickLang(L"3D LUT 电影调色", L"3D LUT Color Grading"));
        DrawTextBox(dc, g_panel.font_small, RGB(218, 182, 116),
                    RECT{174, 446, 344, 468},
                    PickLang(L"外部: TL2_CustomLUT.cube", L"File: TL2_CustomLUT.cube"),
                    DT_LEFT | DT_VCENTER);
        DrawTextBox(dc, g_panel.font_small, RGB(154, 176, 206),
                    RECT{344, 446, 406, 468}, PickLang(L"强度", L"Strength"), DT_RIGHT | DT_VCENTER);
        {
            const size_t s9_idx = ZoneIndexByKind(HitTargetKind::Slider9);
            DrawIntensitySlider(dc, zones[s9_idx].rect, cfg.p2_lut_strength,
                                cfg.p2_lut_preset > 0,
                                g_panel.hover_index == static_cast<int>(s9_idx),
                                g_panel.active_slider_index == 9);
        }
        for (int i = 0; i < 4; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::LutOff) + i));
            const RECT& r = zones[z_idx].rect;
            const bool active = (cfg.p2_lut_preset == i);
            const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
            const COLORREF fill = active ? RGB(144, 92, 38)
                                         : (hovered ? RGB(38, 48, 68) : RGB(26, 32, 46));
            const COLORREF border = active ? RGB(246, 184, 98)
                                           : (hovered ? RGB(172, 140, 92) : RGB(52, 62, 82));
            DrawBorderRect(dc, r, fill, border, 6);
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_body,
                        active ? RGB(255, 248, 236) : RGB(196, 206, 224),
                        r, ZoneLabel(zones[z_idx]), DT_CENTER | DT_VCENTER);
        }

        // Section 4: SMAA 1x Anti-Aliasing
        DrawSectionHeader(dc, 512, PickLang(L"SMAA 1x 亚像素形态学抗锯齿", L"SMAA 1x Anti-Aliasing"));
        DrawTextBox(dc, g_panel.font_small, RGB(154, 176, 206),
                    RECT{344, 508, 594, 530},
                    PickLang(L"0.2ms 极速 · 3D轮廓平滑 · 纯净UI", L"0.2ms · Clean UI · Crisp Silhouettes"),
                    DT_RIGHT | DT_VCENTER);
        for (int i = 0; i < 3; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::SmaaOff) + i));
            const RECT& r = zones[z_idx].rect;
            const bool active = (cfg.smaa_mode == i);
            const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
            const COLORREF fill = active ? RGB(38, 112, 142)
                                         : (hovered ? RGB(38, 48, 68) : RGB(26, 32, 46));
            const COLORREF border = active ? RGB(98, 214, 240)
                                           : (hovered ? RGB(92, 136, 198) : RGB(52, 62, 82));
            DrawBorderRect(dc, r, fill, border, 6);
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_body,
                        active ? RGB(244, 252, 255) : RGB(196, 206, 224),
                        r, ZoneLabel(zones[z_idx]), DT_CENTER | DT_VCENTER);
        }

        // Section 5: Weather & Time of Day
        DrawSectionHeader(dc, 574, PickLang(L"天气与游戏环境时间", L"Weather & In-Game Time of Day"));
        {
            const size_t z_idx = ZoneIndexByKind(HitTargetKind::ToggleWeatherRain);
            const size_t s_idx = ZoneIndexByKind(HitTargetKind::Slider10);
            const RECT& tog_r = zones[z_idx].rect;
            const RECT& sld_r = zones[s_idx].rect;
            const RECT row_r{tog_r.left, tog_r.top, sld_r.right, tog_r.bottom};
            const bool tog_hover = (g_panel.hover_index == static_cast<int>(z_idx));
            const bool sld_hover = (g_panel.hover_index == static_cast<int>(s_idx));
            const bool sld_drag = (g_panel.active_slider_index == 10);
            const bool rain_on = cfg.weather_rain_enabled;

            const COLORREF row_fill = (tog_hover || sld_hover || sld_drag) ? RGB(32, 41, 58) : RGB(24, 30, 42);
            const COLORREF row_border = (tog_hover || sld_hover || sld_drag) ? RGB(92, 152, 226)
                                                                             : (rain_on ? RGB(48, 86, 118) : RGB(42, 49, 64));
            DrawBorderRect(dc, row_r, row_fill, row_border, 6);

            const RECT box{tog_r.left + 8, tog_r.top + 5, tog_r.left + 25, tog_r.top + 22};
            DrawBorderRect(dc, box,
                           rain_on ? RGB(42, 168, 116) : RGB(20, 24, 34),
                           rain_on ? RGB(105, 232, 178) : RGB(96, 110, 136), 4);
            if (rain_on) {
                DrawTextBox(dc, g_panel.font_section, RGB(245, 255, 250), box, L"✓", DT_CENTER | DT_VCENTER);
            }

            RECT text_r{tog_r.left + 32, tog_r.top, tog_r.right - 38, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        rain_on ? RGB(232, 240, 250) : RGB(148, 158, 176),
                        text_r, ZoneLabel(zones[z_idx]), DT_LEFT | DT_VCENTER);

            RECT tag_r{tog_r.right - 38, tog_r.top, tog_r.right - 4, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_small,
                        rain_on ? RGB(102, 232, 170) : RGB(128, 134, 150),
                        tag_r, rain_on ? PickLang(L"开启", L"ON") : PickLang(L"关闭", L"OFF"),
                        DT_RIGHT | DT_VCENTER);

            DrawIntensitySlider(dc, sld_r, cfg.weather_rain_strength, rain_on, sld_hover, sld_drag);
        }
        {
            const size_t time_s_idx = ZoneIndexByKind(HitTargetKind::SliderTime);
            const RECT label_r{kPaddingX, 628, kSliderZoneLeft - 4, 628 + 27};
            const bool sld_hover = (g_panel.hover_index == static_cast<int>(time_s_idx));
            const bool sld_drag = (g_panel.active_slider_index == kSliderTimeIndex);
            const bool locked = cfg.time_of_day_locked && (cfg.time_of_day_hours >= 0);

            const COLORREF row_fill = (sld_hover || sld_drag) ? RGB(32, 41, 58) : RGB(24, 30, 42);
            const COLORREF row_border = (sld_hover || sld_drag) ? RGB(92, 152, 226)
                                                                : (locked ? RGB(144, 108, 48) : RGB(42, 49, 64));
            const RECT row_r{kPaddingX, 628, kSliderZoneRight, 628 + 27};
            DrawBorderRect(dc, row_r, row_fill, row_border, 6);

            RECT text_r{label_r.left + 12, label_r.top, label_r.right - 10, label_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        locked ? RGB(248, 220, 160) : RGB(196, 208, 226),
                        text_r,
                        PickLang(L"昼夜环境时间 (拖动滑块锁定 / 右键恢复自然)",
                                 L"Time of Day (Drag to lock / Right-Click Auto)"),
                        DT_LEFT | DT_VCENTER);

            DrawTimeSlider(dc, zones[time_s_idx].rect, cfg.time_of_day_hours, locked, sld_hover, sld_drag);
        }
        {
            const int effective_hour = (cfg.time_of_day_hours >= 0) ? cfg.time_of_day_hours : GetTimeOfDayHours();
            const HitTargetKind kTimePills[5] = {
                HitTargetKind::TimeAuto,
                HitTargetKind::TimeDawn,
                HitTargetKind::TimeNoon,
                HitTargetKind::TimeDusk,
                HitTargetKind::TimeMidnight,
            };
            for (int i = 0; i < 5; ++i) {
                const size_t z_idx = ZoneIndexByKind(kTimePills[i]);
                const RECT& r = zones[z_idx].rect;
                bool active = false;
                if (i == 0) {
                    active = !cfg.time_of_day_locked || (cfg.time_of_day_hours < 0);
                } else if (i == 1) {
                    active = cfg.time_of_day_locked && (std::abs(effective_hour - 6) <= 1);
                } else if (i == 2) {
                    active = cfg.time_of_day_locked && (std::abs(effective_hour - 12) <= 1);
                } else if (i == 3) {
                    active = cfg.time_of_day_locked && (std::abs(effective_hour - 18) <= 1);
                } else if (i == 4) {
                    active = cfg.time_of_day_locked && (effective_hour >= 23 || effective_hour <= 1);
                }
                const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
                const COLORREF fill = active ? RGB(144, 98, 38)
                                             : (hovered ? RGB(38, 48, 68) : RGB(26, 32, 46));
                const COLORREF border = active ? RGB(246, 184, 98)
                                               : (hovered ? RGB(172, 140, 92) : RGB(52, 62, 82));
                DrawBorderRect(dc, r, fill, border, 5);
                DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_small,
                            active ? RGB(255, 248, 236) : RGB(196, 206, 224),
                            r, ZoneLabel(zones[z_idx]), DT_CENTER | DT_VCENTER);
            }
        }
    } else {
        // ==================== TAB 1: Stylized Ink, 3D Curvature Dry-Brush & Presets ====================
        DrawSectionHeader(dc, 84, PickLang(L"手绘实体剪影描边 (方向 A · 0.04ms 射影轮廓)",
                                           L"Stylized Silhouette Ink (Dir A · 0.04ms Edge)"));
        {
            const wchar_t* badge = PickLang(L"状态: 关闭", L"Status: OFF");
            COLORREF badge_col = RGB(132, 142, 162);
            if (cfg.ink_preset == 4) {
                badge = PickLang(L"状态: 自定义混搭", L"Status: Custom Mix");
                badge_col = RGB(248, 204, 118);
            } else if (cfg.ink_preset > 0) {
                badge = PickLang(L"状态: 预设生效", L"Status: Preset Active");
                badge_col = RGB(114, 232, 178);
            }
            DrawTextBox(dc, g_panel.font_small, badge_col,
                        RECT{420, 82, 594, 102}, badge, DT_RIGHT | DT_VCENTER);
        }

        // Row 1: 4 Mode Pills
        for (int i = 0; i < 4; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::InkOff) + i));
            const RECT& r = zones[z_idx].rect;
            const bool active = (cfg.ink_preset == i);
            const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
            const COLORREF fill = active
                                      ? (i == 0 ? RGB(92, 48, 56) : RGB(44, 118, 172))
                                      : (hovered ? RGB(38, 48, 68) : RGB(26, 32, 46));
            const COLORREF border = active
                                        ? (i == 0 ? RGB(214, 114, 126) : RGB(118, 206, 255))
                                        : (hovered ? RGB(92, 136, 198) : RGB(52, 62, 82));
            DrawBorderRect(dc, r, fill, border, 6);
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_body,
                        active ? RGB(248, 252, 255) : RGB(196, 206, 224),
                        r, ZoneLabel(zones[z_idx]), DT_CENTER | DT_VCENTER);
        }

        // Row 2: 4 True-Color Ink Tint Pills with accurate ink swatch
        const COLORREF kTintSwatches[4] = {
            RGB(68, 118, 136),  // Adaptive Map
            RGB(118, 52, 22),   // Warm Sepia
            RGB(28, 66, 146),   // Cool Indigo
            RGB(22, 24, 30),    // Charcoal
        };
        for (int i = 0; i < 4; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::InkTintAdaptive) + i));
            const RECT& r = zones[z_idx].rect;
            const bool active = (cfg.ink_tint_mode == i);
            const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
            const COLORREF fill = active ? RGB(104, 74, 148)
                                         : (hovered ? RGB(38, 48, 68) : RGB(24, 30, 42));
            const COLORREF border = active ? RGB(194, 156, 252)
                                           : (hovered ? RGB(132, 126, 188) : RGB(48, 58, 78));
            DrawBorderRect(dc, r, fill, border, 5);
            const RECT sw{r.left + 9, r.top + 7, r.left + 19, r.top + 17};
            DrawBorderRect(dc, sw, kTintSwatches[i], RGB(210, 220, 236), 3);
            RECT tr{r.left + 23, r.top, r.right - 4, r.bottom};
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_small,
                        active ? RGB(250, 246, 255) : RGB(188, 198, 218),
                        tr, ZoneLabel(zones[z_idx]), DT_LEFT | DT_VCENTER);
        }

        // Rows 3..4: 2 Independent Ink Sliders
        const bool ink_on = (cfg.ink_preset > 0);
        for (int i = 0; i < 2; ++i) {
            const int slider_idx = static_cast<int>(kLightingSliderCount) + i;
            const size_t s_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::Slider12) + i));
            const RECT& row_r = zones[s_idx].rect;
            const bool hovered = (g_panel.hover_index == static_cast<int>(s_idx));
            const bool dragging = (g_panel.active_slider_index == slider_idx);
            const auto& spec = kSliderSpecs[static_cast<size_t>(slider_idx)];

            const COLORREF row_fill = (hovered || dragging) ? RGB(32, 41, 58) : RGB(24, 30, 42);
            const COLORREF row_border = (hovered || dragging) ? RGB(92, 152, 226)
                                                              : (ink_on ? RGB(64, 96, 136) : RGB(42, 49, 64));
            DrawBorderRect(dc, row_r, row_fill, row_border, 6);

            RECT label_r{row_r.left + 12, row_r.top, kSliderZoneLeft - 8, row_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        ink_on ? RGB(232, 240, 250) : RGB(154, 164, 184),
                        label_r, ZoneLabel(zones[s_idx]), DT_LEFT | DT_VCENTER);

            const RECT sld_r{kSliderZoneLeft, row_r.top, kSliderZoneRight, row_r.bottom};
            DrawIntensitySlider(dc, sld_r, cfg.*(spec.member), ink_on, hovered, dragging,
                                spec.min_val, spec.max_val, 100);
        }

        // Section B: Direction B 3D Geometric Curvature Dry-Brush & Specular AA
        DrawSectionHeader(dc, 233, PickLang(L"3D 几何曲率干刷提边 (方向 B · 倒角提亮/凹槽/高光AA)",
                                            L"3D Geometric Curvature Dry-Brush (Dir B · Bevel & Spec AA)"));
        {
            const bool curv_on = cfg.curv_drybrush_enabled;
            const size_t tog_idx = ZoneIndexByKind(HitTargetKind::ToggleCurvDryBrush);
            const size_t s14_idx = ZoneIndexByKind(HitTargetKind::Slider14);
            const RECT& tog_r = zones[tog_idx].rect;
            const RECT& sld_r = zones[s14_idx].rect;
            const RECT row_r{tog_r.left, tog_r.top, sld_r.right, tog_r.bottom};
            const bool tog_hover = (g_panel.hover_index == static_cast<int>(tog_idx));
            const bool sld_hover = (g_panel.hover_index == static_cast<int>(s14_idx));
            const bool sld_drag = (g_panel.active_slider_index == 14);

            const COLORREF row_fill = (tog_hover || sld_hover || sld_drag) ? RGB(32, 41, 58) : RGB(24, 30, 42);
            const COLORREF row_border = (tog_hover || sld_hover || sld_drag) ? RGB(92, 152, 226)
                                                                             : (curv_on ? RGB(56, 104, 134) : RGB(42, 49, 64));
            DrawBorderRect(dc, row_r, row_fill, row_border, 6);

            const RECT box{tog_r.left + 8, tog_r.top + 4, tog_r.left + 25, tog_r.top + 21};
            DrawBorderRect(dc, box,
                           curv_on ? RGB(42, 168, 116) : RGB(20, 24, 34),
                           curv_on ? RGB(105, 232, 178) : RGB(96, 110, 136), 4);
            if (curv_on) {
                DrawTextBox(dc, g_panel.font_section, RGB(245, 255, 250), box, L"✓", DT_CENTER | DT_VCENTER);
            }

            RECT text_r{tog_r.left + 32, tog_r.top, tog_r.right - 38, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        curv_on ? RGB(232, 240, 250) : RGB(148, 158, 176),
                        text_r, ZoneLabel(zones[tog_idx]), DT_LEFT | DT_VCENTER);

            RECT tag_r{tog_r.right - 38, tog_r.top, tog_r.right - 4, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_small,
                        curv_on ? RGB(102, 232, 170) : RGB(128, 134, 150),
                        tag_r, curv_on ? PickLang(L"开启", L"ON") : PickLang(L"关闭", L"OFF"),
                        DT_RIGHT | DT_VCENTER);

            DrawIntensitySlider(dc, sld_r, cfg.curv_highlight_pct, curv_on, sld_hover, sld_drag, 0, 200, 100);

            const size_t s15_idx = ZoneIndexByKind(HitTargetKind::Slider15);
            const RECT& row2_r = zones[s15_idx].rect;
            const bool h15 = (g_panel.hover_index == static_cast<int>(s15_idx));
            const bool d15 = (g_panel.active_slider_index == 15);
            DrawBorderRect(dc, row2_r,
                           (h15 || d15) ? RGB(32, 41, 58) : RGB(24, 30, 42),
                           (h15 || d15) ? RGB(92, 152, 226) : (curv_on ? RGB(56, 104, 134) : RGB(42, 49, 64)), 6);
            RECT lbl2_r{row2_r.left + 12, row2_r.top, kSliderZoneLeft - 8, row2_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        curv_on ? RGB(224, 234, 248) : RGB(148, 158, 176),
                        lbl2_r, ZoneLabel(zones[s15_idx]), DT_LEFT | DT_VCENTER);
            const RECT sld2_r{kSliderZoneLeft, row2_r.top, kSliderZoneRight, row2_r.bottom};
            DrawIntensitySlider(dc, sld2_r, cfg.curv_crevice_pct, curv_on, h15, d15, 0, 200, 100);
        }

        // Section C: Built-in presets
        DrawSectionHeader(dc, 323, PickLang(L"内置预设 (一键切换)", L"Built-in Presets (One-Click)"));
        for (int i = 0; i < 3; ++i) {
            const size_t z_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::BuiltinFullHd) + i));
            const RECT& r = zones[z_idx].rect;
            const bool matches = (cfg == MakeBuiltinPreset(i));
            const bool hovered = (g_panel.hover_index == static_cast<int>(z_idx));
            const COLORREF fill = matches ? RGB(36, 116, 98)
                                          : (hovered ? RGB(38, 48, 68) : RGB(26, 32, 46));
            const COLORREF border = matches ? RGB(98, 224, 184)
                                            : (hovered ? RGB(92, 136, 198) : RGB(52, 62, 82));
            DrawBorderRect(dc, r, fill, border, 6);
            DrawTextBox(dc, matches ? g_panel.font_section : g_panel.font_body,
                        matches ? RGB(244, 255, 250) : RGB(198, 208, 224),
                        r, ZoneLabel(zones[z_idx]), DT_CENTER | DT_VCENTER);
        }

        // Section D: 10 Custom Presets (2 columns x 5 rows)
        DrawSectionHeader(dc, 383,
                          PickLang(L"自定义预设 (10个槽位 · 自动保存光影/描边/曲率/时间 · 点 [保存] 覆盖)",
                                   L"Custom Presets (10 Slots · Saves All Settings · Click [Save])"));
        for (int i = 0; i < kCustomPresetCount; ++i) {
            const size_t load_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomLoad0) + i));
            const size_t save_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomSave0) + i));
            const PresetSlot& slot = g_panel.presets[static_cast<size_t>(i)];

            const bool load_hover = (g_panel.hover_index == static_cast<int>(load_idx));
            const bool load_active = slot.used && (cfg == slot.cfg) && (g_panel.active_custom_slot == i);
            const COLORREF load_fill = load_active ? RGB(42, 102, 168)
                                                   : (load_hover ? RGB(36, 46, 66) : RGB(24, 30, 42));
            const COLORREF load_border = load_active ? RGB(114, 192, 255)
                                                     : (load_hover ? RGB(92, 148, 218)
                                                                   : (slot.used ? RGB(58, 76, 104) : RGB(42, 48, 62)));
            DrawBorderRect(dc, zones[load_idx].rect, load_fill, load_border, 5);

            wchar_t slot_label[96] = {};
            if (slot.used) {
                const std::wstring summary = FormatPresetSummary(slot.cfg, en);
                swprintf_s(slot_label, en ? L"Slot %d [%ls]%ls" : L"预设%d [%ls]%ls",
                           i + 1, summary.c_str(), (cfg == slot.cfg) ? L"★" : L"");
            } else {
                swprintf_s(slot_label, en ? L"Slot %d  (Empty)" : L"预设 %d  (空)", i + 1);
            }
            RECT label_r = zones[load_idx].rect;
            label_r.left += 7;
            label_r.right -= 5;
            DrawTextBox(dc, g_panel.font_small,
                        slot.used ? RGB(232, 240, 252) : RGB(128, 138, 156),
                        label_r, slot_label, DT_LEFT | DT_VCENTER);

            const bool save_hover = (g_panel.hover_index == static_cast<int>(save_idx));
            DrawBorderRect(dc, zones[save_idx].rect,
                           save_hover ? RGB(60, 120, 88) : RGB(32, 42, 58),
                           save_hover ? RGB(116, 224, 164) : RGB(66, 82, 108), 5);
            DrawTextBox(dc, g_panel.font_small, RGB(214, 242, 224), zones[save_idx].rect,
                        ZoneLabel(zones[save_idx]), DT_CENTER | DT_VCENTER);
        }

        // Clean Guide Card at bottom of Tab 1 (y = 570..698)
        {
            const RECT card{kPaddingX, 570, static_cast<LONG>(kPanelWidth - kPaddingX), 698};
            DrawBorderRect(dc, card, RGB(21, 27, 39), RGB(44, 58, 82), 6);
            DrawTextBox(dc, g_panel.font_section, RGB(144, 206, 255),
                        RECT{card.left + 12, card.top + 8, card.right - 12, card.top + 26},
                        PickLang(L"风格化立体雕刻组合说明 (方向 A 外描黑边 + 方向 B 内提亮棱)",
                                 L"Stylized Sculpting Combo (Dir A Outer Ink + Dir B Inner Bevel)"),
                        DT_LEFT | DT_VCENTER);
            DrawTextBox(dc, g_panel.font_small, RGB(182, 198, 222),
                        RECT{card.left + 12, card.top + 32, card.right - 12, card.top + 50},
                        PickLang(L"• 方向 A 剪影描边: 射影二阶深度双源真显色，零特效/UI污染，关闭 SSAO 也可独立运行",
                                 L"• Dir A Ink: Projective 2nd-order dual-source outline; works without SSAO, clean UI"),
                        DT_LEFT | DT_VCENTER);
            DrawTextBox(dc, g_panel.font_small, RGB(154, 214, 190),
                        RECT{card.left + 12, card.top + 54, card.right - 12, card.top + 72},
                        PickLang(L"• 方向 B 曲率提边: 0 采样法线散度，给石柱/铠甲折角/剑脊刷出倒角高光并压暗凹缝",
                                 L"• Dir B Dry-Brush: 0-fetch normal divergence bevel highlight + subtle seam crevice"),
                        DT_LEFT | DT_VCENTER);
            DrawTextBox(dc, g_panel.font_small, RGB(182, 198, 222),
                        RECT{card.left + 12, card.top + 76, card.right - 12, card.top + 94},
                        PickLang(L"• 几何高光抗闪烁: 复用同组法线导数做能量守恒 GGX 过滤，有效抑制远景金属/栅栏闪烁",
                                 L"• Geometric Specular AA: Energy-preserving normal variance filter stops distant sparkle"),
                        DT_LEFT | DT_VCENTER);
            DrawTextBox(dc, g_panel.font_small, RGB(142, 168, 198),
                        RECT{card.left + 12, card.top + 98, card.right - 12, card.top + 116},
                        PickLang(L"• 拖动滑块自动启用对应效果；滚轮 5% 步进微调，右键滑块一键恢复默认",
                                 L"• Dragging sliders auto-enables effect; Wheel adjusts by 5%; Right-Click resets"),
                        DT_LEFT | DT_VCENTER);
        }
    }

    // Bottom footer bar
    const wchar_t* footer_text = en ? g_panel.status_en.c_str() : g_panel.status_zh.c_str();
    if (g_panel.hover_index >= 0 &&
        static_cast<size_t>(g_panel.hover_index) < zones.size()) {
        const HitTargetKind hover_kind = zones[static_cast<size_t>(g_panel.hover_index)].kind;
        if (hover_kind == HitTargetKind::SmaaOff) {
            footer_text = PickLang(L"关闭 SMAA 1x 抗锯齿", L"Disable SMAA 1x anti-aliasing");
        } else if (hover_kind == HitTargetKind::SmaaColor) {
            footer_text = PickLang(L"SMAA 1x Color: 极速色彩边缘检测 (0.2ms)，消除画面绝大部分几何锯齿",
                                   L"SMAA 1x Color: Ultra-fast luma/chroma edge detection (0.2ms)");
        } else if (hover_kind == HitTargetKind::SmaaDepthColor) {
            footer_text = PickLang(L"SMAA 1x Depth+Color: 二阶线性深度梯度双检，精确锁定 3D 模型轮廓，保护地砖纹理",
                                   L"SMAA 1x Depth+Color: 2nd-order depth gradient guided silhouette AA");
        } else if (hover_kind == HitTargetKind::LutCustomCube) {
            footer_text = IsP2CustomCubeLutLoaded()
                              ? PickLang(L"已检测到 <游戏根目录>\\TL2_CustomLUT.cube，点击即可启用（支持热重载）",
                                         L"Detected <GameRoot>\\TL2_CustomLUT.cube — click to enable (hot-reload)")
                              : PickLang(L"用法: 将 3D .cube 改名为 TL2_CustomLUT.cube 放游戏根目录（支持热重载）",
                                         L"Usage: Rename 3D .cube to TL2_CustomLUT.cube in game root (hot-reload)");
        } else if (hover_kind == HitTargetKind::InkFine) {
            footer_text = PickLang(L"精致细线: 55% 轮廓 · 100% 细笔 · 自适应地图色调",
                                   L"Fine Ink: 55% Outline · 100% Fine Stroke · Adaptive Map Tint");
        } else if (hover_kind == HitTargetKind::InkStandard) {
            footer_text = PickLang(L"手绘标准: 80% 轮廓 · 150% 笔锋 · 暖褐手绘墨水",
                                   L"Hand-Drawn: 80% Outline · 150% Stroke · Warm Sepia Ink");
        } else if (hover_kind == HitTargetKind::InkComicBold) {
            footer_text = PickLang(L"美漫粗墨: 100% 轮廓 · 200% 近粗远细笔锋 · 暗黑炭墨 (推荐)",
                                   L"Comic Bold: 100% Outline · 200% Tapered Pen · Charcoal Ink (Recommended)");
        } else if (hover_kind == HitTargetKind::ToggleCurvDryBrush || hover_kind == HitTargetKind::Slider14) {
            footer_text = PickLang(L"3D 几何曲率干刷提边: 给石柱/铠甲折角/剑脊刷出倒角高光，并开启几何高光抗闪烁",
                                   L"3D Derivative Curvature: Dry-brush highlight on 3D bevels + Geometric Specular AA");
        } else if (hover_kind == HitTargetKind::Slider15) {
            footer_text = PickLang(L"微凹槽与接缝压暗: 联合 3D 凹角与零采样材质微缝，压出甲片/石砖立体渗线阴影 (皮肤自动保护)",
                                   L"Cavity & Seam Darkening: Dual-source 3D concavity + zero-fetch seam wash (skin protected)");
        } else if (hover_kind == HitTargetKind::LangZh) {
            footer_text = L"切换界面语言为简体中文";
        } else if (hover_kind == HitTargetKind::LangEn) {
            footer_text = L"Switch UI language to English";
        }
    }
    FillSolidRect(dc, RECT{0, static_cast<LONG>(kPanelHeight - 30),
                           static_cast<LONG>(kPanelWidth), static_cast<LONG>(kPanelHeight)},
                  RGB(14, 18, 26));
    DrawTextBox(dc, g_panel.font_small, RGB(154, 186, 224),
                RECT{kPaddingX, static_cast<LONG>(kPanelHeight - 28),
                     static_cast<LONG>(kPanelWidth - kPaddingX), static_cast<LONG>(kPanelHeight - 2)},
                footer_text, DT_LEFT | DT_VCENTER);

    g_panel.dirty = false;
}

void HandleHitClickLocked(int hit_idx) {
    if (hit_idx < 0 || hit_idx >= static_cast<int>(GetHitZones().size())) {
        return;
    }
    const HitTargetKind kind = GetHitZones()[static_cast<size_t>(hit_idx)].kind;
    switch (kind) {
        case HitTargetKind::CloseButton:
            g_panel.open = false;
            g_panel.dragging = false;
            g_panel.active_slider_index = -1;
            return;
        case HitTargetKind::LangZh:
            g_panel.language = UiLanguage::ZhCn;
            SetStatusBilingualLocked(L"界面语言已切换为: 简体中文",
                                     L"界面语言已切换为: 简体中文");
            break;
        case HitTargetKind::LangEn:
            g_panel.language = UiLanguage::EnUs;
            SetStatusBilingualLocked(L"UI language switched to: English",
                                     L"UI language switched to: English");
            break;
        case HitTargetKind::TabLighting:
            if (g_panel.active_tab != 0) {
                g_panel.active_tab = 0;
                g_panel.hover_index = -1;
                g_panel.active_slider_index = -1;
                g_panel.dirty = true;
            }
            return;
        case HitTargetKind::TabInkPresets:
            if (g_panel.active_tab != 1) {
                g_panel.active_tab = 1;
                g_panel.hover_index = -1;
                g_panel.active_slider_index = -1;
                g_panel.dirty = true;
            }
            return;
        case HitTargetKind::ResetStrengths: {
            for (size_t i = 0; i < kLightingSliderCount; ++i) {
                kSliderSpecs[i].set_fn(kSliderSpecs[i].default_val);
            }
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"已将全部 12 项光影强度恢复为默认 100%",
                                     L"All 12 lighting strength sliders reset to 100%");
            break;
        }
        case HitTargetKind::ToggleAllOn:
        case HitTargetKind::ToggleAllOff: {
            const bool enable_all = (kind == HitTargetKind::ToggleAllOn);
            VisualConfig next_cfg = CaptureVisualConfigFromEngine();
            next_cfg.phase3_enhance = enable_all;
            next_cfg.af_point_enhance = enable_all;
            next_cfg.p0_rimlit_enhance = enable_all;
            next_cfg.n5_ibl_wrap_enabled = enable_all;
            next_cfg.ao_enabled = enable_all;
            next_cfg.p0_sscs_enabled = enable_all;
            next_cfg.p1_soft_particles = enable_all;
            next_cfg.p2_aerial_vignette = enable_all;
            next_cfg.p2_ssr_enabled = enable_all;
            next_cfg.curv_drybrush_enabled = enable_all;
            ApplyVisualConfigToEngine(next_cfg);
            g_panel.active_custom_slot = -1;
            if (enable_all) {
                SetStatusBilingualLocked(L"已全部开启 9 项实时渲染效果",
                                         L"Enabled all 9 real-time render effects");
            } else {
                SetStatusBilingualLocked(L"已全部关闭 9 项实时渲染效果 (便于原版对比)",
                                         L"Disabled all 9 render effects (vanilla comparison)");
            }
            break;
        }
        case HitTargetKind::TogglePhase3: {
            const bool next = TogglePhase3RuntimeEnhance();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 材质法线细节与边缘光",
                                         L"Enabled: Surface Normals & Rim Lighting");
            } else {
                SetStatusBilingualLocked(L"已关闭: 材质法线细节与边缘光",
                                         L"Disabled: Surface Normals & Rim Lighting");
            }
            break;
        }
        case HitTargetKind::ToggleAfPoint: {
            const bool next = ToggleF11VisualEnhance();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 16x 各向异性过滤 + 动态点光增强",
                                         L"Enabled: 16x Anisotropic Filter + Point Lights");
            } else {
                SetStatusBilingualLocked(L"已关闭: 16x 各向异性过滤 + 动态点光增强",
                                         L"Disabled: 16x Anisotropic Filter + Point Lights");
            }
            break;
        }
        case HitTargetKind::ToggleP0RimLit: {
            const bool next = ToggleP0RimLitEnhance();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 微法线细节 / 金属高光 / 纹理自发光",
                                         L"Enabled: Micro-Normals / Specular / Emissive");
            } else {
                SetStatusBilingualLocked(L"已关闭: 微法线细节 / 金属高光 / 纹理自发光",
                                         L"Disabled: Micro-Normals / Specular / Emissive");
            }
            break;
        }
        case HitTargetKind::ToggleAo: {
            const bool next = ToggleRouteCAoRuntimeEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 屏幕空间环境光遮蔽 (SSAO)",
                                         L"Enabled: Screen-Space Ambient Occlusion (SSAO)");
            } else {
                SetStatusBilingualLocked(L"已关闭: 屏幕空间环境光遮蔽 (SSAO)",
                                         L"Disabled: Screen-Space Ambient Occlusion (SSAO)");
            }
            break;
        }
        case HitTargetKind::ToggleP0Sscs: {
            const bool next = !IsRouteCSscsRuntimeEnabled();
            SetRouteCSscsRuntimeEnabled(next);
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 全分辨率接触阴影 (SSCS) + 冷色调",
                                         L"Enabled: Contact Shadows (SSCS) + Cool Tone");
            } else {
                SetStatusBilingualLocked(L"已关闭: 全分辨率接触阴影 (SSCS) + 冷色调",
                                         L"Disabled: Contact Shadows (SSCS) + Cool Tone");
            }
            break;
        }
        case HitTargetKind::ToggleP1SoftParticles: {
            const bool next = ToggleP1SoftParticlesEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 屏幕空间软粒子",
                                         L"Enabled: Screen-Space Soft Particles");
            } else {
                SetStatusBilingualLocked(L"已关闭: 屏幕空间软粒子",
                                         L"Disabled: Screen-Space Soft Particles");
            }
            break;
        }
        case HitTargetKind::ToggleP2AerialVignette: {
            const bool next = ToggleP2AerialVignetteEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 深度空气透视 + 光学暗角",
                                         L"Enabled: Aerial Perspective + Optical Vignette");
            } else {
                SetStatusBilingualLocked(L"已关闭: 深度空气透视 + 光学暗角",
                                         L"Disabled: Aerial Perspective + Optical Vignette");
            }
            break;
        }
        case HitTargetKind::ToggleP2Ssr: {
            const bool next = ToggleP2SsrEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 局部水面/湿地屏幕空间反射 (SSR)",
                                         L"Enabled: Water / Puddle Reflections (SSR)");
            } else {
                SetStatusBilingualLocked(L"已关闭: 局部水面/湿地屏幕空间反射",
                                         L"Disabled: Water / Puddle Reflections (SSR)");
            }
            break;
        }
        case HitTargetKind::TogglePhase3IblWrap: {
            const bool next = TogglePhase3IblWrap();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 昼夜解析 IBL 金属反光 + 人物柔光 [N5]",
                                         L"Enabled: ToD Analytical IBL Sheen & Wrap [N5]");
            } else {
                SetStatusBilingualLocked(L"已关闭: 昼夜解析 IBL 金属反光 + 人物柔光 [N5]",
                                         L"Disabled: ToD Analytical IBL Sheen & Wrap [N5]");
            }
            break;
        }
        case HitTargetKind::FilterOff:
            SetP2FilterPreset(0);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"画面风格滤镜已设为: 关闭",
                                     L"Visual Style Filter set to: Off");
            break;
        case HitTargetKind::FilterHob:
            SetP2FilterPreset(1);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"画面风格滤镜已设为: Hob 明快",
                                     L"Visual Style Filter set to: Hob Vibrant");
            break;
        case HitTargetKind::FilterDark:
            SetP2FilterPreset(2);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"画面风格滤镜已设为: 暗黑胶片",
                                     L"Visual Style Filter set to: Dark Film");
            break;
        case HitTargetKind::LutOff:
            SetP2LutPreset(0);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"3D LUT 调色已设为: 关闭",
                                     L"3D LUT Color Grading set to: Off");
            break;
        case HitTargetKind::LutTealOrange:
            SetP2LutPreset(1);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"3D LUT 调色已设为: 映画暖青 (Teal & Orange)",
                                     L"3D LUT Color Grading set to: Teal & Orange");
            break;
        case HitTargetKind::LutColdNordic:
            SetP2LutPreset(2);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"3D LUT 调色已设为: 冷峻史诗 (Cold Nordic)",
                                     L"3D LUT Color Grading set to: Cold Nordic");
            break;
        case HitTargetKind::LutCustomCube:
            SetP2LutPreset(3);
            g_panel.active_custom_slot = -1;
            if (IsP2CustomCubeLutLoaded()) {
                SetStatusBilingualLocked(L"3D LUT 已载入: <游戏根目录>\\TL2_CustomLUT.cube",
                                         L"3D LUT loaded: <GameRoot>\\TL2_CustomLUT.cube");
            } else {
                SetStatusBilingualLocked(L"未找到文件: 请将 3D .cube 改名为 TL2_CustomLUT.cube 放游戏根目录",
                                         L"Not found: Rename 3D .cube to TL2_CustomLUT.cube in game root");
            }
            break;
        case HitTargetKind::SmaaOff:
            SetSmaaMode(0);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"抗锯齿已设为: 关闭 (原生边缘)",
                                     L"Anti-Aliasing set to: Off");
            break;
        case HitTargetKind::SmaaColor:
            SetSmaaMode(1);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"抗锯齿已设为: Color (极速色彩边缘检测, 0.2ms)",
                                     L"Anti-Aliasing set to: Color Edge Detection (0.2ms)");
            break;
        case HitTargetKind::SmaaDepthColor:
            SetSmaaMode(2);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"抗锯齿已设为: Depth+Color (二阶线性深度双检, 极致平滑)",
                                     L"Anti-Aliasing set to: Depth+Color (2nd-Order Depth Dual)");
            break;
        case HitTargetKind::ToggleWeatherRain: {
            const bool next = ToggleWeatherRainEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 雨天湿地倒影 (地面动态水坑与波纹)",
                                         L"Enabled: Rain & Wet Ground Reflections (Puddles)");
            } else {
                SetStatusBilingualLocked(L"已关闭: 雨天湿地倒影",
                                         L"Disabled: Rain & Wet Ground Reflections");
            }
            break;
        }
        case HitTargetKind::TimeAuto: {
            SetTimeOfDayLocked(false);
            SetTimeOfDayHours(-1);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"游戏时间已恢复为: 自然昼夜循环",
                                     L"Time of day restored to: Auto day/night cycle");
            break;
        }
        case HitTargetKind::TimeDawn: {
            SetTimeOfDayHours(6);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"游戏时间已设定为: 清晨黎明 (06:00)",
                                     L"Game time set to: Dawn (06:00)");
            break;
        }
        case HitTargetKind::TimeNoon: {
            SetTimeOfDayHours(12);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"游戏时间已设定为: 正午日光 (12:00)",
                                     L"Game time set to: Noon (12:00)");
            break;
        }
        case HitTargetKind::TimeDusk: {
            SetTimeOfDayHours(18);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"游戏时间已设定为: 傍晚黄昏 (18:00)",
                                     L"Game time set to: Dusk (18:00)");
            break;
        }
        case HitTargetKind::TimeMidnight: {
            SetTimeOfDayHours(24);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"游戏时间已设定为: 深夜午夜 (24:00)",
                                     L"Game time set to: Midnight (24:00)");
            break;
        }
        case HitTargetKind::InkOff: {
            SetInkPreset(0);
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"手绘实体剪影描边已关闭",
                                     L"Stylized Silhouette Ink disabled");
            break;
        }
        case HitTargetKind::InkFine:
        case HitTargetKind::InkStandard:
        case HitTargetKind::InkComicBold: {
            const int p = static_cast<int>(kind) - static_cast<int>(HitTargetKind::InkOff);
            const auto& r = kInkRecipes[static_cast<size_t>(p - 1)];
            SetInkPreset(p);
            SetInkSilhouettePct(r.sil);
            SetInkWeightPct(r.weight);
            SetInkTintMode(r.tint);
            g_panel.active_custom_slot = -1;
            const wchar_t* names_zh[3] = {L"精致细线 (55%·100%)", L"手绘标准 (80%·150%)", L"美漫粗墨 (100%·200%)"};
            const wchar_t* names_en[3] = {L"Fine Ink (55%·100%)", L"Hand-Drawn (80%·150%)", L"Comic Bold (100%·200%)"};
            wchar_t msg_zh[96] = {};
            wchar_t msg_en[96] = {};
            swprintf_s(msg_zh, L"手绘描边风格已切换: %ls", names_zh[p - 1]);
            swprintf_s(msg_en, L"Stylized Ink preset: %ls", names_en[p - 1]);
            SetStatusBilingualLocked(msg_zh, msg_en);
            break;
        }
        case HitTargetKind::InkTintAdaptive:
        case HitTargetKind::InkTintWarm:
        case HitTargetKind::InkTintCool:
        case HitTargetKind::InkTintCharcoal: {
            const int mode = static_cast<int>(kind) - static_cast<int>(HitTargetKind::InkTintAdaptive);
            SetInkTintMode(mode);
            if (GetInkPreset() > 0) {
                SetInkPreset(DetectMatchingInkPreset(GetInkSilhouettePct(), GetInkWeightPct(), mode));
            }
            g_panel.active_custom_slot = -1;
            const wchar_t* tints_zh[4] = {L"自适应地图色", L"暖褐手绘墨", L"冷靛墨水", L"暗黑炭墨"};
            const wchar_t* tints_en[4] = {L"Adaptive Map Hue", L"Warm Sepia", L"Cool Indigo", L"Charcoal"};
            wchar_t msg_zh[96] = {};
            wchar_t msg_en[96] = {};
            swprintf_s(msg_zh, L"墨水色调已设为: %ls", tints_zh[mode]);
            swprintf_s(msg_en, L"Ink tint set to: %ls", tints_en[mode]);
            SetStatusBilingualLocked(msg_zh, msg_en);
            break;
        }
        case HitTargetKind::ToggleCurvDryBrush: {
            const bool next = TogglePhase3Curvature();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusBilingualLocked(L"已开启: 3D 几何曲率干刷提边 + 几何高光抗闪烁",
                                         L"Enabled: 3D Geometric Curvature Dry-Brush & Specular AA");
            } else {
                SetStatusBilingualLocked(L"已关闭: 3D 几何曲率干刷提边 + 几何高光抗闪烁",
                                         L"Disabled: 3D Geometric Curvature Dry-Brush & Specular AA");
            }
            break;
        }
        case HitTargetKind::BuiltinFullHd:
            ApplyVisualConfigToEngine(MakeBuiltinPreset(0));
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"已应用内置预设: 全开高清",
                                     L"Applied built-in preset: Full HD+");
            break;
        case HitTargetKind::BuiltinDarkDungeon:
            ApplyVisualConfigToEngine(MakeBuiltinPreset(1));
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"已应用内置预设: 暗黑地牢",
                                     L"Applied built-in preset: Dark Dungeon");
            break;
        case HitTargetKind::BuiltinVanilla:
            ApplyVisualConfigToEngine(MakeBuiltinPreset(2));
            g_panel.active_custom_slot = -1;
            SetStatusBilingualLocked(L"已应用内置预设: 纯原版",
                                     L"Applied built-in preset: Vanilla");
            break;
        case HitTargetKind::CustomLoad0:
        case HitTargetKind::CustomLoad1:
        case HitTargetKind::CustomLoad2:
        case HitTargetKind::CustomLoad3:
        case HitTargetKind::CustomLoad4:
        case HitTargetKind::CustomLoad5:
        case HitTargetKind::CustomLoad6:
        case HitTargetKind::CustomLoad7:
        case HitTargetKind::CustomLoad8:
        case HitTargetKind::CustomLoad9: {
            const int slot = static_cast<int>(kind) - static_cast<int>(HitTargetKind::CustomLoad0);
            if (g_panel.presets[static_cast<size_t>(slot)].used) {
                ApplyVisualConfigToEngine(g_panel.presets[static_cast<size_t>(slot)].cfg);
                g_panel.active_custom_slot = slot;
                wchar_t msg_zh[64] = {};
                wchar_t msg_en[64] = {};
                swprintf_s(msg_zh, L"已切换至自定义预设 %d", slot + 1);
                swprintf_s(msg_en, L"Loaded Custom Slot %d", slot + 1);
                SetStatusBilingualLocked(msg_zh, msg_en);
            } else {
                wchar_t msg_zh[64] = {};
                wchar_t msg_en[64] = {};
                swprintf_s(msg_zh, L"预设 %d 为空，请先点击右侧 [保存]", slot + 1);
                swprintf_s(msg_en, L"Slot %d is empty — click [Save] on the right first", slot + 1);
                SetStatusBilingualLocked(msg_zh, msg_en);
                g_panel.dirty = true;
                return;
            }
            break;
        }
        case HitTargetKind::CustomSave0:
        case HitTargetKind::CustomSave1:
        case HitTargetKind::CustomSave2:
        case HitTargetKind::CustomSave3:
        case HitTargetKind::CustomSave4:
        case HitTargetKind::CustomSave5:
        case HitTargetKind::CustomSave6:
        case HitTargetKind::CustomSave7:
        case HitTargetKind::CustomSave8:
        case HitTargetKind::CustomSave9: {
            const int slot = static_cast<int>(kind) - static_cast<int>(HitTargetKind::CustomSave0);
            g_panel.presets[static_cast<size_t>(slot)].used = true;
            g_panel.presets[static_cast<size_t>(slot)].cfg = CaptureVisualConfigFromEngine();
            g_panel.active_custom_slot = slot;
            wchar_t msg_zh[64] = {};
            wchar_t msg_en[64] = {};
            swprintf_s(msg_zh, L"已保存当前配置至 预设 %d", slot + 1);
            swprintf_s(msg_en, L"Saved current settings to Slot %d", slot + 1);
            SetStatusBilingualLocked(msg_zh, msg_en);
            break;
        }
        default:
            return;
    }

    SaveConfigFileLocked(nullptr);
    g_panel.dirty = true;
}

bool IsMouseMessage(UINT msg) {
    switch (msg) {
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MBUTTONDBLCLK:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            return true;
        default:
            return false;
    }
}

constexpr UINT_PTR kPanelSubclassId = 0x544C3246ULL;  // 'TL2F'

LRESULT CALLBACK PanelHookWndProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR uIdSubclass,
    DWORD_PTR /*dwRefData*/) {
    bool swallow = false;
    bool need_release_capture = false;
    bool need_set_capture = false;
    bool remove_self = false;

    {
        std::lock_guard<std::mutex> lock(g_panel.mutex);

        if (msg == WM_NCDESTROY) {
            g_panel.hwnd = nullptr;
            g_panel.dragging = false;
            g_panel.active_slider_index = -1;
            g_wndproc_attached.store(false, std::memory_order_release);
            remove_self = true;
        } else if (msg == WM_CAPTURECHANGED && (g_panel.dragging || g_panel.active_slider_index >= 0)) {
            g_panel.dragging = false;
            g_panel.active_slider_index = -1;
            g_panel.dirty = true;
        } else if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wParam == VK_F8) {
            if ((lParam & (1LL << 30)) == 0) {
                g_panel.open = !g_panel.open;
                g_panel.dirty = true;
                if (!g_panel.open) {
                    g_panel.dragging = false;
                    g_panel.active_slider_index = -1;
                    need_release_capture = (::GetCapture() == hwnd);
                }
            }
            g_panel.swallow_f8_keyup = true;
            swallow = true;
        } else if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wParam == VK_F8 && g_panel.swallow_f8_keyup) {
            g_panel.swallow_f8_keyup = false;
            swallow = true;
        } else if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wParam == VK_ESCAPE && g_panel.open) {
            g_panel.open = false;
            g_panel.dragging = false;
            g_panel.active_slider_index = -1;
            g_panel.dirty = true;
            g_panel.swallow_esc_keyup = true;
            need_release_capture = (::GetCapture() == hwnd);
            swallow = true;
        } else if ((msg == WM_KEYUP || msg == WM_SYSKEYUP) && wParam == VK_ESCAPE && g_panel.swallow_esc_keyup) {
            g_panel.swallow_esc_keyup = false;
            swallow = true;
        } else if (g_panel.open && IsMouseMessage(msg)) {
            ClampPanelPosLocked();

            float rt_x = 0.0f;
            float rt_y = 0.0f;
            bool have_pt = false;
            if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (::ScreenToClient(hwnd, &pt)) {
                    have_pt = ClientPointToRenderTarget(hwnd, MAKELPARAM(pt.x, pt.y), rt_x, rt_y);
                }
            } else {
                have_pt = ClientPointToRenderTarget(hwnd, lParam, rt_x, rt_y);
            }

            if (have_pt) {
                if (g_panel.dragging && msg == WM_MOUSEMOVE) {
                    g_panel.has_custom_pos = true;
                    g_panel.pos_x = rt_x - static_cast<float>(g_panel.drag_offset_x);
                    g_panel.pos_y = rt_y - static_cast<float>(g_panel.drag_offset_y);
                    ClampPanelPosLocked();
                    g_panel.cursor_panel.x = static_cast<LONG>(rt_x);
                    g_panel.cursor_panel.y = static_cast<LONG>(rt_y);
                    g_panel.cursor_inside = true;
                    swallow = true;
                } else if (g_panel.dragging && msg == WM_LBUTTONUP) {
                    g_panel.dragging = false;
                    need_release_capture = (::GetCapture() == hwnd);
                    swallow = true;
                } else if (g_panel.active_slider_index >= 0 && msg == WM_MOUSEMOVE) {
                    const int local_x = static_cast<int>(rt_x - g_panel.pos_x);
                    if (g_panel.active_slider_index == kSliderTimeIndex) {
                        const int h = HourFromTrackX(local_x);
                        SetTimeOfDayHours(h);
                        SetTimeOfDayLocked(true);
                        g_panel.active_custom_slot = -1;
                        wchar_t msg_zh[64] = {};
                        wchar_t msg_en[64] = {};
                        swprintf_s(msg_zh, L"游戏时间已调节至: %02d:00 (昼夜锁定)", h);
                        swprintf_s(msg_en, L"Game time set to: %02d:00 (Locked)", h);
                        SetStatusBilingualLocked(msg_zh, msg_en);
                        g_panel.dirty = true;
                    } else {
                        ApplyEffectStrengthByIndex(g_panel.active_slider_index,
                                                   PctFromTrackXForSlider(g_panel.active_slider_index, local_x));
                    }
                    g_panel.cursor_panel.x = static_cast<LONG>(rt_x);
                    g_panel.cursor_panel.y = static_cast<LONG>(rt_y);
                    g_panel.cursor_inside = true;
                    swallow = true;
                } else if (g_panel.active_slider_index >= 0 && msg == WM_LBUTTONUP) {
                    const int local_x = static_cast<int>(rt_x - g_panel.pos_x);
                    if (g_panel.active_slider_index == kSliderTimeIndex) {
                        const int h = HourFromTrackX(local_x);
                        SetTimeOfDayHours(h);
                        SetTimeOfDayLocked(true);
                        g_panel.active_custom_slot = -1;
                        wchar_t msg_zh[64] = {};
                        wchar_t msg_en[64] = {};
                        swprintf_s(msg_zh, L"游戏时间已锁定为: %02d:00", h);
                        swprintf_s(msg_en, L"Game time locked at: %02d:00", h);
                        SetStatusBilingualLocked(msg_zh, msg_en);
                    } else {
                        ApplyEffectStrengthByIndex(g_panel.active_slider_index,
                                                   PctFromTrackXForSlider(g_panel.active_slider_index, local_x));
                    }
                    g_panel.active_slider_index = -1;
                    need_release_capture = (::GetCapture() == hwnd);
                    SaveConfigFileLocked(nullptr);
                    swallow = true;
                } else {
                    const int local_x = static_cast<int>(rt_x - g_panel.pos_x);
                    const int local_y = static_cast<int>(rt_y - g_panel.pos_y);
                    const bool over_panel =
                        (local_x >= 0 && local_y >= 0 &&
                         local_x < static_cast<int>(kPanelWidth) &&
                         local_y < static_cast<int>(kPanelHeight));
                    g_panel.cursor_panel.x = static_cast<LONG>(rt_x);
                    g_panel.cursor_panel.y = static_cast<LONG>(rt_y);
                    g_panel.cursor_inside = true;

                    const int new_hover = over_panel ? HitTestPanelLocal(local_x, local_y) : -1;
                    if (new_hover != g_panel.hover_index) {
                        g_panel.hover_index = new_hover;
                        g_panel.dirty = true;
                    }

                    if (over_panel) {
                        swallow = true;
                        if ((msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) && new_hover >= 0) {
                            const HitTargetKind kind =
                                GetHitZones()[static_cast<size_t>(new_hover)].kind;
                            if (kind == HitTargetKind::TitleDrag) {
                                g_panel.dragging = true;
                                g_panel.drag_offset_x = local_x;
                                g_panel.drag_offset_y = local_y;
                                need_set_capture = true;
                            } else if (kind >= HitTargetKind::Slider0 && kind <= HitTargetKind::Slider15) {
                                const int s_idx = static_cast<int>(kind) - static_cast<int>(HitTargetKind::Slider0);
                                const bool full_row_slider = (s_idx == 12 || s_idx == 13 || s_idx == 15);
                                const bool in_track = full_row_slider
                                                          ? (local_x >= kSliderTrackLeft - 8 && local_x <= kSliderTrackRight + 8)
                                                          : (local_x <= kSliderTrackRight + 8);
                                if (in_track) {
                                    g_panel.active_slider_index = s_idx;
                                    need_set_capture = true;
                                    ApplyEffectStrengthByIndex(s_idx, PctFromTrackXForSlider(s_idx, local_x));
                                }
                            } else if (kind == HitTargetKind::SliderTime) {
                                if (local_x <= kSliderTrackRight + 8) {
                                    g_panel.active_slider_index = kSliderTimeIndex;
                                    need_set_capture = true;
                                    const int h = HourFromTrackX(local_x);
                                    SetTimeOfDayHours(h);
                                    SetTimeOfDayLocked(true);
                                    g_panel.active_custom_slot = -1;
                                    wchar_t msg_zh[64] = {};
                                    wchar_t msg_en[64] = {};
                                    swprintf_s(msg_zh, L"游戏时间已调节至: %02d:00 (昼夜锁定)", h);
                                    swprintf_s(msg_en, L"Game time set to: %02d:00 (Locked)", h);
                                    SetStatusBilingualLocked(msg_zh, msg_en);
                                    g_panel.dirty = true;
                                }
                            } else {
                                HandleHitClickLocked(new_hover);
                                if (!g_panel.open) {
                                    need_release_capture = (::GetCapture() == hwnd);
                                }
                            }
                        } else if (msg == WM_RBUTTONDOWN && new_hover >= 0) {
                            const HitTargetKind kind =
                                GetHitZones()[static_cast<size_t>(new_hover)].kind;
                            if (kind >= HitTargetKind::Slider0 && kind <= HitTargetKind::Slider15) {
                                const int s_idx = static_cast<int>(kind) - static_cast<int>(HitTargetKind::Slider0);
                                ApplyEffectStrengthByIndex(s_idx, kSliderSpecs[static_cast<size_t>(s_idx)].default_val);
                                SaveConfigFileLocked(nullptr);
                            } else if (kind == HitTargetKind::SliderTime) {
                                SetTimeOfDayLocked(false);
                                SetTimeOfDayHours(-1);
                                g_panel.active_custom_slot = -1;
                                SetStatusBilingualLocked(L"游戏时间已恢复为: 自然昼夜循环",
                                                         L"Game time restored to: Auto day/night cycle");
                                g_panel.dirty = true;
                                SaveConfigFileLocked(nullptr);
                            }
                        } else if (msg == WM_MOUSEWHEEL && new_hover >= 0) {
                            const HitTargetKind kind =
                                GetHitZones()[static_cast<size_t>(new_hover)].kind;
                            int s_idx = -1;
                            if (kind >= HitTargetKind::Slider0 && kind <= HitTargetKind::Slider15) {
                                s_idx = static_cast<int>(kind) - static_cast<int>(HitTargetKind::Slider0);
                            } else if (kind >= HitTargetKind::TogglePhase3 && kind <= HitTargetKind::ToggleP2Ssr) {
                                const size_t row = static_cast<size_t>(kind) - static_cast<size_t>(HitTargetKind::TogglePhase3);
                                if (row < kSection1SliderIndices.size()) {
                                    s_idx = kSection1SliderIndices[row];
                                }
                            } else if (kind == HitTargetKind::ToggleWeatherRain) {
                                s_idx = 10;
                            } else if (kind == HitTargetKind::ToggleCurvDryBrush) {
                                s_idx = 14;
                            } else if (kind >= HitTargetKind::FilterOff && kind <= HitTargetKind::FilterDark) {
                                s_idx = 8;
                            } else if (kind >= HitTargetKind::LutOff && kind <= HitTargetKind::LutCustomCube) {
                                s_idx = 9;
                            }
                            const int wheel_delta = GET_WHEEL_DELTA_WPARAM(wParam);
                            if (s_idx >= 0 && wheel_delta != 0) {
                                const int step = ((GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) ? 10 : 5) *
                                                 ((wheel_delta > 0) ? 1 : -1);
                                ApplyEffectStrengthByIndex(s_idx, GetEffectStrengthByIndex(s_idx) + step);
                                SaveConfigFileLocked(nullptr);
                            } else if (kind == HitTargetKind::SliderTime && wheel_delta != 0) {
                                int cur = GetTimeOfDayHours();
                                if (cur < 0) cur = 12;
                                int next_h = cur + (wheel_delta > 0 ? 1 : -1);
                                next_h = (next_h % 24 + 24) % 24;
                                SetTimeOfDayHours(next_h);
                                SetTimeOfDayLocked(true);
                                g_panel.active_custom_slot = -1;
                                wchar_t msg_zh[64] = {};
                                wchar_t msg_en[64] = {};
                                swprintf_s(msg_zh, L"游戏时间已调节至: %02d:00 (昼夜锁定)", next_h);
                                swprintf_s(msg_en, L"Game time set to: %02d:00 (Locked)", next_h);
                                SetStatusBilingualLocked(msg_zh, msg_en);
                                g_panel.dirty = true;
                                SaveConfigFileLocked(nullptr);
                            }
                        }
                    }
                }
            }
        }
    }

    if (need_set_capture) {
        ::SetCapture(hwnd);
    }
    if (need_release_capture) {
        ::ReleaseCapture();
    }
    if (remove_self) {
        ::RemoveWindowSubclass(hwnd, &PanelHookWndProc, uIdSubclass);
    }

    if (swallow) {
        return 0;
    }
    return ::DefSubclassProc(hwnd, msg, wParam, lParam);
}

}  // namespace

VisualConfig CaptureVisualConfigFromEngine() {
    VisualConfig cfg;
    cfg.phase3_enhance = IsPhase3RuntimeEnhanceEnabled();
    cfg.af_point_enhance = IsF11VisualEnhanceEnabled();
    cfg.p0_rimlit_enhance = IsP0RimLitEnhanceEnabled();
    cfg.ao_enabled = IsRouteCAoRuntimeEnabled();
    cfg.p0_sscs_enabled = IsRouteCSscsRuntimeEnabled();
    cfg.p1_soft_particles = IsP1SoftParticlesEnabled();
    cfg.p2_aerial_vignette = IsP2AerialVignetteEnabled();
    cfg.p2_ssr_enabled = IsP2SsrEnabled();
    cfg.n5_ibl_wrap_enabled = IsPhase3IblWrapEnabled();
    cfg.p2_filter_preset = ClampFilterPreset(GetP2FilterPreset());
    cfg.p2_lut_preset = ClampLutPreset(GetP2LutPreset());
    cfg.smaa_mode = ClampSmaaMode(GetSmaaMode());
    cfg.weather_rain_enabled = IsWeatherRainEnabled();
    cfg.weather_rain_strength = GetWeatherRainStrengthPct();
    cfg.time_of_day_locked = IsTimeOfDayLocked();
    cfg.time_of_day_hours = cfg.time_of_day_locked ? GetTimeOfDayHours() : -1;
    cfg.ink_preset = ClampInkPreset(GetInkPreset());
    cfg.ink_tint_mode = ClampInkTintMode(GetInkTintMode());
    cfg.curv_drybrush_enabled = IsPhase3CurvatureEnabled();
    for (const auto& spec : kSliderSpecs) {
        cfg.*(spec.member) = ClampSliderValue(spec, spec.get_fn());
    }
    return cfg;
}

void ApplyVisualConfigToEngine(const VisualConfig& cfg) {
    SetPhase3RuntimeEnhanceEnabled(cfg.phase3_enhance);
    SetF11VisualEnhanceEnabled(cfg.af_point_enhance);
    SetP0RimLitEnhanceEnabled(cfg.p0_rimlit_enhance);
    SetRouteCAoRuntimeEnabled(cfg.ao_enabled);
    SetRouteCSscsRuntimeEnabled(cfg.p0_sscs_enabled);
    SetP1SoftParticlesEnabled(cfg.p1_soft_particles);
    SetP2AerialVignetteEnabled(cfg.p2_aerial_vignette);
    SetP2SsrEnabled(cfg.p2_ssr_enabled);
    SetPhase3IblWrapEnabled(cfg.n5_ibl_wrap_enabled);
    SetP2FilterPreset(ClampFilterPreset(cfg.p2_filter_preset));
    SetP2LutPreset(ClampLutPreset(cfg.p2_lut_preset));
    SetSmaaMode(ClampSmaaMode(cfg.smaa_mode));
    SetWeatherRainEnabled(cfg.weather_rain_enabled);
    SetWeatherRainStrengthPct(cfg.weather_rain_strength);
    if (cfg.time_of_day_locked && cfg.time_of_day_hours >= 0) {
        SetTimeOfDayHours(cfg.time_of_day_hours);
        SetTimeOfDayLocked(true);
    } else {
        SetTimeOfDayLocked(false);
        SetTimeOfDayHours(-1);
    }
    SetInkPreset(ClampInkPreset(cfg.ink_preset));
    SetInkTintMode(ClampInkTintMode(cfg.ink_tint_mode));
    SetPhase3CurvatureEnabled(cfg.curv_drybrush_enabled);
    for (const auto& spec : kSliderSpecs) {
        spec.set_fn(ClampSliderValue(spec, cfg.*(spec.member)));
    }
}

std::wstring ResolveDefaultConfigIniPath() {
    return GetExecutableDirectory() + L"\\TL2_RouteB_Config.ini";
}

bool LoadVisualConfigAndPresets(const wchar_t* ini_path_override) {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    const std::wstring target =
        (ini_path_override && ini_path_override[0]) ? std::wstring(ini_path_override)
                                                    : ResolveDefaultConfigIniPath();
    g_panel.ini_path = target;

    const VisualConfig defaults{};
    const UiLanguage sys_lang = DetectSystemDefaultUiLanguage();
    const DWORD attrs = ::GetFileAttributesW(target.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        g_panel.language = sys_lang;
        ApplyVisualConfigToEngine(defaults);
        g_panel.presets = {};
        g_panel.active_custom_slot = -1;
        g_panel.dirty = true;
        return SaveConfigFileLocked(target.c_str());
    }

    const wchar_t* sys_lang_str = (sys_lang == UiLanguage::EnUs) ? L"en" : L"zh";
    wchar_t lang_buf[16] = {};
    ::GetPrivateProfileStringW(L"Panel", L"Language", sys_lang_str, lang_buf, 16, target.c_str());
    if (_wcsicmp(lang_buf, L"en") == 0 || _wcsicmp(lang_buf, L"en-us") == 0 ||
        _wcsicmp(lang_buf, L"1") == 0) {
        g_panel.language = UiLanguage::EnUs;
    } else {
        g_panel.language = UiLanguage::ZhCn;
    }

    const VisualConfig loaded_active = LoadVisualConfigFromSection(L"Active", defaults, target.c_str());
    ApplyVisualConfigToEngine(loaded_active);

    for (int i = 0; i < kCustomPresetCount; ++i) {
        wchar_t sec[32] = {};
        swprintf_s(sec, L"Preset%d", i + 1);
        const bool used = ReadIniInt(sec, L"Used", 0, target.c_str()) != 0;
        g_panel.presets[static_cast<size_t>(i)].used = used;
        g_panel.presets[static_cast<size_t>(i)].cfg =
            used ? LoadVisualConfigFromSection(sec, defaults, target.c_str()) : VisualConfig{};
    }
    g_panel.dirty = true;
    return true;
}

bool SaveVisualConfigAndPresets(const wchar_t* ini_path_override) {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    return SaveConfigFileLocked(ini_path_override);
}

VisualConfig MakeBuiltinPreset(int builtin_index) {
    VisualConfig cfg;
    switch (builtin_index) {
        case 0:  // 全开高清 (Hob 明快)
            cfg.phase3_enhance = true;
            cfg.af_point_enhance = true;
            cfg.p0_rimlit_enhance = true;
            cfg.ao_enabled = true;
            cfg.p0_sscs_enabled = true;
            cfg.p1_soft_particles = true;
            cfg.p2_aerial_vignette = true;
            cfg.p2_ssr_enabled = true;
            cfg.n5_ibl_wrap_enabled = true;
            cfg.curv_drybrush_enabled = true;
            cfg.p2_filter_preset = 1;
            cfg.p2_lut_preset = 0;
            cfg.smaa_mode = 2;
            break;
        case 1:  // 暗黑地牢
            cfg.phase3_enhance = true;
            cfg.af_point_enhance = true;
            cfg.p0_rimlit_enhance = true;
            cfg.ao_enabled = true;
            cfg.p0_sscs_enabled = true;
            cfg.p1_soft_particles = true;
            cfg.p2_aerial_vignette = true;
            cfg.p2_ssr_enabled = true;
            cfg.n5_ibl_wrap_enabled = true;
            cfg.curv_drybrush_enabled = true;
            cfg.p2_filter_preset = 2;
            cfg.p2_lut_preset = 0;
            cfg.smaa_mode = 2;
            break;
        case 2:  // 纯原版
        default:
            cfg.phase3_enhance = false;
            cfg.af_point_enhance = false;
            cfg.p0_rimlit_enhance = false;
            cfg.ao_enabled = false;
            cfg.p0_sscs_enabled = false;
            cfg.p1_soft_particles = false;
            cfg.p2_aerial_vignette = false;
            cfg.p2_ssr_enabled = false;
            cfg.n5_ibl_wrap_enabled = false;
            cfg.curv_drybrush_enabled = false;
            cfg.p2_filter_preset = 0;
            cfg.p2_lut_preset = 0;
            cfg.smaa_mode = 0;
            break;
    }
    return cfg;
}

bool SetAllRenderTogglesEnabled(bool enabled) {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    VisualConfig next_cfg = CaptureVisualConfigFromEngine();
    next_cfg.phase3_enhance = enabled;
    next_cfg.af_point_enhance = enabled;
    next_cfg.p0_rimlit_enhance = enabled;
    next_cfg.ao_enabled = enabled;
    next_cfg.p0_sscs_enabled = enabled;
    next_cfg.p1_soft_particles = enabled;
    next_cfg.p2_aerial_vignette = enabled;
    next_cfg.p2_ssr_enabled = enabled;
    next_cfg.n5_ibl_wrap_enabled = enabled;
    next_cfg.curv_drybrush_enabled = enabled;
    ApplyVisualConfigToEngine(next_cfg);
    g_panel.active_custom_slot = -1;
    g_panel.dirty = true;
    return SaveConfigFileLocked(nullptr);
}

bool ApplyBuiltinPreset(int builtin_index) {
    if (builtin_index < 0 || builtin_index > 2) return false;
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    ApplyVisualConfigToEngine(MakeBuiltinPreset(builtin_index));
    g_panel.active_custom_slot = -1;
    g_panel.dirty = true;
    return SaveConfigFileLocked(nullptr);
}

bool SaveCustomPreset(int slot_index) {
    if (slot_index < 0 || slot_index >= kCustomPresetCount) return false;
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    g_panel.presets[static_cast<size_t>(slot_index)].used = true;
    g_panel.presets[static_cast<size_t>(slot_index)].cfg = CaptureVisualConfigFromEngine();
    g_panel.active_custom_slot = slot_index;
    g_panel.dirty = true;
    return SaveConfigFileLocked(nullptr);
}

bool ApplyCustomPreset(int slot_index) {
    if (slot_index < 0 || slot_index >= kCustomPresetCount) return false;
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    const PresetSlot& slot = g_panel.presets[static_cast<size_t>(slot_index)];
    if (!slot.used) return false;
    ApplyVisualConfigToEngine(slot.cfg);
    g_panel.active_custom_slot = slot_index;
    g_panel.dirty = true;
    return SaveConfigFileLocked(nullptr);
}

PresetSlot GetCustomPresetSlot(int slot_index) {
    if (slot_index < 0 || slot_index >= kCustomPresetCount) return {};
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    return g_panel.presets[static_cast<size_t>(slot_index)];
}

void ResetConfigPanelStateForTest() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    g_panel.open = false;
    g_panel.dirty = true;
    g_panel.active_tab = 0;
    g_panel.has_custom_pos = false;
    g_panel.dragging = false;
    g_panel.active_slider_index = -1;
    g_panel.hover_index = -1;
    g_panel.language = UiLanguage::ZhCn;
    g_panel.presets = {};
    g_panel.active_custom_slot = -1;
    g_panel.ini_path.clear();
    SetStatusBilingualLocked(kDefaultStatusZh, kDefaultStatusEn);
    ApplyVisualConfigToEngine(VisualConfig{});
}

UiLanguage DetectSystemDefaultUiLanguage() {
    const LANGID lang = ::GetUserDefaultUILanguage();
    return (PRIMARYLANGID(lang) == LANG_CHINESE) ? UiLanguage::ZhCn : UiLanguage::EnUs;
}

UiLanguage GetUiLanguage() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    return g_panel.language;
}

void SetUiLanguage(UiLanguage lang) {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    g_panel.language = (lang == UiLanguage::EnUs) ? UiLanguage::EnUs : UiLanguage::ZhCn;
    g_panel.dirty = true;
}

UiLanguage ToggleUiLanguage() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    g_panel.language =
        (g_panel.language == UiLanguage::ZhCn) ? UiLanguage::EnUs : UiLanguage::ZhCn;
    g_panel.dirty = true;
    return g_panel.language;
}

void ToggleConfigPanelOpen() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    g_panel.open = !g_panel.open;
    g_panel.dragging = false;
    g_panel.dirty = true;
}

void SetConfigPanelOpen(bool open) {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    g_panel.open = open;
    if (!open) g_panel.dragging = false;
    g_panel.dirty = true;
}

bool IsConfigPanelOpen() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    return g_panel.open;
}

bool AttachPanelWindow(HWND hwnd) {
    if (!hwnd || !::IsWindow(hwnd)) {
        return false;
    }
    HWND prev_hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_panel.mutex);
        if (g_panel.hwnd == hwnd && g_wndproc_attached.load(std::memory_order_acquire)) {
            return true;
        }
        prev_hwnd = g_panel.hwnd;
        g_panel.hwnd = nullptr;
        g_wndproc_attached.store(false, std::memory_order_release);
    }
    if (prev_hwnd && ::IsWindow(prev_hwnd)) {
        ::RemoveWindowSubclass(prev_hwnd, &PanelHookWndProc, kPanelSubclassId);
    }
    if (!::SetWindowSubclass(hwnd, &PanelHookWndProc, kPanelSubclassId, 0)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_panel.mutex);
        g_panel.hwnd = hwnd;
        g_wndproc_attached.store(true, std::memory_order_release);
    }
    return true;
}

void DetachPanelWindow() {
    HWND hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_panel.mutex);
        hwnd = g_panel.hwnd;
        g_panel.hwnd = nullptr;
        g_panel.dragging = false;
        g_panel.active_slider_index = -1;
        g_wndproc_attached.store(false, std::memory_order_release);
    }
    if (hwnd && ::IsWindow(hwnd)) {
        if (::GetCapture() == hwnd) {
            ::ReleaseCapture();
        }
        ::RemoveWindowSubclass(hwnd, &PanelHookWndProc, kPanelSubclassId);
    }
}

bool IsPanelWindowAttached() {
    return g_wndproc_attached.load(std::memory_order_acquire);
}

void ShutdownConfigPanel() {
    DetachPanelWindow();
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    DestroyGdiSurfaceLocked();
    g_panel.open = false;
}

bool PollFallbackConfigPanelHotkey() {
    if (g_wndproc_attached.load(std::memory_order_acquire)) {
        return false;
    }
    static bool prev_f8 = false;
    const bool f8_down = (::GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    const bool pressed = f8_down && !prev_f8;
    prev_f8 = f8_down;
    if (pressed) {
        ToggleConfigPanelOpen();
        return true;
    }
    return false;
}

bool RenderConfigPanelOverlay(
    void* /*rw*/,
    ID3D11DeviceContext* ctx,
    ID3D11RenderTargetView* target_rtv,
    ConfigPanelLogFn logger) {
    if (!ctx || !target_rtv) return false;

    bool is_open = false;
    {
        std::lock_guard<std::mutex> lock(g_panel.mutex);
        is_open = g_panel.open;
    }
    if (!is_open) return false;

    // Determine backbuffer dimensions from target_rtv
    ID3D11Resource* rt_res = nullptr;
    target_rtv->GetResource(&rt_res);
    float vp_w = 1280.0f;
    float vp_h = 720.0f;
    if (rt_res) {
        ID3D11Texture2D* tex2d = nullptr;
        if (SUCCEEDED(rt_res->QueryInterface(__uuidof(ID3D11Texture2D),
                                             reinterpret_cast<void**>(&tex2d))) &&
            tex2d) {
            D3D11_TEXTURE2D_DESC desc{};
            tex2d->GetDesc(&desc);
            if (desc.Width > 0 && desc.Height > 0) {
                vp_w = static_cast<float>(desc.Width);
                vp_h = static_cast<float>(desc.Height);
            }
            tex2d->Release();
        }
        rt_res->Release();
    }

    RouteCPanelOverlayRequest req{};
    req.ctx = ctx;
    req.target_rtv = target_rtv;
    req.tex_w = kPanelWidth;
    req.tex_h = kPanelHeight;
    req.box_w = static_cast<float>(kPanelWidth);
    req.box_h = static_cast<float>(kPanelHeight);
    req.panel_alpha = 0.96f;

    {
        std::lock_guard<std::mutex> lock(g_panel.mutex);
        g_panel.last_vp_w = vp_w;
        g_panel.last_vp_h = vp_h;
        ClampPanelPosLocked();

        // Update live cursor position via GetCursorPos so cursor renders smoothly even if static.
        if (g_panel.hwnd && ::IsWindow(g_panel.hwnd)) {
            POINT pt{};
            RECT rc{};
            if (::GetCursorPos(&pt) && ::ScreenToClient(g_panel.hwnd, &pt) &&
                ::GetClientRect(g_panel.hwnd, &rc)) {
                const float cw = static_cast<float>(rc.right - rc.left);
                const float ch = static_cast<float>(rc.bottom - rc.top);
                if (cw > 1.0f && ch > 1.0f) {
                    req.cursor_x = static_cast<float>(pt.x) * (vp_w / cw);
                    req.cursor_y = static_cast<float>(pt.y) * (vp_h / ch);
                    req.draw_cursor = true;
                }
            }
        }

        req.upload_dirty = g_panel.dirty || !g_panel.dib_pixels;
        if (req.upload_dirty) {
            PaintPanelToDibLocked();
        }
        req.bgra_pixels = g_panel.dib_pixels;
        req.box_x = g_panel.pos_x;
        req.box_y = g_panel.pos_y;
    }

    if (!req.bgra_pixels) return false;
    return ExecuteRouteCPanelOverlay(req, logger);
}

}  // namespace routeb
