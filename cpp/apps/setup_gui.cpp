// GalileoX1 Setup — user-facing 3-step wizard (Windows GUI).
//
//   Step 1  Speech model: auto-detects a copy already on this PC
//           (install folder, Hugging Face cache, Downloads,
//           GALILEO_MODEL_PATH) and offers "Use found model";
//           otherwise downloads the pinned INT8 ONNX model with a
//           progress bar and SHA-256 verification.
//   Step 2  Groq API key: paste, live-test against Groq, save
//           owner-only. No terminal, no commands.
//   Step 3  Ready: plain-language summary + optional demo launch.
//
// Win32 + the galileo library only. Downloads/checksums/key tests run
// on worker threads and post progress back to the window, so the UI
// never freezes. The console `galileo-setup` remains for power users.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>

#include "galileo/app_paths.hpp"
#include "galileo/groq_key.hpp"
#include "galileo/model_manager.hpp"
#include "galileo/brain.hpp"
#include "galileo/memory_os.hpp"
#include "galileo/orchestrator.hpp"
#include "galileo/sha256.hpp"
#include "galileo/types.hpp"

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#ifdef _MSC_VER
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")
#endif

using namespace galileo;
namespace fs = std::filesystem;

namespace {

constexpr wchar_t kClassName[] = L"GalileoX1SetupWizard";
constexpr UINT WM_DL_PROGRESS = WM_APP + 1;
constexpr UINT WM_DL_DONE = WM_APP + 2;
constexpr UINT WM_KEY_DONE = WM_APP + 3;
constexpr UINT WM_DETECT_DONE = WM_APP + 4;
constexpr UINT WM_DEMO_DONE = WM_APP + 5;

enum Page { PAGE_MODEL = 0, PAGE_KEY = 1, PAGE_DONE = 2, PAGE_DEMO = 3 };

enum CtlId {
    IDC_TITLE = 100,
    IDC_STEP,
    IDC_MODEL_STATUS,
    IDC_MODEL_PATH,
    IDC_BTN_PRIMARY,
    IDC_BTN_CHOOSE,
    IDC_MODEL_NOTE,
    IDC_PROGRESS,
    IDC_KEY_EXPLAIN,
    IDC_BTN_GETKEY,
    IDC_KEY_EXISTING,
    IDC_KEY_LABEL,
    IDC_KEY_EDIT,
    IDC_BTN_TESTKEY,
    IDC_KEY_STATUS,
    IDC_SUMMARY,
    IDC_BTN_DEMO,
    IDC_BTN_BACK,
    IDC_BTN_NEXT,
    IDC_DEMO_OUTPUT,
};

struct App {
    HWND hwnd = nullptr;
    HWND title = nullptr, step = nullptr;
    HWND modelStatus = nullptr, modelPath = nullptr, btnPrimary = nullptr,
        btnChoose = nullptr, modelNote = nullptr, progress = nullptr;
    HWND keyExplain = nullptr, btnGetKey = nullptr, keyExisting = nullptr,
        keyLabel = nullptr, keyEdit = nullptr, btnTestKey = nullptr,
        keyStatus = nullptr;
    HWND summary = nullptr, btnDemo = nullptr, backBtn = nullptr,
        nextBtn = nullptr;
    HWND demoOutput = nullptr;
    bool demoBusy = false;
    HFONT fontBody = nullptr, fontTitle = nullptr, fontSmall = nullptr;
    HBRUSH whiteBrush = nullptr;
    Page page = PAGE_MODEL;
    bool detectBusy = true;
    bool modelBusy = false;
    bool keyBusy = false;
    bool modelReady = false;
    bool modelVerified = false;
    bool hasLocalCandidate = false;
    bool localCandidateVerified = false;
    fs::path localCandidate;
    std::string localCandidateSource;
    std::string modelPathStr;
    ModelManager* mm = nullptr;    // static storage in wWinMain
    GroqKeyStore* store = nullptr; // static storage in wWinMain
};
App g;

void setText(HWND h, const std::wstring& t) {
    if (h) ::SetWindowTextW(h, t.c_str());
}

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                                  nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                  nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n,
                          nullptr, nullptr);
    return s;
}

std::wstring humanSize(uint64_t bytes) {
    const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB"};
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024 && u < 3) { v /= 1024; ++u; }
    wchar_t buf[64];
    if (u == 0)
        std::swprintf(buf, L"%llu B", (unsigned long long)bytes);
    else
        std::swprintf(buf, L"%.1f %s", v, units[u]);
    return buf;
}

std::wstring getText(HWND h) {
    wchar_t buf[4096];
    int n = ::GetWindowTextW(h, buf, 4096);
    return std::wstring(buf, (size_t)(n > 0 ? n : 0));
}

