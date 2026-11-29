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

constexpr uint32_t kPanelWidth = 600;
constexpr uint32_t kPanelHeight = 632;
constexpr float kPanelMargin = 16.0f;
constexpr int kTitleBarHeight = 38;
constexpr int kPaddingX = 16;

constexpr int kSliderZoneLeft = 394;
constexpr int kSliderZoneRight = 584;
constexpr int kSliderTrackLeft = 400;
constexpr int kSliderTrackRight = 520;
constexpr int kSliderReadoutLeft = 524;
constexpr int kSliderReadoutRight = 582;
constexpr int kSliderMaxPct = 200;
constexpr int kSliderTimeIndex = 100;

enum class HitTargetKind {
    None = 0,
    TitleDrag,
    CloseButton,
    LangZh,
    LangEn,
    LangRu,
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
    CustomClear0,
    CustomClear1,
    CustomClear2,
    CustomClear3,
    CustomClear4,
    CustomClear5,
    CustomClear6,
    CustomClear7,
    CustomClear8,
    CustomClear9,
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
    const wchar_t* label_ru = L"";
    int tab = -1;  // -1=shared chrome, 0=Presets & Core tab, 1=Style, Ink & Weather tab
};

constexpr const wchar_t* kDefaultStatusZh = L"F8/ESC 关闭 · 滚轮微调 · 右键滑块重置";
constexpr const wchar_t* kDefaultStatusEn = L"F8/ESC Close · Wheel Adjust · Right-Click Reset";
constexpr const wchar_t* kDefaultStatusRu = L"F8/ESC Закрыть · Колесо: шаг · ПКМ: сброс";

struct PanelRuntimeState {
    std::mutex mutex;
    bool open = false;
    bool dirty = true;
    int active_tab = 0;  // 0=Presets & Core, 1=Style, Ink & Weather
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
    std::wstring status_ru = kDefaultStatusRu;

    HWND hwnd = nullptr;
    bool swallow_esc_keyup = false;
    bool swallow_f8_keyup = false;

    HDC mem_dc = nullptr;
    HBITMAP dib_bitmap = nullptr;
    HGDIOBJ prev_bitmap = nullptr;
    UiLanguage font_lang = UiLanguage::ZhCn;
    bool fonts_ready = false;
    HFONT font_title = nullptr;
    HFONT font_section = nullptr;
    HFONT font_body = nullptr;
    HFONT font_small = nullptr;
    HFONT font_cjk_section = nullptr;
    HFONT font_cjk_small = nullptr;
    uint32_t* dib_pixels = nullptr;
};

PanelRuntimeState g_panel;
std::atomic<bool> g_wndproc_attached{false};

const wchar_t* PickLang(const wchar_t* zh, const wchar_t* en, const wchar_t* ru) {
    switch (g_panel.language) {
        case UiLanguage::EnUs: return en;
        case UiLanguage::RuRu: return ru;
        case UiLanguage::ZhCn:
        default: return zh;
    }
}

const wchar_t* ZoneLabel(const HitZone& z) {
    return PickLang(z.label_zh, z.label_en, z.label_ru);
}

void SetStatusLocalizedLocked(const wchar_t* zh, const wchar_t* en, const wchar_t* ru) {
    g_panel.status_zh = zh ? zh : kDefaultStatusZh;
    g_panel.status_en = en ? en : kDefaultStatusEn;
    g_panel.status_ru = ru ? ru : kDefaultStatusRu;
}

const wchar_t* UiLanguageToIniString(UiLanguage lang) {
    switch (lang) {
        case UiLanguage::EnUs: return L"en";
        case UiLanguage::RuRu: return L"ru";
        case UiLanguage::ZhCn:
        default: return L"zh";
    }
}

UiLanguage ParseIniUiLanguage(const wchar_t* raw) {
    if (!raw) {
        return UiLanguage::ZhCn;
    }
    if (_wcsicmp(raw, L"ru") == 0 || _wcsicmp(raw, L"ru-ru") == 0 || _wcsicmp(raw, L"2") == 0) {
        return UiLanguage::RuRu;
    }
    if (_wcsicmp(raw, L"en") == 0 || _wcsicmp(raw, L"en-us") == 0 || _wcsicmp(raw, L"1") == 0) {
        return UiLanguage::EnUs;
    }
    return UiLanguage::ZhCn;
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
    const wchar_t* label_ru;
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
    {L"Phase3Strength", L"材质法线与边缘光", L"Surface Normals & Rim", L"Нормали и контурный свет", &VisualConfig::phase3_strength, &SetPhase3StrengthPct, &GetPhase3StrengthPct, 0, 200, 100},
    {L"AfPointStrength", L"16x 过滤与动态点光", L"16x AF & Point Lights", L"16x AF и точечный свет", &VisualConfig::af_point_strength, &SetF11PointLightStrengthPct, &GetF11PointLightStrengthPct, 0, 200, 100},
    {L"P0RimLitStrength", L"微法线 / 高光 / 自发光", L"Micro-Normals / Spec / Emissive", L"Микронормали / Блик / Свечение", &VisualConfig::p0_rimlit_strength, &SetP0RimLitStrengthPct, &GetP0RimLitStrengthPct, 0, 200, 100},
    {L"AoStrength", L"环境光遮蔽 (SSAO)", L"Ambient Occlusion (SSAO)", L"Затенение окружения (SSAO)", &VisualConfig::ao_strength, &SetRouteCAoStrengthPct, &GetRouteCAoStrengthPct, 0, 200, 100},
    {L"P0SscsStrength", L"接触阴影 (SSCS)", L"Contact Shadows (SSCS)", L"Контактные тени (SSCS)", &VisualConfig::p0_sscs_strength, &SetRouteCSscsStrengthPct, &GetRouteCSscsStrengthPct, 0, 200, 100},
    {L"P1SoftStrength", L"软粒子平滑", L"Soft Particles", L"Мягкие частицы", &VisualConfig::p1_soft_strength, &SetP1SoftParticlesStrengthPct, &GetP1SoftParticlesStrengthPct, 0, 200, 100},
    {L"P2AerialStrength", L"空气透视与暗角", L"Aerial Fog & Vignette", L"Воздушная дымка и виньетка", &VisualConfig::p2_aerial_strength, &SetP2AerialVignetteStrengthPct, &GetP2AerialVignetteStrengthPct, 0, 200, 100},
    {L"P2SsrStrength", L"水面反射 (SSR)", L"Water Reflections (SSR)", L"Отражения воды (SSR)", &VisualConfig::p2_ssr_strength, &SetP2SsrStrengthPct, &GetP2SsrStrengthPct, 0, 200, 100},
    {L"P2FilterStrength", L"风格滤镜", L"Style Filter", L"Цветовой фильтр", &VisualConfig::p2_filter_strength, &SetP2FilterStrengthPct, &GetP2FilterStrengthPct, 0, 200, 100},
    {L"P2LutStrength", L"3D LUT 调色", L"3D LUT Grading", L"Цветокоррекция 3D LUT", &VisualConfig::p2_lut_strength, &SetP2LutStrengthPct, &GetP2LutStrengthPct, 0, 200, 100},
    {L"WeatherRainStrength", L"雨天湿地倒影", L"Rain & Wet Ground", L"Дождь и мокрая земля", &VisualConfig::weather_rain_strength, &SetWeatherRainStrengthPct, &GetWeatherRainStrengthPct, 0, 200, 100},
    {L"N5IblWrapStrength", L"昼夜金属反光与柔光", L"ToD Metal Sheen & Wrap", L"Блеск металла и мягкий свет", &VisualConfig::n5_ibl_wrap_strength, &SetPhase3IblWrapStrengthPct, &GetPhase3IblWrapStrengthPct, 0, 200, 100},
    {L"InkSilhouettePct", L"轮廓强度", L"Outline Strength", L"Интенсивность контура", &VisualConfig::ink_silhouette_pct, &SetInkSilhouettePct, &GetInkSilhouettePct, 0, 100, 100},
    {L"InkWeightPct", L"笔触粗细", L"Stroke Weight", L"Толщина линий", &VisualConfig::ink_weight_pct, &SetInkWeightPct, &GetInkWeightPct, 50, 200, 200},
    {L"CurvHighlightPct", L"凸棱提亮与高光抗闪", L"Convex Bevel & Spec AA", L"Подсветка граней и Spec AA", &VisualConfig::curv_highlight_pct, &SetPhase3CurvHighlightPct, &GetPhase3CurvHighlightPct, 0, 200, 100},
    {L"CurvCrevicePct", L"凹槽阴影压暗", L"Crevice Darkening", L"Затемнение щелей", &VisualConfig::curv_crevice_pct, &SetPhase3CurvCrevicePct, &GetPhase3CurvCrevicePct, 0, 200, 100},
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
    wchar_t msg_zh[128] = {};
    wchar_t msg_en[128] = {};
    wchar_t msg_ru[128] = {};
    swprintf_s(msg_zh, L"%ls 已调至: %d%%", spec.label_zh, clamped);
    swprintf_s(msg_en, L"%ls: %d%%", spec.label_en, clamped);
    swprintf_s(msg_ru, L"%ls: %d%%", spec.label_ru, clamped);
    SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
        L"Panel", L"Language", UiLanguageToIniString(g_panel.language), target.c_str());

    const VisualConfig current = CaptureVisualConfigFromEngine();
    SaveVisualConfigToSection(L"Active", current, target.c_str());

    for (int i = 0; i < kCustomPresetCount; ++i) {
        wchar_t sec[32] = {};
        swprintf_s(sec, L"Preset%d", i + 1);
        if (g_panel.presets[static_cast<size_t>(i)].used) {
            WriteIniInt(sec, L"Used", 1, target.c_str());
            SaveVisualConfigToSection(sec, g_panel.presets[static_cast<size_t>(i)].cfg, target.c_str());
        } else {
            ::WritePrivateProfileStringW(sec, nullptr, nullptr, target.c_str());
            WriteIniInt(sec, L"Used", 0, target.c_str());
        }
    }
    return true;
}

