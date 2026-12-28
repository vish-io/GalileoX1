#pragma once
// User-facing storage locations. GALILEO_HOME overrides everything
// (tests, portable installs); otherwise per-OS conventions:
//   Windows: %APPDATA%\GalileoX1
//   macOS:   ~/Library/Application Support/GalileoX1
//   Linux:   $XDG_CONFIG_HOME/galileox1 or ~/.config/galileox1
#include <cstdlib>
#include <filesystem>
#include <string>

namespace galileo {
namespace app_paths {

inline std::filesystem::path galileoHome() {
    if (const char* env = std::getenv("GALILEO_HOME"); env && *env)
        return std::filesystem::path(env);
#if defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata)
        return std::filesystem::path(appdata) / "GalileoX1";
#elif defined(__APPLE__)
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / "Library" / "Application Support" /
               "GalileoX1";
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        return std::filesystem::path(xdg) / "galileox1";
    if (const char* home = std::getenv("HOME"); home && *home)
        return std::filesystem::path(home) / ".config" / "galileox1";
#endif
    return std::filesystem::path(".galileox1");
}

inline std::filesystem::path modelsDir() { return galileoHome() / "models"; }
inline std::filesystem::path groqKeyPath() { return galileoHome() / "groq.key"; }
inline std::filesystem::path learnedRulesPath() {
    return galileoHome() / "learned_rules.json";
}

// Single source of truth for the model file name (ModelManager and the
// setup flows both use it).
inline const char* defaultModelFileName() {
    return "cohere-transcribe-2-nano.int8.onnx";
}

inline std::filesystem::path userProfileDir() {
#if defined(_WIN32)
    if (const char* p = std::getenv("USERPROFILE"); p && *p)
        return std::filesystem::path(p);
#endif
    if (const char* h = std::getenv("HOME"); h && *h)
        return std::filesystem::path(h);
    return std::filesystem::path(".");
}

inline std::filesystem::path localAppDataDir() {
#if defined(_WIN32)
    if (const char* p = std::getenv("LOCALAPPDATA"); p && *p)
        return std::filesystem::path(p);
#endif
    return std::filesystem::path();
}

inline std::filesystem::path downloadsDir() {
    return userProfileDir() / "Downloads";
}

}  // namespace app_paths
}  // namespace galileo
