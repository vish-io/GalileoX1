// CohereNanoTranscriber implementation.
//
// Two ONNX Runtime linkage modes, one shared C-API implementation:
//   - GALILEO_HAVE_ONNX (link-time): OrtGetApiBase resolved from
//     -lonnxruntime (dev builds via ORT_DIR).
//   - GALILEO_HAVE_ONNX_DYNAMIC (runtime-loaded): the library is found
//     at first use — GALILEO_ORT_DLL/GALILEO_ORT_LIB env, beside the
//     executable, in the GalileoX1 home dir, extracted from an
//     embedded overlay appended to the executable itself (single-file
//     Windows exe: tools/embed_ort.py), or via the system loader path.
//     The shipped GalileoX1.exe is built this way: one file, no DLL
//     to install, runtime extracted on first transcription.
// The graph is introspected at runtime (input/output names, types,
// shapes): the first float input receives the raw 16 kHz waveform
// (fixed dims honored by pad/truncate); rank-3 inputs (precomputed
// mel features) fail loudly rather than guessing a front-end.
// Outputs decode as: text strings directly, token-id tensors via a
// `<model>.vocab.txt` sidecar (or sibling `vocab.txt`), float logits
// via argmax. Without either mode: missing model points at setup;
// present model explains the build lacks ONNX Runtime.
#include "galileo/transcriber.hpp"
#include "galileo/app_paths.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#if defined(GALILEO_HAVE_ONNX) || defined(GALILEO_HAVE_ONNX_DYNAMIC)
#define GALILEO_ORT_IMPL 1
#include <onnxruntime/core/session/onnxruntime_c_api.h>
#endif

#if defined(_WIN32) && defined(GALILEO_HAVE_ONNX_DYNAMIC)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(GALILEO_HAVE_ONNX_DYNAMIC)
#include <dlfcn.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#else
#include <unistd.h>
#endif
#endif

