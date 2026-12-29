// Windows IOsAgent — real implementation (M2, docs/PLAN.md §5).
//
//   Snapshot: IUIAutomation (CoCreateInstance CLSID_CUIAutomation) ->
//     ElementFromHandle(GetForegroundWindow()) -> recursive child walk
//     keeping control elements that are enabled and on-screen; UIA
//     ControlType ids map to the normalised role vocabulary in
//     types.hpp; names/values/geometry come from Current* properties
//     and the Value pattern. Elements are cached by snapshot id for
//     click/type; a dead cached element fails loudly ("stale") so the
//     orchestrator re-snapshots and re-resolves by fingerprint.
//   Click:  InvokePattern when available, else SendInput mouse at the
//     element centre.
//   Type:   ValuePattern::SetValue when available, else focus +
//     SendInput KEYEVENTF_UNICODE.
//   Scroll: SendInput MOUSEEVENTF_WHEEL. Shortcut: SendInput chord.
//   OpenUrl: ShellExecuteW. Shell: powershell -EncodedCommand
//     (fire-and-forget; quoting-proof).
// COM runs in the multithreaded apartment so the agent is safe to call
// from the app's worker thread. Compiled only on Windows.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define INITGUID
#include <windows.h>
#include <shellapi.h>
#include <uiautomation.h>

#include "galileo/os_agent.hpp"
#include "galileo/platform_os.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace galileo {
namespace {

// RAII COM init for the multithreaded apartment. Tolerates an existing
// apartment of another flavour (RPC_E_CHANGED_MODE) without failing.
struct ComGuard {
    bool inited = false;
    ComGuard() {
        HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        inited = SUCCEEDED(hr);
    }
    ~ComGuard() {
        if (inited) ::CoUninitialize();
    }
    ComGuard(const ComGuard&) = delete;
    ComGuard& operator=(const ComGuard&) = delete;
};

std::string narrowUtf8(const BSTR& b) {
    if (!b) return {};
    const int len = ::SysStringLen(b);
    if (len <= 0) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, b, len, nullptr, 0,
                                        nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    if (::WideCharToMultiByte(CP_UTF8, 0, b, len, &s[0], n, nullptr, nullptr) != n)
        return {};
    return s;
}

std::wstring widenUtf8(const std::string& s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(),
                                        nullptr, 0);
    if (n <= 0) return {};
    std::wstring w((size_t)n, L'\0');
    if (::MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n) != n)
        return {};
    return w;
}

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// UIA ControlType -> normalised role (types.hpp interactive vocabulary).
// Returns nullptr for non-interactive/container types (skipped).
const char* roleForControlType(int ct) {
    switch (ct) {
        case UIA_ButtonControlTypeId: return "button";
        case UIA_EditControlTypeId: return "textbox";
        case UIA_HyperlinkControlTypeId: return "link";
        case UIA_CheckBoxControlTypeId: return "checkbox";
        case UIA_ComboBoxControlTypeId: return "combobox";
        case UIA_MenuItemControlTypeId: return "menuitem";
        case UIA_RadioButtonControlTypeId: return "radio";
        case UIA_TabItemControlTypeId: return "tab";
        case UIA_SliderControlTypeId: return "slider";
        default: return nullptr;
    }
}

bool looksDestructive(const std::string& nameLower) {
    static const char* kWords[] = {"delete", "remove", "erase", "pay",
                                   "send",   "checkout", "place order",
                                   "buy now", "purchase"};
    for (const char* w : kWords)
        if (nameLower.find(w) != std::string::npos) return true;
    return false;
}

std::string windowTitleUtf8(HWND hwnd) {
    if (!hwnd) return {};
    const int len = ::GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring w((size_t)len, L'\0');
    const int got = ::GetWindowTextW(hwnd, &w[0], len + 1);
    if (got <= 0) return {};
    w.resize((size_t)got);
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(),
                                        nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n,
                          nullptr, nullptr);
    return s;
}

