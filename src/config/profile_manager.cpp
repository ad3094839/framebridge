#include "config/profile_manager.h"

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace fb {

namespace {

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    // Profiles use ASCII-safe characters; simple narrow conversion is exact for stem names
    std::string out;
    out.reserve(w.size());
    for (wchar_t wc : w) {
        if (wc > 0 && wc < 128) {
            out.push_back(static_cast<char>(wc));
        }
    }
    return out;
}

std::wstring Utf8ToWide(const std::string& s) {
    return std::wstring(s.begin(), s.end());
}

}  // namespace

std::string SanitizeProfileName(const std::string& rawName) {
    std::string out;
    out.reserve(48);
    for (unsigned char ch : rawName) {
        const bool ok = std::isalnum(ch) || ch == ' ' || ch == '_' || ch == '-';
        if (ok) {
            out.push_back(static_cast<char>(ch));
            if (out.size() >= 48) break;
        }
    }
    const size_t first = out.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    const size_t last = out.find_last_not_of(' ');
    return out.substr(first, last - first + 1);
}

std::vector<std::string> ListProfiles(const std::wstring& profilesDir) {
    std::vector<std::string> names;
    std::error_code ec;
    if (!std::filesystem::exists(profilesDir, ec) || !std::filesystem::is_directory(profilesDir, ec)) {
        return names;
    }

    for (const auto& entry : std::filesystem::directory_iterator(profilesDir, ec)) {
        if (ec || !entry.is_regular_file(ec)) continue;
        const auto ext = entry.path().extension().wstring();
        if (_wcsicmp(ext.c_str(), L".ini") != 0) continue;
        std::string stem = SanitizeProfileName(WideToUtf8(entry.path().stem().wstring()));
        if (!stem.empty()) {
            names.push_back(std::move(stem));
        }
    }

    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        return _stricmp(a.c_str(), b.c_str()) < 0;
    });
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return names;
}

bool SaveProfile(const std::wstring& profilesDir, const std::string& name, const AppConfig& cfg) {
    const std::string clean = SanitizeProfileName(name);
    if (clean.empty()) return false;

    std::error_code ec;
    std::filesystem::create_directories(profilesDir, ec);
    if (ec) return false;

    const std::filesystem::path target = std::filesystem::path(profilesDir) / (Utf8ToWide(clean) + L".ini");
    return SaveAppConfig(target.wstring(), cfg);
}

bool LoadProfile(const std::wstring& profilesDir, const std::string& name, AppConfig& cfg) {
    const std::string clean = SanitizeProfileName(name);
    if (clean.empty()) return false;

    const std::filesystem::path target = std::filesystem::path(profilesDir) / (Utf8ToWide(clean) + L".ini");
    return LoadAppConfig(target.wstring(), cfg);
}

bool DeleteProfile(const std::wstring& profilesDir, const std::string& name) {
    const std::string clean = SanitizeProfileName(name);
    if (clean.empty()) return false;

    const std::filesystem::path target = std::filesystem::path(profilesDir) / (Utf8ToWide(clean) + L".ini");
    std::error_code ec;
    return std::filesystem::remove(target, ec);
}

}  // namespace fb
