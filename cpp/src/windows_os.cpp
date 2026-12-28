// Windows IOsAgent — M2 (docs/PLAN.md §5). Implementation sequence with
// the `windows` crate equivalent in Win32 C++ (or C++/WinRT):
//   CoCreateInstance(CLSID_CUIAutomation) -> IUIAutomation
//   ElementFromHandle(GetForegroundWindow()) -> subtree walk keeping
//   UIA_IsControlElementPropertyId && !IsOffscreen && enabled; map
//   ControlType ids to normalised role strings; cache per generation.
//   Click: IUIAutomationInvokePattern::Invoke(), fallback SendInput
//   MOUSEEVENTF at CurrentBoundingRectangle centre.
//   Type:  IUIAutomationValuePattern::SetValue(), fallback SendInput keys.
//   Scroll: SendInput MOUSEEVENTF_WHEEL. Shortcut: SendInput key chord.
//   OpenUrl: ShellExecuteW. Shell: CreateProcess powershell -NoProfile.
// Until M2 this fails loudly rather than pretending to drive the desktop.
// Compiled only on Windows (see Makefile/CMakeLists platform selection).
#ifdef _WIN32
#include "galileo/os_agent.hpp"
#include "galileo/platform_os.hpp"
#include <stdexcept>

namespace galileo {
namespace {
constexpr const char* kTodo =
    "WindowsOsAgent not implemented yet — M2 in docs/PLAN.md (UIA + SendInput)";
class WindowsOsAgent : public IOsAgent {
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
    return std::make_unique<WindowsOsAgent>();
}
}  // namespace galileo
#endif
