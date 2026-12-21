#include "engine_perf_settings.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "shell32.lib")

namespace routeb {
namespace {

enum class TextEncoding {
    Utf8OrAnsi,
    Utf8Bom,
    Utf16LeBom,
    Utf16LeNoBom,
    Utf16BeBom,
};

struct DecodedTextFile {
    TextEncoding encoding = TextEncoding::Utf8OrAnsi;
    bool use_crlf = true;
    bool trailing_newline = true;
    std::vector<std::wstring> lines;
};

struct KeyPatch {
    const wchar_t* key = nullptr;
    std::wstring value;
    bool matched = false;
};

std::mutex g_exit_guard_mutex;
bool g_exit_guard_registered = false;
bool g_exit_guard_armed = false;
std::wstring g_exit_guard_path;
EnginePerfSettings g_exit_guard_settings{};

bool FileExists(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool DirectoryExists(const std::wstring& path) {
    if (path.empty()) return false;
    const DWORD attrs = ::GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

std::wstring GetParentDirectory(const std::wstring& path) {
    const size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return {};
    return path.substr(0, pos);
}

bool ReadFileBytes(const std::wstring& path, std::vector<uint8_t>* out) {
    if (!out || path.empty()) return false;
    out->clear();
    HANDLE h = ::CreateFileW(
        path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER file_size{};
    if (!::GetFileSizeEx(h, &file_size) || file_size.QuadPart < 0 ||
        file_size.QuadPart > 8LL * 1024LL * 1024LL) {
        ::CloseHandle(h);
        return false;
    }
    const size_t total = static_cast<size_t>(file_size.QuadPart);
    out->resize(total);
    size_t offset = 0;
    while (offset < total) {
        DWORD chunk = 0;
        const DWORD to_read = static_cast<DWORD>((std::min)(total - offset, static_cast<size_t>(65536)));
        if (!::ReadFile(h, out->data() + offset, to_read, &chunk, nullptr) || chunk == 0) {
            ::CloseHandle(h);
            out->clear();
            return false;
        }
        offset += chunk;
    }
    ::CloseHandle(h);
    return true;
}

bool WriteFileBytesAtomic(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    if (path.empty()) return false;
    const std::wstring tmp_path = path + L".routeb_tmp";
    HANDLE h = ::CreateFileW(
        tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        DWORD written = 0;
        const DWORD to_write = static_cast<DWORD>((std::min)(bytes.size() - offset, static_cast<size_t>(65536)));
        if (!::WriteFile(h, bytes.data() + offset, to_write, &written, nullptr) || written != to_write) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok) {
        ::FlushFileBuffers(h);
    }
    ::CloseHandle(h);
    if (!ok) {
        ::DeleteFileW(tmp_path.c_str());
        return false;
    }
    if (!::MoveFileExW(tmp_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ::DeleteFileW(tmp_path.c_str());
        return false;
    }
    return true;
}

bool LooksLikeUtf16LeNoBom(const std::vector<uint8_t>& bytes) {
    if (bytes.size() < 4 || (bytes.size() % 2) != 0) {
        return false;
    }
    const size_t sample_pairs = (std::min)(bytes.size() / 2, static_cast<size_t>(64));
    size_t ascii_pairs = 0;
    for (size_t i = 0; i < sample_pairs; ++i) {
        const uint8_t lo = bytes[i * 2];
        const uint8_t hi = bytes[i * 2 + 1];
        if (hi == 0 && (lo == '\r' || lo == '\n' || lo == '\t' || (lo >= 0x20 && lo <= 0x7E))) {
            ++ascii_pairs;
        }
    }
    return ascii_pairs * 4 >= sample_pairs * 3;
}

std::wstring MultiByteToWideLossless(const char* data, size_t len) {
    if (!data || len == 0) return {};
    int needed = ::MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(len), nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        cp = CP_ACP;
        flags = 0;
        needed = ::MultiByteToWideChar(cp, flags, data, static_cast<int>(len), nullptr, 0);
    }
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(cp, flags, data, static_cast<int>(len), out.data(), needed);
    return out;
}

DecodedTextFile DecodeBytes(const std::vector<uint8_t>& bytes) {
    DecodedTextFile doc;
    std::wstring text;
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        doc.encoding = TextEncoding::Utf16LeBom;
        const size_t count = (bytes.size() - 2) / 2;
        text.resize(count);
        for (size_t i = 0; i < count; ++i) {
            text[i] = static_cast<wchar_t>(
                static_cast<uint16_t>(bytes[2 + i * 2]) |
                (static_cast<uint16_t>(bytes[2 + i * 2 + 1]) << 8));
        }
    } else if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        doc.encoding = TextEncoding::Utf16BeBom;
        const size_t count = (bytes.size() - 2) / 2;
        text.resize(count);
        for (size_t i = 0; i < count; ++i) {
            text[i] = static_cast<wchar_t>(
                (static_cast<uint16_t>(bytes[2 + i * 2]) << 8) |
                static_cast<uint16_t>(bytes[2 + i * 2 + 1]));
        }
    } else if (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF) {
        doc.encoding = TextEncoding::Utf8Bom;
        text = MultiByteToWideLossless(
            reinterpret_cast<const char*>(bytes.data() + 3), bytes.size() - 3);
    } else if (LooksLikeUtf16LeNoBom(bytes)) {
        doc.encoding = TextEncoding::Utf16LeNoBom;
        const size_t count = bytes.size() / 2;
        text.resize(count);
        for (size_t i = 0; i < count; ++i) {
            text[i] = static_cast<wchar_t>(
                static_cast<uint16_t>(bytes[i * 2]) |
                (static_cast<uint16_t>(bytes[i * 2 + 1]) << 8));
        }
    } else {
        doc.encoding = TextEncoding::Utf8OrAnsi;
        if (!bytes.empty()) {
            text = MultiByteToWideLossless(
                reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
    }

    size_t crlf_count = 0;
    size_t lf_only_count = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\n') {
            if (i > 0 && text[i - 1] == L'\r') {
                ++crlf_count;
            } else {
                ++lf_only_count;
            }
        }
    }
    doc.use_crlf = (crlf_count >= lf_only_count);
    doc.trailing_newline = (!text.empty() && text.back() == L'\n');

    size_t start = 0;
    while (start < text.size()) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) {
            std::wstring line = text.substr(start);
            if (!line.empty() && line.back() == L'\r') {
                line.pop_back();
            }
            doc.lines.push_back(std::move(line));
            break;
        }
        std::wstring line = text.substr(start, end - start);
        if (!line.empty() && line.back() == L'\r') {
            line.pop_back();
        }
        doc.lines.push_back(std::move(line));
        start = end + 1;
    }
    return doc;
}

std::vector<uint8_t> EncodeDocument(const DecodedTextFile& doc) {
    std::wstring joined;
    const wchar_t* eol = doc.use_crlf ? L"\r\n" : L"\n";
    const size_t eol_len = doc.use_crlf ? 2 : 1;
    for (size_t i = 0; i < doc.lines.size(); ++i) {
        joined += doc.lines[i];
        if (i + 1 < doc.lines.size() || doc.trailing_newline) {
            joined.append(eol, eol_len);
        }
    }

    std::vector<uint8_t> out;
    switch (doc.encoding) {
        case TextEncoding::Utf16LeBom:
            out.reserve(2 + joined.size() * 2);
            out.push_back(0xFF);
            out.push_back(0xFE);
            for (wchar_t ch : joined) {
                const uint16_t u = static_cast<uint16_t>(ch);
                out.push_back(static_cast<uint8_t>(u & 0xFF));
                out.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
            }
            break;
        case TextEncoding::Utf16LeNoBom:
            out.reserve(joined.size() * 2);
            for (wchar_t ch : joined) {
                const uint16_t u = static_cast<uint16_t>(ch);
                out.push_back(static_cast<uint8_t>(u & 0xFF));
                out.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
            }
            break;
        case TextEncoding::Utf16BeBom:
            out.reserve(2 + joined.size() * 2);
            out.push_back(0xFE);
            out.push_back(0xFF);
            for (wchar_t ch : joined) {
                const uint16_t u = static_cast<uint16_t>(ch);
                out.push_back(static_cast<uint8_t>((u >> 8) & 0xFF));
                out.push_back(static_cast<uint8_t>(u & 0xFF));
            }
            break;
        case TextEncoding::Utf8Bom:
            out.push_back(0xEF);
            out.push_back(0xBB);
            out.push_back(0xBF);
            [[fallthrough]];
        case TextEncoding::Utf8OrAnsi:
        default: {
            if (!joined.empty()) {
                const int needed = ::WideCharToMultiByte(
                    CP_UTF8, 0, joined.data(), static_cast<int>(joined.size()),
                    nullptr, 0, nullptr, nullptr);
                if (needed > 0) {
                    const size_t base = out.size();
                    out.resize(base + static_cast<size_t>(needed));
                    ::WideCharToMultiByte(
                        CP_UTF8, 0, joined.data(), static_cast<int>(joined.size()),
                        reinterpret_cast<char*>(out.data() + base), needed, nullptr, nullptr);
                }
            }
            break;
        }
    }
    return out;
}

std::wstring TrimWhitespace(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && std::iswspace(s[start])) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && std::iswspace(s[end - 1])) {
        --end;
    }
    return s.substr(start, end - start);
}

