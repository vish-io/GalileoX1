// GalileoX1 setup — the two user-facing first-run steps:
//   1. download-model : Cohere Transcribe 2 Nano (INT8 ONNX, checksum-verified)
//   2. add-key        : Groq API key (validated, masked, owner-only file)
// Plus `status` (what's installed/keyed?) and `remove-key`.
//
//   galileo-setup status
//   galileo-setup download-model [--force] [--url URL] [--sha256 HEX]
//   galileo-setup add-key [KEY] [--test]
//   galileo-setup remove-key
//
// Env overrides: GALILEO_HOME, GALILEO_MODEL_URL, GALILEO_MODEL_SHA256,
// GROQ_API_KEY (always wins over the stored key when set).
#include "galileo/app_paths.hpp"
#include "galileo/groq_key.hpp"
#include "galileo/model_manager.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

#if !defined(_WIN32)
#include <termios.h>
#include <unistd.h>
#else
#include <conio.h>
#endif

using namespace galileo;

namespace {

std::string humanSize(uint64_t bytes) {
    const char* units[] = {"B", "KB", "MB", "GB"};
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024 && u < 3) { v /= 1024; u++; }
    char buf[64];
    std::snprintf(buf, sizeof(buf), u ? "%.1f %s" : "%.0f %s", v, units[u]);
    return buf;
}

std::string envOr(const char* name, const std::string& dflt) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : dflt;
}

// discover() must never crash the CLI (std::filesystem can throw on
// exotic paths); on any failure, simply report "nothing found".
std::vector<ModelManager::DiscoveredModel> safeDiscover(ModelManager& mm) {
    try {
        return mm.discover();
    } catch (...) {
        return {};
    }
}

std::string readHiddenLine() {
#if !defined(_WIN32)
    if (isatty(STDIN_FILENO)) {
        termios oldt{};
        tcgetattr(STDIN_FILENO, &oldt);
        termios newt = oldt;
        newt.c_lflag &= ~(unsigned)ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &newt);
        std::string line;
        std::getline(std::cin, line);
        tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
        std::printf("\n");
        return line;
    }
    std::string line;
    std::getline(std::cin, line);
    return line;
#else
    std::string line;
    for (;;) {
        int c = _getch();
        if (c == '\r' || c == '\n') break;
        if (c == 8) { if (!line.empty()) line.pop_back(); continue; }
        if (c >= 32 && c < 127) line.push_back((char)c);
    }
    std::printf("\n");
    return line;
#endif
}

int cmdStatus() {
    ModelManager mm(app_paths::modelsDir());
    GroqKeyStore store(app_paths::groqKeyPath());
    bool modelOk = mm.isInstalled();
    bool modelVerified = modelOk && mm.isVerified(ModelManager::defaultSha256());
    auto key = resolveGroqApiKey(store);
    const char* envKey = std::getenv("GROQ_API_KEY");
    bool envSet = envKey && *envKey;

    std::printf("GalileoX1 setup status\n");
    std::printf("  home directory : %s\n", app_paths::galileoHome().string().c_str());
    std::printf("  %-18s %s\n", "Speech model:",
                modelOk ? (modelVerified ? "installed (checksum OK)"
                                         : "installed (custom download)")
                        : "missing");
    // If the standard location is empty, the model may already exist
    // elsewhere on this PC (HF cache, Downloads, GALILEO_MODEL_PATH...).
    std::optional<ModelManager::DiscoveredModel> local;
    if (!modelOk) {
        for (auto& d : safeDiscover(mm))
            if (!d.standardLocation) { local = d; break; }
    }
    std::printf("  %-18s %s\n", "",
                (modelOk ? ("  " + mm.modelPath().string() + " (" +
                            humanSize(mm.installedSize()) + ")")
                         : local ? ("  found on this PC: " + local->path.string() +
                                    " (" + local->source + ", " +
                                    humanSize(local->sizeBytes) + ")")
                                 : std::string("  ->  galileo-setup download-model"))
                    .c_str());
    if (!modelOk && local)
        std::printf("  %-18s %s\n", "",
                    "  ->  galileo-setup download-model (copies the local file)");
    if (key) {
        std::printf("  %-18s %s\n", "Groq API key:",
                    GroqKeyStore::mask(*key).c_str());
        std::printf("  %-18s   source: %s\n", "",
                    (envSet ? std::string("environment variable GROQ_API_KEY")
                            : ("stored in " + store.filePath().string()))
                        .c_str());
    } else {
        std::printf("  %-18s missing\n", "Groq API key:");
        std::printf("  %-18s   ->  galileo-setup add-key\n", "");
    }
    bool ready = modelOk && key.has_value();
    std::printf("\n%s\n", ready ? "Ready: model + key present."
                                : "Not ready yet — run the -> steps above, then `status` again.");
    return ready ? 0 : 1;
}