// Best-effort diagnostics: append stage markers to
// %TEMP%\GalileoX1-setup.log so a failed launch is debuggable from
// the user's report alone. Never throws, never blocks.
void logLine(const char* stage) {
    try {
        wchar_t tmp[MAX_PATH];
        DWORD n = ::GetTempPathW(MAX_PATH, tmp);
        if (n == 0 || n >= MAX_PATH) return;
        fs::path pth = fs::path(tmp) / L"GalileoX1-setup.log";
        FILE* f = ::_wfopen(pth.c_str(), L"a");
        if (!f) return;
        ::fprintf(f, "[galileo-setup] %s\n", stage);
        ::fclose(f);
    } catch (...) {
    }
}

// ---------------- worker threads ----------------

struct DlProgress {
    double frac;
    uint64_t done, total;
};
struct DlResult {
    bool ok = false, already = false, verified = false;
    uint64_t bytes = 0;
    std::string path, error;
};
struct DlCtx {
    HWND hwnd;
    ModelManager* mm;
    ModelManager::DownloadOptions opts;
};
DWORD WINAPI dlThread(LPVOID p) {
    DlCtx* ctx = (DlCtx*)p;
    HWND hwnd = ctx->hwnd;
    ModelManager* mm = ctx->mm;
    ModelManager::DownloadOptions opts = ctx->opts;
    delete ctx;
    DlResult* out = new DlResult();
    try {
        auto prog = [hwnd](double frac, uint64_t done, uint64_t total) {
            DlProgress* d = new DlProgress{frac, done, total};
            ::PostMessageW(hwnd, WM_DL_PROGRESS, 0, (LPARAM)d);
        };
        ModelManager::DownloadResult res = mm->download(opts, prog);
        out->ok = res.ok;
        out->already = res.alreadyInstalled;
        out->verified = res.verified;
        out->bytes = res.bytes;
        out->path = res.path;
        out->error = res.error;
    } catch (const std::exception& e) {
        out->ok = false;
        out->error = std::string("unexpected error: ") + e.what();
    } catch (...) {
        out->ok = false;
        out->error = "unexpected error during download";
    }
    ::PostMessageW(hwnd, WM_DL_DONE, 0, (LPARAM)out);
    return 0;
}

struct DetectResult {
    std::vector<ModelManager::DiscoveredModel> found;
    std::vector<char> verified;
};
struct DetectCtx {
    HWND hwnd;
    ModelManager* mm;
};
DWORD WINAPI detectThread(LPVOID p) {
    DetectCtx* ctx = (DetectCtx*)p;
    HWND hwnd = ctx->hwnd;
    ModelManager* mm = ctx->mm;
    delete ctx;
    DetectResult* r = new DetectResult();
    try {
        r->found = mm->discover();
        const std::string pinned = ModelManager::defaultSha256();
        bool stdChecked = false, localChecked = false;
        for (auto& d : r->found) {
            bool ok = false;
            const bool want = d.standardLocation ? !stdChecked : !localChecked;
            if (want) {
                if (d.standardLocation) stdChecked = true;
                else localChecked = true;
                std::string hex, err;
                ok = sha256FileHex(d.path.string(), hex, err) && hex == pinned;
            }
            r->verified.push_back(ok ? (char)1 : (char)0);
        }
    } catch (...) {
        // Keep whatever was found; the UI labels what it knows.
    }
    ::PostMessageW(hwnd, WM_DETECT_DONE, 0, (LPARAM)r);
    return 0;
}

struct KeyCtx {
    HWND hwnd;
    std::string key;
};
struct KeyResult {
    KeyValidation v;
    std::string key;
};
DWORD WINAPI keyThread(LPVOID p) {
    KeyCtx* ctx = (KeyCtx*)p;
    HWND hwnd = ctx->hwnd;
    std::string key = ctx->key;
    delete ctx;
    KeyResult* r = new KeyResult();
    try {
        r->v = validateGroqKey(key);
    } catch (const std::exception& e) {
        r->v.formatOk = true;
        r->v.message = std::string("unexpected error: ") + e.what();
    } catch (...) {
        r->v.formatOk = true;
        r->v.message = "unexpected error during key check";
    }
    r->key = key;
    ::PostMessageW(hwnd, WM_KEY_DONE, 0, (LPARAM)r);
    return 0;
}


