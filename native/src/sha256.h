#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

// SHA-256 (FIPS 180-4), for the checksums of downloaded model files. Fed in pieces, so a file of any size streams.
namespace llm {

class sha256 {
public:
    sha256();
    void update(const void * data, size_t n);
    std::string hex();  // ends the hash; lower-case hex, 64 characters

private:
    void block(const uint8_t * p);
    std::array<uint32_t, 8> h_;
    uint8_t buf_[64];
    size_t used_ = 0;
    uint64_t bits_ = 0;
};

// The hash of the first `bytes` of a file (all of it with the default); "" when it cannot be read.
std::string sha256_file(const std::filesystem::path & p, uint64_t bytes = UINT64_MAX);

}  // namespace llm