// Process image basename (no extension) for a pid; "" on failure.
std::string processNameForPid(DWORD pid) {
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH];
    DWORD size = MAX_PATH;
    std::string out;
    if (::QueryFullProcessImageNameW(h, 0, buf, &size) && size > 0) {
        std::wstring path(buf, size);
        size_t slash = path.find_last_of(L"\\/");
        std::wstring file = slash == std::wstring::npos ? path : path.substr(slash + 1);
        size_t dot = file.find_last_of(L'.');
        if (dot != std::wstring::npos) file = file.substr(0, dot);
        const int n = ::WideCharToMultiByte(CP_UTF8, 0, file.data(),
                                            (int)file.size(), nullptr, 0,
                                            nullptr, nullptr);
        if (n > 0) {
            out.assign((size_t)n, '\0');
            ::WideCharToMultiByte(CP_UTF8, 0, file.data(), (int)file.size(),
                                  &out[0], n, nullptr, nullptr);
        }
    }
    ::CloseHandle(h);
    return out;
}

bool sendInputs(INPUT* in, UINT count) {
    return ::SendInput(count, in, sizeof(INPUT)) == count;
}

bool mouseClickAt(int x, int y) {
    if (!::SetCursorPos(x, y)) return false;
    INPUT in[2]{};
    in[0].type = INPUT_MOUSE;
    in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
    in[1].type = INPUT_MOUSE;
    in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    return sendInputs(in, 2);
}

void releaseAllElements(std::unordered_map<uint32_t, IUIAutomationElement*>& m) {
    for (auto& kv : m) kv.second->Release();
    m.clear();
}

// Find a cached element by snapshot id.
IUIAutomationElement* cachedElement(
    const std::unordered_map<uint32_t, IUIAutomationElement*>& m, uint32_t id) {
    auto it = m.find(id);
    return it == m.end() ? nullptr : it->second;
}

// Refresh the rect of a cached element (false when the element is gone).
bool elementRect(IUIAutomationElement* el, RECT& r) {
    return SUCCEEDED(el->get_CurrentBoundingRectangle(&r)) && r.right > r.left &&
           r.bottom > r.top;
}

int vkForKey(const std::string& raw, bool& known) {
    known = true;
    const std::string k = lowerAscii(raw);
    if (k == "ctrl" || k == "control") return VK_CONTROL;
    if (k == "alt") return VK_MENU;
    if (k == "shift") return VK_SHIFT;
    if (k == "win" || k == "windows" || k == "cmd" || k == "command" ||
        k == "meta" || k == "super")
        return VK_LWIN;
    if (k == "enter" || k == "return") return VK_RETURN;
    if (k == "esc" || k == "escape") return VK_ESCAPE;
    if (k == "tab") return VK_TAB;
    if (k == "space") return VK_SPACE;
    if (k == "backspace") return VK_BACK;
    if (k == "delete" || k == "del") return VK_DELETE;
    if (k == "up") return VK_UP;
    if (k == "down") return VK_DOWN;
    if (k == "left") return VK_LEFT;
    if (k == "right") return VK_RIGHT;
    if (k == "home") return VK_HOME;
    if (k == "end") return VK_END;
    if (k == "pageup") return VK_PRIOR;
    if (k == "pagedown") return VK_NEXT;
    if (k.size() == 2 && k[0] == 'f' && std::isdigit((unsigned char)k[1])) {
        int n = k[1] - '0';
        if (n >= 1 && n <= 9) return VK_F1 + (n - 1);
    }
    if (k.size() == 3 && k[0] == 'f' && std::isdigit((unsigned char)k[1]) &&
        std::isdigit((unsigned char)k[2])) {
        int n = (k[1] - '0') * 10 + (k[2] - '0');
        if (n >= 1 && n <= 12) return VK_F1 + (n - 1);
    }
    if (k.size() == 1 && (std::isalnum((unsigned char)k[0]) || k[0] == ' '))
        return (int)std::toupper((unsigned char)k[0]);
    known = false;
    return 0;
}

std::string base64Encode(const std::vector<unsigned char>& data) {
    static const char* kTab =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
        const unsigned b0 = data[i];
        const unsigned b1 = i + 1 < data.size() ? data[i + 1] : 0;
        const unsigned b2 = i + 2 < data.size() ? data[i + 2] : 0;
        out += kTab[b0 >> 2];
        out += kTab[((b0 & 3) << 4) | (b1 >> 4)];
        out += (i + 1 < data.size()) ? kTab[((b1 & 15) << 2) | (b2 >> 6)] : '=';
        out += (i + 2 < data.size()) ? kTab[b2 & 63] : '=';
    }
    return out;
}