// Built-in demo (same scenarios as apps/demo.cpp, condensed): runs the
// real orchestrator against an in-memory desktop and returns its log.
std::string runEmbeddedDemo() {
    std::string out;
    auto line = [&out](const std::string& s) { out += s; out += "\r\n"; };
    auto makeNode = [](uint32_t id, const char* role, const char* name) {
        UiNode n;
        n.id = id; n.role = role; n.name = name;
        n.x = (int)id * 10; n.y = (int)id * 5; n.w = 80; n.h = 30;
        return n;
    };
    auto makeSnap = [&]() {
        UiSnapshot s;
        s.app = "Demo Browser";
        s.windowTitle = "Example - Sign in";
        s.generation = 7;
        s.nodes = {makeNode(1, "textbox", "Email"),
                   makeNode(2, "textbox", "Password"),
                   makeNode(3, "button", "Submit"),
                   makeNode(5, "button", "Pay now")};
        s.nodes[3].destructive = true;
        return s;
    };
    auto show = [&line](const char* title, const RunReport& r,
                        const MemoryOsAgent& os, int brainCalls) {
        char buf[64];
        line("");
        line(std::string("== ") + title + " ==");
        line("transcript : " + r.transcript);
        line(std::string("completed  : ") + (r.completed ? "yes" : "no") +
             " (planner=" + (r.plannerUsed ? "yes" : "no") +
             ", declined=" + (r.declined ? "yes" : "no") + ")");
        line("brain calls: " + std::to_string(brainCalls) +
             " | steps: " + std::to_string(r.steps));
        std::string calls = "os calls   : ";
        for (auto& c : os.calls()) calls += "[" + c + "] ";
        line(calls);
        std::string stages = "stages     : ";
        for (auto& t : r.timings) {
            std::snprintf(buf, sizeof(buf), "%.3fms ", t.ms);
            stages += t.stage + "=" + buf;
        }
        line(stages);
    };
    line("GalileoX1 built-in demo — runs entirely on this PC.");
    {
        Orchestrator orch;
        MemoryOsAgent os(makeSnap());
        MockBrain brain({});
        auto rep = orch.run("click submit", brain, os);
        show("1. Simple command — local rule, no brain", rep, os,
             brain.callCount());
    }
    {
        Config cfg;
        cfg.useRuleEngine = false;
        Orchestrator orch(cfg);
        MemoryOsAgent os(makeSnap());
        MockBrain brain({Action::click(3),
                         Action::done("Clicked Submit (demo)")});
        auto rep = orch.run("click submit", brain, os);
        show("2. Simple command — brain path (rules off)", rep, os,
             brain.callCount());
    }
    {
        Orchestrator orch;
        MemoryOsAgent os(makeSnap());
        MockBrain brain({Action::click(5), Action::done("paid")});
        auto rep = orch.run("hit the payment button right away", brain, os,
                            [](const Action&) { return false; });
        show("3. Destructive 'Pay now' — confirmation denied, "
             "nothing clicked",
             rep, os, brain.callCount());
    }
    line("");
    line("Rule path = 0 AI calls. That speed is the point of GalileoX1.");
    return out;
}

struct DemoCtx {
    HWND hwnd;
};
DWORD WINAPI demoThread(LPVOID p) {
    DemoCtx* ctx = (DemoCtx*)p;
    HWND hwnd = ctx->hwnd;
    delete ctx;
    std::string* out = new std::string();
    try {
        *out = runEmbeddedDemo();
    } catch (const std::exception& e) {
        *out = std::string("Demo hit an error: ") + e.what();
    } catch (...) {
        *out = "Demo hit an unexpected error.";
    }
    ::PostMessageW(hwnd, WM_DEMO_DONE, 0, (LPARAM)out);
    return 0;
}

bool startThread(LPTHREAD_START_ROUTINE fn, LPVOID param) {
    HANDLE th = ::CreateThread(nullptr, 0, fn, param, 0, nullptr);
    if (!th) return false;
    ::CloseHandle(th);
    return true;
}

// ---------------- UI state ----------------

void refreshButtons() {
    ::EnableWindow(g.btnPrimary, !g.modelBusy && !g.detectBusy);
    ::EnableWindow(g.btnChoose,
                   !g.modelBusy && !g.detectBusy && !g.modelReady);
    ::EnableWindow(g.nextBtn, g.page != PAGE_DEMO && !g.modelBusy);
    ::EnableWindow(g.backBtn, g.page != PAGE_MODEL && !g.modelBusy);
    ::EnableWindow(g.btnTestKey, !g.keyBusy);
}