std::wstring FormatPresetSummary(const VisualConfig& cfg, UiLanguage lang) {
    auto pick = [lang](const wchar_t* zh, const wchar_t* en, const wchar_t* ru) {
        switch (lang) {
            case UiLanguage::EnUs: return en;
            case UiLanguage::RuRu: return ru;
            case UiLanguage::ZhCn:
            default: return zh;
        }
    };

    const wchar_t* filter_str = pick(L"原", L"Off", L"Выкл");
    if (cfg.p2_filter_preset == 1) filter_str = L"Hob";
    else if (cfg.p2_filter_preset == 2) filter_str = pick(L"暗", L"Dark", L"Тёмн");

    const wchar_t* lut_str = L"";
    if (cfg.p2_lut_preset == 1) lut_str = pick(L"·暖", L"·Warm", L"·Тёп");
    else if (cfg.p2_lut_preset == 2) lut_str = pick(L"·冷", L"·Cold", L"·Хол");
    else if (cfg.p2_lut_preset == 3) lut_str = L"·CUBE";

    const wchar_t* smaa_str = L"";
    if (cfg.smaa_mode == 1) smaa_str = L"·SMAA-C";
    else if (cfg.smaa_mode == 2) smaa_str = L"·SMAA-D";

    const wchar_t* ink_str = L"";
    if (cfg.ink_preset == 1) ink_str = pick(L"·细", L"·Fine", L"·Тон");
    else if (cfg.ink_preset == 2) ink_str = pick(L"·绘", L"·Ink", L"·Туш");
    else if (cfg.ink_preset == 3) ink_str = pick(L"·漫", L"·Comic", L"·Ком");
    else if (cfg.ink_preset == 4) ink_str = pick(L"·描*", L"·Ink*", L"·Туш*");

    const wchar_t* curv_str = cfg.curv_drybrush_enabled ? pick(L"·棱", L"·Edg", L"·Гр") : L"";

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

    wchar_t buf[96] = {};
    swprintf_s(buf, L"%d/9·%ls%ls%ls%ls%ls", on_count, filter_str, lut_str, smaa_str, ink_str, curv_str);
    return buf;
}

