#include "zip_extractor.hpp"
#include "strings.hpp"
#include "types.hpp"
#include "utils.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <vector>

namespace msstore {

namespace {

uint16_t read_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t read_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t read_u64(const uint8_t* p) {
    return static_cast<uint64_t>(read_u32(p)) |
           (static_cast<uint64_t>(read_u32(p + 4)) << 32);
}

// Standard IEEE 802.3 CRC-32 table
const std::array<uint32_t, 256>& crc32_table() {
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    return table;
}

uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
    const auto& tbl = crc32_table();
    uint32_t c = crc ^ 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        c = tbl[(c ^ data[i]) & 0xFFU] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFU;
}

bool seek_file(HANDLE hFile, uint64_t offset) {
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN) != 0;
}

bool read_exact(HANDLE hFile, void* dst, size_t len) {
    auto* p = static_cast<uint8_t*>(dst);
    while (len > 0) {
        DWORD chunk = len > 0x40000000ULL ? 0x40000000UL : static_cast<DWORD>(len);
        DWORD got = 0;
        if (!ReadFile(hFile, p, chunk, &got, nullptr) || got == 0) {
            return false;
        }
        p += got;
        len -= got;
    }
    return true;
}

bool write_exact(HANDLE hFile, const void* src, size_t len) {
    const auto* p = static_cast<const uint8_t*>(src);
    while (len > 0) {
        DWORD chunk = len > 0x40000000ULL ? 0x40000000UL : static_cast<DWORD>(len);
        DWORD written = 0;
        if (!WriteFile(hFile, p, chunk, &written, nullptr) || written == 0) {
            return false;
        }
        p += written;
        len -= written;
    }
    return true;
}

// ═════════════════════════════════════════════════════════════════════════════
// Streaming RFC 1951 Inflate (Deflate Decompressor)
// ═════════════════════════════════════════════════════════════════════════════
class Inflater {
public:
    Inflater(HANDLE hIn, uint64_t comp_size, uint64_t max_uncomp_size, HANDLE hOut,
             uint32_t& crc, uint64_t& out_written, const CancelCheck& cancel_check)
        : hIn_(hIn), remaining_(comp_size), max_uncomp_size_(max_uncomp_size), hOut_(hOut),
          crc_(crc), out_written_(out_written), cancel_(cancel_check),
          in_buf_(64 * 1024), window_(32768, 0), out_buf_(64 * 1024) {}

    bool inflate() {
        bool bfinal = false;
        while (!bfinal) {
            if (cancel_ && cancel_()) {
                throw DownloadCancelledError();
            }
            uint32_t bf = 0, btype = 0;
            if (!read_bits(1, bf) || !read_bits(2, btype)) return false;
            bfinal = (bf != 0);

            if (btype == 0) {
                if (!inflate_stored()) return false;
            } else if (btype == 1) {
                if (!inflate_fixed()) return false;
            } else if (btype == 2) {
                if (!inflate_dynamic()) return false;
            } else {
                return false;
            }
        }
        return flush_output();
    }

private:
    struct Huffman {
        static constexpr int MAX_BITS = 15;
        std::array<int, MAX_BITS + 1> count{};
        std::vector<int> symbols;

        bool build(const int* lengths, int num_syms) {
            count.fill(0);
            for (int i = 0; i < num_syms; ++i) {
                if (lengths[i] < 0 || lengths[i] > MAX_BITS) return false;
                count[lengths[i]]++;
            }
            if (count[0] == num_syms) {
                symbols.clear();
                return true;
            }
            int left = 1;
            for (int len = 1; len <= MAX_BITS; ++len) {
                left <<= 1;
                left -= count[len];
                if (left < 0) return false;
            }
            std::array<int, MAX_BITS + 1> offs{};
            offs[1] = 0;
            for (int len = 1; len < MAX_BITS; ++len) {
                offs[len + 1] = offs[len] + count[len];
            }
            symbols.assign(static_cast<size_t>(num_syms), 0);
            for (int sym = 0; sym < num_syms; ++sym) {
                if (lengths[sym] != 0) {
                    symbols[static_cast<size_t>(offs[lengths[sym]]++)] = sym;
                }
            }
            return true;
        }
    };

    HANDLE hIn_;
    uint64_t remaining_;
    uint64_t max_uncomp_size_;
    HANDLE hOut_;
    uint32_t& crc_;
    uint64_t& out_written_;
    uint64_t total_emitted_ = 0;
    const CancelCheck& cancel_;

