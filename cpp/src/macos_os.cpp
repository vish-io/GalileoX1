// macOS IOsAgent — M3 (docs/PLAN.md §5). Implementation sequence:
//   Gate on AXIsProcessTrusted() (fail closed + Settings deep-link).
//   NSWorkspace frontmostApplication pid -> AXUIElementCreateApplication;
//   walk kAXChildren keeping interactive roles (kAXButton etc.), read
//   kAXTitle/kAXValue/kAXPosition/kAXSize; map roles to normalised names.
//   Click: AXUIElementPerformAction(kAXPressAction), fallback CGEvent
//   mouse at element centre. Type: AXUIElementSetAttributeValue(kAXValue),
//   fallback CGEvent keyboard. Scroll: CGEvent scroll wheel. Shortcut:
//   CGEvent chord (Cmd). OpenUrl: NSWorkspace openURL. Shell: /bin/zsh -lc.
// Until M3 this fails loudly rather than pretending to drive the desktop.
// Compiled only on macOS (see Makefile/CMakeLists platform selection).
#ifdef __APPLE__
#include "galileo/os_agent.hpp"
#include "galileo/platform_os.hpp"
#include <stdexcept>

namespace galileo {
namespace {
constexpr const char* kTodo =
    "MacOsAgent not implemented yet — M3 in docs/PLAN.md (AXUIElement + CGEvent)";
class MacOsAgent : public IOsAgent {
public:
    UiSnapshot snapshot() const override {
        throw std::runtime_error(kTodo);
    }
    uint64_t generation() const override { return 0; }
    std::string foregroundApp() const override { return ""; }
    ExecResult click(uint32_t) override { return ExecResult::fail(kTodo); }
    ExecResult typeInto(uint32_t, const std::string&) override {
        return ExecResult::fail(kTodo);
    }
    ExecResult scroll(ScrollDir, int) override { return ExecResult::fail(kTodo); }
    ExecResult shortcut(const std::vector<std::string>&) override {
        return ExecResult::fail(kTodo);
    }
    ExecResult openUrl(const std::string&) override { return ExecResult::fail(kTodo); }
    ExecResult shell(const std::string&) override { return ExecResult::fail(kTodo); }
};
}  // namespace

std::unique_ptr<IOsAgent> makePlatformAgent() {
    return std::make_unique<MacOsAgent>();
}
}  // namespace galileo
#endif
