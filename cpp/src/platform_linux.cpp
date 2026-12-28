// Linux/dev fallback: in-memory agent (real AT-SPI support is post-v1).
#if !defined(_WIN32) && !defined(__APPLE__)
#include "galileo/memory_os.hpp"
#include "galileo/platform_os.hpp"

namespace galileo {
std::unique_ptr<IOsAgent> makePlatformAgent() {
    return std::make_unique<MemoryOsAgent>();
}
}  // namespace galileo
#endif