bool EqualsIgnoreCase(const std::wstring& a, const wchar_t* b) {
    if (!b) return false;
    return _wcsicmp(a.c_str(), b) == 0;
}

bool ParseSettingsLine(const std::wstring& line, std::wstring* out_key, std::wstring* out_val, size_t* out_colon) {
    if (line.empty()) return false;
    const size_t colon = line.find(L':');
    if (colon == std::wstring::npos || colon == 0) {
        return false;
    }
    const std::wstring key = TrimWhitespace(line.substr(0, colon));
    if (key.empty() || key[0] == L'#' || key[0] == L';' ||
        (key.size() >= 2 && key[0] == L'/' && key[1] == L'/')) {
        return false;
    }
    if (out_key) *out_key = key;
    if (out_val) *out_val = TrimWhitespace(line.substr(colon + 1));
    if (out_colon) *out_colon = colon;
    return true;
}

bool ParseIntValue(const std::wstring& val, int* out) {
    if (!out || val.empty()) return false;
    wchar_t* end = nullptr;
    const double d = std::wcstod(val.c_str(), &end);
    if (end == val.c_str() || !std::isfinite(d)) {
        return false;
    }
    *out = static_cast<int>(std::lround(d));
    return true;
}

int SnapToClosest(int v, const int* choices, size_t count) {
    int best = choices[0];
    int best_diff = std::abs(v - best);
    for (size_t i = 1; i < count; ++i) {
        const int diff = std::abs(v - choices[i]);
        if (diff < best_diff) {
            best = choices[i];
            best_diff = diff;
        }
    }
    return best;
}

