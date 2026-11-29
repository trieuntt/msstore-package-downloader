#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace msstore {

using ExtractProgressCallback = std::function<void(uint64_t done_bytes, uint64_t total_bytes)>;
using CancelCheck = std::function<bool()>;

// Extracts ZIP/MSIX/APPX/MSIXBUNDLE/APPXBUNDLE to target_dir (or package_path without extension).
// Checks available disk space, supports Stored + Deflate + ZIP64 + CRC32, reports progress & supports cancellation.
std::wstring extract_package(const std::wstring& package_path,
                             const std::wstring& target_dir = L"",
                             ExtractProgressCallback progress_callback = nullptr,
                             CancelCheck cancel_check = nullptr);

} // namespace msstore
