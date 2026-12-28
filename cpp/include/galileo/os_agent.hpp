#pragma once
// OS seam (PLAN §5): one interface, Windows = UIA/SendInput, macOS = AX/CGEvent.
// Implementations return ExecResult instead of throwing on expected failures
// (stale element, missing pattern) so the orchestrator can replan.
#include "galileo/types.hpp"
#include <memory>
#include <string>

namespace galileo {

struct ExecResult {
    bool ok = false;
    std::string error;
    static ExecResult success() { return {true, ""}; }
    static ExecResult fail(std::string e) { return {false, std::move(e)}; }
};

class IOsAgent {
public:
    virtual ~IOsAgent() = default;
    // Fresh snapshot of the foreground window's interactive tree.
    // Real impls walk UIA/AX internally; the orchestrator caches the result
    // (background refresher) so the hot path never pays the walk.
    virtual UiSnapshot snapshot() const = 0;
    virtual uint64_t generation() const = 0;  // cheap change counter
    virtual std::string foregroundApp() const = 0;

    virtual ExecResult click(uint32_t id) = 0;
    virtual ExecResult typeInto(uint32_t id, const std::string& text) = 0;
    virtual ExecResult scroll(ScrollDir dir, int amount) = 0;
    virtual ExecResult shortcut(const std::vector<std::string>& keys) = 0;
    virtual ExecResult openUrl(const std::string& url) = 0;
    virtual ExecResult shell(const std::string& cmd) = 0;
};

}  // namespace galileo
