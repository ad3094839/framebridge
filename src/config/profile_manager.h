#pragma once

#include "config/app_config.h"

#include <string>
#include <vector>

namespace fb {

/// Sanitizes a user profile name into a safe filename stem ([A-Za-z0-9 _-], max 48 chars).
/// Returns an empty string if no valid characters remain.
std::string SanitizeProfileName(const std::string& rawName);

/// Lists saved `.ini` profile names inside `profilesDir` sorted alphabetically (zero built-in presets).
std::vector<std::string> ListProfiles(const std::wstring& profilesDir);

/// Saves `cfg` to `profilesDir/<sanitized>.ini` (creates `profilesDir` if needed).
bool SaveProfile(const std::wstring& profilesDir, const std::string& name, const AppConfig& cfg);

/// Loads `profilesDir/<sanitized>.ini` into `cfg`.
bool LoadProfile(const std::wstring& profilesDir, const std::string& name, AppConfig& cfg);

/// Deletes `profilesDir/<sanitized>.ini` if it exists.
bool DeleteProfile(const std::wstring& profilesDir, const std::string& name);

}  // namespace fb