class WindowsOsAgent : public IOsAgent {
public:
    ~WindowsOsAgent() override {
        std::lock_guard<std::mutex> lk(m_);
        releaseAllElements(elements_);
        if (automation_) automation_->Release();
    }

    UiSnapshot snapshot() const override {
        ComGuard com;
        std::lock_guard<std::mutex> lk(m_);
        UiSnapshot snap;
        HWND fg = ::GetForegroundWindow();
        lastForeground_ = fg;
        if (!fg || !ensureAutomationLocked()) return snap;  // empty, loud upstream
        snap.app = foregroundAppLocked(fg);
        snap.windowTitle = windowTitleUtf8(fg);
        IUIAutomationElement* root = nullptr;
        if (FAILED(automation_->ElementFromHandle(fg, &root)) || !root)
            return snap;
        releaseAllElements(elements_);
        uint32_t nextId = 1;
        walkLocked(root, 0, snap, nextId);
        root->Release();
        snap.generation = gen_.load();
        return snap;
    }

    uint64_t generation() const override {
        HWND fg = ::GetForegroundWindow();
        if (fg != lastForeground_) {
            lastForeground_ = fg;
            ++gen_;
        }
        return gen_.load();
    }

    std::string foregroundApp() const override {
        std::lock_guard<std::mutex> lk(m_);
        lastForeground_ = ::GetForegroundWindow();
        return foregroundAppLocked(lastForeground_);
    }

    ExecResult click(uint32_t id) override {
        ComGuard com;
        std::lock_guard<std::mutex> lk(m_);
        IUIAutomationElement* el = cachedElement(elements_, id);
        if (!el)
            return ExecResult::fail("stale id: no cached element #" +
                                    std::to_string(id) +
                                    " (take a fresh snapshot)");
        // Invoke pattern first.
        IUnknown* unk = nullptr;
        if (SUCCEEDED(el->GetCurrentPattern(UIA_InvokePatternId, &unk)) && unk) {
            IUIAutomationInvokePattern* inv = nullptr;
            HRESULT hr = unk->QueryInterface(IID_IUIAutomationInvokePattern,
                                             (void**)&inv);
            unk->Release();
            if (SUCCEEDED(hr) && inv) {
                hr = inv->Invoke();
                inv->Release();
                if (SUCCEEDED(hr)) {
                    ++gen_;
                    return ExecResult::success();
                }
            }
        }
        // Fallback: physical mouse click at the element centre.
        RECT r{};
        if (!elementRect(el, r))
            return ExecResult::fail("stale element #" + std::to_string(id) +
                                    ": no on-screen rectangle (re-snapshot)");
        if (!mouseClickAt((r.left + r.right) / 2, (r.top + r.bottom) / 2))
            return ExecResult::fail("mouse click failed (SendInput)");
        ++gen_;
        return ExecResult::success();
    }