    std::vector<uint8_t> in_buf_;
    size_t in_pos_ = 0;
    size_t in_len_ = 0;
    uint32_t bit_buf_ = 0;
    int bit_cnt_ = 0;

    std::vector<uint8_t> window_;
    size_t win_pos_ = 0;
    std::vector<uint8_t> out_buf_;
    size_t out_pos_ = 0;

    bool refill_input() {
        if (remaining_ == 0) return false;
        DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(in_buf_.size(), remaining_));
        DWORD got = 0;
        if (!ReadFile(hIn_, in_buf_.data(), to_read, &got, nullptr) || got == 0) {
            return false;
        }
        remaining_ -= got;
        in_pos_ = 0;
        in_len_ = got;
        return true;
    }

    bool read_byte(uint8_t& out) {
        if (in_pos_ >= in_len_) {
            if (!refill_input()) return false;
        }
        out = in_buf_[in_pos_++];
        return true;
    }

    bool read_bits(int n, uint32_t& out) {
        while (bit_cnt_ < n) {
            uint8_t b = 0;
            if (!read_byte(b)) return false;
            bit_buf_ |= static_cast<uint32_t>(b) << bit_cnt_;
            bit_cnt_ += 8;
        }
        out = bit_buf_ & ((1U << n) - 1U);
        bit_buf_ >>= n;
        bit_cnt_ -= n;
        return true;
    }

    void align_to_byte() {
        bit_buf_ = 0;
        bit_cnt_ = 0;
    }

    bool decode_symbol(const Huffman& h, int& out_sym) {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= Huffman::MAX_BITS; ++len) {
            uint32_t bit = 0;
            if (!read_bits(1, bit)) return false;
            code |= static_cast<int>(bit);
            int cnt = h.count[len];
            if (code - cnt < first) {
                out_sym = h.symbols[static_cast<size_t>(index + (code - first))];
                return true;
            }
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }

    bool flush_output() {
        if (out_pos_ == 0) return true;
        if (cancel_ && cancel_()) {
            throw DownloadCancelledError();
        }
        crc_ = crc32_update(crc_, out_buf_.data(), out_pos_);
        if (!write_exact(hOut_, out_buf_.data(), out_pos_)) {
            return false;
        }
        out_written_ += out_pos_;
        out_pos_ = 0;
        return true;
    }

    bool emit_byte(uint8_t b) {
        if (total_emitted_ >= max_uncomp_size_) return false; // Zip-bomb guard
        ++total_emitted_;
        window_[win_pos_] = b;
        win_pos_ = (win_pos_ + 1) & 32767U;
        out_buf_[out_pos_++] = b;
        if (out_pos_ == out_buf_.size()) {
            return flush_output();
        }
        return true;
    }

    bool inflate_stored() {
        align_to_byte();
        uint8_t hdr[4]{};
        for (int i = 0; i < 4; ++i) {
            if (!read_byte(hdr[i])) return false;
        }
        uint16_t len = read_u16(hdr);
        uint16_t nlen = read_u16(hdr + 2);
        if (static_cast<uint16_t>(len ^ 0xFFFFU) != nlen) return false;
        for (uint16_t i = 0; i < len; ++i) {
            uint8_t b = 0;
            if (!read_byte(b)) return false;
            if (!emit_byte(b)) return false;
        }
        return true;
    }

    bool inflate_codes(const Huffman& litlen, const Huffman& dist) {
        static constexpr uint16_t kLenBase[29] = {
            3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
            35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
        };
        static constexpr uint8_t kLenExtra[29] = {
            0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
            3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
        };
        static constexpr uint16_t kDistBase[30] = {
            1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
            257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
            8193, 12289, 16385, 24577
        };
        static constexpr uint8_t kDistExtra[30] = {
            0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
            7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
        };

        for (;;) {
            int sym = 0;
            if (!decode_symbol(litlen, sym)) return false;
            if (sym < 256) {
                if (!emit_byte(static_cast<uint8_t>(sym))) return false;
            } else if (sym == 256) {
                return true;
            } else {
                int lidx = sym - 257;
                if (lidx < 0 || lidx >= 29) return false;
                uint32_t extra = 0;
                if (kLenExtra[lidx] > 0 && !read_bits(kLenExtra[lidx], extra)) return false;
                uint32_t length = kLenBase[lidx] + extra;

                int dsym = 0;
                if (!decode_symbol(dist, dsym)) return false;
                if (dsym < 0 || dsym >= 30) return false;
                uint32_t dextra = 0;
                if (kDistExtra[dsym] > 0 && !read_bits(kDistExtra[dsym], dextra)) return false;
                uint32_t distance = kDistBase[dsym] + dextra;
                if (distance == 0 || distance > 32768 || distance > total_emitted_) return false;

                for (uint32_t i = 0; i < length; ++i) {
                    uint8_t b = window_[(win_pos_ - distance) & 32767U];
                    if (!emit_byte(b)) return false;
                }
            }
        }
    }

    bool inflate_fixed() {
        int lit_lens[288]{};
        for (int i = 0; i <= 143; ++i) lit_lens[i] = 8;
        for (int i = 144; i <= 255; ++i) lit_lens[i] = 9;
        for (int i = 256; i <= 279; ++i) lit_lens[i] = 7;
        for (int i = 280; i <= 287; ++i) lit_lens[i] = 8;

        int dist_lens[32]{};
        for (int i = 0; i < 32; ++i) dist_lens[i] = 5;

        Huffman litlen, dist;
        if (!litlen.build(lit_lens, 288) || !dist.build(dist_lens, 32)) return false;
        return inflate_codes(litlen, dist);
    }

    bool inflate_dynamic() {
        static constexpr int kOrder[19] = {
            16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
        };

        uint32_t hlit = 0, hdist = 0, hclen = 0;
        if (!read_bits(5, hlit) || !read_bits(5, hdist) || !read_bits(4, hclen)) return false;
        int nlen = static_cast<int>(hlit) + 257;
        int ndist = static_cast<int>(hdist) + 1;
        int ncode = static_cast<int>(hclen) + 4;
        if (nlen > 286 || ndist > 30) return false;

        int clens[19]{};
        for (int i = 0; i < ncode; ++i) {
            uint32_t v = 0;
            if (!read_bits(3, v)) return false;
            clens[kOrder[i]] = static_cast<int>(v);
        }

        Huffman code_tree;
        if (!code_tree.build(clens, 19)) return false;

        std::vector<int> lengths(static_cast<size_t>(nlen + ndist), 0);
        int idx = 0;
        while (idx < nlen + ndist) {
            int sym = 0;
            if (!decode_symbol(code_tree, sym)) return false;
            if (sym < 16) {
                lengths[static_cast<size_t>(idx++)] = sym;
            } else {
                int repeat_val = 0;
                uint32_t extra = 0;
                int count = 0;
                if (sym == 16) {
                    if (idx == 0) return false;
                    repeat_val = lengths[static_cast<size_t>(idx - 1)];
                    if (!read_bits(2, extra)) return false;
                    count = 3 + static_cast<int>(extra);
                } else if (sym == 17) {
                    if (!read_bits(3, extra)) return false;
                    count = 3 + static_cast<int>(extra);
                } else if (sym == 18) {
                    if (!read_bits(7, extra)) return false;
                    count = 11 + static_cast<int>(extra);
                } else {
                    return false;
                }
                if (idx + count > nlen + ndist) return false;
                for (int r = 0; r < count; ++r) {
                    lengths[static_cast<size_t>(idx++)] = repeat_val;
                }
            }
        }

        Huffman litlen, dist;
        if (!litlen.build(lengths.data(), nlen) ||
            !dist.build(lengths.data() + nlen, ndist)) {
            return false;
        }
        return inflate_codes(litlen, dist);
    }
};

