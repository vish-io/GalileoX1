// macOS IOsAgent — real implementation (M3, docs/PLAN.md §5).
//
// Pure C APIs (no Objective-C needed):
//   Gate: AXIsProcessTrusted() — actions fail closed with a message
//     pointing at System Settings -> Privacy & Security ->
//     Accessibility; snapshot() throws the same guidance (the app's
//     worker surfaces it verbatim).
//   Snapshot: AXUIElementCreateSystemWideElement() ->
//     kAXFocusedApplicationAttribute -> recursive kAXChildrenAttribute
//     walk keeping interactive roles (AXButton, AXTextField/AXTextArea,
//     AXLink, AXCheckBox, AXRadioButton, AXMenuItem, AXPopUpButton,
//     AXSlider); name from AXTitle/AXDescription/AXValue, geometry
//     from AXPosition/AXSize. Elements cached (CFRetain) by snapshot id.
//   Click:  AXUIElementPerformAction(kAXPressAction), fallback CGEvent
//     mouse at element centre. Type: SetAttributeValue(kAXValue),
//     fallback focus + CGEvent unicode keyboard events.
//   Scroll: CGEvent scroll wheel. Shortcut: CGEvent chord (Cmd flags).
//   OpenUrl: LSOpenCFURLRef. Shell: /bin/zsh -lc (detached waiter).
// Compiled only on macOS (see Makefile/CMakeLists platform selection).
// NOTE: this file cannot be compile-checked in the Linux sandbox (no
// macOS SDK); it is verified by CI's macOS job. APIs used are the
// long-stable C surface of ApplicationServices/CoreServices.
#ifdef __APPLE__
#include <ApplicationServices/ApplicationServices.h>
#include <CoreServices/CoreServices.h>
#include <libproc.h>
#include <sys/wait.h>
#include <unistd.h>

#include "galileo/os_agent.hpp"
#include "galileo/platform_os.hpp"