namespace galileo {
namespace {

std::filesystem::path resolveEffectivePath(
    const std::filesystem::path& modelPath) {
    std::error_code ec;
    if (std::filesystem::exists(modelPath, ec)) return modelPath;
    if (const char* env = std::getenv("GALILEO_MODEL_PATH");
        env && *env && std::filesystem::exists(env, ec))
        return std::filesystem::path(env);
    return modelPath;
}

#ifdef GALILEO_ORT_IMPL

std::string trimCopy(const std::string& s) {
    size_t a = 0, b = s.size();
    auto sp = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (a < b && sp(s[a])) ++a;
    while (b > a && sp(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::vector<std::string> loadVocab(const std::filesystem::path& modelPath) {
    std::vector<std::filesystem::path> candidates;
    candidates.push_back(
        std::filesystem::path(modelPath.string() + ".vocab.txt"));
    if (modelPath.has_parent_path())
        candidates.push_back(modelPath.parent_path() / "vocab.txt");
    for (auto& p : candidates) {
        std::ifstream in(p);
        if (!in) continue;
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
        if (!lines.empty()) return lines;
    }
    return {};
}

std::string decodeIds(const std::vector<int64_t>& ids,
                      const std::vector<std::string>& vocab) {
    std::string out;
    for (int64_t id : ids) {
        std::string tok;
        if (!vocab.empty()) {
            tok = (id >= 0 && (size_t)id < vocab.size())
                      ? vocab[(size_t)id]
                      : "<unk>";
            if (tok == "<pad>" || tok.empty()) continue;
        } else {
            tok = "<" + std::to_string(id) + ">";
        }
        if (!out.empty()) out += ' ';
        out += tok;
    }
    return trimCopy(out);
}

std::vector<float> resample16k(const float* in, size_t n, uint32_t rate) {
    if (rate == 16000 || n == 0) return std::vector<float>(in, in + n);
    const double ratio = (double)rate / 16000.0;
    const size_t outN = (size_t)((double)n / ratio);
    std::vector<float> out(outN);
    for (size_t i = 0; i < outN; ++i) {
        double pos = (double)i * ratio;
        size_t j = (size_t)pos;
        double frac = pos - (double)j;
        float a = in[j];
        float b = (j + 1 < n) ? in[j + 1] : a;
        out[i] = (float)(a * (1.0 - frac) + b * frac);
    }
    return out;
}

struct TensorInfo {
    std::string name;
    ONNXTensorElementDataType type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    std::vector<int64_t> dims;
};

// --- dynamic loader (GALILEO_HAVE_ONNX_DYNAMIC only) ---

#ifdef GALILEO_HAVE_ONNX_DYNAMIC

void* loadModule(const std::string& path) {
#if defined(_WIN32)
    return (void*)::LoadLibraryA(path.c_str());
#else
    return ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
}

void* moduleSymbol(void* module, const char* name) {
#if defined(_WIN32)
    return (void*)::GetProcAddress((HMODULE)module, name);
#else
    return ::dlsym(module, name);
#endif
}

std::filesystem::path ownExecutablePath() {
#if defined(_WIN32)
    for (DWORD cap = 260; cap <= 32768; cap *= 2) {
        std::wstring buf(cap, L'\0');
        const DWORD n = ::GetModuleFileNameW(nullptr, &buf[0], cap);
        if (n == 0) return {};
        if (n < cap) {
            buf.resize(n);
            return std::filesystem::path(buf);
        }
    }
    return {};
#elif defined(__APPLE__)
    char buf[4096];
    uint32_t size = sizeof(buf);
    if (::NSGetExecutablePath(buf, &size) == 0)
        return std::filesystem::path(buf);
    return {};
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    return std::filesystem::path(buf);
#endif
}

const char* ortLibraryFileName() {
#if defined(_WIN32)
    return "onnxruntime.dll";
#elif defined(__APPLE__)
    return "libonnxruntime.dylib";
#else
    return "libonnxruntime.so";
#endif
}

// Embedded-runtime overlay: tools/embed_ort.py appends
// [library bytes][uint64 LE size][16-byte magic] to the executable.
// Extracts to `dest` (home cache). Returns false (err set) when no
// overlay is present — the normal case for dev builds.
bool extractEmbeddedOrt(const std::filesystem::path& dest, std::string& err) {
    static const char kMagic[16] = {'G', 'A', 'L', 'I', 'L', 'E', 'O', 'O',
                                    'R', 'T', 'v', '1', '\0', '\0', '\0', '\0'};
    const std::filesystem::path exe = ownExecutablePath();
    if (exe.empty()) {
        err = "cannot locate own executable path";
        return false;
    }
    std::ifstream in(exe, std::ios::binary | std::ios::ate);
    if (!in) {
        err = "cannot open own executable for embedded runtime";
        return false;
    }
    constexpr std::streamoff kFooter = 24;
    const std::streamoff total = in.tellg();
    if (total < kFooter + 1) {
        err = "no embedded ONNX Runtime in executable";
        return false;
    }
    in.seekg(total - kFooter);
    char footer[24];
    in.read(footer, sizeof(footer));
    if (in.gcount() != (std::streamsize)sizeof(footer) ||
        std::memcmp(footer + 8, kMagic, 16) != 0) {
        err = "no embedded ONNX Runtime in executable";
        return false;
    }
    uint64_t size = 0;
    std::memcpy(&size, footer, 8);  // little-endian hosts (x86_64/arm64)
    if (size == 0 || size > (uint64_t)(total - kFooter)) {
        err = "embedded ONNX Runtime size is invalid";
        return false;
    }
    std::error_code ec;
    if (std::filesystem::file_size(dest, ec) == size && !ec) return true;
    if (dest.has_parent_path())
        std::filesystem::create_directories(dest.parent_path(), ec);
    in.seekg(total - kFooter - (std::streamoff)size);
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out) {
        err = "cannot write extracted ONNX Runtime to " + dest.string();
        return false;
    }
    std::vector<char> chunk(1 << 20);
    uint64_t remaining = size;
    while (remaining > 0) {
        const size_t want = (size_t)std::min<uint64_t>(remaining, chunk.size());
        in.read(chunk.data(), (std::streamsize)want);
        if (in.gcount() != (std::streamsize)want) {
            err = "short read extracting embedded ONNX Runtime";
            return false;
        }
        out.write(chunk.data(), (std::streamsize)want);
        remaining -= want;
    }
    out.flush();
    if (!out) {
        err = "failed writing extracted ONNX Runtime";
        return false;
    }
    return true;
}

const OrtApi* negotiateApi(const OrtApiBase* base) {
    if (!base) return nullptr;
    for (uint32_t v = ORT_API_VERSION;; --v) {
        if (const OrtApi* api = base->GetApi(v)) return api;
        if (v <= 17) break;
    }
    return nullptr;
}

#endif  // dynamic only

// --- small RAII guards for Ort* handles ---

struct TypeInfoGuard {
    const OrtApi* api;
    OrtTypeInfo* p = nullptr;
    ~TypeInfoGuard() {
        if (p) api->ReleaseTypeInfo(p);
    }
};
struct ShapeInfoGuard {
    const OrtApi* api;
    OrtTensorTypeAndShapeInfo* p = nullptr;
    ~ShapeInfoGuard() {
        if (p) api->ReleaseTensorTypeAndShapeInfo(p);
    }
};
struct ValueGuard {
    const OrtApi* api;
    OrtValue* p = nullptr;
    explicit ValueGuard(const OrtApi* a) : api(a) {}
    ValueGuard(const OrtApi* a, OrtValue* v) : api(a), p(v) {}
    ~ValueGuard() {
        if (p) api->ReleaseValue(p);
    }
    ValueGuard(const ValueGuard&) = delete;
    ValueGuard& operator=(const ValueGuard&) = delete;
    ValueGuard(ValueGuard&& o) noexcept : api(o.api), p(o.p) { o.p = nullptr; }
    ValueGuard& operator=(ValueGuard&& o) noexcept {
        if (this != &o) {
            if (p) api->ReleaseValue(p);
            p = o.p;
            o.p = nullptr;
        }
        return *this;
    }
};

struct OrtStatusError {
    explicit OrtStatusError(std::string m) : msg(std::move(m)) {}
    std::string msg;
};

void checkStatus(const OrtApi* api, OrtStatus* st, const char* what) {
    if (!st) return;
    std::string msg = api->GetErrorMessage(st);
    api->ReleaseStatus(st);
    throw OrtStatusError(std::string(what) + ": " + msg);
}

std::vector<TensorInfo> describeIO(const OrtApi* api, OrtSession* session,
                                   OrtAllocator* allocator, bool inputs) {
    size_t count = 0;
    checkStatus(api,
                inputs ? api->SessionGetInputCount(session, &count)
                       : api->SessionGetOutputCount(session, &count),
                inputs ? "SessionGetInputCount" : "SessionGetOutputCount");
    std::vector<TensorInfo> out;
    for (size_t i = 0; i < count; ++i) {
        TensorInfo ti;
        char* cname = nullptr;
        checkStatus(api,
                    inputs ? api->SessionGetInputName(session, i, allocator,
                                                      &cname)
                           : api->SessionGetOutputName(session, i, allocator,
                                                       &cname),
                    "SessionGet*Name");
        if (cname) {
            ti.name = cname;
            if (OrtStatus* st = api->AllocatorFree(allocator, cname))
                api->ReleaseStatus(st);
        }
        TypeInfoGuard tg{api};
        checkStatus(api,
                    inputs ? api->SessionGetInputTypeInfo(session, i, &tg.p)
                           : api->SessionGetOutputTypeInfo(session, i, &tg.p),
                    "SessionGet*TypeInfo");
        // Borrowed view into tg.p — must NOT be freed (valid until the
        // TypeInfo is released at scope end below).
        const OrtTensorTypeAndShapeInfo* shape = nullptr;
        checkStatus(api, api->CastTypeInfoToTensorInfo(tg.p, &shape),
                    "CastTypeInfoToTensorInfo");
        if (!shape) {
            ti.type = ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
            out.push_back(std::move(ti));
            continue;
        }
        checkStatus(api, api->GetTensorElementType(shape, &ti.type),
                    "GetTensorElementType");
        size_t dc = 0;
        checkStatus(api, api->GetDimensionsCount(shape, &dc),
                    "GetDimensionsCount");
        ti.dims.assign(dc, 0);
        if (dc)
            checkStatus(api, api->GetDimensions(shape, ti.dims.data(), dc),
                        "GetDimensions");
        out.push_back(std::move(ti));
    }
    return out;
}

std::string decodeOutput(const OrtApi* api, OrtValue* value,
                         const std::vector<std::string>& vocab) {
    ShapeInfoGuard sg{api};
    checkStatus(api, api->GetTensorTypeAndShape(value, &sg.p),
                "GetTensorTypeAndShape");
    ONNXTensorElementDataType type =
        ONNX_TENSOR_ELEMENT_DATA_TYPE_UNDEFINED;
    checkStatus(api, api->GetTensorElementType(sg.p, &type),
                "GetTensorElementType");
    size_t dc = 0;
    checkStatus(api, api->GetDimensionsCount(sg.p, &dc),
                "GetDimensionsCount");
    std::vector<int64_t> dims(dc, 0);
    if (dc)
        checkStatus(api, api->GetDimensions(sg.p, dims.data(), dc),
                    "GetDimensions");
    size_t elems = 0;
    if (OrtStatus* st = api->GetTensorShapeElementCount(sg.p, &elems)) {
        api->ReleaseStatus(st);  // fall back to computing from dims below
        elems = 0;
    }
    if (elems == 0) {
        elems = 1;
        for (int64_t d : dims) elems *= (d > 0 ? (size_t)d : 1);
        if (dims.empty()) elems = 1;
    }

    void* data = nullptr;
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_STRING) {
        size_t len = 0;
        checkStatus(api, api->GetStringTensorDataLength(value, &len),
                    "GetStringTensorDataLength");
        std::string buf(len, '\0');
        std::vector<size_t> offsets(elems, 0);
        if (len)
            checkStatus(api,
                        api->GetStringTensorContent(value, buf.data(), len,
                                                    offsets.data(),
                                                    offsets.size()),
                        "GetStringTensorContent");
        if (elems <= 1) return trimCopy(buf);
        std::string joined;
        for (size_t i = 0; i < offsets.size(); ++i) {
            size_t begin = offsets[i];
            size_t end = (i + 1 < offsets.size()) ? offsets[i + 1] : len;
            if (begin > len || end > len || end < begin) continue;
            std::string piece = trimCopy(buf.substr(begin, end - begin));
            if (!piece.empty()) {
                if (!joined.empty()) joined += ' ';
                joined += piece;
            }
        }
        return joined;
    }
    checkStatus(api, api->GetTensorMutableData(value, &data),
                "GetTensorMutableData");
    if (!data) return "";
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        if (dims.empty() || dims.back() <= 0) return "";
        const size_t cols = (size_t)dims.back();
        const size_t rows = cols ? elems / cols : 0;
        const float* fp = (const float*)data;
        std::vector<int64_t> ids;
        for (size_t r = 0; r < rows; ++r) {
            size_t best = 0;
            for (size_t c = 1; c < cols; ++c)
                if (fp[r * cols + c] > fp[r * cols + best]) best = c;
            ids.push_back((int64_t)best);
        }
        return decodeIds(ids, vocab);
    }
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64) {
        const int64_t* ip = (const int64_t*)data;
        return decodeIds(std::vector<int64_t>(ip, ip + elems), vocab);
    }
    if (type == ONNX_TENSOR_ELEMENT_DATA_TYPE_INT32) {
        const int32_t* ip = (const int32_t*)data;
        return decodeIds(std::vector<int64_t>(ip, ip + elems), vocab);
    }
    return "";
}

#endif  // GALILEO_ORT_IMPL

}  // namespace

