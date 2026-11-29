#include "utils.hpp"
#include "types.hpp"

#include <windows.h>
#include <rpc.h>

#include <cstdio>
#include <filesystem>

namespace msstore {

std::string PackageFile::extension() const {
    auto dot = name.rfind('.');
    if (dot == std::string::npos || dot + 1 >= name.size()) {
        return "";
    }
    return to_lower_ascii(std::string_view(name).substr(dot + 1));
}

std::string PackageFile::size_str() const {
    return format_pkg_size(size);
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::string wide_to_utf8(std::wstring_view ws) {
    if (ws.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::string trim(std::string_view s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return std::string(s.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

std::string to_upper_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

bool iequals_ascii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char ca = a[i];
        char cb = b[i];
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<char>(ca + 32);
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<char>(cb + 32);
        if (ca != cb) return false;
    }
    return true;
}

bool icontains_ascii(std::string_view haystack, std::string_view needle) {
    if (needle.empty()) return true;
    if (needle.size() > haystack.size()) return false;
    for (size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        if (iequals_ascii(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

std::string replace_all(std::string text, std::string_view from, std::string_view to) {
    if (from.empty()) return text;
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

static void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

std::string html_unescape(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    while (i < input.size()) {
        if (input[i] == '&') {
            auto semi = input.find(';', i + 1);
            if (semi != std::string_view::npos && semi - i <= 12) {
                auto ent = input.substr(i + 1, semi - i - 1);
                if (ent == "lt") {
                    out.push_back('<');
                    i = semi + 1;
                    continue;
                } else if (ent == "gt") {
                    out.push_back('>');
                    i = semi + 1;
                    continue;
                } else if (ent == "amp") {
                    out.push_back('&');
                    i = semi + 1;
                    continue;
                } else if (ent == "quot") {
                    out.push_back('"');
                    i = semi + 1;
                    continue;
                } else if (ent == "apos") {
                    out.push_back('\'');
                    i = semi + 1;
                    continue;
                } else if (!ent.empty() && ent[0] == '#') {
                    uint32_t cp = 0;
                    bool valid = false;
                    if (ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X')) {
                        valid = true;
                        for (size_t j = 2; j < ent.size(); ++j) {
                            char c = ent[j];
                            uint32_t digit = 0;
                            if (c >= '0' && c <= '9') digit = static_cast<uint32_t>(c - '0');
                            else if (c >= 'a' && c <= 'f') digit = static_cast<uint32_t>(c - 'a' + 10);
                            else if (c >= 'A' && c <= 'F') digit = static_cast<uint32_t>(c - 'A' + 10);
                            else { valid = false; break; }
                            if (cp > 0x10FFFFU) { valid = false; break; }
                            cp = (cp << 4) | digit;
                        }
                    } else if (ent.size() > 1) {
                        valid = true;
                        for (size_t j = 1; j < ent.size(); ++j) {
                            char c = ent[j];
                            if (c >= '0' && c <= '9') {
                                if (cp > 0x10FFFFU) { valid = false; break; }
                                cp = cp * 10 + static_cast<uint32_t>(c - '0');
                            } else {
                                valid = false;
                                break;
                            }
                        }
                    }
                    // Reject NUL, out-of-range, and UTF-16 surrogate code points
                    if (valid && cp > 0 && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                        append_utf8_codepoint(out, cp);
                        i = semi + 1;
                        continue;
                    }
                }
            }
        }
        out.push_back(input[i]);
        ++i;
    }
    return out;
}

std::string get_architecture(std::string_view filename) {
    std::string nl = to_lower_ascii(filename);
    if (nl.find("_x64") != std::string::npos) return "x64";
    if (nl.find("_arm64") != std::string::npos) return "ARM64";
    if (nl.find("_x86") != std::string::npos) return "x86";
    if (nl.find("_arm") != std::string::npos) return "ARM";
    if (nl.find("neutral") != std::string::npos) return "Neutral";
    return "";
}

std::string format_size(uint64_t bytes) {
    char buf[64];
    constexpr uint64_t MB = 1024ULL * 1024ULL;
    constexpr uint64_t GB = 1024ULL * 1024ULL * 1024ULL;
    if (bytes < MB) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < GB) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / static_cast<double>(MB));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / static_cast<double>(GB));
    }
    return buf;
}

std::string format_pkg_size(uint64_t bytes) {
    if (bytes == 0) return "N/A";
    char buf[64];
    constexpr uint64_t KB = 1024ULL;
    constexpr uint64_t MB = 1024ULL * 1024ULL;
    constexpr uint64_t GB = 1024ULL * 1024ULL * 1024ULL;
    if (bytes < KB) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < MB) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < GB) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / static_cast<double>(MB));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / static_cast<double>(GB));
    }
    return buf;
}