std::wstring FormatInt(int v) {
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%d", v);
    return buf;
}

std::wstring FormatFloat6(int v) {
    wchar_t buf[32] = {};
    swprintf_s(buf, L"%.6f", static_cast<double>(v));
    return buf;
}

std::vector<KeyPatch> BuildPatches(const EnginePerfSettings& s) {
    const EnginePerfSettings clean = SanitizeEnginePerfSettings(s);
    std::vector<KeyPatch> patches;
    patches.push_back({L"ALLOW HWSKINNING", FormatInt(clean.allow_hw_skinning ? 1 : 0), false});
    patches.push_back({L"SHADOWRESOLUTION", FormatInt(clean.shadow_resolution), false});
    patches.push_back({L"PARTICLEFPS", FormatFloat6(clean.particle_fps), false});
    patches.push_back({L"ANIMATION_FPS", FormatFloat6(clean.animation_fps), false});
    patches.push_back({L"MAX_PARTICLES", FormatInt(clean.max_particles), false});
    patches.push_back({L"PARTICLE_EMIT_PCT", FormatFloat6(clean.particle_emit_pct), false});
    patches.push_back({L"DESTROY DEAD CORPSE", FormatInt(clean.destroy_dead_corpse ? 1 : 0), false});
    if (clean.max_fps > 0) {
        patches.push_back({L"MAX_FPS", FormatInt(clean.max_fps), false});
        patches.push_back({L"MAX_RENDER_FPS", FormatInt(clean.max_fps), false});
    }
    return patches;
}