struct CohereNanoTranscriber::Impl {
#ifdef GALILEO_ORT_IMPL
    const OrtApi* api = nullptr;
    void* module = nullptr;  // stays loaded for the process lifetime
    OrtEnv* env = nullptr;
    OrtSession* session = nullptr;
    OrtMemoryInfo* memInfo = nullptr;
    OrtAllocator* allocator = nullptr;
    std::filesystem::path loadedPath;
    ~Impl() {
        if (!api) return;
        if (session) api->ReleaseSession(session);
        if (memInfo) api->ReleaseMemoryInfo(memInfo);
        if (env) api->ReleaseEnv(env);
    }
#endif
};

CohereNanoTranscriber::CohereNanoTranscriber(std::filesystem::path modelPath)
    : impl_(std::make_unique<Impl>()), modelPath_(std::move(modelPath)) {}

CohereNanoTranscriber::~CohereNanoTranscriber() = default;

#ifndef GALILEO_ORT_IMPL

std::string CohereNanoTranscriber::transcribe(const float* /*samples*/,
                                              size_t /*n*/,
                                              uint32_t /*sampleRate*/) {
    ++calls_;
    const std::filesystem::path effective = resolveEffectivePath(modelPath_);
    std::error_code ec;
    if (!std::filesystem::exists(effective, ec)) {
        throw std::runtime_error(
            "Cohere Transcribe 2 Nano model not found at " +
            modelPath_.string() +
            ". Download it with: galileo-setup download-model (or open "
            "GalileoX1 Setup)");
    }
    throw std::runtime_error(
        "model found at " + effective.string() +
        ", but this build was compiled without ONNX Runtime. Rebuild "
        "with ORT_DIR=<onnxruntime install> (link-time) or "
        "-DGALILEO_HAVE_ONNX_DYNAMIC (runtime-loaded) to enable speech "
        "recognition.");
}

