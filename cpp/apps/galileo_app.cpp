// GalileoX1 — cross-platform app (Windows + macOS + Linux, one source).
//
// The product shell: a 3-step setup wizard (speech model → Groq key →
// ready) served by an embedded localhost web UI, plus the built-in
// demo. Identical on every platform because it is the same C++ code:
// POSIX sockets on macOS/Linux, Winsock on Windows, std::thread
// workers, and the shared galileo library (discovery, resumable
// checksum-verified download, owner-only key store, demo runner).
// The browser is the only "GUI framework" — no native toolkit,
// identical pixels everywhere.
//
// Security: binds 127.0.0.1 only, ephemeral port, every API call
// requires the per-run token (printed/opened only locally). The key
// and model paths never leave this machine except the key-validation
// request to api.groq.com and the model download itself.
#include "galileo/app_paths.hpp"
#include "galileo/audio_capture.hpp"
#include "galileo/demo_runner.hpp"
#include "galileo/groq_brain.hpp"
#include "galileo/groq_key.hpp"
#include "galileo/model_manager.hpp"
#include "galileo/orchestrator.hpp"
#include "galileo/platform_os.hpp"
#include "galileo/sha256.hpp"
#include "galileo/transcriber.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <winsock2.h>
#include <ws2tcpip.h>
using Sock = SOCKET;
static const Sock kInvalidSock = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using Sock = int;
static const Sock kInvalidSock = -1;
#endif

using namespace galileo;
namespace fs = std::filesystem;