static bool is_windows_reserved_name(std::string_view name) {
    auto dot = name.find('.');
    std::string base = to_upper_ascii(dot == std::string_view::npos ? name : name.substr(0, dot));
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL") return true;
    if (base.size() == 4 && (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) &&
        base[3] >= '1' && base[3] <= '9') {
        return true;
    }
    return false;
}

std::string sanitize_filename(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (unsigned char uc : name) {
        if (uc < 0x20 || uc == 0x7F) continue;
        char c = static_cast<char>(uc);
        if (c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
            continue;
        }
        out.push_back(c);
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    size_t lead = 0;
    while (lead < out.size() && out[lead] == ' ') ++lead;
    if (lead > 0) out.erase(0, lead);

    if (out.empty() || out == "." || out == "..") {
        return "package.bin";
    }
    if (is_windows_reserved_name(out)) {
        out = "_" + out;
    }
    return out;
}

bool is_extractable_extension(std::string_view ext_lower) {
    return ext_lower == "msix" || ext_lower == "appx" ||
           ext_lower == "msixbundle" || ext_lower == "appxbundle" ||
           ext_lower == "zip";
}

std::string generate_uuid_v4() {
    UUID uuid{};
    UuidCreate(&uuid);
    RPC_CSTR str = nullptr;
    std::string result;
    if (UuidToStringA(&uuid, &str) == RPC_S_OK && str) {
        result = reinterpret_cast<const char*>(str);
        RpcStringFreeA(&str);
    }
    return result;
}

static SYSTEMTIME utc_with_offset(int64_t offset_seconds) {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    uli.QuadPart += static_cast<uint64_t>(offset_seconds) * 10000000ULL;
    ft.dwLowDateTime = uli.LowPart;
    ft.dwHighDateTime = uli.HighPart;
    SYSTEMTIME st{};
    FileTimeToSystemTime(&ft, &st);
    return st;
}

std::string format_utc_iso8601_ms(int64_t offset_seconds) {
    SYSTEMTIME st = utc_with_offset(offset_seconds);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    return buf;
}

std::string format_utc_iso8601_sec(int64_t offset_seconds) {
    SYSTEMTIME st = utc_with_offset(offset_seconds);
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%04u-%02u-%02uT%02u:%02u:%02uZ",
                  st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond);
    return buf;
}

std::wstring get_user_home_dir() {
    DWORD needed = GetEnvironmentVariableW(L"USERPROFILE", nullptr, 0);
    if (needed > 1) {
        std::wstring buf(static_cast<size_t>(needed), L'\0');
        DWORD got = GetEnvironmentVariableW(L"USERPROFILE", buf.data(), needed);
        if (got > 0 && got < needed) {
            buf.resize(static_cast<size_t>(got));
            return buf;
        }
    }
    return L".";
}

std::wstring get_default_download_dir() {
    return join_path(join_path(get_user_home_dir(), L"Downloads"), L"MSStore");
}

std::wstring join_path(const std::wstring& dir, const std::wstring& child) {
    if (dir.empty()) return child;
    if (child.empty()) return dir;
    if (dir.back() == L'\\' || dir.back() == L'/') {
        return dir + child;
    }
    return dir + L"\\" + child;
}

std::wstring normalize_path(const std::wstring& path) {
    if (path.empty()) return {};
    return std::filesystem::path(path).lexically_normal().wstring();
}

bool file_exists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool dir_exists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool get_file_size(const std::wstring& path, uint64_t& out_size) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return false;
    }
    ULARGE_INTEGER uli{};
    uli.LowPart = fad.nFileSizeLow;
    uli.HighPart = fad.nFileSizeHigh;
    out_size = uli.QuadPart;
    return true;
}

bool ensure_directory(const std::wstring& path) {
    if (path.empty()) return false;
    if (dir_exists(path)) return true;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(path), ec);
    return !ec || dir_exists(path);
}

bool atomic_replace_file(const std::wstring& src_tmp, const std::wstring& dst) {
    return MoveFileExW(src_tmp.c_str(), dst.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

void remove_file_if_exists(const std::wstring& path) {
    if (!path.empty()) {
        DeleteFileW(path.c_str());
    }
}

} // namespace msstore