    ExecResult typeInto(uint32_t id, const std::string& text) override {
        ComGuard com;
        std::lock_guard<std::mutex> lk(m_);
        IUIAutomationElement* el = cachedElement(elements_, id);
        if (!el)
            return ExecResult::fail("stale id: no cached element #" +
                                    std::to_string(id) +
                                    " (take a fresh snapshot)");
        const std::wstring wtext = widenUtf8(text);
        // Value pattern first.
        IUnknown* unk = nullptr;
        if (SUCCEEDED(el->GetCurrentPattern(UIA_ValuePatternId, &unk)) && unk) {
            IUIAutomationValuePattern* val = nullptr;
            HRESULT hr = unk->QueryInterface(IID_IUIAutomationValuePattern,
                                             (void**)&val);
            unk->Release();
            if (SUCCEEDED(hr) && val) {
                BSTR b = ::SysAllocStringLen(wtext.data(), (UINT)wtext.size());
                hr = b ? val->SetValue(b) : E_OUTOFMEMORY;
                if (b) ::SysFreeString(b);
                val->Release();
                if (SUCCEEDED(hr)) {
                    ++gen_;
                    return ExecResult::success();
                }
            }
        }
        // Fallback: focus the element and type with SendInput unicode.
        RECT r{};
        if (!elementRect(el, r))
            return ExecResult::fail("stale element #" + std::to_string(id) +
                                    ": no on-screen rectangle (re-snapshot)");
        if (!mouseClickAt((r.left + r.right) / 2, (r.top + r.bottom) / 2))
            return ExecResult::fail("could not focus element for typing");
        for (wchar_t ch : wtext) {
            INPUT in[2]{};
            in[0].type = INPUT_KEYBOARD;
            in[0].ki.wVk = 0;
            in[0].ki.wScan = (WORD)ch;
            in[0].ki.dwFlags = KEYEVENTF_UNICODE;
            in[1] = in[0];
            in[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            if (!sendInputs(in, 2))
                return ExecResult::fail("SendInput typing failed");
        }
        ++gen_;
        return ExecResult::success();
    }

    ExecResult scroll(ScrollDir dir, int amount) override {
        ComGuard com;
        const int units = amount > 0 ? amount : 1;
        const int delta = units * (int)WHEEL_DELTA *
                          (dir == ScrollDir::Up ? 1 : -1);
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
        in.mi.mouseData = (DWORD)delta;
        if (!sendInputs(&in, 1))
            return ExecResult::fail("wheel scroll failed (SendInput)");
        ++gen_;
        return ExecResult::success();
    }

    ExecResult shortcut(const std::vector<std::string>& keys) override {
        ComGuard com;
        if (keys.empty()) return ExecResult::fail("empty shortcut");
        std::vector<WORD> vks;
        for (const auto& k : keys) {
            bool known = false;
            int vk = vkForKey(k, known);
            if (!known)
                return ExecResult::fail("unknown key in shortcut: '" + k + "'");
            vks.push_back((WORD)vk);
        }
        std::vector<INPUT> seq;
        seq.reserve(vks.size() * 2);
        auto keyIn = [](WORD vk, bool up) {
            INPUT in{};
            in.type = INPUT_KEYBOARD;
            in.ki.wVk = vk;
            in.ki.dwFlags = up ? KEYEVENTF_KEYUP : 0;
            return in;
        };
        for (WORD vk : vks) seq.push_back(keyIn(vk, false));
        for (auto it = vks.rbegin(); it != vks.rend(); ++it)
            seq.push_back(keyIn(*it, true));
        if (!sendInputs(seq.data(), (UINT)seq.size()))
            return ExecResult::fail("SendInput shortcut failed");
        ++gen_;
        return ExecResult::success();
    }

    ExecResult openUrl(const std::string& url) override {
        ComGuard com;
        const std::wstring wurl = widenUtf8(url);
        HINSTANCE h = ::ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr,
                                      nullptr, SW_SHOWNORMAL);
        if ((INT_PTR)h <= 32)
            return ExecResult::fail("ShellExecute(open_url) failed with code " +
                                    std::to_string((INT_PTR)h));
        ++gen_;
        return ExecResult::success();
    }

