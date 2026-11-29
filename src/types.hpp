#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace msstore {

enum class RowStatus {
    Ready = 0,
    Waiting,
    Downloading,
    Done,
    Error,
    Cancelled
};

struct RowState {
    RowStatus status = RowStatus::Ready;
    int percent = -1;
};

struct PackageFile {
    std::string name;
    uint64_t size = 0;
    std::string digest;        // SHA-1 Base64
    std::string digest_sha256; // SHA-256 Base64
    std::string update_id;     // GUID
    std::string revision = "1";
    std::string download_url;
    std::string file_guid;

    std::string extension() const;
    std::string size_str() const;
};

struct ProductInfo {
    std::string product_id;
    std::string title = "Unknown";
    std::string publisher;
    std::string wu_category_id;
};

class StoreError : public std::runtime_error {
public:
    StoreError(std::string key, std::string formatted_msg)
        : std::runtime_error(formatted_msg), key_(std::move(key)) {}

    const std::string& key() const noexcept { return key_; }

private:
    std::string key_;
};

class DownloadCancelledError : public std::runtime_error {
public:
    DownloadCancelledError() : std::runtime_error("Download cancelled") {}
};

class HttpStatusError : public std::runtime_error {
public:
    HttpStatusError(int status_code, const std::string& msg)
        : std::runtime_error(msg), status_code_(status_code) {}

    int status_code() const noexcept { return status_code_; }

private:
    int status_code_;
};

inline const char* row_status_to_string(RowStatus st) noexcept {
    switch (st) {
        case RowStatus::Waiting:     return "waiting";
        case RowStatus::Downloading: return "downloading";
        case RowStatus::Done:        return "done";
        case RowStatus::Error:       return "error";
        case RowStatus::Cancelled:   return "cancelled";
        default:                     return "ready";
    }
}

inline RowStatus row_status_from_string(const std::string& s) noexcept {
    if (s == "waiting")     return RowStatus::Waiting;
    if (s == "downloading") return RowStatus::Downloading;
    if (s == "done")        return RowStatus::Done;
    if (s == "error")       return RowStatus::Error;
    if (s == "cancelled")   return RowStatus::Cancelled;
    return RowStatus::Ready;
}

} // namespace msstore