void CohereNanoTranscriber::ensureSession(const std::filesystem::path&) {}

#else  // GALILEO_ORT_IMPL

void CohereNanoTranscriber::ensureSession(
    const std::filesystem::path& path) {
    Impl& im = *impl_;
    auto ensureApi = [&]() -> const OrtApi* {
    if (im.api) return im.api;
#if !defined(GALILEO_HAVE_ONNX_DYNAMIC) && defined(GALILEO_HAVE_ONNX)
    if (const OrtApiBase* base = ::OrtGetApiBase()) {
        for (uint32_t v = ORT_API_VERSION;; --v) {
            if (const OrtApi* a = base->GetApi(v)) {
                im.api = a;
                return a;
            }
            if (v <= 17) break;
        }
    }
    throw std::runtime_error(
        "ONNX Runtime library present but OrtGetApiBase/GetApi failed "
        "(incompatible library version?)");
#elif defined(GALILEO_HAVE_ONNX_DYNAMIC)
    std::vector<std::string> tried;
    auto tryLoad = [&](const std::string& libPath) -> bool {
        tried.push_back(libPath);
        void* m = loadModule(libPath);
        if (!m) return false;
        auto getBase = (const OrtApiBase* (*)())moduleSymbol(m, "OrtGetApiBase");
        if (!getBase) return false;
        const OrtApi* a = negotiateApi(getBase());
        if (!a) return false;
        im.module = m;
        im.api = a;
        return true;
    };
    const char* libName = ortLibraryFileName();
    // 1) explicit env override (either name, either platform)
    for (const char* var : {"GALILEO_ORT_DLL", "GALILEO_ORT_LIB"}) {
        if (const char* v = std::getenv(var); v && *v) {
            if (tryLoad(v)) return im.api;
        }
    }
    const std::filesystem::path exe = ownExecutablePath();
    const std::filesystem::path exeDir =
        exe.has_parent_path() ? exe.parent_path()
                              : std::filesystem::path(".");
    const std::filesystem::path home = app_paths::galileoHome();
    // 2) beside the executable, 3) in the GalileoX1 home cache
    if (tryLoad((exeDir / libName).string())) return im.api;
    if (tryLoad((home / libName).string())) return im.api;
    // 4) embedded overlay inside this executable -> extract to cache
    {
        std::string err;
        const std::filesystem::path cache = home / libName;
        tried.push_back("<embedded in " + exe.string() + ">");
        if (extractEmbeddedOrt(cache, err) && tryLoad(cache.string()))
            return im.api;
    }
    // 5) system loader search path
    if (tryLoad(libName)) return im.api;
#if !defined(_WIN32) && !defined(__APPLE__)
    if (tryLoad("libonnxruntime.so.1")) return im.api;
#endif
    std::string msg =
        "ONNX Runtime library not found. Searched:\n";
    for (auto& t : tried) msg += "  - " + t + "\n";
    msg += "Install ONNX Runtime, set GALILEO_ORT_DLL to its path, or use "
           "a GalileoX1 build with the runtime embedded.";
    throw std::runtime_error(msg);
#else
    throw std::runtime_error("ONNX Runtime unavailable in this build");
#endif
    };
    const OrtApi* api = ensureApi();
    if (im.session && im.loadedPath == path) return;
    try {
        if (!im.env)
            checkStatus(api, api->CreateEnv(ORT_LOGGING_LEVEL_WARNING,
                                            "GalileoX1", &im.env),
                        "CreateEnv");
        OrtSessionOptions* opts = nullptr;
        checkStatus(api, api->CreateSessionOptions(&opts),
                    "CreateSessionOptions");
        struct OptsGuard {
            const OrtApi* api;
            OrtSessionOptions* p;
            ~OptsGuard() { api->ReleaseSessionOptions(p); }
        } og{api, opts};
        checkStatus(api,
                    api->SetSessionGraphOptimizationLevel(
                        og.p, GraphOptimizationLevel::ORT_ENABLE_ALL),
                    "SetSessionGraphOptimizationLevel");
        OrtSession* session = nullptr;
#if defined(_WIN32)
        {
            const std::wstring wpath = path.wstring();
            checkStatus(api, api->CreateSession(im.env, wpath.c_str(), og.p,
                                                &session),
                        "CreateSession");
        }
#else
        checkStatus(api,
                    api->CreateSession(im.env, path.string().c_str(), og.p,
                                       &session),
                    "CreateSession");
#endif
        if (im.session) api->ReleaseSession(im.session);
        im.session = session;
        if (!im.memInfo)
            checkStatus(api,
                        api->CreateCpuMemoryInfo(OrtArenaAllocator,
                                                 OrtMemTypeDefault,
                                                 &im.memInfo),
                        "CreateCpuMemoryInfo");
        if (!im.allocator)
            checkStatus(api, api->GetAllocatorWithDefaultOptions(&im.allocator),
                        "GetAllocatorWithDefaultOptions");
        im.loadedPath = path;
    } catch (const OrtStatusError& e) {
        throw std::runtime_error("failed to load ONNX model: " + e.msg);
    }
}