    ExecResult shell(const std::string& cmd) override {
        ComGuard com;
        // powershell -EncodedCommand (UTF-16LE, base64) makes quoting a
        // non-issue. Fire-and-forget: the orchestrator verifies effects
        // via generation/snapshot, exactly like openUrl.
        const std::wstring wcmd = widenUtf8(cmd);
        std::vector<unsigned char> bytes;
        bytes.reserve(wcmd.size() * 2 + 2);
        for (wchar_t c : wcmd) {
            bytes.push_back((unsigned char)(c & 0xFF));
            bytes.push_back((unsigned char)((c >> 8) & 0xFF));
        }
        bytes.push_back(0);
        bytes.push_back(0);
        const std::string b64 = base64Encode(bytes);
        std::wstring line = L"powershell.exe -NoProfile -NonInteractive "
                            L"-EncodedCommand ";
        line += widenUtf8(b64);
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        if (!::CreateProcessW(nullptr, &line[0], nullptr, nullptr, FALSE,
                              CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
            return ExecResult::fail("CreateProcess(powershell) failed, error " +
                                    std::to_string(::GetLastError()));
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        ++gen_;
        return ExecResult::success();
    }

private:
    bool ensureAutomationLocked() const {
        if (automation_) return true;
        HRESULT hr = ::CoCreateInstance(CLSID_CUIAutomation, nullptr,
                                        CLSCTX_INPROC_SERVER,
                                        IID_IUIAutomation,
                                        (void**)&automation_);
        return SUCCEEDED(hr) && automation_ != nullptr;
    }

    std::string foregroundAppLocked(HWND fg) const {
        if (!fg) return {};
        DWORD pid = 0;
        ::GetWindowThreadProcessId(fg, &pid);
        return pid ? processNameForPid(pid) : std::string();
    }

    void walkLocked(IUIAutomationElement* el, int depth, UiSnapshot& snap,
                    uint32_t& nextId) const {
        constexpr int kMaxDepth = 40;
        constexpr size_t kMaxNodes = 400;
        if (!el || depth > kMaxDepth || snap.nodes.size() >= kMaxNodes) return;

        CONTROLTYPEID ct = 0;
        const char* role = nullptr;
        if (SUCCEEDED(el->get_CurrentControlType(&ct)))
            role = roleForControlType((int)ct);
        if (role) {
            // Property-based reads: identical in the MSVC SDK and in
            // mingw/wine headers (whose get_CurrentIs* signatures differ).
            bool enabled = true, offscreen = false;
            {
                VARIANT v{};
                if (SUCCEEDED(el->GetCurrentPropertyValue(
                        UIA_IsEnabledPropertyId, &v))) {
                    if (v.vt == VT_BOOL) enabled = v.boolVal != VARIANT_FALSE;
                    ::VariantClear(&v);
                }
                if (SUCCEEDED(el->GetCurrentPropertyValue(
                        UIA_IsOffscreenPropertyId, &v))) {
                    if (v.vt == VT_BOOL) offscreen = v.boolVal != VARIANT_FALSE;
                    ::VariantClear(&v);
                }
            }
            RECT r{};
            const bool hasRect = elementRect(el, r);
            if (enabled && !offscreen && hasRect) {
                UiNode n;
                n.id = nextId++;
                n.role = role;
                BSTR name = nullptr;
                if (SUCCEEDED(el->get_CurrentName(&name)) && name) {
                    n.name = narrowUtf8(name);
                    ::SysFreeString(name);
                }
                const std::string nameLower = lowerAscii(n.name);
                n.destructive = looksDestructive(nameLower);
                n.x = r.left;
                n.y = r.top;
                n.w = r.right - r.left;
                n.h = r.bottom - r.top;
                // Value pattern (text currently in the field).
                IUnknown* unk = nullptr;
                if (SUCCEEDED(el->GetCurrentPattern(UIA_ValuePatternId, &unk)) &&
                    unk) {
                    IUIAutomationValuePattern* val = nullptr;
                    if (SUCCEEDED(unk->QueryInterface(
                            IID_IUIAutomationValuePattern, (void**)&val)) &&
                        val) {
                        BSTR bv = nullptr;
                        if (SUCCEEDED(val->get_CurrentValue(&bv)) && bv) {
                            n.value = narrowUtf8(bv);
                            ::SysFreeString(bv);
                        }
                        val->Release();
                    }
                    unk->Release();
                }
                el->AddRef();
                elements_[n.id] = el;
                snap.nodes.push_back(std::move(n));
            }
        }

        IUIAutomationElementArray* kids = nullptr;
        {
            IUIAutomationCondition* cond = nullptr;
            if (SUCCEEDED(automation_->CreateTrueCondition(&cond)) && cond) {
                el->FindAll(TreeScope_Children, cond, &kids);
                cond->Release();
            }
        }
        if (!kids) return;
        int len = 0;
        kids->get_Length(&len);
        for (int i = 0; i < len; ++i) {
            IUIAutomationElement* child = nullptr;
            if (SUCCEEDED(kids->GetElement(i, &child)) && child) {
                walkLocked(child, depth + 1, snap, nextId);
                child->Release();
            }
            if (snap.nodes.size() >= kMaxNodes) break;
        }
        kids->Release();
    }

    mutable std::mutex m_;
    mutable IUIAutomation* automation_ = nullptr;
    mutable std::unordered_map<uint32_t, IUIAutomationElement*> elements_;
    mutable std::atomic<uint64_t> gen_{0};
    mutable HWND lastForeground_ = nullptr;
};

}  // namespace

std::unique_ptr<IOsAgent> makePlatformAgent() {
    return std::make_unique<WindowsOsAgent>();
}
}  // namespace galileo
#endif
