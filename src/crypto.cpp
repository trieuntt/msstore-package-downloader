#include "crypto.hpp"
#include "utils.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <utility>

namespace msstore {

StreamHasher::StreamHasher(HashAlgo algo) : algo_(algo) {
    if (algo == HashAlgo::None) return;

    LPCWSTR alg_id = (algo == HashAlgo::SHA256) ? BCRYPT_SHA256_ALGORITHM : BCRYPT_SHA1_ALGORITHM;
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, alg_id, nullptr, 0) != 0) {
        algo_ = HashAlgo::None;
        return;
    }
    alg_handle_ = hAlg;

    DWORD obj_len = 0;
    DWORD cb_data = 0;
    if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                          sizeof(DWORD), &cb_data, 0) != 0 || obj_len == 0) {
        cleanup();
        return;
    }

    hash_object_.resize(obj_len);
    BCRYPT_HASH_HANDLE hHash = nullptr;
    if (BCryptCreateHash(hAlg, &hHash, hash_object_.data(), obj_len, nullptr, 0, 0) != 0) {
        cleanup();
        return;
    }
    hash_handle_ = hHash;
}

StreamHasher::~StreamHasher() {
    cleanup();
}

StreamHasher::StreamHasher(StreamHasher&& other) noexcept
    : algo_(other.algo_),
      alg_handle_(other.alg_handle_),
      hash_handle_(other.hash_handle_),
      hash_object_(std::move(other.hash_object_)),
      finished_(other.finished_),
      cached_digest_(std::move(other.cached_digest_)) {
    other.algo_ = HashAlgo::None;
    other.alg_handle_ = nullptr;
    other.hash_handle_ = nullptr;
    other.finished_ = false;
}

StreamHasher& StreamHasher::operator=(StreamHasher&& other) noexcept {
    if (this != &other) {
        cleanup();
        algo_ = other.algo_;
        alg_handle_ = other.alg_handle_;
        hash_handle_ = other.hash_handle_;
        hash_object_ = std::move(other.hash_object_);
        finished_ = other.finished_;
        cached_digest_ = std::move(other.cached_digest_);
        other.algo_ = HashAlgo::None;
        other.alg_handle_ = nullptr;
        other.hash_handle_ = nullptr;
        other.finished_ = false;
    }
    return *this;
}

void StreamHasher::cleanup() noexcept {
    if (hash_handle_) {
        BCryptDestroyHash(static_cast<BCRYPT_HASH_HANDLE>(hash_handle_));
        hash_handle_ = nullptr;
    }
    if (alg_handle_) {
        BCryptCloseAlgorithmProvider(static_cast<BCRYPT_ALG_HANDLE>(alg_handle_), 0);
        alg_handle_ = nullptr;
    }
    algo_ = HashAlgo::None;
    finished_ = false;
}

const char* StreamHasher::algo_name() const noexcept {
    switch (algo_) {
        case HashAlgo::SHA256: return "SHA-256";
        case HashAlgo::SHA1:   return "SHA-1";
        default:               return "";
    }
}

bool StreamHasher::update(const void* data, size_t len) {
    if (!valid() || finished_) return false;
    if (len == 0) return true;
    const auto* ptr = static_cast<const uint8_t*>(data);
    while (len > 0) {
        ULONG chunk = len > 0x40000000ULL ? 0x40000000UL : static_cast<ULONG>(len);
        if (BCryptHashData(static_cast<BCRYPT_HASH_HANDLE>(hash_handle_),
                           const_cast<PUCHAR>(ptr), chunk, 0) != 0) {
            return false;
        }
        ptr += chunk;
        len -= chunk;
    }
    return true;
}

bool StreamHasher::finish(std::vector<uint8_t>& out_digest) {
    if (finished_) {
        out_digest = cached_digest_;
        return true;
    }
    if (!valid()) return false;

    DWORD hash_len = (algo_ == HashAlgo::SHA256) ? 32 : 20;
    cached_digest_.resize(hash_len);
    if (BCryptFinishHash(static_cast<BCRYPT_HASH_HANDLE>(hash_handle_),
                         cached_digest_.data(), hash_len, 0) != 0) {
        cached_digest_.clear();
        return false;
    }
    finished_ = true;
    out_digest = cached_digest_;
    return true;
}

std::string StreamHasher::to_base64(const std::vector<uint8_t>& bytes) {
    static constexpr char kTable[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= bytes.size()) {
        uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                     (static_cast<uint32_t>(bytes[i + 1]) << 8) |
                     static_cast<uint32_t>(bytes[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back(kTable[v & 0x3F]);
        i += 3;
    }
    size_t rem = bytes.size() - i;
    if (rem == 1) {
        uint32_t v = static_cast<uint32_t>(bytes[i]) << 16;
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        uint32_t v = (static_cast<uint32_t>(bytes[i]) << 16) |
                     (static_cast<uint32_t>(bytes[i + 1]) << 8);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back(kTable[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

std::string StreamHasher::to_hex(const std::vector<uint8_t>& bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0F]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

bool StreamHasher::matches(std::string_view expected_b64_or_hex, std::string& out_actual_b64) {
    std::vector<uint8_t> digest;
    if (!finish(digest)) return false;
    out_actual_b64 = to_base64(digest);
    if (expected_b64_or_hex == out_actual_b64) {
        return true;
    }
    std::string act_hex = to_hex(digest);
    return iequals_ascii(expected_b64_or_hex, act_hex);
}

HashAlgo select_hash_algo(std::string_view expected_sha1,
                          std::string_view expected_sha256,
                          std::string& out_expected) {
    std::string exp256 = trim(expected_sha256);
    if (!exp256.empty()) {
        out_expected = std::move(exp256);
        return HashAlgo::SHA256;
    }
    std::string exp1 = trim(expected_sha1);
    if (!exp1.empty()) {
        out_expected = std::move(exp1);
        return HashAlgo::SHA1;
    }
    out_expected.clear();
    return HashAlgo::None;
}

bool verify_file_digest(const std::wstring& file_path,
                        std::string_view expected_sha1,
                        std::string_view expected_sha256) {
    if (!file_exists(file_path)) {
        return false;
    }

    std::string expected;
    HashAlgo algo = select_hash_algo(expected_sha1, expected_sha256, expected);
    if (algo == HashAlgo::None) {
        return true;
    }

    HANDLE hFile = CreateFileW(file_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    struct FileGuard {
        HANDLE h;
        ~FileGuard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    } file_guard{hFile};

    StreamHasher hasher(algo);
    if (!hasher.valid()) {
        return false;
    }

    constexpr DWORD kBufSize = 256 * 1024; // 256 KB
    std::vector<uint8_t> buf(kBufSize);
    bool io_ok = true;
    for (;;) {
        DWORD bytes_read = 0;
        if (!ReadFile(hFile, buf.data(), kBufSize, &bytes_read, nullptr)) {
            io_ok = false;
            break;
        }
        if (bytes_read == 0) break;
        if (!hasher.update(buf.data(), bytes_read)) {
            io_ok = false;
            break;
        }
    }

    if (!io_ok) return false;
    std::string actual_b64;
    return hasher.matches(expected, actual_b64);
}

} // namespace msstore