struct ZipEntry {
    std::string filename;
    uint16_t method = 0;
    uint16_t flags = 0;
    uint32_t crc32 = 0;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
    uint64_t local_header_offset = 0;
    bool is_dir = false;
};

bool is_reserved_win_segment(std::string_view part) {
    auto dot = part.find('.');
    std::string base = to_upper_ascii(dot == std::string_view::npos ? part : part.substr(0, dot));
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL") return true;
    if (base.size() == 4 && (base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0) &&
        base[3] >= '1' && base[3] <= '9') {
        return true;
    }
    return false;
}

// Sanitize ZIP relative path to prevent zip-slip directory traversal & invalid Win32 paths
bool sanitize_zip_relpath(const std::string& raw, std::wstring& out_rel) {
    for (unsigned char uc : raw) {
        if (uc < 0x20 || uc == 0x7F) return false; // NUL or control char
    }
    std::string s = raw;
    std::replace(s.begin(), s.end(), '\\', '/');
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    if (s.empty()) return false;

    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= s.size()) {
        size_t slash = s.find('/', start);
        std::string part = (slash == std::string::npos) ? s.substr(start) : s.substr(start, slash - start);
        if (part == "..") {
            return false; // zip-slip attempt
        }
        if (!part.empty() && part != ".") {
            if (part.find(':') != std::string::npos) return false;
            if (part.back() == ' ' || part.back() == '.') return false;
            if (is_reserved_win_segment(part)) return false;
            parts.push_back(std::move(part));
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    if (parts.empty()) return false;

    std::wstring rel;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) rel.push_back(L'\\');
        rel += utf8_to_wide(parts[i]);
    }
    out_rel = std::move(rel);
    return true;
}