int cmdDownloadModel(const std::vector<std::string>& args) {
    ModelManager::DownloadOptions opts;
    opts.force = false;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--force") opts.force = true;
        else if (args[i] == "--url" && i + 1 < args.size()) opts.url = args[++i];
        else if (args[i] == "--sha256" && i + 1 < args.size()) opts.sha256Hex = args[++i];
        else {
            std::fprintf(stderr, "unknown argument: %s\n", args[i].c_str());
            return 2;
        }
    }
    if (opts.url.empty()) opts.url = envOr("GALILEO_MODEL_URL", "");
    if (opts.sha256Hex.empty()) opts.sha256Hex = envOr("GALILEO_MODEL_SHA256", "");

    ModelManager mm(app_paths::modelsDir());
    // Already on this PC? Copy + verify the local file instead of
    // downloading hundreds of MB again.
    bool usingLocal = false;
    if (opts.url.empty() && !opts.force && !mm.isInstalled()) {
        for (auto& d : safeDiscover(mm)) {
            if (d.standardLocation) continue;
            opts.url = "file://" + d.path.string();
            if (d.path.filename().string() == ModelManager::defaultFileName() &&
                opts.sha256Hex.empty())
                opts.sha256Hex = ModelManager::defaultSha256();
            usingLocal = true;
            std::printf("Found the speech model already on this PC (%s):\n  %s\n",
                        d.source.c_str(), d.path.string().c_str());
            break;
        }
    }
    std::printf(usingLocal ? "Installing Cohere Transcribe 2 Nano (INT8 ONNX) from this PC…\n"
                           : "Downloading Cohere Transcribe 2 Nano (INT8 ONNX)…\n");
    std::printf("  from : %s\n", opts.url.empty() ? ModelManager::defaultUrl().c_str()
                                                  : opts.url.c_str());
    std::printf("  to   : %s\n", mm.modelPath().string().c_str());

    int lastPct = -1;
    auto progress = [&](double frac, uint64_t done, uint64_t total) {
        int pct = frac >= 0 ? (int)(frac * 100) : -1;
        if (pct == lastPct) return;
        lastPct = pct;
        if (pct >= 0) {
            std::printf("\r  downloading… %3d%% (%s / %s)   ", pct,
                        humanSize(done).c_str(),
                        total ? humanSize(total).c_str() : "?");
        } else {
            std::printf("\r  downloading… %s          ", humanSize(done).c_str());
        }
        std::fflush(stdout);
    };

    auto res = mm.download(opts, progress);
    std::printf("\r                                                              \r");
    if (!res.ok) {
        std::fprintf(stderr, "\nDownload failed: %s\n", res.error.c_str());
        return 1;
    }
    if (res.alreadyInstalled) {
        std::printf("Already installed: %s (%s)%s\n", res.path.c_str(),
                    humanSize(res.bytes).c_str(),
                    res.verified ? " — checksum OK" : "");
        std::printf("Use --force to download again.\n");
        return 0;
    }
    std::printf("Installed: %s (%s)%s\n", res.path.c_str(),
                humanSize(res.bytes).c_str(),
                res.verified ? " — checksum verified" : " — no checksum supplied (unverified!)");
    std::printf("Next: galileo-setup add-key\n");
    return 0;
}

int cmdAddKey(const std::vector<std::string>& args) {
    bool doTest = false;
    std::string key;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "--test") doTest = true;
        else if (args[i] == "--no-test") doTest = false;
        else if (key.empty() && args[i].rfind("--", 0) != 0) key = args[i];
        else {
            std::fprintf(stderr, "unknown argument: %s\n", args[i].c_str());
            return 2;
        }
    }
    if (key.empty()) {
        std::printf("Get a free key at https://console.groq.com/keys\n");
        std::printf("Paste your Groq API key (input hidden): ");
        std::fflush(stdout);
        key = readHiddenLine();
    }
    std::string why;
    if (!GroqKeyStore::formatValid(key, why)) {
        std::fprintf(stderr, "That doesn't look like a Groq key: %s\n", why.c_str());
        return 2;
    }
    GroqKeyStore store(app_paths::groqKeyPath());
    std::string error;
    if (!store.save(key, error)) {
        std::fprintf(stderr, "Could not save key: %s\n", error.c_str());
        return 1;
    }
    std::printf("Saved key %s to %s\n", GroqKeyStore::mask(key).c_str(),
                store.filePath().string().c_str());
    std::printf("(owner-only file; override anytime with the GROQ_API_KEY env var)\n");
    if (doTest) {
        auto v = validateGroqKey(key);
        if (v.tested) {
            std::printf("Live check: %s\n", v.message.c_str());
            if (!v.accepted) return 3;
        } else {
            std::printf("Live check skipped: %s\n", v.message.c_str());
        }
    } else {
        std::printf("Tip: re-run with --test to verify it live: galileo-setup add-key --test\n");
    }
    return 0;
}

int cmdRemoveKey() {
    GroqKeyStore store(app_paths::groqKeyPath());
    if (!store.exists()) {
        std::printf("No stored key at %s (nothing removed).\n",
                    store.filePath().string().c_str());
        return 0;
    }
    if (store.remove()) {
        std::printf("Removed stored Groq key.\n");
        return 0;
    }
    std::fprintf(stderr, "Could not remove %s\n", store.filePath().string().c_str());
    return 1;
}

void usage() {
    std::printf(
        "GalileoX1 setup\n\n"
        "  galileo-setup status                        model + key checklist\n"
        "  galileo-setup download-model [--force]      download Cohere Transcribe 2 Nano\n"
        "      [--url URL] [--sha256 HEX]              (checksum-verified, resumable)\n"
        "  galileo-setup add-key [KEY] [--test]        save your Groq API key\n"
        "  galileo-setup remove-key                    delete the stored key\n\n"
        "Env: GALILEO_HOME, GALILEO_MODEL_URL, GALILEO_MODEL_SHA256, GROQ_API_KEY\n");
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args(argv + 1, argv + argc);
    if (args.empty() || args[0] == "status") return cmdStatus();
    if (args[0] == "download-model")
        return cmdDownloadModel(std::vector<std::string>(args.begin() + 1, args.end()));
    if (args[0] == "add-key")
        return cmdAddKey(std::vector<std::string>(args.begin() + 1, args.end()));
    if (args[0] == "remove-key") return cmdRemoveKey();
    if (args[0] == "--help" || args[0] == "-h" || args[0] == "help") {
        usage();
        return 0;
    }
    std::fprintf(stderr, "unknown command: %s\n\n", args[0].c_str());
    usage();
    return 2;
}