#include <atomic>
#include <cctype>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace galileo {
namespace {

const char* kUntrustedMsg =
    "macOS Accessibility permission not granted to GalileoX1. Enable it "
    "in System Settings -> Privacy & Security -> Accessibility, then "
    "retry.";

struct CfRelease {
    void operator()(CFTypeRef p) const {
        if (p) CFRelease(p);
    }
};
template <typename T>
using CfPtr = std::unique_ptr<T, CfRelease>;

std::string cfStringToUtf8(CFStringRef s) {
    if (!s) return {};
    const char* fast = CFStringGetCStringPtr(s, kCFStringEncodingUTF8);
    if (fast) return std::string(fast);
    char buf[1024];
    if (CFStringGetCString(s, buf, sizeof(buf), kCFStringEncodingUTF8))
        return std::string(buf);
    const CFIndex len = CFStringGetLength(s);
    if (len <= 0) return {};
    std::vector<char> tmp((size_t)len * 3 + 1);
    CFIndex used = 0;
    CFStringGetBytes(s, CFRangeMake(0, len), kCFStringEncodingUTF8, 0,
                     false, (UInt8*)tmp.data(), tmp.size() - 1, &used);
    return std::string(tmp.data(), (size_t)used);
}

CFStringRef cfCopyStringAttr(AXUIElementRef el, CFStringRef attr) {
    CFTypeRef v = nullptr;
    if (AXUIElementCopyAttributeValue(el, attr, &v) != kAXErrorSuccess || !v)
        return nullptr;
    if (CFGetTypeID(v) != CFStringGetTypeID()) {
        CFRelease(v);
        return nullptr;
    }
    return (CFStringRef)v;  // caller releases
}

std::string stringAttr(AXUIElementRef el, CFStringRef attr) {
    CFStringRef s = cfCopyStringAttr(el, attr);
    if (!s) return {};
    std::string out = cfStringToUtf8(s);
    CFRelease(s);
    return out;
}

bool boolAttr(AXUIElementRef el, CFStringRef attr, bool dflt) {
    CFTypeRef v = nullptr;
    if (AXUIElementCopyAttributeValue(el, attr, &v) != kAXErrorSuccess || !v)
        return dflt;
    bool out = dflt;
    if (CFGetTypeID(v) == CFBooleanGetTypeID())
        out = CFBooleanGetValue((CFBooleanRef)v);
    CFRelease(v);
    return out;
}

bool pointSizeAttr(AXUIElementRef el, CGPoint& pos, CGSize& size) {
    bool ok = false;
    CFTypeRef v = nullptr;
    if (AXUIElementCopyAttributeValue(el, kAXPositionAttribute, &v) ==
            kAXErrorSuccess &&
        v && CFGetTypeID(v) == AXValueGetTypeID() &&
        AXValueGetType((AXValueRef)v) == kAXValueCGPointType) {
        ok = AXValueGetValue((AXValueRef)v, kAXValueCGPointType, &pos);
    }
    if (v) CFRelease(v);
    v = nullptr;
    if (AXUIElementCopyAttributeValue(el, kAXSizeAttribute, &v) ==
            kAXErrorSuccess &&
        v && CFGetTypeID(v) == AXValueGetTypeID() &&
        AXValueGetType((AXValueRef)v) == kAXValueCGSizeType) {
        ok = AXValueGetValue((AXValueRef)v, kAXValueCGSizeType, &size) && ok;
    }
    if (v) CFRelease(v);
    return ok;
}

// AX role (string value) -> normalised role; "" = not interactive.
const char* normalizedRole(const std::string& axRole) {
    if (axRole == "AXButton") return "button";
    if (axRole == "AXTextField" || axRole == "AXTextArea" ||
        axRole == "AXSecureTextField")
        return "textbox";
    if (axRole == "AXLink") return "link";
    if (axRole == "AXCheckBox") return "checkbox";
    if (axRole == "AXRadioButton") return "radio";
    if (axRole == "AXMenuItem") return "menuitem";
    if (axRole == "AXPopUpButton") return "combobox";
    if (axRole == "AXSlider") return "slider";
    return "";
}

std::string lowerAscii(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool looksDestructive(const std::string& nameLower) {
    static const char* kWords[] = {"delete", "remove", "erase", "pay",
                                   "send",   "checkout", "place order",
                                   "buy now", "purchase"};
    for (const char* w : kWords)
        if (nameLower.find(w) != std::string::npos) return true;
    return false;
}

std::string axErrorText(AXError e) {
    switch (e) {
        case kAXErrorSuccess: return "success";
        case kAXErrorInvalidUIElement: return "stale element (invalid UI element)";
        case kAXErrorAttributeUnsupported: return "attribute unsupported by element";
        case kAXErrorActionUnsupported: return "action unsupported by element";
        case kAXErrorNotificationUnsupported: return "notification unsupported";
        case kAXErrorNotImplemented: return "not implemented";
        case kAXErrorCannotComplete: return "cannot complete";
        case kAXErrorInvalidUIElementObserver: return "invalid observer";
        case kAXErrorAPIDisabled: return std::string(kUntrustedMsg);
        default: return "AXError " + std::to_string((int)e);
    }
}

// macOS virtual keycodes (ANSI hardware layout — stable constants, so
// this file needs no Carbon/HIToolbox headers). -1 = unknown.
int keycodeFor(const std::string& rawKey, bool& isModifier,
               CGEventFlags& modFlag) {
    isModifier = false;
    modFlag = 0;
    const std::string k = lowerAscii(rawKey);
    if (k == "cmd" || k == "command" || k == "meta" || k == "super" ||
        k == "win") {
        isModifier = true; modFlag = kCGEventFlagMaskCommand; return 55;
    }
    if (k == "ctrl" || k == "control") {
        isModifier = true; modFlag = kCGEventFlagMaskControl; return 59;
    }
    if (k == "alt" || k == "option") {
        isModifier = true; modFlag = kCGEventFlagMaskAlternate; return 58;
    }
    if (k == "shift") {
        isModifier = true; modFlag = kCGEventFlagMaskShift; return 56;
    }
    struct Entry { const char* name; int code; };
    static const Entry kTable[] = {
        {"a", 0}, {"s", 1}, {"d", 2}, {"f", 3}, {"h", 4}, {"g", 5},
        {"z", 6}, {"x", 7}, {"c", 8}, {"v", 9}, {"b", 11}, {"q", 12},
        {"w", 13}, {"e", 14}, {"r", 15}, {"y", 16}, {"t", 17},
        {"1", 18}, {"2", 19}, {"3", 20}, {"4", 21}, {"5", 23}, {"6", 22},
        {"7", 26}, {"8", 28}, {"9", 25}, {"0", 29},
        {"return", 36}, {"enter", 36}, {"tab", 48}, {"space", 49},
        {"delete", 51}, {"esc", 53}, {"escape", 53}, {"f1", 122},
        {"f2", 120}, {"f3", 99}, {"f4", 118}, {"f5", 96}, {"f6", 97},
        {"f7", 98}, {"f8", 100}, {"f9", 101}, {"f10", 109}, {"f11", 103},
        {"f12", 111}, {"home", 115}, {"pageup", 116}, {"forwarddelete", 117},
        {"end", 119}, {"pagedown", 121}, {"left", 123}, {"right", 124},
        {"down", 125}, {"up", 126}, {"-", 27}, {"=", 24}, {"[", 33},
        {"]", 30}, {";", 41}, {"'", 39}, {"`", 50}, {",", 43},
        {".", 47}, {"/", 44}, {"\\", 42},
    };
    for (const auto& e : kTable)
        if (k == e.name) return e.code;
    return -1;
}

bool postMouseClick(CGPoint center) {
    CGEventRef down = CGEventCreateMouseEvent(
        nullptr, kCGEventLeftMouseDown, center, kCGMouseButtonLeft);
    CGEventRef up = CGEventCreateMouseEvent(
        nullptr, kCGEventLeftMouseUp, center, kCGMouseButtonLeft);
    if (!down || !up) {
        if (down) CFRelease(down);
        if (up) CFRelease(up);
        return false;
    }
    CGEventPost(kCGHIDEventTap, down);
    CGEventPost(kCGHIDEventTap, up);
    CFRelease(down);
    CFRelease(up);
    return true;
}

// Type text via CGEvent unicode events (one down+up pair per UTF-16 unit).
bool typeUnicode(const std::string& text) {
    CfPtr<CFStringRef> s(CFStringCreateWithCString(
        kCFAllocatorDefault, text.c_str(), kCFStringEncodingUTF8));
    if (!s) return false;
    const CFIndex len = CFStringGetLength(s.get());
    for (CFIndex i = 0; i < len; ++i) {
        UniChar ch = CFStringGetCharacterAtIndex(s.get(), i);
        CGEventRef down = CGEventCreateKeyboardEvent(nullptr, 0, true);
        CGEventRef up = CGEventCreateKeyboardEvent(nullptr, 0, false);
        if (!down || !up) {
            if (down) CFRelease(down);
            if (up) CFRelease(up);
            return false;
        }
        CGEventKeyboardSetUnicodeString(down, 1, &ch);
        CGEventKeyboardSetUnicodeString(up, 1, &ch);
        CGEventPost(kCGHIDEventTap, down);
        CGEventPost(kCGHIDEventTap, up);
        CFRelease(down);
        CFRelease(up);
    }
    return true;
}

std::string processNameForPid(pid_t pid) {
    if (pid <= 0) return {};
    char buf[1024];
    const int n = proc_name((int)pid, buf, sizeof(buf));
    if (n <= 0) return {};
    return std::string(buf, (size_t)n);
}

class MacOsAgent : public IOsAgent {
public:
    ~MacOsAgent() override {
        std::lock_guard<std::mutex> lk(m_);
        releaseAllLocked();
    }

    UiSnapshot snapshot() const override {
        if (!AXIsProcessTrusted())
            throw std::runtime_error(kUntrustedMsg);
        std::lock_guard<std::mutex> lk(m_);
        UiSnapshot snap;
        AXUIElementRef appEl = focusedApplicationLocked();
        if (!appEl) return snap;
        pid_t pid = 0;
        AXUIElementGetPid(appEl, &pid);
        lastPid_ = pid;
        snap.app = processNameForPid(pid);
        // Focused window title (best effort).
        CFTypeRef win = nullptr;
        if (AXUIElementCopyAttributeValue(appEl, kAXFocusedWindowAttribute,
                                          &win) == kAXErrorSuccess &&
            win && CFGetTypeID(win) == AXUIElementGetTypeID()) {
            snap.windowTitle =
                stringAttr((AXUIElementRef)win, kAXTitleAttribute);
        }
        if (win) CFRelease(win);

        releaseAllLocked();
        uint32_t nextId = 1;
        walkLocked(appEl, snap, nextId);
        CFRelease(appEl);
        snap.generation = gen_.load();
        return snap;
    }

    uint64_t generation() const override {
        // Cheap poll: focused-app pid change bumps the generation.
        AXUIElementRef sys = AXUIElementCreateSystemWideElement();
        if (!sys) return gen_.load();
        CFTypeRef app = nullptr;
        pid_t pid = 0;
        if (AXUIElementCopyAttributeValue(sys, kAXFocusedApplicationAttribute,
                                          &app) == kAXErrorSuccess &&
            app) {
            AXUIElementGetPid((AXUIElementRef)app, &pid);
            CFRelease(app);
        }
        CFRelease(sys);
        if (pid != lastPid_) {
            lastPid_ = pid;
            ++gen_;
        }
        return gen_.load();
    }

    std::string foregroundApp() const override {
        AXUIElementRef appEl = focusedApplicationLocked();
        if (!appEl) return {};
        pid_t pid = 0;
        AXUIElementGetPid(appEl, &pid);
        CFRelease(appEl);
        return processNameForPid(pid);
    }

    ExecResult click(uint32_t id) override {
        if (!AXIsProcessTrusted()) return ExecResult::fail(kUntrustedMsg);
        std::lock_guard<std::mutex> lk(m_);
        AXUIElementRef el = cachedLocked(id);
        if (!el)
            return ExecResult::fail("stale id: no cached element #" +
                                    std::to_string(id) +
                                    " (take a fresh snapshot)");
        AXError err = AXUIElementPerformAction(el, kAXPressAction);
        if (err == kAXErrorSuccess) {
            ++gen_;
            return ExecResult::success();
        }
        // Fallback: physical click at the element centre.
        CGPoint pos{0, 0};
        CGSize size{0, 0};
        if (pointSizeAttr(el, pos, size) && size.width > 0 && size.height > 0) {
            CGPoint center{pos.x + size.width / 2.0, pos.y + size.height / 2.0};
            if (postMouseClick(center)) {
                ++gen_;
                return ExecResult::success();
            }
        }
        return ExecResult::fail("click failed: " + axErrorText(err));
    }

    ExecResult typeInto(uint32_t id, const std::string& text) override {
        if (!AXIsProcessTrusted()) return ExecResult::fail(kUntrustedMsg);
        std::lock_guard<std::mutex> lk(m_);
        AXUIElementRef el = cachedLocked(id);
        if (!el)
            return ExecResult::fail("stale id: no cached element #" +
                                    std::to_string(id) +
                                    " (take a fresh snapshot)");
        CfPtr<CFStringRef> cfText(CFStringCreateWithCString(
            kCFAllocatorDefault, text.c_str(), kCFStringEncodingUTF8));
        if (!cfText) return ExecResult::fail("could not encode text");
        AXError err = AXUIElementSetAttributeValue(el, kAXValueAttribute,
                                                   cfText.get());
        if (err == kAXErrorSuccess) {
            ++gen_;
            return ExecResult::success();
        }
        // Fallback: focus the element, then type unicode keystrokes.
        AXUIElementSetAttributeValue(el, kAXFocusedAttribute, kCFBooleanTrue);
        if (!typeUnicode(text))
            return ExecResult::fail("type failed: " + axErrorText(err) +
                                    " and keyboard fallback failed");
        ++gen_;
        return ExecResult::success();
    }

    ExecResult scroll(ScrollDir dir, int amount) override {
        const int units = amount > 0 ? amount : 1;
        const int32_t delta = (int32_t)units * (dir == ScrollDir::Up ? 1 : -1);
        CGEventRef ev = CGEventCreateScrollWheelEvent(
            nullptr, kCGScrollEventUnitLine, 1, delta);
        if (!ev) return ExecResult::fail("could not create scroll event");
        CGEventPost(kCGHIDEventTap, ev);
        CFRelease(ev);
        ++gen_;
        return ExecResult::success();
    }

    ExecResult shortcut(const std::vector<std::string>& keys) override {
        if (keys.empty()) return ExecResult::fail("empty shortcut");
        CGEventFlags flags = 0;
        std::vector<int> codes;
        for (const auto& k : keys) {
            bool isMod = false;
            CGEventFlags f = 0;
            const int code = keycodeFor(k, isMod, f);
            if (code < 0)
                return ExecResult::fail("unknown key in shortcut: '" + k + "'");
            if (isMod) flags |= f;
            codes.push_back(code);
        }
        // Modifier-only chord (e.g. just "cmd") still posts its own event.
        for (int code : codes) {
            CGEventRef down = CGEventCreateKeyboardEvent(nullptr, (CGKeyCode)code, true);
            CGEventRef up = CGEventCreateKeyboardEvent(nullptr, (CGKeyCode)code, false);
            if (!down || !up) {
                if (down) CFRelease(down);
                if (up) CFRelease(up);
                return ExecResult::fail("could not create key event");
            }
            CGEventSetFlags(down, flags);
            CGEventSetFlags(up, flags);
            CGEventPost(kCGHIDEventTap, down);
            CGEventPost(kCGHIDEventTap, up);
            CFRelease(down);
            CFRelease(up);
        }
        ++gen_;
        return ExecResult::success();
    }

    ExecResult openUrl(const std::string& url) override {
        CfPtr<CFStringRef> cfUrl(CFStringCreateWithCString(
            kCFAllocatorDefault, url.c_str(), kCFStringEncodingUTF8));
        if (!cfUrl) return ExecResult::fail("could not encode URL");
        CfPtr<CFURLRef> cf(
            CFURLCreateWithString(kCFAllocatorDefault, cfUrl.get(), nullptr));
        if (!cf) return ExecResult::fail("invalid URL: " + url);
        const OSStatus st = LSOpenCFURLRef(cf.get(), nullptr);
        if (st != noErr)
            return ExecResult::fail("LSOpenCFURLRef failed, OSStatus " +
                                    std::to_string((int)st));
        ++gen_;
        return ExecResult::success();
    }

    ExecResult shell(const std::string& cmd) override {
        const pid_t pid = ::fork();
        if (pid < 0) return ExecResult::fail("fork failed for shell command");
        if (pid == 0) {
            ::execl("/bin/zsh", "zsh", "-lc", cmd.c_str(), (char*)nullptr);
            _exit(127);
        }
        // Detached waiter reaps the child (no zombie); fire-and-forget
        // semantics like openUrl — the orchestrator verifies via snapshot.
        std::thread([pid]() {
            int status = 0;
            ::waitpid(pid, &status, 0);
        }).detach();
        ++gen_;
        return ExecResult::success();
    }

private:
    // +1 retained reference (caller releases) or nullptr.
    AXUIElementRef focusedApplicationLocked() const {
        AXUIElementRef sys = AXUIElementCreateSystemWideElement();
        if (!sys) return nullptr;
        CFTypeRef app = nullptr;
        AXError err = AXUIElementCopyAttributeValue(
            sys, kAXFocusedApplicationAttribute, &app);
        CFRelease(sys);
        if (err != kAXErrorSuccess || !app) return nullptr;
        if (CFGetTypeID(app) != AXUIElementGetTypeID()) {
            CFRelease(app);
            return nullptr;
        }
        return (AXUIElementRef)app;
    }

    AXUIElementRef cachedLocked(uint32_t id) const {
        auto it = elements_.find(id);
        return it == elements_.end() ? nullptr : it->second;
    }

    void releaseAllLocked() const {
        for (auto& kv : elements_) CFRelease(kv.second);
        elements_.clear();
    }

    void walkLocked(AXUIElementRef root, UiSnapshot& snap,
                    uint32_t& nextId) const {
        constexpr int kMaxDepth = 40;
        constexpr size_t kMaxNodes = 400;
        struct Frame {
            AXUIElementRef el;  // +1
            int depth;
        };
        std::vector<Frame> stack;
        CFRetain(root);
        stack.push_back({root, 0});
        while (!stack.empty()) {
            Frame fr = stack.back();
            stack.pop_back();
            AXUIElementRef el = fr.el;
            if (fr.depth <= kMaxDepth && snap.nodes.size() < kMaxNodes) {
                const std::string roleText =
                    stringAttr(el, kAXRoleAttribute);
                const char* role = normalizedRole(roleText);
                if (role[0]) {
                    UiNode n;
                    n.id = nextId++;
                    n.role = role;
                    n.name = stringAttr(el, kAXTitleAttribute);
                    if (n.name.empty())
                        n.name = stringAttr(el, kAXDescriptionAttribute);
                    if (n.name.empty())
                        n.name = stringAttr(el, kAXValueAttribute);
                    n.value = stringAttr(el, kAXValueAttribute);
                    n.enabled = boolAttr(el, kAXEnabledAttribute, true);
                    n.destructive = looksDestructive(lowerAscii(n.name));
                    CGPoint pos{0, 0};
                    CGSize size{0, 0};
                    if (pointSizeAttr(el, pos, size)) {
                        n.x = (int)pos.x;
                        n.y = (int)pos.y;
                        n.w = (int)size.width;
                        n.h = (int)size.height;
                    }
                    if (n.enabled) {
                        CFRetain(el);
                        elements_[n.id] = el;
                        snap.nodes.push_back(std::move(n));
                    } else {
                        --nextId;  // id unused; keep ids dense
                    }
                }
            }
            // Push children (reversed so traversal stays left-to-right).
            if (fr.depth < kMaxDepth) {
                CFTypeRef kids = nullptr;
                if (AXUIElementCopyAttributeValue(el, kAXChildrenAttribute,
                                                  &kids) == kAXErrorSuccess &&
                    kids && CFGetTypeID(kids) == CFArrayGetTypeID()) {
                    const CFIndex count = CFArrayGetCount((CFArrayRef)kids);
                    for (CFIndex i = count - 1; i >= 0; --i) {
                        CFTypeRef child =
                            CFArrayGetValueAtIndex((CFArrayRef)kids, i);
                        if (child && CFGetTypeID(child) == AXUIElementGetTypeID()) {
                            CFRetain(child);
                            stack.push_back(
                                {(AXUIElementRef)child, fr.depth + 1});
                        }
                    }
                }
                if (kids) CFRelease(kids);
            }
            CFRelease(el);
        }
    }

    mutable std::mutex m_;
    mutable std::unordered_map<uint32_t, AXUIElementRef> elements_;
    mutable std::atomic<uint64_t> gen_{0};
    mutable pid_t lastPid_ = 0;
};

}  // namespace

std::unique_ptr<IOsAgent> makePlatformAgent() {
    return std::make_unique<MacOsAgent>();
}
}  // namespace galileo
#endif