bool parse_central_directory(HANDLE hFile, uint64_t file_size, std::vector<ZipEntry>& out_entries) {
    if (file_size < 22) return false;

    uint64_t search_len = std::min<uint64_t>(file_size, 65535 + 22);
    uint64_t search_start = file_size - search_len;
    std::vector<uint8_t> tail(static_cast<size_t>(search_len));
    if (!seek_file(hFile, search_start) || !read_exact(hFile, tail.data(), tail.size())) {
        return false;
    }

    int64_t eocd_pos = -1;
    for (int64_t i = static_cast<int64_t>(tail.size()) - 22; i >= 0; --i) {
        if (read_u32(tail.data() + i) == 0x06054B50U) {
            uint16_t comment_len = read_u16(tail.data() + i + 20);
            if (static_cast<size_t>(i + 22 + comment_len) == tail.size()) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) return false;

    const uint8_t* eocd = tail.data() + eocd_pos;
    uint64_t total_entries = read_u16(eocd + 10);
    uint64_t cd_size = read_u32(eocd + 12);
    uint64_t cd_offset = read_u32(eocd + 16);

    // Check ZIP64 EOCD Locator (20 bytes before EOCD)
    uint64_t abs_eocd = search_start + static_cast<uint64_t>(eocd_pos);
    if (abs_eocd >= 20) {
        uint8_t loc[20]{};
        if (seek_file(hFile, abs_eocd - 20) && read_exact(hFile, loc, 20) &&
            read_u32(loc) == 0x07064B50U) {
            uint64_t z64_eocd_off = read_u64(loc + 8);
            uint8_t z64[56]{};
            if (file_size >= 56 && z64_eocd_off <= file_size - 56 &&
                seek_file(hFile, z64_eocd_off) && read_exact(hFile, z64, 56) &&
                read_u32(z64) == 0x06064B50U) {
                total_entries = read_u64(z64 + 32);
                cd_size = read_u64(z64 + 40);
                cd_offset = read_u64(z64 + 48);
            }
        }
    }

    constexpr uint64_t kMaxCdSize = 128ULL * 1024ULL * 1024ULL; // 128 MB cap
    if (cd_size > kMaxCdSize || cd_offset > file_size || cd_size > file_size - cd_offset) {
        return false;
    }

    std::vector<uint8_t> cd(static_cast<size_t>(cd_size));
    if (!seek_file(hFile, cd_offset) || !read_exact(hFile, cd.data(), cd.size())) {
        return false;
    }

    out_entries.clear();
    out_entries.reserve(static_cast<size_t>(std::min<uint64_t>(total_entries, 65536)));

    size_t pos = 0;
    for (uint64_t i = 0; i < total_entries; ++i) {
        if (cd.size() - pos < 46) return false;
        const uint8_t* h = cd.data() + pos;
        if (read_u32(h) != 0x02014B50U) return false;

        ZipEntry e;
        e.flags = read_u16(h + 8);
        e.method = read_u16(h + 10);
        e.crc32 = read_u32(h + 16);
        e.comp_size = read_u32(h + 20);
        e.uncomp_size = read_u32(h + 24);
        uint16_t name_len = read_u16(h + 28);
        uint16_t extra_len = read_u16(h + 30);
        uint16_t comment_len = read_u16(h + 32);
        e.local_header_offset = read_u32(h + 42);

        size_t tail_len = static_cast<size_t>(name_len) + static_cast<size_t>(extra_len) + static_cast<size_t>(comment_len);
        if (tail_len > cd.size() - pos - 46) return false;

        e.filename.assign(reinterpret_cast<const char*>(h + 46), name_len);
        e.is_dir = !e.filename.empty() && (e.filename.back() == '/' || e.filename.back() == '\\');

        // Parse ZIP64 Extra Field (header ID 0x0001)
        const uint8_t* extra = h + 46 + name_len;
        size_t epos = 0;
        while (epos + 4 <= extra_len) {
            uint16_t eid = read_u16(extra + epos);
            uint16_t esz = read_u16(extra + epos + 2);
            epos += 4;
            if (epos + esz > extra_len) break;
            if (eid == 0x0001) {
                size_t p64 = epos;
                if (e.uncomp_size == 0xFFFFFFFFULL && p64 + 8 <= epos + esz) {
                    e.uncomp_size = read_u64(extra + p64);
                    p64 += 8;
                }
                if (e.comp_size == 0xFFFFFFFFULL && p64 + 8 <= epos + esz) {
                    e.comp_size = read_u64(extra + p64);
                    p64 += 8;
                }
                if (e.local_header_offset == 0xFFFFFFFFULL && p64 + 8 <= epos + esz) {
                    e.local_header_offset = read_u64(extra + p64);
                    p64 += 8;
                }
            }
            epos += esz;
        }

        out_entries.push_back(std::move(e));
        pos += 46 + name_len + extra_len + comment_len;
    }

    return true;
}

} // namespace