void refreshModelLabels() {
    if (g.modelBusy) {
        // Status text owned by progress messages while downloading.
    } else if (g.detectBusy) {
        setText(g.modelStatus, L"Looking for the speech model on this PC…");
        setText(g.modelPath, L"");
        setText(g.btnPrimary, L"Please wait…");
    } else if (g.modelReady) {
        setText(g.modelStatus,
                g.modelVerified
                    ? L"✓ Speech model installed and checksum-verified."
                    : L"✓ Speech model installed (custom file — its checksum "
                      L"differs from the pinned download).");
        setText(g.modelPath, widen(g.modelPathStr));
        setText(g.btnPrimary, L"Re-download model");
    } else if (g.hasLocalCandidate) {
        std::wstring s = L"✓ We found the speech model already on this PC";
        if (!g.localCandidateSource.empty())
            s += L" (" + widen(g.localCandidateSource) + L")";
        s += L".";
        s += g.localCandidateVerified
                 ? L"\nIts checksum matches the pinned model."
                 : L"\nUse it now — no download needed.";
        setText(g.modelStatus, s);
        setText(g.modelPath, g.localCandidate.wstring());
        setText(g.btnPrimary, L"Use found model");
    } else {
        setText(g.modelStatus,
                L"No speech model found on this PC yet.\n"
                L"Download it once (a few hundred MB). It then runs "
                L"entirely on your device — your voice never leaves "
                L"the PC for transcription.");
        setText(g.modelPath, L"");
        setText(g.btnPrimary, L"Download model");
    }
    refreshButtons();
}

void refreshKeyExisting() {
    auto key = resolveGroqApiKey(*g.store);
    const char* env = ::getenv("GROQ_API_KEY");
    bool envSet = env && *env;
    if (key) {
        setText(g.keyExisting,
                L"Groq API key: " + widen(GroqKeyStore::mask(*key)) +
                    (envSet ? L"  (from environment variable) ✓"
                            : L"  (saved on this PC) ✓"));
    } else {
        setText(g.keyExisting,
                L"No Groq API key yet — paste a free one below.");
    }
}

void refreshSummary() {
    std::wstring t;
    if (g.modelReady) {
        t += L"✓ Speech model — installed\r\n   " + widen(g.modelPathStr) +
             L"\r\n";
        t += g.modelVerified ? L"   Checksum verified.\r\n"
                             : L"   Custom file (not the pinned download).\r\n";
    } else {
        t += L"✗ Speech model — not installed yet\r\n"
             L"   Go back to Step 1 to download it, or use a copy "
             L"already on this PC.\r\n";
    }
    auto key = resolveGroqApiKey(*g.store);
    const char* env = ::getenv("GROQ_API_KEY");
    bool envSet = env && *env;
    if (key) {
        t += L"✓ Groq API key — " + widen(GroqKeyStore::mask(*key)) +
             (envSet ? L"  (environment variable)\r\n"
                     : L"  (saved on this PC)\r\n");
    } else {
        t += L"✗ Groq API key — missing\r\n"
             L"   Add a free key in Step 2 (console.groq.com/keys).\r\n";
    }
    t += L"\r\n";
    t += (g.modelReady && key)
             ? L"Everything is ready — GalileoX1 can hear you and plan tasks."
             : L"You can finish now; run GalileoX1-Setup again anytime "
               L"to complete the missing step.";
    setText(g.summary, t);
}

void showPage(Page page) {
    g.page = page;
    auto show = [](HWND h, bool on) {
        if (h) ::ShowWindow(h, on ? SW_SHOW : SW_HIDE);
    };
    const bool p1 = page == PAGE_MODEL;
    const bool p2 = page == PAGE_KEY;
    const bool p3 = page == PAGE_DONE;
    const bool pd = page == PAGE_DEMO;
    show(g.modelStatus, p1); show(g.modelPath, p1);
    show(g.btnPrimary, p1);  show(g.btnChoose, p1);
    show(g.modelNote, p1);   show(g.progress, p1 && g.modelBusy);
    show(g.keyExplain, p2);  show(g.btnGetKey, p2);
    show(g.keyExisting, p2); show(g.keyLabel, p2);
    show(g.keyEdit, p2);     show(g.btnTestKey, p2);
    show(g.keyStatus, p2);
    show(g.summary, p3);     show(g.btnDemo, p3);
    show(g.demoOutput, pd);

    if (p1) {
        setText(g.title, L"Speech model");
        setText(g.step, L"Step 1 of 3 · Runs entirely on your PC");
    } else if (p2) {
        setText(g.title, L"Groq API key");
        setText(g.step, L"Step 2 of 3 · Free key powers the AI brain");
    } else if (p3) {
        setText(g.title, L"You're all set");
        setText(g.step, L"Step 3 of 3 · Summary");
    } else {
        setText(g.title, L"Built-in demo");
        setText(g.step, L"Step 3 of 3 · Runs entirely on this PC");
    }
    setText(g.nextBtn, (p3 || pd) ? L"Finish" : L"Next ›");
    refreshButtons();
    if (p1) refreshModelLabels();
    if (p2) refreshKeyExisting();
    if (p3) refreshSummary();
}

