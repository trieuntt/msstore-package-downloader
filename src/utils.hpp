#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace msstore {

// UTF-8 <-> UTF-16 conversions (Win32)
std::wstring utf8_to_wide(std::string_view s);
std::string wide_to_utf8(std::wstring_view ws);

// String helpers
std::string trim(std::string_view s);
std::string to_lower_ascii(std::string_view s);
std::string to_upper_ascii(std::string_view s);
bool iequals_ascii(std::string_view a, std::string_view b);
bool icontains_ascii(std::string_view haystack, std::string_view needle);
std::string replace_all(std::string text, std::string_view from, std::string_view to);

// XML/HTML entity unescaping (&lt; &gt; &amp; &quot; &apos; &#...; &#x...;)
std::string html_unescape(std::string_view input);

// Package helpers
std::string get_architecture(std::string_view filename);
std::string format_size(uint64_t bytes);        // KB / MB / GB (matches app.format_size)
std::string format_pkg_size(uint64_t bytes);    // N/A / B / KB / MB / GB (matches PackageFile.size_str)
std::string sanitize_filename(std::string_view name);
bool is_extractable_extension(std::string_view ext_lower);

// System helpers
std::string generate_uuid_v4();
std::string format_utc_iso8601_ms(int64_t offset_seconds);
std::string format_utc_iso8601_sec(int64_t offset_seconds);
std::wstring get_user_home_dir();
std::wstring get_default_download_dir();
std::wstring join_path(const std::wstring& dir, const std::wstring& child);
std::wstring normalize_path(const std::wstring& path);
bool file_exists(const std::wstring& path);
bool dir_exists(const std::wstring& path);
bool get_file_size(const std::wstring& path, uint64_t& out_size);
bool ensure_directory(const std::wstring& path);
bool atomic_replace_file(const std::wstring& src_tmp, const std::wstring& dst);
void remove_file_if_exists(const std::wstring& path);

} // namespace msstore