namespace {

const char* kHtml = R"HTML(<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>GalileoX1 Setup</title>
<style>
  * { box-sizing: border-box; }
  body { margin:0; font-family: "Segoe UI", system-ui, -apple-system, sans-serif;
         background:#eef2f7; color:#16202e; }
  .wrap { max-width:640px; margin:32px auto; padding:0 16px 48px; }
  h1 { font-size:26px; margin:0 0 4px; }
  .sub { color:#5b6b7f; margin:0 0 20px; font-size:14px; }
  .steps { display:flex; gap:8px; margin-bottom:18px; }
  .pill { flex:1; text-align:center; padding:9px 4px; border-radius:999px;
          background:#dbe4ef; color:#42536a; font-weight:600; font-size:13px; }
  .pill.on { background:#1f6feb; color:#fff; }
  .pill.done { background:#1a7f37; color:#fff; }
  .card { background:#fff; border-radius:14px; padding:24px;
          box-shadow:0 4px 18px rgba(20,40,70,.10); }
  h2 { margin:0 0 6px; font-size:20px; }
  p.desc { color:#5b6b7f; margin:0 0 16px; font-size:14px; line-height:1.5; }
  .status { background:#f2f6fb; border:1px solid #d7e1ee; border-radius:10px;
            padding:12px 14px; font-size:14px; line-height:1.5; margin-bottom:14px; }
  .status.ok { background:#e9f7ee; border-color:#bfe6cf; }
  .status.err { background:#fdecec; border-color:#f5c6c6; }
  .path { font-family: ui-monospace, Consolas, monospace; font-size:12px;
          color:#42536a; word-break:break-all; }
  button { font:inherit; font-weight:600; border:0; border-radius:10px;
           padding:12px 20px; cursor:pointer; background:#1f6feb; color:#fff; }
  button:hover { background:#1a62d6; }
  button:disabled { background:#9db4cc; cursor:default; }
  button.ghost { background:#e6edf5; color:#16202e; }
  button.ghost:hover { background:#d5e0ee; }
  .barwrap { height:14px; background:#dbe4ef; border-radius:7px; overflow:hidden;
             margin:14px 0 6px; display:none; }
  #bar { height:100%; width:0%; background:#1f6feb; transition:width .25s; }
  .bartext { font-size:13px; color:#42536a; display:none; margin-bottom:10px; }
  input[type=text], input[type=password] { width:100%; padding:12px; font:inherit;
    border:1px solid #b9c9dc; border-radius:10px; margin-bottom:12px; }
  .row { display:flex; gap:10px; flex-wrap:wrap; align-items:center; }
  .nav { display:flex; justify-content:space-between; margin-top:18px; }
  pre.log { background:#0e1622; color:#cfe3ff; padding:16px; border-radius:10px;
            font-size:12.5px; line-height:1.55; overflow:auto; max-height:340px;
            white-space:pre-wrap; }
  .hidden { display:none !important; }
  .fineprint { color:#8296ad; font-size:12px; margin-top:14px; line-height:1.5; }
</style></head><body>
<div class="wrap">
  <h1>GalileoX1 Setup</h1>
  <p class="sub">Set up in 3 short steps. Everything runs on this PC except the Groq brain requests.</p>
  <div class="steps">
    <div class="pill" id="pill1">1 · Speech model</div>
    <div class="pill" id="pill2">2 · Groq key</div>
    <div class="pill" id="pill3">3 · Done</div>
  </div>

  <div class="card" id="page1">
    <h2>Speech model</h2>
    <p class="desc">Energize tunes your voice locally with Cohere Transcribe 2 Nano — your audio never leaves this PC for transcription.</p>
    <div class="status" id="modelStatus">Looking for the speech model on this PC…</div>
    <div class="path" id="modelPath"></div>
    <div class="barwrap" id="barwrap"><div id="bar"></div></div>
    <div class="bartext" id="bartext"></div>
    <div class="row">
      <button id="modelBtn" disabled>Please wait…</button>
      <button class="ghost" id="modelNext">Next ›</button>
    </div>
    <p class="fineprint">Already downloaded the model on this PC (Hugging Face cache, Downloads, …)? GalileoX1 finds it automatically above — no re-download needed.</p>
  </div>

  <div class="card hidden" id="page2">
    <h2>Groq API key</h2>
    <p class="desc">GalileoX1 understands you locally, then asks Groq's AI to plan each task. Paste a free API key — we test it live and store it only on this PC.</p>
    <div class="status" id="keyExisting">Checking…</div>
    <div class="row" style="margin-bottom:12px">
      <button class="ghost" id="getKeyBtn">Get a free key (opens browser)</button>
    </div>
    <input type="password" id="keyInput" placeholder="Paste your Groq API key (starts with gsk_)" autocomplete="off">
    <div class="status hidden" id="keyMsg"></div>
    <div class="row"><button id="keyBtn">Test &amp; save key</button></div>
    <div class="nav">
      <button class="ghost" id="keyBack">‹ Back</button>
      <button id="keyNext">Next ›</button>
    </div>
  </div>

  <div class="card hidden" id="page3">
    <h2 id="doneTitle">You're all set</h2>
    <div class="status" id="summary">…</div>
    <div class="row">
      <button id="demoBtn">Run built-in demo</button>
      <button id="finishBtn">Finish &amp; close</button>
    </div>
    <pre class="log hidden" id="demoLog"></pre>
    <div class="nav"><span class="fineprint" id="micInfo"></span></div>
    <div class="row">
      <button id="listenBtn">🎙 Listen &amp; act</button>
    </div>
    <div class="status hidden" id="listenStatus"></div>
    <input type="text" id="cmdInput" placeholder="Or type a command (accessibility / testing)">
    <div class="row"><button class="ghost" id="cmdBtn">Run typed command</button></div>
    <div class="nav"><button class="ghost" id="doneBack">‹ Back</button></div>
  </div>
</div>
<script>
const T = new URLSearchParams(location.search).get('t') || '';
let step = 1, S = null;
const $ = id => document.getElementById(id);
async function api(p, opts) {
  const r = await fetch(p + (p.includes('?') ? '&' : '?') + 't=' + encodeURIComponent(T), opts);
  return r.json();
}
function show(n) {
  step = n;
  [1,2,3].forEach(i => {
    $('page'+i).classList.toggle('hidden', i !== n);
    $('pill'+i).className = 'pill' + (i===n ? ' on' : (i<n ? ' done' : ''));
  });
  window.scrollTo(0,0);
}
function human(b){ if(!b) return '0 B'; const u=['B','KB','MB','GB']; let v=b,i=0;
  while(v>=1024&&i<3){v/=1024;i++;} return (i?v.toFixed(1):Math.round(v))+' '+u[i]; }
function render(s) {
  S = s; const m = s.model, k = s.key;
  // Step 1
  const ms = $('modelStatus'), btn = $('modelBtn');
  $('barwrap').style.display = m.busy ? 'block' : 'none';
  $('bartext').style.display = m.busy ? 'block' : 'none';
  if (m.busy) {
    ms.className = 'status';
    ms.textContent = 'Working…';
    const pct = m.frac >= 0 ? Math.round(m.frac*100) : -1;
    $('bar').style.width = (pct >= 0 ? pct : 0) + '%';
    $('bartext').textContent = pct >= 0
      ? pct + '%  (' + human(m.done) + ' / ' + human(m.total) + ')'
      : human(m.done);
    btn.disabled = true; btn.textContent = 'Please wait…';
  } else if (m.error) {
    ms.className = 'status err'; ms.textContent = '✗ ' + m.error;
    btn.disabled = !!s.checking;
    btn.textContent = m.found ? 'Use found model' : (m.ready ? 'Re-download model' : 'Download model');
    $('modelPath').textContent = m.ready ? m.path : (m.found ? m.foundPath : '');
  } else if (s.checking) {
    ms.className = 'status'; ms.textContent = 'Looking for the speech model on this PC…';
    btn.disabled = true; btn.textContent = 'Please wait…'; $('modelPath').textContent = '';
  } else if (m.ready) {
    ms.className = 'status ok';
    ms.textContent = '✓ Speech model installed' + (m.verified ? ' and checksum-verified.' : ' (custom file).');
    $('modelPath').textContent = m.path;
    btn.disabled = false; btn.textContent = 'Re-download model';
  } else if (m.found) {
    ms.className = 'status ok';
    ms.textContent = '✓ Found the speech model already on this PC (' + m.foundSource + ').' +
      (m.foundVerified ? ' Its checksum matches the pinned model.' : '');
    $('modelPath').textContent = m.foundPath;
    btn.disabled = false; btn.textContent = 'Use found model';
  } else {
    ms.className = 'status';
    ms.textContent = 'No speech model found on this PC yet. Download it once (a few hundred MB) — it then runs entirely on your device.';
    $('modelPath').textContent = '';
    btn.disabled = false; btn.textContent = 'Download model';
  }
  // Step 2
  $('keyExisting').textContent = k.present
    ? 'Groq API key: ' + k.masked + '  (' + k.source + ') ✓'
    : 'No Groq API key yet — paste a free one below.';
  $('keyBtn').disabled = k.busy;
  $('keyBtn').textContent = k.busy ? 'Testing with Groq…' : 'Test & save key';
  if (k.message) {
    $('keyMsg').classList.remove('hidden');
    $('keyMsg').className = 'status ' + (k.ok ? 'ok' : 'err');
    $('keyMsg').textContent = k.message;
  }
  // Step 3 summary
  let lines = [];
  lines.push(m.ready
    ? '✓ Speech model — installed' + (m.verified ? ' (checksum verified)' : '') + '\n   ' + m.path
    : '✗ Speech model — not installed yet (go to Step 1)');
  lines.push(k.present
    ? '✓ Groq API key — ' + k.masked + ' (' + k.source + ')'
    : '✗ Groq API key — missing (add it in Step 2)');
  lines.push('');
  lines.push(m.ready && k.present
    ? 'Everything is ready — GalileoX1 can hear you and plan tasks.'
    : 'You can finish now; reopen GalileoX1 anytime to complete the missing step.');
  $('summary').className = 'status ' + ((m.ready && k.present) ? 'ok' : '');
  $('summary').style.whiteSpace = 'pre-line';
  $('summary').textContent = lines.join('\n');
  $('doneTitle').textContent = (m.ready && k.present) ? "You're all set" : 'Almost there';
  // Voice loop state
  const L = s.listen || {};
  const lb = $('listenBtn');
  lb.disabled = !!L.busy;
  lb.textContent = L.busy ? 'Listening… speak now' : '🎙 Listen & act';
  const ls = $('listenStatus');
  if (L.busy || L.message) {
    ls.classList.remove('hidden');
    ls.className = 'status' + (L.busy ? '' :
      (String(L.message).indexOf('Error') === 0 ? ' err' : ' ok'));
    ls.textContent = L.busy ? 'Listening — speak a command…' :
      ((L.transcript ? 'Heard: "' + L.transcript + '" — ' : '') + L.message);
  }
  $('micInfo').textContent = (L.mics && L.mics.length)
    ? 'Microphone: ' + L.mics.join(', ')
    : 'No microphone detected by the OS audio stack yet.';
}
async function poll() { try { render(await api('/api/status')); } catch(e) {} }
$('modelBtn').onclick = async () => {
  $('modelBtn').disabled = true;
  await api('/api/download', {method:'POST', headers:{'Content-Type':'application/json'}, body:'{}'});
  poll();
};
$('modelNext').onclick = () => { show(2); poll(); };
$('keyBack').onclick = () => show(1);
$('keyNext').onclick = () => { show(3); poll(); };
$('doneBack').onclick = () => show(2);
$('getKeyBtn').onclick = () => window.open('https://console.groq.com/keys', '_blank');
$('keyBtn').onclick = async () => {
  const key = $('keyInput').value.trim();
  if (!key) { alert('Paste your Groq API key first (starts with gsk_).'); return; }
  $('keyBtn').disabled = true;
  await api('/api/key', {method:'POST', headers:{'Content-Type':'application/json'},
    body: JSON.stringify({key: key})});
  $('keyInput').value = '';
  poll();
};
$('demoBtn').onclick = async () => {
  $('demoBtn').disabled = true; $('demoBtn').textContent = 'Running…';
  const pre = $('demoLog'); pre.classList.remove('hidden'); pre.textContent = 'Running built-in demo…';
  try {
    const r = await api('/api/demo', {method:'POST'});
    pre.textContent = r.log || r.error || '(no output)';
  } catch(e) { pre.textContent = 'Demo request failed: ' + e; }
  $('demoBtn').disabled = false; $('demoBtn').textContent = 'Run built-in demo';
};
$('listenBtn').onclick = async () => {
  $('listenBtn').disabled = true;
  await api('/api/listen', {method:'POST', headers:{'Content-Type':'application/json'}, body:'{}'});
  poll();
};
$('cmdBtn').onclick = async () => {
  const t = $('cmdInput').value.trim();
  if (!t) { alert('Type a command first.'); return; }
  $('cmdBtn').disabled = true;
  await api('/api/command', {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify({text: t})});
  $('cmdInput').value = '';
  $('cmdBtn').disabled = false;
  poll();
};
$('finishBtn').onclick = async () => {
  document.querySelector('.wrap').innerHTML =
    '<h1>All done ✓</h1><p class="sub">You can close this tab. GalileoX1 setup is complete (or safely resumable — just reopen GalileoX1 anytime).</p>';
  try { await api('/api/shutdown', {method:'POST'}); } catch(e) {}
};
show(1); poll(); setInterval(poll, 800);
</script>
</body></html>
)HTML";

// ---------------- small helpers ----------------

std::string jsonEscape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else {
                    o += (char)c;
                }
        }
    }
    return o;
}

std::string jsonStr(const std::string& s) { return "\"" + jsonEscape(s) + "\""; }

std::string toLowerCopy(std::string s) {
    for (auto& c : s)
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

bool verifyPinned(const fs::path& p) {
    std::string hex, err;
    return sha256FileHex(p.string(), hex, err) &&
           hex == ModelManager::defaultSha256();
}

// Extract a JSON string value for `field` from a small request body.
// Keys are ASCII tokens (gsk_...), so escape handling stays minimal
// but correct for \" and \\.
bool extractJsonString(const std::string& body, const std::string& field,
                       std::string& out) {
    const std::string pat = "\"" + field + "\"";
    size_t i = body.find(pat);
    if (i == std::string::npos) return false;
    i = body.find(':', i + pat.size());
    if (i == std::string::npos) return false;
    i = body.find('"', i);
    if (i == std::string::npos) return false;
    ++i;
    out.clear();
    for (; i < body.size(); ++i) {
        char c = body[i];
        if (c == '\\' && i + 1 < body.size()) { out += body[++i]; continue; }
        if (c == '"') return true;
        out += c;
    }
    return false;
}

std::string queryParam(const std::string& pathAndQuery,
                       const std::string& name) {
    size_t q = pathAndQuery.find('?');
    if (q == std::string::npos) return "";
    std::string qs = pathAndQuery.substr(q + 1);
    size_t start = 0;
    while (start < qs.size()) {
        size_t eq = qs.find('=', start);
        size_t amp = qs.find('&', start);
        if (eq == std::string::npos) break;
        if (qs.compare(start, eq - start, name) == 0) {
            size_t end = (amp == std::string::npos) ? qs.size() : amp;
            return qs.substr(eq + 1, end - eq - 1);
        }
        if (amp == std::string::npos) break;
        start = amp + 1;
    }
    return "";
}

std::string makeToken() {
    std::string tok;
    try {
        std::random_device rd;
        const char* hex = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) tok += hex[rd() & 0xF];
        return tok;
    } catch (...) {
        uint64_t x = (uint64_t)std::chrono::steady_clock::now()
                         .time_since_epoch()
                         .count() ^
                     0x9e3779b97f4a7c15ULL;
        const char* hex = "0123456789abcdef";
        for (int i = 0; i < 32; ++i) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            tok += hex[x & 0xF];
        }
        return tok;
    }
}

// ---------------- shared state ----------------

struct App {
    ModelManager mm;
    GroqKeyStore store;
    std::string token;
    std::mutex m;
    std::atomic<bool> stop{false};
    // detection (set by detect thread, then by download worker)
    bool checking = true;
    bool modelReady = false, modelVerified = false;
    std::string modelPathStr;
    bool hasLocal = false, localVerified = false;
    fs::path localPath;
    std::string localSource;
    // download progress
    bool dlBusy = false, dlOk = false;
    double frac = -1;
    uint64_t dlDone = 0, dlTotal = 0;
    std::string dlError;
    // key test
    bool keyBusy = false, keyOk = false;
    std::string keyMessage;
    // voice loop: /api/listen (mic) and /api/command (typed) share one
    // busy slot — only one orchestrated run at a time.
    bool runBusy = false;
    std::string runTranscript, runMessage;
    std::vector<std::string> micDevices;
    std::thread dlThread, keyThread, detectThread, listenThread, cmdThread;
    explicit App(std::string tok)
        : mm(app_paths::modelsDir()), store(app_paths::groqKeyPath()),
          token(std::move(tok)) {}
};

void detectWorker(App* app) {
    try {
        auto found = app->mm.discover();
        bool stdChecked = false, localChecked = false;
        std::lock_guard<std::mutex> lk(app->m);
        for (auto& d : found) {
            const bool want = d.standardLocation ? !stdChecked : !localChecked;
            bool ver = false;
            if (want) {
                if (d.standardLocation) stdChecked = true;
                else localChecked = true;
                ver = verifyPinned(d.path);
            }
            if (d.standardLocation) {
                app->modelReady = true;
                app->modelVerified = ver;
                app->modelPathStr = d.path.string();
            } else if (!app->hasLocal) {
                app->hasLocal = true;
                app->localPath = d.path;
                app->localSource = d.source;
                app->localVerified = ver;
            }
        }
    } catch (...) {
    }
    std::vector<std::string> mics;
    try {
        mics = AudioCapture::listInputDevices();
    } catch (...) {
    }
    std::lock_guard<std::mutex> lk(app->m);
    app->micDevices = std::move(mics);
    app->checking = false;
}

void downloadWorker(App* app) {
    ModelManager::DownloadOptions opts;
    {
        std::lock_guard<std::mutex> lk(app->m);
        if (!app->modelReady && app->hasLocal) {
            opts.url = "file://" + app->localPath.string();
            if (app->localPath.filename().string() ==
                ModelManager::defaultFileName())
                opts.sha256Hex = ModelManager::defaultSha256();
        } else if (app->modelReady) {
            opts.force = true;
        }
    }
    auto prog = [app](double f, uint64_t done, uint64_t total) {
        std::lock_guard<std::mutex> lk(app->m);
        app->frac = f;
        app->dlDone = done;
        app->dlTotal = total;
    };
    ModelManager::DownloadResult res;
    try {
        res = app->mm.download(opts, prog);
    } catch (const std::exception& e) {
        res.ok = false;
        res.error = std::string("unexpected error: ") + e.what();
    } catch (...) {
        res.ok = false;
        res.error = "unexpected error during download";
    }
    std::lock_guard<std::mutex> lk(app->m);
    app->dlBusy = false;
    app->frac = 1.0;
    app->dlOk = res.ok;
    app->dlError = res.ok ? "" : res.error;
    if (res.ok) {
        app->modelReady = true;
        app->modelVerified = res.verified;
        app->modelPathStr = res.path;
        app->hasLocal = false;
    }
}

void keyWorker(App* app, std::string key) {
    KeyValidation v;
    try {
        v = validateGroqKey(key);
    } catch (const std::exception& e) {
        v.formatOk = true;
        v.message = std::string("unexpected error: ") + e.what();
    } catch (...) {
        v.formatOk = true;
        v.message = "unexpected error during key check";
    }
    std::string msg;
    bool ok = false;
    if (v.accepted) {
        std::string err;
        if (app->store.save(key, err)) {
            msg = "✓ Groq accepted this key — saved on this PC.";
            ok = true;
        } else {
            msg = "Key works, but saving failed: " + err;
        }
    } else if (v.tested && v.httpCode >= 400) {
        msg = "✗ Groq rejected this key (HTTP " +
              std::to_string(v.httpCode) +
              "). Copy the complete key and try again.";
    } else if (v.tested) {
        std::string err;
        if (app->store.save(key, err)) {
            msg = "Saved on this PC. (Couldn't reach Groq to verify just "
                  "now — check your connection later.)";
            ok = true;
        } else {
            msg = "✗ " + err;
        }
    } else {
        msg = v.message;
    }
    std::lock_guard<std::mutex> lk(app->m);
    app->keyBusy = false;
    app->keyOk = ok;
    app->keyMessage = msg;
}

// Brain used when no Groq key is configured: the orchestrator's local
// rules can still complete simple commands; anything needing the LLM
// fails with a pointer to Step 2 instead of crashing the run.
class NoKeyBrain : public IBrain {
public:
    Action nextAction(const BrainRequest&) override {
        throw std::runtime_error(
            "No Groq API key saved — add one in Step 2 (local rules can "
            "still handle simple commands)");
    }
};

fs::path modelPathFor(App* app) {
    std::lock_guard<std::mutex> lk(app->m);
    if (app->modelReady && !app->modelPathStr.empty())
        return app->modelPathStr;
    if (app->hasLocal) return app->localPath;
    return app_paths::modelsDir() / app_paths::defaultModelFileName();
}

// One orchestrated run against the real platform agent. Destructive
// and shell actions are declined in this web flow (confirmation would
// need a dedicated prompt surface); everything else executes.
std::string executeTranscript(App* app, const std::string& transcript) {
    Config cfg;
    cfg.learnedRulesPath = app_paths::learnedRulesPath().string();
    Orchestrator orch(cfg);
    auto agent = makePlatformAgent();
    std::unique_ptr<IBrain> brain;
    if (auto key = resolveGroqApiKey(app->store); key && !key->empty()) {
        brain = makeGroqLadder(*key, cfg);
    } else {
        brain = std::make_unique<NoKeyBrain>();
    }
    RunReport rep = orch.run(transcript, *brain, *agent,
                             [](const Action&) { return false; });
    std::string msg;
    if (rep.declined)
        msg = "declined a destructive or shell action (confirmation "
              "required — nothing was executed).";
    else if (rep.completed)
        msg = "done.";
    else
        msg = "not completed.";
    for (auto it = rep.actions.rbegin(); it != rep.actions.rend(); ++it) {
        if (it->type == ActionType::Done && !it->reply.empty()) {
            msg += " " + it->reply;
            break;
        }
    }
    for (auto& n : rep.notes) {
        msg += " ";
        msg += n;
    }
    return msg;
}

void finishRun(App* app, const std::string& transcript,
               const std::string& message) {
    std::lock_guard<std::mutex> lk(app->m);
    app->runBusy = false;
    app->runTranscript = transcript;
    app->runMessage = message;
}

// Mic path: capture until the VAD ends the utterance, transcribe
// locally (ONNX), then orchestrate a real desktop run.
void listenWorker(App* app) {
    std::string transcript, message;
    try {
        AudioCapture cap;
        EnergyVad vad;
        CaptureResult capRes = cap.captureUntilSilence(vad, 15);
        if (!capRes.ok) {
            message = "Microphone: " + capRes.error;
        } else {
            CohereNanoTranscriber stt(modelPathFor(app));
            transcript = stt.transcribe(capRes.samples.data(),
                                         capRes.samples.size(),
                                         capRes.sampleRate);
            if (!transcript.empty())
                message = executeTranscript(app, transcript);
        }
    } catch (const std::exception& e) {
        message = std::string("Error: ") + e.what();
    } catch (...) {
        message = "Error: unexpected failure while listening.";
    }
    finishRun(app, transcript, message);
}

// Typed path (accessibility/testing): same orchestration, no mic/STT.
void commandWorker(App* app, std::string text) {
    std::string message;
    try {
        message = executeTranscript(app, text);
    } catch (const std::exception& e) {
        message = std::string("Error: ") + e.what();
    } catch (...) {
        message = "Error: unexpected failure running command.";
    }
    finishRun(app, text, message);
}

std::string statusJson(App* app) {
    std::string home = app_paths::galileoHome().string();
    auto resolved = resolveGroqApiKey(app->store);
    const char* env = std::getenv("GROQ_API_KEY");
    const bool envSet = env && *env;
    std::lock_guard<std::mutex> lk(app->m);
    std::string o = "{";
    o += "\"checking\":" + std::string(app->checking ? "true" : "false") + ",";
    o += "\"home\":" + jsonStr(home) + ",";
    o += "\"model\":{";
    o += "\"ready\":" + std::string(app->modelReady ? "true" : "false") + ",";
    o += "\"verified\":" + std::string(app->modelVerified ? "true" : "false") + ",";
    o += "\"path\":" + jsonStr(app->modelPathStr) + ",";
    o += "\"found\":" + std::string(app->hasLocal ? "true" : "false") + ",";
    o += "\"foundPath\":" + jsonStr(app->localPath.string()) + ",";
    o += "\"foundSource\":" + jsonStr(app->localSource) + ",";
    o += "\"foundVerified\":" + std::string(app->localVerified ? "true" : "false") + ",";
    o += "\"busy\":" + std::string(app->dlBusy ? "true" : "false") + ",";
    {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.4f", app->frac);
        o += "\"frac\":" + std::string(buf) + ",";
    }
    o += "\"done\":" + std::to_string(app->dlDone) + ",";
    o += "\"total\":" + std::to_string(app->dlTotal) + ",";
    o += "\"error\":" + jsonStr(app->dlError) + ",";
    o += "\"ok\":" + std::string(app->dlOk ? "true" : "false");
    o += "},\"key\":{";
    o += "\"present\":" + std::string(resolved ? "true" : "false") + ",";
    o += "\"masked\":" + jsonStr(resolved ? GroqKeyStore::mask(*resolved) : "") + ",";
    o += "\"source\":" +
         jsonStr(envSet ? "environment variable" : "saved on this PC") + ",";
    o += "\"busy\":" + std::string(app->keyBusy ? "true" : "false") + ",";
    o += "\"ok\":" + std::string(app->keyOk ? "true" : "false") + ",";
    o += "\"message\":" + jsonStr(app->keyMessage);
    o += "},\"listen\":{";
    o += "\"busy\":" + std::string(app->runBusy ? "true" : "false") + ",";
    o += "\"transcript\":" + jsonStr(app->runTranscript) + ",";
    o += "\"message\":" + jsonStr(app->runMessage) + ",";
    o += "\"mics\":[";
    for (size_t i = 0; i < app->micDevices.size(); ++i) {
        if (i) o += ",";
        o += jsonStr(app->micDevices[i]);
    }
    o += "]}}";
    return o;
}

// ---------------- tiny HTTP server ----------------

void closeSock(Sock s) {
#if defined(_WIN32)
    ::closesocket(s);
#else
    ::close(s);
#endif
}

bool sendAll(Sock s, const std::string& data) {
    size_t off = 0;
    while (off < data.size()) {
#if defined(_WIN32)
        int n = ::send(s, data.data() + off, (int)(data.size() - off), 0);
#else
        ssize_t n = ::send(s, data.data() + off, data.size() - off, MSG_NOSIGNAL);
#endif
        if (n <= 0) return false;
        off += (size_t)n;
    }
    return true;
}

void respond(Sock s, int code, const char* contentType, const std::string& body) {
    const char* reason = code == 200 ? "OK" : code == 403 ? "Forbidden"
                                            : code == 404 ? "Not Found"
                                                          : "Error";
    std::string h = "HTTP/1.1 " + std::to_string(code) + " " + reason +
                    "\r\nContent-Type: " + contentType +
                    "\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
    sendAll(s, h);
    sendAll(s, body);
}

struct Request {
    std::string method, path, body;
};

bool readRequest(Sock s, Request& req) {
    std::string buf;
    char chunk[8192];
    size_t headerEnd = std::string::npos;
    while (headerEnd == std::string::npos) {
#if defined(_WIN32)
        int n = ::recv(s, chunk, sizeof(chunk), 0);
#else
        ssize_t n = ::recv(s, chunk, sizeof(chunk), 0);
#endif
        if (n <= 0) return false;
        buf.append(chunk, (size_t)n);
        headerEnd = buf.find("\r\n\r\n");
        if (buf.size() > 65536) return false;
    }
    size_t lineEnd = buf.find("\r\n");
    std::string line = buf.substr(0, lineEnd);
    size_t sp1 = line.find(' ');
    size_t sp2 = sp1 == std::string::npos ? std::string::npos
                                          : line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = line.substr(0, sp1);
    req.path = line.substr(sp1 + 1, sp2 - sp1 - 1);

    // Content-Length (headers from fetch() are canonical case; be lenient)
    std::string lower = toLowerCopy(buf.substr(0, headerEnd));
    size_t clPos = lower.find("content-length:");
    long want = 0;
    if (clPos != std::string::npos)
        want = std::atol(lower.c_str() + clPos + 15);
    std::string body = buf.substr(headerEnd + 4);
    while ((long)body.size() < want) {
#if defined(_WIN32)
        int n = ::recv(s, chunk, sizeof(chunk), 0);
#else
        ssize_t n = ::recv(s, chunk, sizeof(chunk), 0);
#endif
        if (n <= 0) break;
        body.append(chunk, (size_t)n);
    }
    req.body = body;
    return true;
}

void handleClient(App* app, Sock s) {
    Request req;
    if (!readRequest(s, req)) { closeSock(s); return; }
    const std::string pathOnly = req.path.substr(0, req.path.find('?'));
    auto badToken = [&]() {
        respond(s, 403, "application/json", "{\"error\":\"bad token\"}");
    };
    const bool tokenOk = queryParam(req.path, "t") == app->token;
    if (pathOnly == "/") {
        respond(s, 200, "text/html; charset=utf-8", kHtml);
    } else if (pathOnly.rfind("/api/", 0) == 0 && !tokenOk) {
        badToken();
    } else if (pathOnly == "/api/status") {
        respond(s, 200, "application/json", statusJson(app));
    } else if (pathOnly == "/api/download" && req.method == "POST") {
        bool busy;
        {
            std::lock_guard<std::mutex> lk(app->m);
            busy = app->dlBusy;
            if (!busy) {
                app->dlBusy = true;
                app->dlOk = false;
                app->dlError.clear();
                app->frac = -1;
            }
        }
        if (!busy) {
            if (app->dlThread.joinable()) app->dlThread.join();
            app->dlThread = std::thread(downloadWorker, app);
        }
        respond(s, 200, "application/json", "{\"started\":true}");
    } else if (pathOnly == "/api/key" && req.method == "POST") {
        std::string key;
        extractJsonString(req.body, "key", key);
        bool busy;
        {
            std::lock_guard<std::mutex> lk(app->m);
            busy = app->keyBusy;
            if (!busy) {
                app->keyBusy = true;
                app->keyOk = false;
                app->keyMessage.clear();
            }
        }
        if (!busy) {
            if (app->keyThread.joinable()) app->keyThread.join();
            app->keyThread = std::thread(keyWorker, app, key);
        }
        respond(s, 200, "application/json", "{\"started\":true}");
    } else if (pathOnly == "/api/demo" && req.method == "POST") {
        std::string log;
        try {
            log = runEmbeddedDemo();
        } catch (const std::exception& e) {
            log = std::string("Demo hit an error: ") + e.what();
        } catch (...) {
            log = "Demo hit an unexpected error.";
        }
        respond(s, 200, "application/json",
                "{\"log\":" + jsonStr(log) + "}");
    } else if (pathOnly == "/api/listen" && req.method == "POST") {
        bool busy;
        {
            std::lock_guard<std::mutex> lk(app->m);
            busy = app->runBusy;
            if (!busy) {
                app->runBusy = true;
                app->runTranscript.clear();
                app->runMessage = "Listening — speak a command…";
            }
        }
        if (!busy) {
            if (app->listenThread.joinable()) app->listenThread.join();
            app->listenThread = std::thread(listenWorker, app);
        }
        respond(s, 200, "application/json", "{\"started\":true}");
    } else if (pathOnly == "/api/command" && req.method == "POST") {
        std::string text;
        extractJsonString(req.body, "text", text);
        if (text.empty()) {
            respond(s, 200, "application/json",
                    "{\"error\":\"empty command\"}");
        } else {
            bool busy;
            {
                std::lock_guard<std::mutex> lk(app->m);
                busy = app->runBusy;
                if (!busy) {
                    app->runBusy = true;
                    app->runTranscript.clear();
                    app->runMessage = "Running…";
                }
            }
            if (!busy) {
                if (app->cmdThread.joinable()) app->cmdThread.join();
                app->cmdThread = std::thread(commandWorker, app, text);
            }
            respond(s, 200, "application/json", "{\"started\":true}");
        }
    } else if (pathOnly == "/api/shutdown" && req.method == "POST") {
        respond(s, 200, "application/json", "{\"bye\":true}");
        app->stop = true;
    } else {
        respond(s, 404, "application/json", "{\"error\":\"not found\"}");
    }
    closeSock(s);
}

void openBrowser(const std::string& url) {
#if defined(_WIN32)
    std::wstring w;
    w.reserve(url.size());
    for (char c : url) w += (wchar_t)(unsigned char)c;
    ::ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr,
                    SW_SHOWNORMAL);
#elif defined(__APPLE__)
    std::string cmd = "open \"" + url + "\" >/dev/null 2>&1 &";
    std::system(cmd.c_str());
#else
    std::string cmd = "xdg-open \"" + url + "\" >/dev/null 2>&1 &";
    std::system(cmd.c_str());
#endif
}

}  // namespace

int realMain() {
#if defined(_WIN32)
    WSADATA wsa{};
    if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#endif
    // Heap-allocated and intentionally leaked: worker threads may
    // briefly outlive it during shutdown joins.
    App* app = new App(makeToken());

    Sock listenFd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenFd == kInvalidSock) return 1;
#if defined(_WIN32)
    BOOL yes = TRUE;
    ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes,
                 sizeof(yes));
#else
    int yes = 1;
    ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::htonl(0x7f000001);  // 127.0.0.1 only
    addr.sin_port = 0;                           // ephemeral
    if (::bind(listenFd, (sockaddr*)&addr, sizeof(addr)) != 0 ||
        ::listen(listenFd, 16) != 0) {
        closeSock(listenFd);
        return 1;
    }
    sockaddr_in bound{};
    socklen_t blen = sizeof(bound);
    ::getsockname(listenFd, (sockaddr*)&bound, &blen);
    const int port = ::ntohs(bound.sin_port);
    const std::string url = "http://127.0.0.1:" + std::to_string(port) +
                            "/?t=" + app->token;

    std::printf("GalileoX1 is running.\nOpen this URL in your browser:\n  %s\n", url.c_str());
    std::fflush(stdout);
    {
        // Also leave the URL in the config folder as a fallback.
        std::ofstream out(app_paths::galileoHome() / "open-this-url.txt");
        out << url << "\n";
    }
    openBrowser(url);

    app->detectThread = std::thread(detectWorker, app);
    while (!app->stop) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(listenFd, &rfds);
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 250000;
        int r = ::select((int)(listenFd + 1), &rfds, nullptr, nullptr, &tv);
        if (r > 0 && FD_ISSET(listenFd, &rfds)) {
            Sock c = ::accept(listenFd, nullptr, nullptr);
            if (c != kInvalidSock) {
#if defined(_WIN32)
                DWORD timeoutMs = 5000;
                ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char*)&timeoutMs,
                             sizeof(timeoutMs));
#else
                timeval rtv{};
                rtv.tv_sec = 5;
                ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
#endif
                handleClient(app, c);
            }
        }
    }
    closeSock(listenFd);
    if (app->detectThread.joinable()) app->detectThread.join();
    if (app->dlThread.joinable()) app->dlThread.join();
    if (app->keyThread.joinable()) app->keyThread.join();
    if (app->listenThread.joinable()) app->listenThread.join();
    if (app->cmdThread.joinable()) app->cmdThread.join();
#if defined(_WIN32)
    ::WSACleanup();
#endif
    return 0;
}

#if defined(_WIN32)
#ifndef UNICODE
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) { return realMain(); }
#else
int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) { return realMain(); }
#endif
#else
int main() { return realMain(); }
#endif