void startDetect() {
    g.detectBusy = true;
    DetectCtx* ctx = new DetectCtx();
    ctx->hwnd = g.hwnd;
    ctx->mm = g.mm;
    if (!startThread(detectThread, ctx)) {
        delete ctx;
        g.detectBusy = false;
    }
    refreshModelLabels();
}

void startDownload(const ModelManager::DownloadOptions& opts) {
    g.modelBusy = true;
    ::ShowWindow(g.progress, SW_SHOW);
    ::SendMessageW(g.progress, PBM_SETPOS, 0, 0);
    setText(g.modelStatus, L"Working…");
    refreshButtons();
    DlCtx* ctx = new DlCtx();
    ctx->hwnd = g.hwnd;
    ctx->mm = g.mm;
    ctx->opts = opts;
    if (!startThread(dlThread, ctx)) {
        delete ctx;
        g.modelBusy = false;
        ::ShowWindow(g.progress, SW_HIDE);
        setText(g.modelStatus, L"✗ Could not start the download. Please retry.");
        refreshButtons();
    }
}

void onPrimaryClicked() {
    if (g.modelBusy || g.detectBusy) return;
    ModelManager::DownloadOptions opts;
    if (!g.modelReady && g.hasLocalCandidate) {
        opts.url = "file://" + g.localCandidate.string();
        if (g.localCandidate.filename().string() ==
                ModelManager::defaultFileName())
            opts.sha256Hex = ModelManager::defaultSha256();
    } else if (g.modelReady) {
        opts.force = true;  // deliberate re-download of the pinned model
    }
    startDownload(opts);
}

void onChooseFile() {
    if (g.modelBusy || g.detectBusy) return;
    wchar_t pathBuf[4096] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g.hwnd;
    ofn.lpstrFile = pathBuf;
    ofn.nMaxFile = 4096;
    ofn.lpstrFilter =
        L"ONNX model (*.onnx)\0*.onnx\0All files (*.*)\0*.*\0";
    ofn.lpstrTitle = L"Choose the Cohere Transcribe 2 Nano model file";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    if (::GetOpenFileNameW(&ofn)) {
        fs::path chosen = fs::path(pathBuf);
        if (chosen == g.mm->modelPath()) {
            startDetect();  // re-evaluate (now installed)
            return;
        }
        g.modelReady = false;
        g.hasLocalCandidate = true;
        g.localCandidate = chosen;
        g.localCandidateSource = "chosen file";
        g.localCandidateVerified = false;
        refreshModelLabels();
    }
}

void onTestKeyClicked() {
    if (g.keyBusy) return;
    std::string key = narrow(getText(g.keyEdit));
    KeyCtx* ctx = new KeyCtx();
    ctx->hwnd = g.hwnd;
    ctx->key = key;
    g.keyBusy = true;
    ::EnableWindow(g.btnTestKey, FALSE);
    setText(g.keyStatus, L"Testing with Groq…");
    if (!startThread(keyThread, ctx)) {
        delete ctx;
        g.keyBusy = false;
        ::EnableWindow(g.btnTestKey, TRUE);
        setText(g.keyStatus, L"✗ Could not start the key check. Please retry.");
    }
}

void onDemoClicked() {
    if (g.demoBusy) return;
    showPage(PAGE_DEMO);
    setText(g.demoOutput, L"Running the built-in demo…");
    DemoCtx* ctx = new DemoCtx();
    ctx->hwnd = g.hwnd;
    g.demoBusy = true;
    if (!startThread(demoThread, ctx)) {
        delete ctx;
        g.demoBusy = false;
        setText(g.demoOutput, L"✗ Could not start the demo. Please retry.");
    }
}

// ---------------- window ----------------