std::vector<HitZone> BuildHitZones() {
    std::vector<HitZone> zones;
    zones.reserve(116);

    // Shared Chrome (tab = -1): Close [X], [中], [EN], [RU], TitleDrag, Top 2 Tabs
    zones.push_back({RECT{static_cast<LONG>(kPanelWidth - 38), 6,
                          static_cast<LONG>(kPanelWidth - 10), 32},
                     HitTargetKind::CloseButton, L"×", L"×", L"×", -1});
    zones.push_back({RECT{438, 7, 474, 31}, HitTargetKind::LangZh, L"中", L"中", L"中", -1});
    zones.push_back({RECT{478, 7, 514, 31}, HitTargetKind::LangEn, L"EN", L"EN", L"EN", -1});
    zones.push_back({RECT{518, 7, 554, 31}, HitTargetKind::LangRu, L"RU", L"RU", L"RU", -1});
    zones.push_back({RECT{0, 0, static_cast<LONG>(kPanelWidth), kTitleBarHeight},
                     HitTargetKind::TitleDrag, L"", L"", L"", -1});

    // Top 2-Tab Navigation Bar (y = 44..72, content width 568 = 280 + 8 + 280)
    zones.push_back({RECT{kPaddingX, 44, 296, 72},
                     HitTargetKind::TabLighting,
                     L"1. 预设 · 核心画质", L"1. Presets & Core", L"1. Пресеты и графика", -1});
    zones.push_back({RECT{304, 44, 584, 72},
                     HitTargetKind::TabInkPresets,
                     L"2. 调色 · 描边 · 天气", L"2. Style · Ink · Weather", L"2. Стиль · Контур · Погода", -1});

    // Common horizontal grid metrics inside x = 16..584 (568 px)
    const int pill3_w = 184;
    const int pill3_gap = 8;
    const int pill4_w = 136;
    const int pill4_gap = 8;

    // ==================== TAB 0: Presets & Core Render Toggles ====================
    // Section 1: Built-in Presets (y = 104..130)
    int y = 104;
    zones.push_back({RECT{kPaddingX, y, kPaddingX + pill3_w, y + 26},
                     HitTargetKind::BuiltinFullHd, L"全开高清", L"Full HD+", L"Полный HD+", 0});
    zones.push_back({RECT{kPaddingX + (pill3_w + pill3_gap), y,
                          kPaddingX + (pill3_w + pill3_gap) + pill3_w, y + 26},
                     HitTargetKind::BuiltinDarkDungeon, L"暗黑地牢", L"Dark Dungeon", L"Тёмное подземелье", 0});
    zones.push_back({RECT{kPaddingX + 2 * (pill3_w + pill3_gap), y,
                          kPaddingX + 2 * (pill3_w + pill3_gap) + pill3_w, y + 26},
                     HitTargetKind::BuiltinVanilla, L"纯原版", L"Vanilla", L"Оригинал", 0});

    // Section 2: 10 Custom Presets (2 columns x 5 rows, y = 162..298)
    const int base_y = 162;
    const int col_w = 280;
    const int col_gap = 8;
    const int clear_w = 24;
    const int save_w = 44;
    const int btn_gap = 3;
    const int load_w = col_w - save_w - clear_w - 2 * btn_gap;
    for (int i = 0; i < kCustomPresetCount; ++i) {
        const int col = i % 2;
        const int row = i / 2;
        const int cx = kPaddingX + col * (col_w + col_gap);
        const int ry = base_y + row * 28;
        const auto load_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomLoad0) + i);
        const auto save_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomSave0) + i);
        const auto clear_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomClear0) + i);
        const int save_x = cx + load_w + btn_gap;
        const int clear_x = save_x + save_w + btn_gap;
        zones.push_back({RECT{cx, ry, cx + load_w, ry + 24}, load_kind, L"", L"", L"", 0});
        zones.push_back({RECT{save_x, ry, save_x + save_w, ry + 24}, save_kind, L"保存", L"Save", L"Сохр.", 0});
        zones.push_back({RECT{clear_x, ry, cx + col_w, ry + 24}, clear_kind, L"×", L"×", L"×", 0});
    }

    // Section 3: Core Render Toggles (header actions y = 306..325, 9 rows y = 333..591)
    zones.push_back({RECT{352, 306, 438, 325}, HitTargetKind::ResetStrengths, L"强度归位", L"Reset 100%", L"Сброс 100%", 0});
    zones.push_back({RECT{444, 306, 508, 325}, HitTargetKind::ToggleAllOn, L"全开", L"All On", L"Вкл. всё", 0});
    zones.push_back({RECT{514, 306, 584, 325}, HitTargetKind::ToggleAllOff, L"全关", L"All Off", L"Выкл. всё", 0});

    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
        const wchar_t* label_ru;
    } kToggles[9] = {
        {HitTargetKind::TogglePhase3, L"材质法线与边缘光", L"Surface Normals & Rim", L"Нормали и контурный свет"},
        {HitTargetKind::ToggleAfPoint, L"16x 过滤与动态点光", L"16x AF & Point Lights", L"16x AF и точечный свет"},
        {HitTargetKind::ToggleP0RimLit, L"微法线 / 高光 / 自发光", L"Micro-Normals / Spec / Emissive", L"Микронормали / Блик / Свечение"},
        {HitTargetKind::TogglePhase3IblWrap, L"昼夜金属反光与柔光", L"ToD Metal Sheen & Wrap", L"Блеск металла и мягкий свет"},
        {HitTargetKind::ToggleAo, L"环境光遮蔽 (SSAO)", L"Ambient Occlusion (SSAO)", L"Затенение окружения (SSAO)"},
        {HitTargetKind::ToggleP0Sscs, L"接触阴影 (SSCS)", L"Contact Shadows (SSCS)", L"Контактные тени (SSCS)"},
        {HitTargetKind::ToggleP1SoftParticles, L"软粒子平滑", L"Soft Particles", L"Мягкие частицы"},
        {HitTargetKind::ToggleP2AerialVignette, L"空气透视与暗角", L"Aerial Fog & Vignette", L"Воздушная дымка и виньетка"},
        {HitTargetKind::ToggleP2Ssr, L"水面反射 (SSR)", L"Water Reflections (SSR)", L"Отражения воды (SSR)"},
    };
    y = 333;
    for (int i = 0; i < 9; ++i) {
        zones.push_back({RECT{kPaddingX, y, kSliderZoneLeft - 4, y + 26},
                         kToggles[i].kind, kToggles[i].label_zh, kToggles[i].label_en, kToggles[i].label_ru, 0});
        const int slider_idx = kSection1SliderIndices[static_cast<size_t>(i)];
        const auto s_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::Slider0) + slider_idx);
        zones.push_back({RECT{kSliderZoneLeft, y, kSliderZoneRight, y + 26}, s_kind, L"", L"", L"", 0});
        y += 29;
    }

    // ==================== TAB 1: Style Filter, LUT, SMAA, Ink, Curvature, Weather ====================
    // Section 1: Style Filter (Slider8 y = 76..98, 3 pills y = 104..129)
    zones.push_back({RECT{kSliderZoneLeft, 76, kSliderZoneRight, 98}, HitTargetKind::Slider8, L"", L"", L"", 1});
    y = 104;
    zones.push_back({RECT{kPaddingX, y, kPaddingX + pill3_w, y + 25},
                     HitTargetKind::FilterOff, L"关闭", L"Off", L"Выкл.", 1});
    zones.push_back({RECT{kPaddingX + (pill3_w + pill3_gap), y,
                          kPaddingX + (pill3_w + pill3_gap) + pill3_w, y + 25},
                     HitTargetKind::FilterHob, L"Hob 明快", L"Hob Vibrant", L"Hob Яркий", 1});
    zones.push_back({RECT{kPaddingX + 2 * (pill3_w + pill3_gap), y,
                          kPaddingX + 2 * (pill3_w + pill3_gap) + pill3_w, y + 25},
                     HitTargetKind::FilterDark, L"暗黑胶片", L"Dark Film", L"Тёмное кино", 1});

    // Section 2: 3D LUT Color Grading (Slider9 y = 134..156, 4 pills y = 162..187)
    zones.push_back({RECT{kSliderZoneLeft, 134, kSliderZoneRight, 156}, HitTargetKind::Slider9, L"", L"", L"", 1});
    y = 162;
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
        const wchar_t* label_ru;
    } kLuts[4] = {
        {HitTargetKind::LutOff, L"关闭", L"Off", L"Выкл."},
        {HitTargetKind::LutTealOrange, L"映画暖青", L"Teal & Orange", L"Бирюза-янтарь"},
        {HitTargetKind::LutColdNordic, L"冷峻史诗", L"Cold Nordic", L"Холодный север"},
        {HitTargetKind::LutCustomCube, L"外部 .cube", L"Custom .cube", L"Свой .cube"},
    };
    for (int i = 0; i < 4; ++i) {
        const int lx = kPaddingX + i * (pill4_w + pill4_gap);
        zones.push_back({RECT{lx, y, lx + pill4_w, y + 25},
                         kLuts[i].kind, kLuts[i].label_zh, kLuts[i].label_en, kLuts[i].label_ru, 1});
    }

    // Section 3: SMAA Anti-Aliasing (3 pills y = 220..245)
    y = 220;
    zones.push_back({RECT{kPaddingX, y, kPaddingX + pill3_w, y + 25},
                     HitTargetKind::SmaaOff, L"关闭", L"Off", L"Выкл.", 1});
    zones.push_back({RECT{kPaddingX + (pill3_w + pill3_gap), y,
                          kPaddingX + (pill3_w + pill3_gap) + pill3_w, y + 25},
                     HitTargetKind::SmaaColor, L"色彩 (Color)", L"Color", L"Цвет (Color)", 1});
    zones.push_back({RECT{kPaddingX + 2 * (pill3_w + pill3_gap), y,
                          kPaddingX + 2 * (pill3_w + pill3_gap) + pill3_w, y + 25},
                     HitTargetKind::SmaaDepthColor, L"深度+色彩 (双检)", L"Depth+Color", L"Глубина + Цвет", 1});

    // Section 4: Stylized Ink (4 Mode pills y = 278..302, 4 Tint pills y = 307..331, 2 Sliders y = 336..390)
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
        const wchar_t* label_ru;
    } kInkModes[4] = {
        {HitTargetKind::InkOff, L"关闭", L"Off", L"Выкл."},
        {HitTargetKind::InkFine, L"精致细线", L"Fine Ink", L"Тонкая тушь"},
        {HitTargetKind::InkStandard, L"手绘标准", L"Hand-Drawn", L"Рисованный"},
        {HitTargetKind::InkComicBold, L"美漫粗墨", L"Comic Bold", L"Жирный комикс"},
    };
    for (int i = 0; i < 4; ++i) {
        const int lx = kPaddingX + i * (pill4_w + pill4_gap);
        zones.push_back({RECT{lx, 278, lx + pill4_w, 302},
                         kInkModes[i].kind, kInkModes[i].label_zh, kInkModes[i].label_en, kInkModes[i].label_ru, 1});
    }

    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
        const wchar_t* label_ru;
    } kInkTints[4] = {
        {HitTargetKind::InkTintAdaptive, L"自适应色", L"Adaptive", L"Адаптивный"},
        {HitTargetKind::InkTintWarm, L"暖褐墨", L"Warm Sepia", L"Тёплая сепия"},
        {HitTargetKind::InkTintCool, L"冷靛墨", L"Cool Indigo", L"Хол. индиго"},
        {HitTargetKind::InkTintCharcoal, L"暗炭墨", L"Charcoal", L"Угольный"},
    };
    for (int i = 0; i < 4; ++i) {
        const int lx = kPaddingX + i * (pill4_w + pill4_gap);
        zones.push_back({RECT{lx, 307, lx + pill4_w, 331},
                         kInkTints[i].kind, kInkTints[i].label_zh, kInkTints[i].label_en, kInkTints[i].label_ru, 1});
    }

    for (int i = 0; i < 2; ++i) {
        const int ry = 336 + i * 29;
        const auto s_kind = static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::Slider12) + i);
        const auto& spec = kSliderSpecs[kLightingSliderCount + static_cast<size_t>(i)];
        zones.push_back({RECT{kPaddingX, ry, kSliderZoneRight, ry + 25},
                         s_kind, spec.label_zh, spec.label_en, spec.label_ru, 1});
    }

    // Section 5: 3D Curvature Dry-Brush (y = 423..477)
    zones.push_back({RECT{kPaddingX, 423, kSliderZoneLeft - 4, 448},
                     HitTargetKind::ToggleCurvDryBrush,
                     L"凸棱提亮与高光抗闪",
                     L"Convex Bevel & Spec AA",
                     L"Подсветка граней и Spec AA", 1});
    zones.push_back({RECT{kSliderZoneLeft, 423, kSliderZoneRight, 448},
                     HitTargetKind::Slider14, L"", L"", L"", 1});
    zones.push_back({RECT{kPaddingX, 452, kSliderZoneRight, 477},
                     HitTargetKind::Slider15,
                     kSliderSpecs[15].label_zh, kSliderSpecs[15].label_en, kSliderSpecs[15].label_ru, 1});

    // Section 6: Weather & Time of Day (y = 510..594)
    zones.push_back({RECT{kPaddingX, 510, kSliderZoneLeft - 4, 535},
                     HitTargetKind::ToggleWeatherRain,
                     L"雨天湿地倒影",
                     L"Rain & Wet Ground",
                     L"Дождь и мокрая земля", 1});
    zones.push_back({RECT{kSliderZoneLeft, 510, kSliderZoneRight, 535},
                     HitTargetKind::Slider10, L"", L"", L"", 1});
    zones.push_back({RECT{kPaddingX, 539, kSliderZoneRight, 564},
                     HitTargetKind::SliderTime, L"昼夜时间", L"Time of Day", L"Время суток", 1});

    const int five_pill_w = 108;
    const int five_pill_gap = 7;
    const struct {
        HitTargetKind kind;
        const wchar_t* label_zh;
        const wchar_t* label_en;
        const wchar_t* label_ru;
    } kTimePills[5] = {
        {HitTargetKind::TimeAuto, L"自然", L"Auto", L"Авто"},
        {HitTargetKind::TimeDawn, L"清晨 06", L"Dawn 06", L"Рассвет 06"},
        {HitTargetKind::TimeNoon, L"正午 12", L"Noon 12", L"Полдень 12"},
        {HitTargetKind::TimeDusk, L"黄昏 18", L"Dusk 18", L"Закат 18"},
        {HitTargetKind::TimeMidnight, L"午夜 24", L"Night 24", L"Ночь 24"},
    };
    for (int i = 0; i < 5; ++i) {
        const int px = kPaddingX + i * (five_pill_w + five_pill_gap);
        zones.push_back({RECT{px, 569, px + five_pill_w, 594},
                         kTimePills[i].kind, kTimePills[i].label_zh, kTimePills[i].label_en, kTimePills[i].label_ru, 1});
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

void DestroyPanelFontsLocked() {
    auto del = [](HFONT& f) {
        if (f) {
            ::DeleteObject(f);
            f = nullptr;
        }
    };
    del(g_panel.font_title);
    del(g_panel.font_section);
    del(g_panel.font_body);
    del(g_panel.font_small);
    del(g_panel.font_cjk_section);
    del(g_panel.font_cjk_small);
    g_panel.fonts_ready = false;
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
    DestroyPanelFontsLocked();
    if (g_panel.mem_dc) {
        ::DeleteDC(g_panel.mem_dc);
        g_panel.mem_dc = nullptr;
    }
}

int CALLBACK EnumFontExistsProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lparam) {
    *reinterpret_cast<bool*>(lparam) = true;
    return 0;
}

