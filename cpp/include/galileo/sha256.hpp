#pragma once
// Dependency-free SHA-256 (FIPS 180-4) for model checksum verification.
#include <cstdint>
#include <string>

namespace galileo {

class Sha256 {
public:
    Sha256();
    void update(const void* data, size_t len);
    void update(const std::string& s) { update(s.data(), s.size()); }
    std::string finalHex();  // lowercase hex digest; resets after call

private:
    void transform(const uint8_t block[64]);
    uint32_t state_[8];
    uint64_t bitLen_ = 0;
    uint8_t buffer_[64];
    size_t bufferLen_ = 0;
};

// Convenience: hex digest of file contents ("" + error via ok flag if unreadable).
bool sha256FileHex(const std::string& path, std::string& outHex, std::string& error);
std::string sha256HexOf(const std::string& data);

}  // namespace galileo