std::wstring extract_package(const std::wstring& package_path,
                             const std::wstring& target_dir,
                             ExtractProgressCallback progress_callback,
                             CancelCheck cancel_check) {
    std::filesystem::path src = std::filesystem::absolute(std::filesystem::path(package_path)).lexically_normal();
    if (!file_exists(src.wstring())) {
        std::string msg = "File not found: " + wide_to_utf8(src.wstring());
        throw StoreError("err_extract", strings::err_extract(msg));
    }

    std::filesystem::path dst = target_dir.empty()
        ? src.parent_path() / src.stem()
        : std::filesystem::absolute(std::filesystem::path(target_dir)).lexically_normal();

    uint64_t zip_file_size = 0;
    if (!get_file_size(src.wstring(), zip_file_size)) {
        throw StoreError("err_extract", strings::err_extract("Cannot stat archive file."));
    }

    HANDLE hZip = CreateFileW(src.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hZip == INVALID_HANDLE_VALUE) {
        throw StoreError("err_extract", strings::err_extract("Failed to open archive file."));
    }

    struct HandleGuard {
        HANDLE h;
        ~HandleGuard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    } zip_guard{hZip};

    std::vector<ZipEntry> entries;
    if (!parse_central_directory(hZip, zip_file_size, entries)) {
        std::string msg = "Not a valid zip/package archive: " + wide_to_utf8(src.filename().wstring());
        throw StoreError("err_extract", strings::err_extract(msg));
    }

    uint64_t total_uncompressed = 0;
    for (const auto& e : entries) {
        if (e.uncomp_size > UINT64_MAX - total_uncompressed) {
            throw StoreError("err_extract", strings::err_extract("Archive uncompressed size overflow."));
        }
        total_uncompressed += e.uncomp_size;
    }

    if (!ensure_directory(dst.wstring())) {
        throw StoreError("err_extract", strings::err_extract("Failed to create destination folder."));
    }

    ULARGE_INTEGER free_avail{};
    if (GetDiskFreeSpaceExW(dst.c_str(), &free_avail, nullptr, nullptr)) {
        if (free_avail.QuadPart < total_uncompressed) {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "Not enough disk space: %.1f MB needed, but only %.1f MB available.",
                          static_cast<double>(total_uncompressed) / (1024.0 * 1024.0),
                          static_cast<double>(free_avail.QuadPart) / (1024.0 * 1024.0));
            throw StoreError("err_extract", strings::err_extract(buf));
        }
    }

    std::wstring dst_prefix = dst.wstring();
    if (!dst_prefix.empty() && dst_prefix.back() != L'\\' && dst_prefix.back() != L'/') {
        dst_prefix.push_back(L'\\');
    }

    uint64_t done = 0;
    std::vector<uint8_t> copy_buf(256 * 1024);

    for (const auto& e : entries) {
        if (cancel_check && cancel_check()) {
            throw DownloadCancelledError();
        }

        std::wstring rel_path;
        if (!sanitize_zip_relpath(e.filename, rel_path)) {
            if (e.is_dir) continue;
            throw StoreError("err_extract", strings::err_extract("Unsafe path inside archive: " + e.filename));
        }

        std::filesystem::path out_path = (dst / rel_path).lexically_normal();
        std::wstring out_str = out_path.wstring();
        if (out_str.size() <= dst_prefix.size() || out_str.compare(0, dst_prefix.size(), dst_prefix) != 0) {
            throw StoreError("err_extract", strings::err_extract("Unsafe path inside archive: " + e.filename));
        }
        if (e.is_dir) {
            ensure_directory(out_str);
            continue;
        }

        if (e.flags & 0x0001U) {
            throw StoreError("err_extract", strings::err_extract("Encrypted archive entries are not supported: " + e.filename));
        }
        if (e.method == 0 && e.comp_size != e.uncomp_size) {
            throw StoreError("err_extract", strings::err_extract("Corrupted stored entry size: " + e.filename));
        }

        if (out_path.has_parent_path()) {
            ensure_directory(out_path.parent_path().wstring());
        }

        // Read Local File Header to locate compressed data start (overflow-safe)
        if (zip_file_size < 30 || e.local_header_offset > zip_file_size - 30) {
            throw StoreError("err_extract", strings::err_extract("Corrupted local file header."));
        }
        uint8_t lfh[30]{};
        if (!seek_file(hZip, e.local_header_offset) || !read_exact(hZip, lfh, 30) ||
            read_u32(lfh) != 0x04034B50U) {
            throw StoreError("err_extract", strings::err_extract("Invalid local file header signature."));
        }
        uint16_t lfh_name_len = read_u16(lfh + 26);
        uint16_t lfh_extra_len = read_u16(lfh + 28);
        uint64_t lfh_total = 30ULL + static_cast<uint64_t>(lfh_name_len) + static_cast<uint64_t>(lfh_extra_len);
        if (lfh_total > zip_file_size - e.local_header_offset) {
            throw StoreError("err_extract", strings::err_extract("Truncated archive entry header."));
        }
        uint64_t data_offset = e.local_header_offset + lfh_total;
        if (e.comp_size > zip_file_size - data_offset || !seek_file(hZip, data_offset)) {
            throw StoreError("err_extract", strings::err_extract("Truncated archive entry data."));
        }

        HANDLE hOut = CreateFileW(out_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hOut == INVALID_HANDLE_VALUE) {
            throw StoreError("err_extract", strings::err_extract("Cannot create output file: " + e.filename));
        }
        bool entry_ok = false;
        struct OutputFileGuard {
            HANDLE h;
            const std::wstring& path;
            bool& ok;
            ~OutputFileGuard() {
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
                if (!ok) remove_file_if_exists(path);
            }
        } out_guard{hOut, out_str, entry_ok};

        uint32_t actual_crc = 0;
        uint64_t written = 0;

        if (e.method == 0) {
            // Stored (uncompressed)
            uint64_t rem = e.comp_size;
            while (rem > 0) {
                if (cancel_check && cancel_check()) {
                    throw DownloadCancelledError();
                }
                DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(rem, copy_buf.size()));
                if (!read_exact(hZip, copy_buf.data(), chunk)) {
                    throw StoreError("err_extract", strings::err_extract("Unexpected EOF reading entry: " + e.filename));
                }
                actual_crc = crc32_update(actual_crc, copy_buf.data(), chunk);
                if (!write_exact(hOut, copy_buf.data(), chunk)) {
                    throw StoreError("err_extract", strings::err_extract("Write error extracting: " + e.filename));
                }
                rem -= chunk;
                written += chunk;
            }
        } else if (e.method == 8) {
            // Deflate
            Inflater inflater(hZip, e.comp_size, e.uncomp_size, hOut, actual_crc, written, cancel_check);
            if (!inflater.inflate()) {
                throw StoreError("err_extract", strings::err_extract("Deflate decompression failed: " + e.filename));
            }
        } else {
            throw StoreError("err_extract", strings::err_extract("Unsupported compression method: " + std::to_string(e.method)));
        }

        if (actual_crc != e.crc32 || written != e.uncomp_size) {
            throw StoreError("err_extract", strings::err_extract("CRC/size mismatch for entry: " + e.filename));
        }

        entry_ok = true;
        done += e.uncomp_size;
        if (progress_callback) {
            progress_callback(done, total_uncompressed);
        }
    }

    return dst.wstring();
}

} // namespace msstore