bool IsGdiFontInstalled(HDC dc, const wchar_t* face_name) {
    if (!dc || !face_name || !face_name[0]) {
        return false;
    }
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy_s(lf.lfFaceName, face_name, _TRUNCATE);
    bool found = false;
    ::EnumFontFamiliesExW(dc, &lf, &EnumFontExistsProc, reinterpret_cast<LPARAM>(&found), 0);
    return found;
}

// Why NOT: do not hardcode L"Microsoft YaHei UI" — Windows 7 lacks that font,
// and Cyrillic/Latin renders sharper and more compactly in Segoe UI.
const wchar_t* PickPanelFontFace(HDC dc, UiLanguage lang) {
    static constexpr const wchar_t* kZhFonts[] = {
        L"Microsoft YaHei UI", L"Microsoft YaHei", L"SimSun", L"Segoe UI", L"Arial", nullptr};
    static constexpr const wchar_t* kLatinCyrillicFonts[] = {
        L"Segoe UI", L"Tahoma", L"Arial", L"Microsoft YaHei UI", L"Microsoft YaHei", nullptr};
    const wchar_t* const* candidates = (lang == UiLanguage::ZhCn) ? kZhFonts : kLatinCyrillicFonts;
    for (size_t i = 0; candidates[i] != nullptr; ++i) {
        if (IsGdiFontInstalled(dc, candidates[i])) {
            return candidates[i];
        }
    }
    return L"Arial";
}

HFONT CreatePanelFont(int height_px, int weight, const wchar_t* face_name) {
    return ::CreateFontW(
        -height_px, 0, 0, 0, weight, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face_name);
}

void EnsurePanelFontsLocked() {
    if (!g_panel.mem_dc) {
        return;
    }
    if (g_panel.fonts_ready && g_panel.font_lang == g_panel.language) {
        return;
    }
    DestroyPanelFontsLocked();
    const wchar_t* face = PickPanelFontFace(g_panel.mem_dc, g_panel.language);
    const wchar_t* cjk_face = PickPanelFontFace(g_panel.mem_dc, UiLanguage::ZhCn);
    g_panel.font_title = CreatePanelFont(16, FW_BOLD, face);
    g_panel.font_section = CreatePanelFont(13, FW_BOLD, face);
    g_panel.font_body = CreatePanelFont(13, FW_NORMAL, face);
    g_panel.font_small = CreatePanelFont(12, FW_NORMAL, face);
    g_panel.font_cjk_section = CreatePanelFont(13, FW_BOLD, cjk_face);
    g_panel.font_cjk_small = CreatePanelFont(12, FW_NORMAL, cjk_face);
    g_panel.font_lang = g_panel.language;
    g_panel.fonts_ready = true;
}