std::string CohereNanoTranscriber::transcribe(const float* samples, size_t n,
                                              uint32_t sampleRate) {
    ++calls_;
    const std::filesystem::path effective = resolveEffectivePath(modelPath_);
    std::error_code ec;
    if (!std::filesystem::exists(effective, ec)) {
        throw std::runtime_error(
            "Cohere Transcribe 2 Nano model not found at " +
            modelPath_.string() +
            ". Download it with: galileo-setup download-model (or open "
            "GalileoX1 Setup)");
    }
    if (!samples || n == 0)
        throw std::runtime_error("no audio samples to transcribe");

    ensureSession(effective);
    Impl& im = *impl_;
    const OrtApi* api = im.api;
    try {
        const auto inputs = describeIO(api, im.session, im.allocator, true);
        size_t inputIdx = inputs.size();
        for (size_t i = 0; i < inputs.size(); ++i) {
            if (inputs[i].type == ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
                inputIdx = i;
                break;
            }
        }
        if (inputIdx == inputs.size())
            throw std::runtime_error(
                "ONNX model has no float input tensor — incompatible "
                "graph for waveform transcription");
        const TensorInfo& in = inputs[inputIdx];
        if (in.dims.size() == 3)
            throw std::runtime_error(
                "ONNX model expects precomputed features (rank-3 input '" +
                in.name +
                "'), not raw waveform. This graph needs a mel front-end "
                "— use the gn64 single-file waveform model or add the "
                "M4 front-end for this checkpoint");
        if (in.dims.size() > 3)
            throw std::runtime_error("ONNX model input rank > 3 is unsupported");
        if (in.dims.empty())
            throw std::runtime_error("ONNX model input is a scalar — unsupported");

        std::vector<float> wave =
            resample16k(samples, n, sampleRate ? sampleRate : 16000);
        std::vector<int64_t> shape = in.dims;
        size_t seqDim = 0;
        if (shape.size() == 2) {
            seqDim = 1;
            if (shape[0] <= 0) shape[0] = 1;
        }
        const int64_t fixed = shape[seqDim];
        const size_t want = fixed > 0 ? (size_t)fixed : wave.size();
        if (fixed <= 0) shape[seqDim] = (int64_t)wave.size();
        std::vector<float> buf(want, 0.0f);
        std::copy(wave.begin(),
                  wave.begin() + std::min(want, wave.size()), buf.begin());

        ValueGuard input{api};
        checkStatus(api,
                    api->CreateTensorWithDataAsOrtValue(
                        im.memInfo, buf.data(), buf.size() * sizeof(float),
                        shape.data(), shape.size(),
                        ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &input.p),
                    "CreateTensorWithDataAsOrtValue");

        const auto outputs = describeIO(api, im.session, im.allocator, false);
        std::vector<std::string> outNames;
        std::vector<const char*> outNamePtrs;
        for (auto& o : outputs) {
            outNames.push_back(o.name);
            outNamePtrs.push_back(outNames.back().c_str());
        }
        const char* inName = in.name.c_str();
        std::vector<OrtValue*> rawOuts(outputs.size(), nullptr);
        checkStatus(api,
                    api->Run(im.session, nullptr, &inName, &input.p, 1,
                             outNamePtrs.data(), outNamePtrs.size(),
                             rawOuts.data()),
                    "Run");
        std::vector<ValueGuard> guards;
        guards.reserve(rawOuts.size());
        for (OrtValue* v : rawOuts) guards.push_back(ValueGuard{api, v});

        const std::vector<std::string> vocab = loadVocab(effective);
        std::string transcript;
        for (auto& g : guards) {
            if (!g.p) continue;
            std::string piece = decodeOutput(api, g.p, vocab);
            if (!piece.empty()) {
                if (!transcript.empty()) transcript += ' ';
                transcript += piece;
            }
        }
        transcript = trimCopy(transcript);
        if (transcript.empty())
            throw std::runtime_error(
                "ONNX model produced no transcript (empty output) — the "
                "model file may be incompatible with this build");
        return transcript;
    } catch (const OrtStatusError& e) {
        throw std::runtime_error("ONNX inference failed: " + e.msg);
    }
}

#endif  // GALILEO_ORT_IMPL

}  // namespace galileo