// Updates a single settings file. If append_missing is false, only updates keys that already exist.
bool PatchSettingsFile(
    const std::wstring& path,
    const EnginePerfSettings& settings,
    bool append_missing,
    bool create_backup_if_missing,
    bool* out_created_backup,
    bool* out_changed) {
    if (out_created_backup) *out_created_backup = false;
    if (out_changed) *out_changed = false;

    DecodedTextFile doc;
    const bool existed = FileExists(path);
    if (existed) {
        std::vector<uint8_t> raw;
        if (!ReadFileBytes(path, &raw)) {
            return false;
        }
        doc = DecodeBytes(raw);
    } else if (!append_missing) {
        return true;
    }

    std::vector<KeyPatch> patches = BuildPatches(settings);
    bool changed = false;

    for (std::wstring& line : doc.lines) {
        std::wstring key;
        std::wstring val;
        size_t colon = 0;
        if (!ParseSettingsLine(line, &key, &val, &colon)) {
            continue;
        }
        for (KeyPatch& p : patches) {
            if (EqualsIgnoreCase(key, p.key)) {
                p.matched = true;
                const std::wstring prefix = line.substr(0, colon + 1);
                const std::wstring next_line = prefix + p.value;
                if (next_line != line) {
                    line = next_line;
                    changed = true;
                }
                break;
            }
        }
    }

    if (append_missing) {
        for (const KeyPatch& p : patches) {
            if (!p.matched) {
                doc.lines.push_back(std::wstring(p.key) + L" :" + p.value);
                changed = true;
            }
        }
    }

    if (!changed && existed) {
        return true;
    }

    if (create_backup_if_missing && existed) {
        const std::wstring bak = GetEngineSettingsBackupPath(path);
        if (!FileExists(bak)) {
            if (::CopyFileW(path.c_str(), bak.c_str(), TRUE)) {
                if (out_created_backup) *out_created_backup = true;
            }
        }
    }

    const std::vector<uint8_t> encoded = EncodeDocument(doc);
    if (!WriteFileBytesAtomic(path, encoded)) {
        return false;
    }
    if (out_changed) *out_changed = true;
    return true;
}

std::vector<std::wstring> FindSiblingSettingsTxtFiles(const std::wstring& local_settings_path) {
    std::vector<std::wstring> found;
    const std::wstring dir = GetParentDirectory(local_settings_path);
    if (dir.empty()) return found;

    const std::wstring root_settings = dir + L"\\settings.txt";
    if (FileExists(root_settings)) {
        found.push_back(root_settings);
    }

    const std::wstring save_dir = dir + L"\\save";
    if (DirectoryExists(save_dir)) {
        WIN32_FIND_DATAW fd{};
        const std::wstring pattern = save_dir + L"\\*";
        HANDLE h = ::FindFirstFileW(pattern.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
                    std::wcscmp(fd.cFileName, L".") != 0 &&
                    std::wcscmp(fd.cFileName, L"..") != 0) {
                    const std::wstring sub = save_dir + L"\\" + fd.cFileName + L"\\settings.txt";
                    if (FileExists(sub)) {
                        found.push_back(sub);
                    }
                }
            } while (::FindNextFileW(h, &fd));
            ::FindClose(h);
        }
    }
    return found;
}

void OnProcessAtExitReapply() {
    ReapplyPendingEnginePerfSettingsIfNeeded();
}

}  // namespace

EnginePerfSettings MakeEnginePerfPreset(int preset_index) {
    EnginePerfSettings s;
    switch (preset_index) {
        case 0:  // Vanilla defaults
            s.particle_emit_pct = 100;
            s.max_particles = 10000;
            s.particle_fps = 100;
            s.animation_fps = 100;
            s.allow_hw_skinning = true;
            s.destroy_dead_corpse = false;
            s.shadow_resolution = 1024;
            s.max_fps = 0;
            break;
        case 2:  // Max FPS (horde / heavy spell fight)
            s.particle_emit_pct = 35;
            s.max_particles = 1500;
            s.particle_fps = 30;
            s.animation_fps = 30;
            s.allow_hw_skinning = true;
            s.destroy_dead_corpse = true;
            s.shadow_resolution = 512;
            s.max_fps = 0;
            break;
        case 1:  // Balanced (recommended sweet-spot)
        default:
            s.particle_emit_pct = 70;
            s.max_particles = 5000;
            s.particle_fps = 60;
            s.animation_fps = 60;
            s.allow_hw_skinning = true;
            s.destroy_dead_corpse = true;
            s.shadow_resolution = 1024;
            s.max_fps = 0;
            break;
    }
    return s;
}