bool EnsureGdiSurfaceLocked() {
    if (g_panel.mem_dc && g_panel.dib_pixels) {
        EnsurePanelFontsLocked();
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

    EnsurePanelFontsLocked();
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
    wchar_t time_buf[24] = {};
    if (locked && hours >= 0) {
        swprintf_s(time_buf, L"%02d:00", clamped_hour);
    } else {
        swprintf_s(time_buf, PickLang(L"自然(%02d)", L"Auto(%02d)", L"Авто(%02d)"), clamped_hour);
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

    const UiLanguage lang = g_panel.language;
    DrawTextBox(dc, g_panel.font_title, RGB(238, 245, 255),
                RECT{kPaddingX, 0, 430, kTitleBarHeight},
                PickLang(L"TL2 DX11 画质面板 [F8]", L"TL2 DX11 Panel [F8]", L"Панель TL2 DX11 [F8]"),
                DT_LEFT | DT_VCENTER);

    // Explicit [中], [EN], [RU] language buttons
    {
        const auto draw_lang_btn = [&](HitTargetKind kind, bool active, bool use_cjk_font) {
            const size_t idx = ZoneIndexByKind(kind);
            const bool hovered = (g_panel.hover_index == static_cast<int>(idx));
            const COLORREF fill = active ? RGB(42, 112, 186)
                                         : (hovered ? RGB(38, 48, 68) : RGB(24, 30, 44));
            const COLORREF border = active ? RGB(114, 194, 255)
                                           : (hovered ? RGB(92, 136, 198) : RGB(56, 70, 96));
            DrawBorderRect(dc, zones[idx].rect, fill, border, 5);
            HFONT f = use_cjk_font ? (active ? g_panel.font_cjk_section : g_panel.font_cjk_small)
                                   : (active ? g_panel.font_section : g_panel.font_small);
            DrawTextBox(dc, f,
                        active ? RGB(248, 252, 255) : (hovered ? RGB(214, 226, 244) : RGB(156, 170, 194)),
                        zones[idx].rect, ZoneLabel(zones[idx]), DT_CENTER | DT_VCENTER);
        };
        draw_lang_btn(HitTargetKind::LangZh, lang == UiLanguage::ZhCn, true);
        draw_lang_btn(HitTargetKind::LangEn, lang == UiLanguage::EnUs, false);
        draw_lang_btn(HitTargetKind::LangRu, lang == UiLanguage::RuRu, false);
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

    // Top 2-Tab Navigation Bar
    {
        const auto draw_tab_btn = [&](HitTargetKind kind, int tab_id) {
            const size_t idx = ZoneIndexByKind(kind);
            const bool active = (g_panel.active_tab == tab_id);
            const bool hovered = (g_panel.hover_index == static_cast<int>(idx));
            const COLORREF fill = active ? RGB(38, 92, 156)
                                         : (hovered ? RGB(34, 44, 62) : RGB(22, 28, 40));
            const COLORREF border = active ? RGB(114, 196, 255)
                                           : (hovered ? RGB(86, 128, 186) : RGB(48, 58, 78));
            DrawBorderRect(dc, zones[idx].rect, fill, border, 6);
            DrawTextBox(dc, active ? g_panel.font_section : g_panel.font_body,
                        active ? RGB(246, 252, 255) : RGB(178, 192, 214),
                        zones[idx].rect, ZoneLabel(zones[idx]), DT_CENTER | DT_VCENTER);
        };
        draw_tab_btn(HitTargetKind::TabLighting, 0);
        draw_tab_btn(HitTargetKind::TabInkPresets, 1);
    }

    if (g_panel.active_tab == 0) {
        // ==================== TAB 0: Presets & Core Render Toggles ====================
        // Section 1: Built-in presets
        DrawSectionHeader(dc, 80, PickLang(L"内置预设", L"Built-in Presets", L"Встроенные пресеты"));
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

        // Section 2: 10 Custom Presets (2 columns x 5 rows)
        DrawSectionHeader(dc, 138, PickLang(L"自定义预设", L"Custom Presets", L"Пользовательские пресеты"));
        for (int i = 0; i < kCustomPresetCount; ++i) {
            const size_t load_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomLoad0) + i));
            const size_t save_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomSave0) + i));
            const size_t clear_idx = ZoneIndexByKind(
                static_cast<HitTargetKind>(static_cast<int>(HitTargetKind::CustomClear0) + i));
            const PresetSlot& slot = g_panel.presets[static_cast<size_t>(i)];

            const bool load_hover = (g_panel.hover_index == static_cast<int>(load_idx));
            const bool load_active = slot.used && (cfg == slot.cfg) && (g_panel.active_custom_slot == i);
            const COLORREF load_fill = load_active ? RGB(42, 102, 168)
                                                   : (load_hover ? RGB(36, 46, 66) : RGB(24, 30, 42));
            const COLORREF load_border = load_active ? RGB(114, 192, 255)
                                                     : (load_hover ? RGB(92, 148, 218)
                                                                   : (slot.used ? RGB(58, 76, 104) : RGB(42, 48, 62)));
            DrawBorderRect(dc, zones[load_idx].rect, load_fill, load_border, 5);

            wchar_t slot_label[128] = {};
            if (slot.used) {
                const std::wstring summary = FormatPresetSummary(slot.cfg, lang);
                swprintf_s(slot_label,
                           PickLang(L"预设%d [%ls]%ls", L"Slot %d [%ls]%ls", L"Слот %d [%ls]%ls"),
                           i + 1, summary.c_str(), (cfg == slot.cfg) ? L"★" : L"");
            } else {
                swprintf_s(slot_label,
                           PickLang(L"预设 %d  (空)", L"Slot %d  (Empty)", L"Слот %d  (пусто)"),
                           i + 1);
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

            const bool clear_hover = slot.used && (g_panel.hover_index == static_cast<int>(clear_idx));
            const COLORREF clear_fill = !slot.used ? RGB(22, 26, 36)
                                                   : (clear_hover ? RGB(152, 46, 56) : RGB(48, 28, 34));
            const COLORREF clear_border = !slot.used ? RGB(38, 44, 58)
                                                     : (clear_hover ? RGB(232, 114, 124) : RGB(110, 66, 76));
            const COLORREF clear_text = !slot.used ? RGB(74, 82, 98)
                                                   : (clear_hover ? RGB(255, 242, 244) : RGB(224, 152, 160));
            DrawBorderRect(dc, zones[clear_idx].rect, clear_fill, clear_border, 5);
            DrawTextBox(dc, g_panel.font_section, clear_text, zones[clear_idx].rect,
                        ZoneLabel(zones[clear_idx]), DT_CENTER | DT_VCENTER);
        }

        // Section 3: Core Render Toggles
        DrawSectionHeader(dc, 308, PickLang(L"核心画质开关", L"Core Render Effects", L"Основные эффекты"));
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

            const RECT box{tog_r.left + 8, tog_r.top + 4, tog_r.left + 25, tog_r.top + 21};
            DrawBorderRect(dc, box,
                           on ? RGB(42, 168, 116) : RGB(20, 24, 34),
                           on ? RGB(105, 232, 178) : RGB(96, 110, 136), 4);
            if (on) {
                DrawTextBox(dc, g_panel.font_section, RGB(245, 255, 250), box, L"✓",
                            DT_CENTER | DT_VCENTER);
            }

            RECT text_r{tog_r.left + 32, tog_r.top, tog_r.right - 6, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        on ? RGB(232, 240, 250) : RGB(148, 158, 176),
                        text_r, ZoneLabel(zones[z_idx]), DT_LEFT | DT_VCENTER);

            DrawIntensitySlider(dc, sld_r, cfg.*(kSliderSpecs[static_cast<size_t>(slider_idx)].member),
                                on, sld_hover, sld_drag);
        }
    } else {
        // ==================== TAB 1: Style Filter, LUT, SMAA, Ink, Curvature, Weather ====================
        // Section 1: Style Filter pills + strength slider
        DrawSectionHeader(dc, 80, PickLang(L"风格滤镜", L"Style Filter", L"Цветовой фильтр"));
        DrawTextBox(dc, g_panel.font_small, RGB(154, 176, 206),
                    RECT{320, 76, 392, 98}, PickLang(L"强度", L"Strength", L"Сила"), DT_RIGHT | DT_VCENTER);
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

        // Section 2: 3D LUT Color Grading pills + strength slider
        DrawSectionHeader(dc, 138, PickLang(L"3D LUT 调色", L"3D LUT Grading", L"Цветокоррекция 3D LUT"));
        DrawTextBox(dc, g_panel.font_small, RGB(154, 176, 206),
                    RECT{320, 134, 392, 156}, PickLang(L"强度", L"Strength", L"Сила"), DT_RIGHT | DT_VCENTER);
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

        // Section 3: SMAA Anti-Aliasing
        DrawSectionHeader(dc, 196, PickLang(L"抗锯齿 (SMAA)", L"Anti-Aliasing (SMAA)", L"Сглаживание (SMAA)"));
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

        // Section 4: Stylized Silhouette Ink
        DrawSectionHeader(dc, 254, PickLang(L"手绘描边", L"Stylized Ink", L"Стилизованный контур"));
        {
            const wchar_t* badge = PickLang(L"状态: 关闭", L"Status: OFF", L"Статус: Выкл.");
            COLORREF badge_col = RGB(132, 142, 162);
            if (cfg.ink_preset == 4) {
                badge = PickLang(L"状态: 自定义", L"Status: Custom", L"Статус: Свой");
                badge_col = RGB(248, 204, 118);
            } else if (cfg.ink_preset > 0) {
                badge = PickLang(L"状态: 已启用", L"Status: Active", L"Статус: Вкл.");
                badge_col = RGB(114, 232, 178);
            }
            DrawTextBox(dc, g_panel.font_small, badge_col,
                        RECT{420, 252, 584, 272}, badge, DT_RIGHT | DT_VCENTER);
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

        // Row 2: 4 True-Color Ink Tint Pills with swatch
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
            RECT tr{r.left + 24, r.top, r.right - 4, r.bottom};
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

        // Section 5: 3D Curvature Dry-Brush
        DrawSectionHeader(dc, 399, PickLang(L"3D 曲率提边", L"3D Curvature Edge", L"3D-кривизна граней"));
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

            RECT text_r{tog_r.left + 32, tog_r.top, tog_r.right - 6, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        curv_on ? RGB(232, 240, 250) : RGB(148, 158, 176),
                        text_r, ZoneLabel(zones[tog_idx]), DT_LEFT | DT_VCENTER);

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

        // Section 6: Weather & Time of Day
        DrawSectionHeader(dc, 486, PickLang(L"天气与时间", L"Weather & Time", L"Погода и время суток"));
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

            const RECT box{tog_r.left + 8, tog_r.top + 4, tog_r.left + 25, tog_r.top + 21};
            DrawBorderRect(dc, box,
                           rain_on ? RGB(42, 168, 116) : RGB(20, 24, 34),
                           rain_on ? RGB(105, 232, 178) : RGB(96, 110, 136), 4);
            if (rain_on) {
                DrawTextBox(dc, g_panel.font_section, RGB(245, 255, 250), box, L"✓", DT_CENTER | DT_VCENTER);
            }

            RECT text_r{tog_r.left + 32, tog_r.top, tog_r.right - 6, tog_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        rain_on ? RGB(232, 240, 250) : RGB(148, 158, 176),
                        text_r, ZoneLabel(zones[z_idx]), DT_LEFT | DT_VCENTER);

            DrawIntensitySlider(dc, sld_r, cfg.weather_rain_strength, rain_on, sld_hover, sld_drag);
        }
        {
            const size_t time_s_idx = ZoneIndexByKind(HitTargetKind::SliderTime);
            const RECT& row_r = zones[time_s_idx].rect;
            const bool sld_hover = (g_panel.hover_index == static_cast<int>(time_s_idx));
            const bool sld_drag = (g_panel.active_slider_index == kSliderTimeIndex);
            const bool locked = cfg.time_of_day_locked && (cfg.time_of_day_hours >= 0);

            const COLORREF row_fill = (sld_hover || sld_drag) ? RGB(32, 41, 58) : RGB(24, 30, 42);
            const COLORREF row_border = (sld_hover || sld_drag) ? RGB(92, 152, 226)
                                                                : (locked ? RGB(144, 108, 48) : RGB(42, 49, 64));
            DrawBorderRect(dc, row_r, row_fill, row_border, 6);

            RECT text_r{row_r.left + 12, row_r.top, kSliderZoneLeft - 8, row_r.bottom};
            DrawTextBox(dc, g_panel.font_body,
                        locked ? RGB(248, 220, 160) : RGB(196, 208, 226),
                        text_r, ZoneLabel(zones[time_s_idx]), DT_LEFT | DT_VCENTER);

            const RECT sld_r{kSliderZoneLeft, row_r.top, kSliderZoneRight, row_r.bottom};
            DrawTimeSlider(dc, sld_r, cfg.time_of_day_hours, locked, sld_hover, sld_drag);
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
    }

    // Bottom footer bar
    wchar_t hover_buf[128] = {};
    const wchar_t* footer_text = PickLang(
        g_panel.status_zh.c_str(), g_panel.status_en.c_str(), g_panel.status_ru.c_str());
    if (g_panel.hover_index >= 0 &&
        static_cast<size_t>(g_panel.hover_index) < zones.size()) {
        const HitTargetKind hover_kind = zones[static_cast<size_t>(g_panel.hover_index)].kind;
        if (hover_kind >= HitTargetKind::CustomClear0 && hover_kind <= HitTargetKind::CustomClear9) {
            const int slot = static_cast<int>(hover_kind) - static_cast<int>(HitTargetKind::CustomClear0);
            if (g_panel.presets[static_cast<size_t>(slot)].used) {
                swprintf_s(hover_buf,
                           PickLang(L"清空 预设 %d", L"Clear Slot %d", L"Очистить слот %d"),
                           slot + 1);
            } else {
                swprintf_s(hover_buf,
                           PickLang(L"预设 %d 为空", L"Slot %d is empty", L"Слот %d пуст"),
                           slot + 1);
            }
            footer_text = hover_buf;
        } else if (hover_kind == HitTargetKind::LutCustomCube) {
            footer_text = IsP2CustomCubeLutLoaded()
                              ? PickLang(L"已载入 <游戏根目录>\\TL2_CustomLUT.cube",
                                         L"Loaded <GameRoot>\\TL2_CustomLUT.cube",
                                         L"Загружен <Корень игры>\\TL2_CustomLUT.cube")
                              : PickLang(L"将 .cube 改名为 TL2_CustomLUT.cube 放入游戏根目录",
                                         L"Place TL2_CustomLUT.cube in game root folder",
                                         L"Поместите TL2_CustomLUT.cube в корневую папку игры");
        } else if (hover_kind == HitTargetKind::LangZh) {
            footer_text = L"切换为简体中文";
        } else if (hover_kind == HitTargetKind::LangEn) {
            footer_text = L"Switch to English";
        } else if (hover_kind == HitTargetKind::LangRu) {
            footer_text = L"Переключить на русский";
        }
    }
    FillSolidRect(dc, RECT{0, static_cast<LONG>(kPanelHeight - 28),
                           static_cast<LONG>(kPanelWidth), static_cast<LONG>(kPanelHeight)},
                  RGB(14, 18, 26));
    DrawTextBox(dc, g_panel.font_small, RGB(154, 186, 224),
                RECT{kPaddingX, static_cast<LONG>(kPanelHeight - 26),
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
            SetStatusLocalizedLocked(L"界面语言已切换为: 简体中文",
                                     L"界面语言已切换为: 简体中文",
                                     L"界面语言已切换为: 简体中文");
            break;
        case HitTargetKind::LangEn:
            g_panel.language = UiLanguage::EnUs;
            SetStatusLocalizedLocked(L"UI language switched to: English",
                                     L"UI language switched to: English",
                                     L"UI language switched to: English");
            break;
        case HitTargetKind::LangRu:
            g_panel.language = UiLanguage::RuRu;
            SetStatusLocalizedLocked(L"Язык интерфейса: Русский",
                                     L"Язык интерфейса: Русский",
                                     L"Язык интерфейса: Русский");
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
            SetStatusLocalizedLocked(L"已将全部 12 项光影强度恢复为默认 100%",
                                     L"All 12 lighting strength sliders reset to 100%",
                                     L"Все 12 ползунков силы сброшены на 100%");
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
                SetStatusLocalizedLocked(L"已全部开启核心画质效果",
                                         L"Enabled all core render effects",
                                         L"Все основные эффекты включены");
            } else {
                SetStatusLocalizedLocked(L"已全部关闭核心画质效果",
                                         L"Disabled all core render effects",
                                         L"Все основные эффекты отключены");
            }
            break;
        }
        case HitTargetKind::TogglePhase3: {
            const bool next = TogglePhase3RuntimeEnhance();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 材质法线与边缘光",
                                         L"Enabled: Surface Normals & Rim",
                                         L"Включено: Нормали и контурный свет");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 材质法线与边缘光",
                                         L"Disabled: Surface Normals & Rim",
                                         L"Отключено: Нормали и контурный свет");
            }
            break;
        }
        case HitTargetKind::ToggleAfPoint: {
            const bool next = ToggleF11VisualEnhance();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 16x 过滤与动态点光",
                                         L"Enabled: 16x AF & Point Lights",
                                         L"Включено: 16x AF и точечный свет");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 16x 过滤与动态点光",
                                         L"Disabled: 16x AF & Point Lights",
                                         L"Отключено: 16x AF и точечный свет");
            }
            break;
        }
        case HitTargetKind::ToggleP0RimLit: {
            const bool next = ToggleP0RimLitEnhance();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 微法线 / 高光 / 自发光",
                                         L"Enabled: Micro-Normals / Spec / Emissive",
                                         L"Включено: Микронормали / Блик / Свечение");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 微法线 / 高光 / 自发光",
                                         L"Disabled: Micro-Normals / Spec / Emissive",
                                         L"Отключено: Микронормали / Блик / Свечение");
            }
            break;
        }
        case HitTargetKind::ToggleAo: {
            const bool next = ToggleRouteCAoRuntimeEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 环境光遮蔽 (SSAO)",
                                         L"Enabled: Ambient Occlusion (SSAO)",
                                         L"Включено: Затенение окружения (SSAO)");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 环境光遮蔽 (SSAO)",
                                         L"Disabled: Ambient Occlusion (SSAO)",
                                         L"Отключено: Затенение окружения (SSAO)");
            }
            break;
        }
        case HitTargetKind::ToggleP0Sscs: {
            const bool next = !IsRouteCSscsRuntimeEnabled();
            SetRouteCSscsRuntimeEnabled(next);
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 接触阴影 (SSCS)",
                                         L"Enabled: Contact Shadows (SSCS)",
                                         L"Включено: Контактные тени (SSCS)");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 接触阴影 (SSCS)",
                                         L"Disabled: Contact Shadows (SSCS)",
                                         L"Отключено: Контактные тени (SSCS)");
            }
            break;
        }
        case HitTargetKind::ToggleP1SoftParticles: {
            const bool next = ToggleP1SoftParticlesEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 软粒子平滑",
                                         L"Enabled: Soft Particles",
                                         L"Включено: Мягкие частицы");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 软粒子平滑",
                                         L"Disabled: Soft Particles",
                                         L"Отключено: Мягкие частицы");
            }
            break;
        }
        case HitTargetKind::ToggleP2AerialVignette: {
            const bool next = ToggleP2AerialVignetteEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 空气透视与暗角",
                                         L"Enabled: Aerial Fog & Vignette",
                                         L"Включено: Воздушная дымка и виньетка");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 空气透视与暗角",
                                         L"Disabled: Aerial Fog & Vignette",
                                         L"Отключено: Воздушная дымка и виньетка");
            }
            break;
        }
        case HitTargetKind::ToggleP2Ssr: {
            const bool next = ToggleP2SsrEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 水面反射 (SSR)",
                                         L"Enabled: Water Reflections (SSR)",
                                         L"Включено: Отражения воды (SSR)");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 水面反射 (SSR)",
                                         L"Disabled: Water Reflections (SSR)",
                                         L"Отключено: Отражения воды (SSR)");
            }
            break;
        }
        case HitTargetKind::TogglePhase3IblWrap: {
            const bool next = TogglePhase3IblWrap();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 昼夜金属反光与柔光",
                                         L"Enabled: ToD Metal Sheen & Wrap",
                                         L"Включено: Блеск металла и мягкий свет");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 昼夜金属反光与柔光",
                                         L"Disabled: ToD Metal Sheen & Wrap",
                                         L"Отключено: Блеск металла и мягкий свет");
            }
            break;
        }
        case HitTargetKind::FilterOff:
            SetP2FilterPreset(0);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"风格滤镜: 关闭",
                                     L"Style Filter: Off",
                                     L"Цветовой фильтр: Выкл.");
            break;
        case HitTargetKind::FilterHob:
            SetP2FilterPreset(1);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"风格滤镜: Hob 明快",
                                     L"Style Filter: Hob Vibrant",
                                     L"Цветовой фильтр: Hob Яркий");
            break;
        case HitTargetKind::FilterDark:
            SetP2FilterPreset(2);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"风格滤镜: 暗黑胶片",
                                     L"Style Filter: Dark Film",
                                     L"Цветовой фильтр: Тёмное кино");
            break;
        case HitTargetKind::LutOff:
            SetP2LutPreset(0);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"3D LUT 调色: 关闭",
                                     L"3D LUT Grading: Off",
                                     L"Цветокоррекция 3D LUT: Выкл.");
            break;
        case HitTargetKind::LutTealOrange:
            SetP2LutPreset(1);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"3D LUT 调色: 映画暖青",
                                     L"3D LUT Grading: Teal & Orange",
                                     L"Цветокоррекция 3D LUT: Бирюза-янтарь");
            break;
        case HitTargetKind::LutColdNordic:
            SetP2LutPreset(2);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"3D LUT 调色: 冷峻史诗",
                                     L"3D LUT Grading: Cold Nordic",
                                     L"Цветокоррекция 3D LUT: Холодный север");
            break;
        case HitTargetKind::LutCustomCube:
            SetP2LutPreset(3);
            g_panel.active_custom_slot = -1;
            if (IsP2CustomCubeLutLoaded()) {
                SetStatusLocalizedLocked(L"3D LUT 已载入: TL2_CustomLUT.cube",
                                         L"3D LUT loaded: TL2_CustomLUT.cube",
                                         L"3D LUT загружен: TL2_CustomLUT.cube");
            } else {
                SetStatusLocalizedLocked(L"未找到文件: 请放 TL2_CustomLUT.cube 到游戏根目录",
                                         L"Not found: Place TL2_CustomLUT.cube in game root",
                                         L"Не найден: поместите TL2_CustomLUT.cube в папку игры");
            }
            break;
        case HitTargetKind::SmaaOff:
            SetSmaaMode(0);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"抗锯齿: 关闭",
                                     L"Anti-Aliasing: Off",
                                     L"Сглаживание: Выкл.");
            break;
        case HitTargetKind::SmaaColor:
            SetSmaaMode(1);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"抗锯齿: 色彩 (Color)",
                                     L"Anti-Aliasing: Color",
                                     L"Сглаживание: Цвет (Color)");
            break;
        case HitTargetKind::SmaaDepthColor:
            SetSmaaMode(2);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"抗锯齿: 深度+色彩 (双检)",
                                     L"Anti-Aliasing: Depth+Color",
                                     L"Сглаживание: Глубина + Цвет");
            break;
        case HitTargetKind::ToggleWeatherRain: {
            const bool next = ToggleWeatherRainEnabled();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 雨天湿地倒影",
                                         L"Enabled: Rain & Wet Ground",
                                         L"Включено: Дождь и мокрая земля");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 雨天湿地倒影",
                                         L"Disabled: Rain & Wet Ground",
                                         L"Отключено: Дождь и мокрая земля");
            }
            break;
        }
        case HitTargetKind::TimeAuto: {
            SetTimeOfDayLocked(false);
            SetTimeOfDayHours(-1);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"昼夜时间: 自然循环",
                                     L"Time of Day: Auto",
                                     L"Время суток: Авто");
            break;
        }
        case HitTargetKind::TimeDawn: {
            SetTimeOfDayHours(6);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"昼夜时间: 清晨 06:00",
                                     L"Time of Day: Dawn 06:00",
                                     L"Время суток: Рассвет 06:00");
            break;
        }
        case HitTargetKind::TimeNoon: {
            SetTimeOfDayHours(12);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"昼夜时间: 正午 12:00",
                                     L"Time of Day: Noon 12:00",
                                     L"Время суток: Полдень 12:00");
            break;
        }
        case HitTargetKind::TimeDusk: {
            SetTimeOfDayHours(18);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"昼夜时间: 黄昏 18:00",
                                     L"Time of Day: Dusk 18:00",
                                     L"Время суток: Закат 18:00");
            break;
        }
        case HitTargetKind::TimeMidnight: {
            SetTimeOfDayHours(24);
            SetTimeOfDayLocked(true);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"昼夜时间: 午夜 24:00",
                                     L"Time of Day: Midnight 24:00",
                                     L"Время суток: Ночь 24:00");
            break;
        }
        case HitTargetKind::InkOff: {
            SetInkPreset(0);
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"手绘描边: 关闭",
                                     L"Stylized Ink: Off",
                                     L"Стилизованный контур: Выкл.");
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
            const wchar_t* names_zh[3] = {L"精致细线", L"手绘标准", L"美漫粗墨"};
            const wchar_t* names_en[3] = {L"Fine Ink", L"Hand-Drawn", L"Comic Bold"};
            const wchar_t* names_ru[3] = {L"Тонкая тушь", L"Рисованный", L"Жирный комикс"};
            wchar_t msg_zh[128] = {};
            wchar_t msg_en[128] = {};
            wchar_t msg_ru[128] = {};
            swprintf_s(msg_zh, L"手绘描边: %ls", names_zh[p - 1]);
            swprintf_s(msg_en, L"Stylized Ink: %ls", names_en[p - 1]);
            swprintf_s(msg_ru, L"Стилизованный контур: %ls", names_ru[p - 1]);
            SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
            const wchar_t* tints_zh[4] = {L"自适应色", L"暖褐墨", L"冷靛墨", L"暗炭墨"};
            const wchar_t* tints_en[4] = {L"Adaptive", L"Warm Sepia", L"Cool Indigo", L"Charcoal"};
            const wchar_t* tints_ru[4] = {L"Адаптивный", L"Тёплая сепия", L"Холодный индиго", L"Угольный"};
            wchar_t msg_zh[128] = {};
            wchar_t msg_en[128] = {};
            wchar_t msg_ru[128] = {};
            swprintf_s(msg_zh, L"墨水色调: %ls", tints_zh[mode]);
            swprintf_s(msg_en, L"Ink Tint: %ls", tints_en[mode]);
            swprintf_s(msg_ru, L"Оттенок контура: %ls", tints_ru[mode]);
            SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
            break;
        }
        case HitTargetKind::ToggleCurvDryBrush: {
            const bool next = TogglePhase3Curvature();
            g_panel.active_custom_slot = -1;
            if (next) {
                SetStatusLocalizedLocked(L"已开启: 3D 曲率提边",
                                         L"Enabled: 3D Curvature Edge",
                                         L"Включено: 3D-кривизна граней");
            } else {
                SetStatusLocalizedLocked(L"已关闭: 3D 曲率提边",
                                         L"Disabled: 3D Curvature Edge",
                                         L"Отключено: 3D-кривизна граней");
            }
            break;
        }
        case HitTargetKind::BuiltinFullHd:
            ApplyVisualConfigToEngine(MakeBuiltinPreset(0));
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"已应用内置预设: 全开高清",
                                     L"Applied built-in preset: Full HD+",
                                     L"Применён пресет: Полный HD+");
            break;
        case HitTargetKind::BuiltinDarkDungeon:
            ApplyVisualConfigToEngine(MakeBuiltinPreset(1));
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"已应用内置预设: 暗黑地牢",
                                     L"Applied built-in preset: Dark Dungeon",
                                     L"Применён пресет: Тёмное подземелье");
            break;
        case HitTargetKind::BuiltinVanilla:
            ApplyVisualConfigToEngine(MakeBuiltinPreset(2));
            g_panel.active_custom_slot = -1;
            SetStatusLocalizedLocked(L"已应用内置预设: 纯原版",
                                     L"Applied built-in preset: Vanilla",
                                     L"Применён пресет: Оригинал");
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
                wchar_t msg_zh[128] = {};
                wchar_t msg_en[128] = {};
                wchar_t msg_ru[128] = {};
                swprintf_s(msg_zh, L"已切换至自定义预设 %d", slot + 1);
                swprintf_s(msg_en, L"Loaded Custom Slot %d", slot + 1);
                swprintf_s(msg_ru, L"Загружен пользовательский слот %d", slot + 1);
                SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
            } else {
                wchar_t msg_zh[128] = {};
                wchar_t msg_en[128] = {};
                wchar_t msg_ru[128] = {};
                swprintf_s(msg_zh, L"预设 %d 为空，请先点击右侧 [保存]", slot + 1);
                swprintf_s(msg_en, L"Slot %d is empty — click [Save] on the right first", slot + 1);
                swprintf_s(msg_ru, L"Слот %d пуст — сначала нажмите [Сохр.] справа", slot + 1);
                SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
            wchar_t msg_zh[128] = {};
            wchar_t msg_en[128] = {};
            wchar_t msg_ru[128] = {};
            swprintf_s(msg_zh, L"已保存当前配置至 预设 %d", slot + 1);
            swprintf_s(msg_en, L"Saved current settings to Slot %d", slot + 1);
            swprintf_s(msg_ru, L"Текущие настройки сохранены в слот %d", slot + 1);
            SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
            break;
        }
        case HitTargetKind::CustomClear0:
        case HitTargetKind::CustomClear1:
        case HitTargetKind::CustomClear2:
        case HitTargetKind::CustomClear3:
        case HitTargetKind::CustomClear4:
        case HitTargetKind::CustomClear5:
        case HitTargetKind::CustomClear6:
        case HitTargetKind::CustomClear7:
        case HitTargetKind::CustomClear8:
        case HitTargetKind::CustomClear9: {
            const int slot = static_cast<int>(kind) - static_cast<int>(HitTargetKind::CustomClear0);
            if (!g_panel.presets[static_cast<size_t>(slot)].used) {
                return;
            }
            g_panel.presets[static_cast<size_t>(slot)].used = false;
            g_panel.presets[static_cast<size_t>(slot)].cfg = VisualConfig{};
            if (g_panel.active_custom_slot == slot) {
                g_panel.active_custom_slot = -1;
            }
            wchar_t msg_zh[128] = {};
            wchar_t msg_en[128] = {};
            wchar_t msg_ru[128] = {};
            swprintf_s(msg_zh, L"已清空 预设 %d", slot + 1);
            swprintf_s(msg_en, L"Cleared Slot %d", slot + 1);
            swprintf_s(msg_ru, L"Слот %d очищен", slot + 1);
            SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
                        wchar_t msg_zh[128] = {};
                        wchar_t msg_en[128] = {};
                        wchar_t msg_ru[128] = {};
                        swprintf_s(msg_zh, L"游戏时间已调节至: %02d:00 (昼夜锁定)", h);
                        swprintf_s(msg_en, L"Game time set to: %02d:00 (Locked)", h);
                        swprintf_s(msg_ru, L"Время игры: %02d:00 (зафиксировано)", h);
                        SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
                        wchar_t msg_zh[128] = {};
                        wchar_t msg_en[128] = {};
                        wchar_t msg_ru[128] = {};
                        swprintf_s(msg_zh, L"游戏时间已锁定为: %02d:00", h);
                        swprintf_s(msg_en, L"Game time locked at: %02d:00", h);
                        swprintf_s(msg_ru, L"Время игры зафиксировано: %02d:00", h);
                        SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
                                if (local_x >= kSliderTrackLeft - 8 && local_x <= kSliderTrackRight + 8) {
                                    g_panel.active_slider_index = kSliderTimeIndex;
                                    need_set_capture = true;
                                    const int h = HourFromTrackX(local_x);
                                    SetTimeOfDayHours(h);
                                    SetTimeOfDayLocked(true);
                                    g_panel.active_custom_slot = -1;
                                    wchar_t msg_zh[128] = {};
                                    wchar_t msg_en[128] = {};
                                    wchar_t msg_ru[128] = {};
                                    swprintf_s(msg_zh, L"游戏时间已调节至: %02d:00 (昼夜锁定)", h);
                                    swprintf_s(msg_en, L"Game time set to: %02d:00 (Locked)", h);
                                    swprintf_s(msg_ru, L"Время игры: %02d:00 (зафиксировано)", h);
                                    SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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
                                SetStatusLocalizedLocked(L"游戏时间已恢复为: 自然昼夜循环",
                                                         L"Game time restored to: Auto day/night cycle",
                                                         L"Время игры: возвращён естественный цикл");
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
                                wchar_t msg_zh[128] = {};
                                wchar_t msg_en[128] = {};
                                wchar_t msg_ru[128] = {};
                                swprintf_s(msg_zh, L"游戏时间已调节至: %02d:00 (昼夜锁定)", next_h);
                                swprintf_s(msg_en, L"Game time set to: %02d:00 (Locked)", next_h);
                                swprintf_s(msg_ru, L"Время игры: %02d:00 (зафиксировано)", next_h);
                                SetStatusLocalizedLocked(msg_zh, msg_en, msg_ru);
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

    const wchar_t* sys_lang_str = UiLanguageToIniString(sys_lang);
    wchar_t lang_buf[16] = {};
    ::GetPrivateProfileStringW(L"Panel", L"Language", sys_lang_str, lang_buf, 16, target.c_str());
    g_panel.language = ParseIniUiLanguage(lang_buf);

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

bool ClearCustomPreset(int slot_index) {
    if (slot_index < 0 || slot_index >= kCustomPresetCount) return false;
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    PresetSlot& slot = g_panel.presets[static_cast<size_t>(slot_index)];
    if (!slot.used) return false;
    slot.used = false;
    slot.cfg = VisualConfig{};
    if (g_panel.active_custom_slot == slot_index) {
        g_panel.active_custom_slot = -1;
    }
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
    SetStatusLocalizedLocked(kDefaultStatusZh, kDefaultStatusEn, kDefaultStatusRu);
    ApplyVisualConfigToEngine(VisualConfig{});
}

UiLanguage DetectSystemDefaultUiLanguage() {
    const LANGID lang = ::GetUserDefaultUILanguage();
    const WORD primary = PRIMARYLANGID(lang);
    if (primary == LANG_CHINESE) {
        return UiLanguage::ZhCn;
    }
    if (primary == LANG_RUSSIAN) {
        return UiLanguage::RuRu;
    }
    return UiLanguage::EnUs;
}

UiLanguage GetUiLanguage() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    return g_panel.language;
}

void SetUiLanguage(UiLanguage lang) {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    switch (lang) {
        case UiLanguage::ZhCn:
        case UiLanguage::EnUs:
        case UiLanguage::RuRu:
            g_panel.language = lang;
            break;
        default:
            g_panel.language = UiLanguage::ZhCn;
            break;
    }
    g_panel.dirty = true;
}

UiLanguage ToggleUiLanguage() {
    std::lock_guard<std::mutex> lock(g_panel.mutex);
    switch (g_panel.language) {
        case UiLanguage::ZhCn:
            g_panel.language = UiLanguage::EnUs;
            break;
        case UiLanguage::EnUs:
            g_panel.language = UiLanguage::RuRu;
            break;
        case UiLanguage::RuRu:
        default:
            g_panel.language = UiLanguage::ZhCn;
            break;
    }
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