HWND addCtl(const wchar_t* cls, const wchar_t* text, DWORD style, int x,
            int y, int w, int h, int id, HFONT font) {
    HWND ctl = ::CreateWindowExW(0, cls, text, style, x, y, w, h, g.hwnd,
                                (HMENU)(INT_PTR)id,
                                ::GetModuleHandleW(nullptr), nullptr);
    if (ctl && font) ::SendMessageW(ctl, WM_SETFONT, (WPARAM)font, TRUE);
    return ctl;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            // CRITICAL: g.hwnd must be set here — CreateWindowExW sends
            // WM_CREATE before returning, so wWinMain's assignment after
            // creation is too late for child controls (they were being
            // parented to nullptr and never appeared: blank window).
            g.hwnd = hwnd;
            g.fontTitle = ::CreateFontW(-19, 0, 0, 0, FW_BOLD, FALSE, FALSE,
                                        FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                        DEFAULT_PITCH, L"Segoe UI");
            g.fontBody = ::CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE,
                                       FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                       DEFAULT_PITCH, L"Segoe UI");
            g.fontSmall = ::CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE,
                                        FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                        DEFAULT_PITCH, L"Segoe UI");
            g.whiteBrush = ::CreateSolidBrush(RGB(255, 255, 255));

            const DWORD stat = WS_CHILD | WS_VISIBLE | SS_LEFT;
            g.title = addCtl(L"STATIC", L"Speech model",
                             WS_CHILD | WS_VISIBLE | SS_LEFT, 24, 14, 496, 28,
                             IDC_TITLE, g.fontTitle);
            g.step = addCtl(L"STATIC", L"Step 1 of 3", stat, 24, 44, 496, 18,
                            IDC_STEP, g.fontSmall);
            addCtl(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_ETCHEDHORZ, 24,
                   66, 496, 4, IDC_STEP + 100, g.fontSmall);

            // Page 1 — model
            g.modelStatus = addCtl(
                L"EDIT", L"",
                WS_CHILD | WS_VISIBLE | ES_READONLY | ES_MULTILINE |
                    ES_AUTOVSCROLL | WS_VSCROLL,
                24, 84, 496, 62, IDC_MODEL_STATUS, g.fontBody);
            g.modelPath = addCtl(L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | ES_READONLY |
                                     ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL,
                                 24, 150, 496, 38, IDC_MODEL_PATH, g.fontSmall);
            g.btnPrimary = addCtl(
                L"BUTTON", L"Download model",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP, 24, 196, 190, 36,
                IDC_BTN_PRIMARY, g.fontBody);
            g.btnChoose = addCtl(L"BUTTON", L"Choose file…",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP, 226, 196,
                                 170, 36, IDC_BTN_CHOOSE, g.fontBody);
            g.modelNote = addCtl(
                L"STATIC",
                L"Already downloaded this model elsewhere? “Choose file…” "
                L"lets GalileoX1 verify its checksum and install it "
                L"locally — no need to move files by hand.",
                stat, 24, 244, 496, 60, IDC_MODEL_NOTE, g.fontSmall);
            g.progress = addCtl(L"msctls_progress_class", L"",
                                WS_CHILD | PBS_SMOOTH, 24, 310, 496, 18,
                                IDC_PROGRESS, g.fontBody);
            ::SendMessageW(g.progress, PBM_SETRANGE32, 0, 1000);
            ::ShowWindow(g.progress, SW_HIDE);

            // Page 2 — key
            g.keyExplain = addCtl(
                L"STATIC",
                L"GalileoX1 understands your words on this PC, then asks "
                L"Groq's AI to plan each task. Paste a free API key — "
                L"we test it live and store it only here.",
                stat, 24, 84, 496, 66, IDC_KEY_EXPLAIN, g.fontBody);
            g.btnGetKey = addCtl(
                L"BUTTON", L"Get a free key (opens browser)",
                WS_CHILD | WS_VISIBLE | WS_TABSTOP, 24, 158, 250, 32,
                IDC_BTN_GETKEY, g.fontBody);
            g.keyExisting = addCtl(L"STATIC", L"", stat, 24, 200, 496, 20,
                                   IDC_KEY_EXISTING, g.fontBody);
            g.keyLabel = addCtl(L"STATIC", L"Paste your Groq API key:", stat,
                                24, 228, 300, 18, IDC_KEY_LABEL, g.fontBody);
            g.keyEdit = addCtl(L"EDIT", L"",
                               WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP |
                                   ES_PASSWORD | ES_AUTOHSCROLL,
                               24, 250, 496, 30, IDC_KEY_EDIT, g.fontBody);
            g.btnTestKey = addCtl(L"BUTTON", L"Test && save key",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                  24, 290, 190, 36, IDC_BTN_TESTKEY, g.fontBody);
            g.keyStatus = addCtl(L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | ES_READONLY |
                                     ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL,
                                 24, 334, 496, 34, IDC_KEY_STATUS, g.fontSmall);

            // Page 3 — summary + demo output
            g.summary = addCtl(L"STATIC", L"", stat, 24, 84, 496, 236,
                               IDC_SUMMARY, g.fontBody);
            g.btnDemo = addCtl(L"BUTTON", L"Run built-in demo",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP, 24, 330,
                               190, 36, IDC_BTN_DEMO, g.fontBody);
            g.demoOutput = addCtl(L"EDIT", L"",
                                  WS_CHILD | WS_VISIBLE | WS_BORDER |
                                      ES_READONLY | ES_MULTILINE |
                                      ES_AUTOVSCROLL | WS_VSCROLL,
                                  24, 84, 496, 288, IDC_DEMO_OUTPUT,
                                  g.fontSmall);

            // Footer
            g.backBtn = addCtl(L"BUTTON", L"‹ Back",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP, 290, 382,
                               104, 36, IDC_BTN_BACK, g.fontBody);
            g.nextBtn = addCtl(L"BUTTON", L"Next ›",
                               WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                   BS_DEFPUSHBUTTON,
                               406, 382, 104, 36, IDC_BTN_NEXT, g.fontBody);

            showPage(PAGE_MODEL);
            startDetect();
            return 0;
        }
        case WM_ERASEBKGND: {
            RECT rc;
            ::GetClientRect(hwnd, &rc);
            ::FillRect((HDC)wp, &rc,
                       g.whiteBrush ? g.whiteBrush
                                    : (HBRUSH)(COLOR_WINDOW + 1));
            return 1;
        }
        case WM_CTLCOLORSTATIC: {
            HDC hdc = (HDC)lp;
            ::SetBkColor(hdc, RGB(255, 255, 255));
            const int id = ::GetDlgCtrlID((HWND)wp);  // control HWND is in wParam
            ::SetTextColor(hdc, (id == IDC_STEP || id == IDC_MODEL_NOTE ||
                                 id == IDC_KEY_EXPLAIN)
                                    ? RGB(0x59, 0x59, 0x59)
                                    : RGB(0x1A, 0x1A, 0x1A));
            return (LRESULT)(g.whiteBrush ? g.whiteBrush
                                          : (HBRUSH)(COLOR_WINDOW + 1));
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (HIWORD(wp) != BN_CLICKED) break;
            switch (id) {
                case IDC_BTN_PRIMARY: onPrimaryClicked(); break;
                case IDC_BTN_CHOOSE: onChooseFile(); break;
                case IDC_BTN_GETKEY:
                    ::ShellExecuteW(
                        hwnd, L"open",
                        L"https://console.groq.com/keys", nullptr, nullptr,
                        SW_SHOWNORMAL);
                    break;
                case IDC_BTN_TESTKEY: onTestKeyClicked(); break;
                case IDC_BTN_DEMO: onDemoClicked(); break;
                case IDC_BTN_BACK:
                    if (g.page == PAGE_KEY) showPage(PAGE_MODEL);
                    else if (g.page == PAGE_DONE) showPage(PAGE_KEY);
                    else if (g.page == PAGE_DEMO) showPage(PAGE_DONE);
                    break;
                case IDC_BTN_NEXT:
                    if (!g.modelBusy) {
                        if (g.page == PAGE_MODEL) {
                            showPage(PAGE_KEY);
                            ::SetFocus(g.keyEdit);
                        } else if (g.page == PAGE_KEY) {
                            showPage(PAGE_DONE);
                        } else if (g.page == PAGE_DONE) {
                            ::DestroyWindow(hwnd);
                        }
                        // PAGE_DEMO: Next is disabled; ignore defensively.
                    }
                    break;
            }
            return 0;
        }
        case WM_DL_PROGRESS: {
            DlProgress* d = (DlProgress*)lp;
            if (d) {
                if (d->frac >= 0) {
                    int pct = (int)(d->frac * 100);
                    ::SendMessageW(g.progress, PBM_SETPOS, pct * 10, 0);
                    setText(g.modelStatus,
                            L"Downloading… " + std::to_wstring(pct) +
                                L"%  (" + humanSize(d->done) + L" / " +
                                humanSize(d->total) + L")");
                } else {
                    setText(g.modelStatus,
                            L"Downloading… " + humanSize(d->done));
                }
                delete d;
            }
            return 0;
        }
        case WM_DL_DONE: {
            DlResult* r = (DlResult*)lp;
            g.modelBusy = false;
            ::ShowWindow(g.progress, SW_HIDE);
            if (r) {
                if (r->ok) {
                    g.modelReady = true;
                    g.modelVerified = r->verified;
                    g.modelPathStr = r->path;
                    g.hasLocalCandidate = false;
                } else {
                    setText(g.modelStatus, L"✗ " + widen(r->error));
                }
                delete r;
            }
            if (g.modelReady) refreshModelLabels();
            else refreshButtons();
            return 0;
        }
        case WM_DETECT_DONE: {
            DetectResult* r = (DetectResult*)lp;
            logLine("detect done");
            g.detectBusy = false;
            if (r) {
                for (size_t i = 0; i < r->found.size(); ++i) {
                    const auto& d = r->found[i];
                    const bool ver = i < r->verified.size() && r->verified[i];
                    if (d.standardLocation) {
                        g.modelReady = true;
                        g.modelVerified = ver;
                        g.modelPathStr = d.path.string();
                    } else if (!g.hasLocalCandidate) {
                        g.hasLocalCandidate = true;
                        g.localCandidate = d.path;
                        g.localCandidateSource = d.source;
                        g.localCandidateVerified = ver;
                    }
                }
                delete r;
            }
            refreshModelLabels();
            return 0;
        }
        case WM_KEY_DONE: {
            KeyResult* r = (KeyResult*)lp;
            g.keyBusy = false;
            ::EnableWindow(g.btnTestKey, TRUE);
            if (r) {
                const KeyValidation& v = r->v;
                if (v.accepted) {
                    std::string err;
                    if (g.store->save(r->key, err)) {
                        setText(g.keyStatus,
                                L"✓ Groq accepted this key — saved on "
                                L"this PC.");
                    } else {
                        setText(g.keyStatus,
                                L"Key works, but saving failed: " +
                                    widen(err));
                    }
                } else if (v.tested && v.httpCode >= 400) {
                    setText(g.keyStatus,
                            L"✗ Groq rejected this key (HTTP " +
                                std::to_wstring(v.httpCode) +
                                L"). Copy the complete key and try again.");
                } else if (v.tested) {
                    // Couldn't reach Groq (offline?) — format was fine,
                    // so save and say so honestly.
                    std::string err;
                    if (g.store->save(r->key, err)) {
                        setText(g.keyStatus,
                                L"Saved on this PC. (Couldn't reach Groq "
                                L"to verify just now — check your "
                                L"connection later.)");
                    } else {
                        setText(g.keyStatus, L"✗ " + widen(err));
                    }
                } else {
                    setText(g.keyStatus, widen(v.message));
                }
                delete r;
            }
            refreshKeyExisting();
            return 0;
        }
        case WM_DEMO_DONE: {
            std::string* out = (std::string*)lp;
            g.demoBusy = false;
            logLine("demo done");
            if (out) {
                setText(g.demoOutput, widen(*out));
                delete out;
            }
            return 0;
        }
        case WM_CLOSE: {
            if (g.modelBusy || g.keyBusy || g.detectBusy) {
                int ans = ::MessageBoxW(
                    hwnd,
                    L"A download or check is still running.\nClose setup "
                    L"anyway?",
                    L"GalileoX1 Setup", MB_YESNO | MB_ICONQUESTION);
                if (ans != IDYES) return 0;
            }
            ::DestroyWindow(hwnd);
            return 0;
        }
        case WM_DESTROY: {
            if (g.fontTitle) ::DeleteObject(g.fontTitle);
            if (g.fontBody) ::DeleteObject(g.fontBody);
            if (g.fontSmall) ::DeleteObject(g.fontSmall);
            if (g.whiteBrush) ::DeleteObject(g.whiteBrush);
            ::PostQuitMessage(0);
            return 0;
        }
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int runSetupInner(HINSTANCE hInst, int nShow) {
    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_PROGRESS_CLASS;
    ::InitCommonControlsEx(&icc);

    // Static storage: worker threads may briefly outlive the window.
    static ModelManager mm(app_paths::modelsDir());
    static GroqKeyStore store(app_paths::groqKeyPath());
    g.mm = &mm;
    g.store = &store;

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = kClassName;
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hIcon = ::LoadIconW(nullptr, MAKEINTRESOURCEW(32512));
    ::RegisterClassW(&wc);

    g.hwnd = ::CreateWindowExW(0, kClassName, L"GalileoX1 Setup",
                               WS_OVERLAPPED | WS_SYSMENU | WS_MINIMIZEBOX |
                                   WS_CLIPCHILDREN,
                               CW_USEDEFAULT, CW_USEDEFAULT, 544, 468,
                               nullptr, nullptr, hInst, nullptr);
    if (!g.hwnd) return 1;
    logLine("window created");
    ::ShowWindow(g.hwnd, nShow);
    ::UpdateWindow(g.hwnd);

    MSG msg;
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!::IsDialogMessageW(g.hwnd, &msg)) {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        }
    }
    return (int)msg.wParam;
}

int runSetup(HINSTANCE hInst, int nShow) {
    logLine("start");
    try {
        return runSetupInner(hInst, nShow);
    } catch (const std::exception& e) {
        logLine("fatal error");
        std::string m =
            std::string("GalileoX1 hit an error:\n\n") + e.what() +
            "\n\nDetails: %TEMP%\\GalileoX1-setup.log\n"
            "Please send that file if you report this.";
        ::MessageBoxA(nullptr, m.c_str(), "GalileoX1", MB_OK | MB_ICONERROR);
        return 1;
    } catch (...) {
        logLine("fatal unknown error");
        ::MessageBoxA(nullptr,
                      "GalileoX1 hit an unexpected error.\n\n"
                      "Details: %TEMP%\\GalileoX1-setup.log",
                      "GalileoX1", MB_OK | MB_ICONERROR);
        return 1;
    }
}

#ifndef UNICODE
int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nShow) {
    return runSetup(hInst, nShow);
}
#else
int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, LPWSTR, int nShow) {
    return runSetup(hInst, nShow);
}
#endif