EnginePerfSettings SanitizeEnginePerfSettings(const EnginePerfSettings& raw) {
    EnginePerfSettings out = raw;
    out.particle_emit_pct = (std::clamp)(raw.particle_emit_pct, 10, 100);
    out.particle_emit_pct = ((out.particle_emit_pct + 2) / 5) * 5;
    out.particle_emit_pct = (std::clamp)(out.particle_emit_pct, 10, 100);

    static constexpr int kParticleCapChoices[4] = {1500, 3000, 5000, 10000};
    out.max_particles = SnapToClosest((std::clamp)(raw.max_particles, 500, 10000), kParticleCapChoices, 4);

    static constexpr int kSimFpsChoices[3] = {30, 60, 100};
    out.particle_fps = SnapToClosest(raw.particle_fps, kSimFpsChoices, 3);
    out.animation_fps = SnapToClosest(raw.animation_fps, kSimFpsChoices, 3);

    static constexpr int kShadowChoices[2] = {512, 1024};
    out.shadow_resolution = SnapToClosest(raw.shadow_resolution, kShadowChoices, 2);

    if (raw.max_fps <= 0) {
        out.max_fps = 0;
    } else {
        static constexpr int kMaxFpsChoices[4] = {60, 120, 144, 240};
        out.max_fps = SnapToClosest(raw.max_fps, kMaxFpsChoices, 4);
    }
    return out;
}

std::wstring ResolveDefaultEngineSettingsPath(const wchar_t* path_override) {
    if (path_override && path_override[0]) {
        return std::wstring(path_override);
    }

    wchar_t docs_dir[MAX_PATH] = {};
    if (SUCCEEDED(::SHGetFolderPathW(nullptr, CSIDL_PERSONAL, nullptr, SHGFP_TYPE_CURRENT, docs_dir)) &&
        docs_dir[0] != L'\0') {
        const std::wstring base_2 = std::wstring(docs_dir) + L"\\My Games\\Runic Games\\Torchlight 2";
        const std::wstring cand_2 = base_2 + L"\\local_settings.txt";
        if (FileExists(cand_2)) {
            return cand_2;
        }
        const std::wstring base_ii = std::wstring(docs_dir) + L"\\My Games\\Runic Games\\Torchlight II";
        const std::wstring cand_ii = base_ii + L"\\local_settings.txt";
        if (FileExists(cand_ii)) {
            return cand_ii;
        }
        if (DirectoryExists(base_2)) {
            return cand_2;
        }
        if (DirectoryExists(base_ii)) {
            return cand_ii;
        }
    }
    return {};
}

std::wstring GetEngineSettingsBackupPath(const std::wstring& settings_path) {
    if (settings_path.empty()) return {};
    return settings_path + L".routeb_orig.bak";
}

EnginePerfLoadResult LoadEnginePerfSettings(
    EnginePerfSettings* out_settings,
    const wchar_t* path_override) {
    EnginePerfLoadResult res;
    EnginePerfSettings loaded = MakeEnginePerfPreset(0);
    res.resolved_path = ResolveDefaultEngineSettingsPath(path_override);
    if (res.resolved_path.empty()) {
        if (out_settings) *out_settings = loaded;
        return res;
    }

    res.has_backup = FileExists(GetEngineSettingsBackupPath(res.resolved_path));
    res.file_found = FileExists(res.resolved_path);
    if (!res.file_found) {
        if (out_settings) *out_settings = loaded;
        return res;
    }

    std::vector<uint8_t> raw;
    if (!ReadFileBytes(res.resolved_path, &raw)) {
        if (out_settings) *out_settings = loaded;
        return res;
    }

    const DecodedTextFile doc = DecodeBytes(raw);
    for (const std::wstring& line : doc.lines) {
        std::wstring key;
        std::wstring val;
        if (!ParseSettingsLine(line, &key, &val, nullptr)) {
            continue;
        }
        int parsed = 0;
        if (!ParseIntValue(val, &parsed)) {
            continue;
        }
        if (EqualsIgnoreCase(key, L"PARTICLE_EMIT_PCT")) {
            loaded.particle_emit_pct = parsed;
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"MAX_PARTICLES")) {
            loaded.max_particles = parsed;
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"PARTICLEFPS")) {
            loaded.particle_fps = parsed;
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"ANIMATION_FPS")) {
            loaded.animation_fps = parsed;
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"ALLOW HWSKINNING")) {
            loaded.allow_hw_skinning = (parsed != 0);
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"DESTROY DEAD CORPSE")) {
            loaded.destroy_dead_corpse = (parsed != 0);
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"SHADOWRESOLUTION")) {
            loaded.shadow_resolution = parsed;
            ++res.matched_keys;
        } else if (EqualsIgnoreCase(key, L"MAX_RENDER_FPS") || EqualsIgnoreCase(key, L"MAX_FPS")) {
            // Keep existing unless user explicitly picks an FPS cap in UI.
            // If file already matches one of our explicit caps, reflect it cleanly.
            if (parsed == 60 || parsed == 120 || parsed == 144 || parsed == 240) {
                loaded.max_fps = parsed;
            } else {
                loaded.max_fps = 0;
            }
            ++res.matched_keys;
        }
    }

    if (out_settings) {
        *out_settings = SanitizeEnginePerfSettings(loaded);
    }
    res.loaded_ok = true;
    return res;
}

