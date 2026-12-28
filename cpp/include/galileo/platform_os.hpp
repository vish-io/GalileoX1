#pragma once
// Factory for the host-OS agent: Windows -> UIA/SendInput, macOS ->
// AX/CGEvent, everything else -> in-memory fixture (dev/demo).
#include "galileo/os_agent.hpp"
#include <memory>

namespace galileo {
std::unique_ptr<IOsAgent> makePlatformAgent();
}  // namespace galileo
