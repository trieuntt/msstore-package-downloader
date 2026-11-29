#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace msstore {

enum class HashAlgo {
    None = 0,
    SHA1,
    SHA256
};

class StreamHasher {
public:
    StreamHasher() = default;
    explicit StreamHasher(HashAlgo algo);
    ~StreamHasher();

    StreamHasher(const StreamHasher&) = delete;
    StreamHasher& operator=(const StreamHasher&) = delete;
    StreamHasher(StreamHasher&& other) noexcept;
    StreamHasher& operator=(StreamHasher&& other) noexcept;

    bool valid() const noexcept { return algo_ != HashAlgo::None && hash_handle_ != nullptr; }
    const char* algo_name() const noexcept;

    bool update(const void* data, size_t len);
    bool finish(std::vector<uint8_t>& out_digest);

    static std::string to_base64(const std::vector<uint8_t>& bytes);
    static std::string to_hex(const std::vector<uint8_t>& bytes);

    // Returns (matches, actual_base64)
    bool matches(std::string_view expected_b64_or_hex, std::string& out_actual_b64);

private:
    void cleanup() noexcept;

    HashAlgo algo_ = HashAlgo::None;
    void* alg_handle_ = nullptr;
    void* hash_handle_ = nullptr;
    std::vector<uint8_t> hash_object_;
    bool finished_ = false;
    std::vector<uint8_t> cached_digest_;
};

// Selects SHA-256 if expected_sha256 is non-empty, else SHA-1 if expected_sha1 is non-empty.
HashAlgo select_hash_algo(std::string_view expected_sha1,
                          std::string_view expected_sha256,
                          std::string& out_expected);

// Verifies file on disk against SHA-256 (preferred) or SHA-1 (Base64 or Hex).
bool verify_file_digest(const std::wstring& file_path,
                        std::string_view expected_sha1,
                        std::string_view expected_sha256);

} // namespace msstore