EnginePerfSaveResult SaveEnginePerfSettings(
    const EnginePerfSettings& settings,
    const wchar_t* path_override,
    bool register_exit_guard) {
    EnginePerfSaveResult res;
    res.resolved_path = ResolveDefaultEngineSettingsPath(path_override);
    if (res.resolved_path.empty()) {
        return res;
    }

    const EnginePerfSettings clean = SanitizeEnginePerfSettings(settings);
    bool created_bak = false;
    bool primary_changed = false;
    if (!PatchSettingsFile(res.resolved_path, clean, true, true, &created_bak, &primary_changed)) {
        return res;
    }
    res.created_backup = created_bak;
    res.updated_files = 1;

    // Only update keys that already exist in sibling settings.txt files so we never pollute
    // unrelated files with keys they did not own.
    const std::vector<std::wstring> siblings = FindSiblingSettingsTxtFiles(res.resolved_path);
    for (const std::wstring& sib : siblings) {
        bool sib_changed = false;
        if (PatchSettingsFile(sib, clean, false, false, nullptr, &sib_changed) && sib_changed) {
            ++res.updated_files;
        }
    }

    if (register_exit_guard) {
        std::lock_guard<std::mutex> lock(g_exit_guard_mutex);
        g_exit_guard_armed = true;
        g_exit_guard_path = res.resolved_path;
        g_exit_guard_settings = clean;
        if (!g_exit_guard_registered) {
            // Why NOT: do not write local_settings.txt inside DllMain(DLL_PROCESS_DETACH) —
            // doing file I/O under the Windows loader lock risks deadlocks. Registering an atexit
            // handler runs cleanly after CGame shutdown flushes stale CSettings to disk.
            std::atexit(&OnProcessAtExitReapply);
            g_exit_guard_registered = true;
        }
    }

    res.ok = true;
    return res;
}

bool RestoreEnginePerfBackup(std::wstring* out_path, const wchar_t* path_override) {
    const std::wstring target = ResolveDefaultEngineSettingsPath(path_override);
    if (out_path) *out_path = target;
    if (target.empty()) return false;

    const std::wstring bak = GetEngineSettingsBackupPath(target);
    if (!FileExists(bak)) {
        return false;
    }
    ClearPendingEnginePerfExitGuard();
    std::vector<uint8_t> raw;
    if (!ReadFileBytes(bak, &raw)) {
        return false;
    }
    return WriteFileBytesAtomic(target, raw);
}

bool HasEnginePerfBackup(const wchar_t* path_override) {
    const std::wstring target = ResolveDefaultEngineSettingsPath(path_override);
    return !target.empty() && FileExists(GetEngineSettingsBackupPath(target));
}

bool ReapplyPendingEnginePerfSettingsIfNeeded() {
    std::wstring target;
    EnginePerfSettings settings;
    {
        std::lock_guard<std::mutex> lock(g_exit_guard_mutex);
        if (!g_exit_guard_armed || g_exit_guard_path.empty()) {
            return false;
        }
        target = g_exit_guard_path;
        settings = g_exit_guard_settings;
    }
    const EnginePerfSaveResult res = SaveEnginePerfSettings(settings, target.c_str(), false);
    return res.ok;
}

void ClearPendingEnginePerfExitGuard() {
    std::lock_guard<std::mutex> lock(g_exit_guard_mutex);
    g_exit_guard_armed = false;
    g_exit_guard_path.clear();
}

}  // namespace routeb
