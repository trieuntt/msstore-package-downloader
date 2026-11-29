#include "config.hpp"
#include "crypto.hpp"
#include "http_client.hpp"
#include "json.hpp"
#include "ms_store_api.hpp"
#include "soap_templates.hpp"
#include "strings.hpp"
#include "types.hpp"
#include "utils.hpp"
#include "zip_extractor.hpp"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

using namespace msstore;
namespace fs = std::filesystem;

#define CHECK(...)                                                                       \
    do {                                                                                 \
        if (!(__VA_ARGS__)) {                                                            \
            std::cerr << "FAIL at " << __FILE__ << ":" << __LINE__ << ": " #__VA_ARGS__ "\n"; \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

namespace {

std::wstring temp_dir_path() {
    wchar_t buf[MAX_PATH]{};
    GetTempPathW(MAX_PATH, buf);
    std::wstring d = join_path(buf, L"msstore_cpp_tests");
    ensure_directory(d);
    return d;
}

void write_bytes(const std::wstring& path, const std::string& data) {
    std::ofstream ofs(fs::path(path), std::ios::binary | std::ios::trunc);
    CHECK(ofs.good());
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
}

std::string read_bytes(const std::wstring& path) {
    std::ifstream ifs(fs::path(path), std::ios::binary);
    CHECK(ifs.good());
    return std::string((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
}

std::string sha1_b64_of(const std::string& data) {
    StreamHasher h(HashAlgo::SHA1);
    CHECK(h.update(data.data(), data.size()));
    std::vector<uint8_t> d;
    CHECK(h.finish(d));
    return StreamHasher::to_base64(d);
}

std::string sha1_hex_of(const std::string& data) {
    StreamHasher h(HashAlgo::SHA1);
    CHECK(h.update(data.data(), data.size()));
    std::vector<uint8_t> d;
    CHECK(h.finish(d));
    return StreamHasher::to_hex(d);
}

std::string sha256_b64_of(const std::string& data) {
    StreamHasher h(HashAlgo::SHA256);
    CHECK(h.update(data.data(), data.size()));
    std::vector<uint8_t> d;
    CHECK(h.finish(d));
    return StreamHasher::to_base64(d);
}

std::string sha256_hex_of(const std::string& data) {
    StreamHasher h(HashAlgo::SHA256);
    CHECK(h.update(data.data(), data.size()));
    std::vector<uint8_t> d;
    CHECK(h.finish(d));
    return StreamHasher::to_hex(d);
}

class MockHttpClient final : public IHttpClient {
public:
    std::function<HttpResponse(const HttpRequest&)> on_send;
    std::function<int(const std::string&, const std::map<std::string, std::string>&,
                      StreamHeaderCallback, StreamChunkCallback, HttpCancelCheck)> on_stream;

    HttpResponse send(const HttpRequest& req) override {
        if (on_send) return on_send(req);
        return HttpResponse{404, "", "Not mocked"};
    }

    int stream_get(const std::string& url,
                   const std::map<std::string, std::string>& headers,
                   bool, int, int,
                   StreamHeaderCallback on_headers,
                   StreamChunkCallback on_chunk,
                   HttpCancelCheck cancel_check) override {
        if (on_stream) return on_stream(url, headers, on_headers, on_chunk, cancel_check);
        throw std::runtime_error("stream_get not mocked");
    }

    void close_all() override {}
};

// Build a valid ZIP archive with STORED entries (method 0) for unit testing
void create_stored_zip(const std::wstring& zip_path,
                       const std::vector<std::pair<std::string, std::string>>& entries) {
    auto crc32_calc = [](const std::string& s) -> uint32_t {
        uint32_t c = 0xFFFFFFFFU;
        for (unsigned char b : s) {
            c ^= b;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        }
        return c ^ 0xFFFFFFFFU;
    };
    auto push_u16 = [](std::string& o, uint16_t v) {
        o.push_back(static_cast<char>(v & 0xFF));
        o.push_back(static_cast<char>((v >> 8) & 0xFF));
    };
    auto push_u32 = [](std::string& o, uint32_t v) {
        o.push_back(static_cast<char>(v & 0xFF));
        o.push_back(static_cast<char>((v >> 8) & 0xFF));
        o.push_back(static_cast<char>((v >> 16) & 0xFF));
        o.push_back(static_cast<char>((v >> 24) & 0xFF));
    };

    std::string out;
    std::string cd;
    for (const auto& [name, content] : entries) {
        uint32_t offset = static_cast<uint32_t>(out.size());
        uint32_t crc = crc32_calc(content);
        uint32_t sz = static_cast<uint32_t>(content.size());

        // Local file header
        push_u32(out, 0x04034B50U);
        push_u16(out, 20);
        push_u16(out, 0);
        push_u16(out, 0); // STORED
        push_u16(out, 0);
        push_u16(out, 0);
        push_u32(out, crc);
        push_u32(out, sz);
        push_u32(out, sz);
        push_u16(out, static_cast<uint16_t>(name.size()));
        push_u16(out, 0);
        out += name;
        out += content;

        // Central directory header
        push_u32(cd, 0x02014B50U);
        push_u16(cd, 20);
        push_u16(cd, 20);
        push_u16(cd, 0);
        push_u16(cd, 0);
        push_u16(cd, 0);
        push_u16(cd, 0);
        push_u32(cd, crc);
        push_u32(cd, sz);
        push_u32(cd, sz);
        push_u16(cd, static_cast<uint16_t>(name.size()));
        push_u16(cd, 0);
        push_u16(cd, 0);
        push_u16(cd, 0);
        push_u16(cd, 0);
        push_u32(cd, 0);
        push_u32(cd, offset);
        cd += name;
    }

    uint32_t cd_offset = static_cast<uint32_t>(out.size());
    uint32_t cd_size = static_cast<uint32_t>(cd.size());
    out += cd;

    // EOCD
    push_u32(out, 0x06054B50U);
    push_u16(out, 0);
    push_u16(out, 0);
    push_u16(out, static_cast<uint16_t>(entries.size()));
    push_u16(out, static_cast<uint16_t>(entries.size()));
    push_u32(out, cd_size);
    push_u32(out, cd_offset);
    push_u16(out, 0);

    write_bytes(zip_path, out);
}

void test_utilities() {
    std::cout << "[1] Testing utilities, PackageFile, architecture & sorting...\n";
    CHECK(PackageFile{"App.msixbundle", 0}.size_str() == "N/A");
    CHECK(PackageFile{"App.msixbundle", 512}.size_str() == "512 B");
    CHECK(PackageFile{"App.msix", 2048}.size_str() == "2.0 KB");
    CHECK(PackageFile{"App.appx", 5ULL * 1024 * 1024}.size_str() == "5.0 MB");
    CHECK(PackageFile{"App.msix", 2ULL * 1024 * 1024 * 1024}.size_str() == "2.00 GB");
    CHECK(PackageFile{"App_1.0.MSIX"}.extension() == "msix");
    CHECK(PackageFile{"NoExt"}.extension() == "");

    CHECK(get_architecture("Pkg_1.0_x64__abc.msix") == "x64");
    CHECK(get_architecture("Pkg_1.0_arm64__abc.msix") == "ARM64");
    CHECK(get_architecture("Pkg_1.0_x86__abc.appx") == "x86");
    CHECK(get_architecture("Pkg_1.0_arm__abc.appx") == "ARM");
    CHECK(get_architecture("Pkg_1.0_neutral__abc.msixbundle") == "Neutral");
    CHECK(get_architecture("Unknown.cab") == "");

    CHECK(format_size(5120) == "5.0 KB");
    CHECK(format_size(3ULL * 1024 * 1024) == "3.0 MB");
    CHECK(format_size(2ULL * 1024 * 1024 * 1024) == "2.00 GB");

    CHECK(sanitize_filename("App:1.0/x64*?.msix") == "App1.0x64.msix");
    CHECK(html_unescape("&lt;File Name=&quot;a&amp;b&quot;/&gt;") == "<File Name=\"a&b\"/>");

    // Package sorting order: bundles (desc size) -> msix/appx (desc size) -> other -> blockmap/xml/cab
    std::vector<PackageFile> pkgs = {
        {"z.cab", 100},
        {"small.appx", 1000},
        {"big.msix", 5000},
        {"bundle.msixbundle", 2000},
        {"other.bin", 3000},
    };
    MSStoreAPI::sort_packages(pkgs);
    CHECK(pkgs[0].name == "bundle.msixbundle");
    CHECK(pkgs[1].name == "big.msix");
    CHECK(pkgs[2].name == "small.appx");
    CHECK(pkgs[3].name == "other.bin");
    CHECK(pkgs[4].name == "z.cab");
    std::cout << "    OK\n";
}

void test_product_id_and_soap() {
    std::cout << "[2] Testing Product ID extraction & dynamic SOAP builders...\n";
    CHECK(MSStoreAPI::extract_product_id("https://apps.microsoft.com/applications/9WZDNCRFJBMP") == "9WZDNCRFJBMP");
    CHECK(MSStoreAPI::extract_product_id("https://apps.microsoft.com/store/detail/9NCBCSZSJRSB?hl=en-us") == "9NCBCSZSJRSB");
    CHECK(MSStoreAPI::extract_product_id("  9wzdncrfjbmp ") == "9WZDNCRFJBMP");
    CHECK(MSStoreAPI::extract_product_id("https://apps.microsoft.com/detail/9n0dx20hk701?hl=en-us") == "9N0DX20HK701");
    CHECK(MSStoreAPI::extract_product_id("ms-windows-store://pdp/?productId=9wzdncrfhvn5") == "9WZDNCRFHVN5");
    CHECK(MSStoreAPI::extract_product_id("https://www.microsoft.com/p/app/9WZDNCRFJ3TJ") == "9WZDNCRFJ3TJ");

    std::string s1 = build_get_cookie_soap();
    std::string s2 = build_get_cookie_soap();
    CHECK(s1.find("{msg_id}") == std::string::npos);
    CHECK(s1.find("{created}") == std::string::npos);
    CHECK(s1.find("{expires}") == std::string::npos);
    CHECK(s1 != s2);

    std::string su = build_sync_updates_soap("COOKIE_TOKEN", "00000000-0000-0000-0000-000000000000", RELEASE_TYPE_RETAIL, "Retail");
    CHECK(su.find("COOKIE_TOKEN") != std::string::npos);
    CHECK(su.find("{cookie_expires}") == std::string::npos);

    std::string fu = build_get_file_url_soap("11111111-1111-1111-1111-111111111111", "1", RELEASE_TYPE_RETAIL, "WIF");
    CHECK(fu.find("11111111-1111-1111-1111-111111111111") != std::string::npos);
    CHECK(fu.find("FlightRing=WIF") != std::string::npos);
    CHECK(fu.find("{msg_id}") == std::string::npos);

    CHECK(ring_to_flight_ring("Retail") == "Retail");
    CHECK(ring_to_flight_ring("Release Preview") == "RP");
    CHECK(ring_to_flight_ring("Insider Slow") == "WIS");
    CHECK(ring_to_flight_ring("Insider Fast") == "WIF");
    std::cout << "    OK\n";
}

void test_json_and_config() {
    std::cout << "[3] Testing JSON parser/serializer & atomic ConfigStore...\n";
    std::wstring cfg_path = join_path(temp_dir_path(), L"test_config.json");
    DeleteFileW(cfg_path.c_str());

    // Corrupt config resilience
    write_bytes(cfg_path, "{corrupt json");
    ConfigStore store(cfg_path);
    AppConfig loaded = store.load();
    CHECK(!loaded.session.has_value());

    // Roundtrip config + session persistence
    AppConfig cfg;
    cfg.download_dir = join_path(temp_dir_path(), L"CustomSave");
    cfg.window = WindowState{1180, 740, true};
    SessionData sd;
    sd.query = "9N0DX20HK701";
    sd.ring_idx = 2;
    sd.arch_idx = 1;
    sd.product_info = ProductInfo{"9N0DX20HK701", "Windows Terminal", "Microsoft", "11111111-2222-3333-4444-555555555555"};
    sd.packages.push_back(PackageFile{"WinTerm_1.0_x64.msixbundle", 123456, "sha1v", "sha256v", "uid1", "2", "https://cdn/a", "fg1"});
    sd.checked_rows = {0};
    sd.row_states = {RowStatus::Downloading}; // Should normalize to Cancelled on save
    cfg.session = sd;

    CHECK(store.save(cfg));
    CHECK(!file_exists(cfg_path + L".tmp"));

    AppConfig reloaded = store.load();
    CHECK(reloaded.download_dir == cfg.download_dir);
    CHECK(reloaded.window.has_value());
    CHECK(reloaded.window->width == 1180);
    CHECK(reloaded.window->height == 740);
    CHECK(reloaded.window->maximized == true);
    CHECK(reloaded.session.has_value());
    CHECK(reloaded.session->query == "9N0DX20HK701");
    CHECK(reloaded.session->ring_idx == 2);
    CHECK(reloaded.session->arch_idx == 1);
    CHECK(reloaded.session->product_info->title == "Windows Terminal");
    CHECK(reloaded.session->packages.size() == 1);
    CHECK(reloaded.session->packages[0].size == 123456);
    CHECK(reloaded.session->packages[0].digest_sha256 == "sha256v");
    CHECK(reloaded.session->checked_rows.count(0) == 1);
    CHECK(reloaded.session->row_states[0] == RowStatus::Cancelled);

    DeleteFileW(cfg_path.c_str());
    std::cout << "    OK\n";
}

void test_crypto_dual_hash() {
    std::cout << "[4] Testing CNG dual SHA-256 & SHA-1 verification...\n";
    std::string payload;
    for (int i = 0; i < 50; ++i) payload += "MicrosoftStorePackage_Dual_Digest_Verification_Payload";

    std::string s1_b64 = sha1_b64_of(payload);
    std::string s1_hex = sha1_hex_of(payload);
    std::string s256_b64 = sha256_b64_of(payload);
    std::string s256_hex = sha256_hex_of(payload);

    std::wstring fpath = join_path(temp_dir_path(), L"digest_test.bin");
    write_bytes(fpath, payload);

    CHECK(verify_file_digest(fpath, "", s256_b64));
    CHECK(verify_file_digest(fpath, "", s256_hex));
    CHECK(verify_file_digest(fpath, s1_b64, s256_b64));
    // SHA-256 takes precedence over SHA-1
    CHECK(verify_file_digest(fpath, "WRONG_SHA1", s256_b64));
    CHECK(!verify_file_digest(fpath, s1_b64, "WRONG_SHA256"));
    // Fallback to SHA-1 when SHA-256 absent
    CHECK(verify_file_digest(fpath, s1_b64, ""));
    CHECK(verify_file_digest(fpath, s1_hex, ""));
    CHECK(!verify_file_digest(fpath, "WRONG_SHA1", ""));
    // Both empty passes
    CHECK(verify_file_digest(fpath, "", ""));
    // Missing file fails
    CHECK(!verify_file_digest(fpath + L".missing", "", ""));

    DeleteFileW(fpath.c_str());
    std::cout << "    OK\n";
}

void test_search_pipeline_and_parsers() {
    std::cout << "[5] Testing parallel search pipeline, XML <AdditionalDigest> & 404 fast-fail...\n";
    std::string s1 = "DIGEST1";
    std::string s256 = "SHA256DIGEST1";

    std::string dc_json = R"({"Product":{"LocalizedProperties":[{"ProductTitle":"Calc","PublisherName":"MS"}]},"WuCategoryId":"11111111-2222-3333-4444-555555555555"})";
    std::string cookie_xml = R"(<Envelope><Body><GetCookieResponse xmlns="http://www.microsoft.com/SoftwareDistribution/Server/ClientWebService"><GetCookieResult><EncryptedData>COOKIE_XYZ</EncryptedData></GetCookieResult></GetCookieResponse></Body></Envelope>)";
    std::string sync_xml =
        "<Envelope><Body><SyncUpdatesResponse><SyncUpdatesResult>"
        "<NewUpdates><UpdateInfo><ID>1</ID><Xml>&lt;UpdateIdentity UpdateID=\"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\" RevisionNumber=\"1\"/&gt;</Xml></UpdateInfo></NewUpdates>"
        "<Updates><Update><ID>1</ID><Files>"
        "<File Digest=\"" + s1 + "\" FileName=\"guid1.msix\" InstallerSpecificIdentifier=\"Calc_1.0_x64\" Size=\"2048\">"
        "<AdditionalDigest Algorithm=\"SHA256\">" + s256 + "</AdditionalDigest></File>"
        "</Files></Update></Updates>"
        "</SyncUpdatesResult></SyncUpdatesResponse></Body></Envelope>";
    std::string url_xml =
        "<Envelope><Body><GetExtendedUpdateInfo2Response><GetExtendedUpdateInfo2Result>"
        "<FileLocations><FileLocation><FileDigest>" + s1 + "</FileDigest>"
        "<Url>https://cdn.example.com/calc.msix</Url></FileLocation></FileLocations>"
        "</GetExtendedUpdateInfo2Result></GetExtendedUpdateInfo2Response></Body></Envelope>";

    auto mock = std::make_unique<MockHttpClient>();
    auto* mock_ptr = mock.get();
    mock_ptr->on_send = [&](const HttpRequest& req) -> HttpResponse {
        if (req.url.find("displaycatalog") != std::string::npos) {
            return HttpResponse{200, dc_json, ""};
        }
        if (req.body.find("GetCookie") != std::string::npos) {
            return HttpResponse{200, cookie_xml, ""};
        }
        if (req.body.find("SyncUpdates") != std::string::npos) {
            return HttpResponse{200, sync_xml, ""};
        }
        return HttpResponse{200, url_xml, ""};
    };

    MSStoreAPI api(std::move(mock));
    std::vector<std::string> steps;
    auto [info, pkgs] = api.search("9WZDNCRFHVN5", "Retail", [&](const SearchStatusEvent& ev) {
        steps.push_back(ev.key);
    });

    CHECK(info.title == "Calc");
    CHECK(info.publisher == "MS");
    CHECK(info.wu_category_id == "11111111-2222-3333-4444-555555555555");
    CHECK(pkgs.size() == 1);
    CHECK(pkgs[0].name == "Calc_1.0_x64.msix");
    CHECK(pkgs[0].size == 2048);
    CHECK(pkgs[0].digest == s1);
    CHECK(pkgs[0].digest_sha256 == s256);
    CHECK(pkgs[0].download_url == "https://cdn.example.com/calc.msix");
    CHECK(steps.size() == 9);
    CHECK(steps[0] == "prog_lookup" && steps[8] == "prog_done");

    // 404 fast-fail (isolated MSStoreAPI instance to avoid mutating mock callback concurrently)
    {
        auto mock404 = std::make_unique<MockHttpClient>();
        mock404->on_send = [cookie_xml](const HttpRequest& req) -> HttpResponse {
            if (req.url.find("displaycatalog") != std::string::npos) {
                return HttpResponse{404, "{}", ""};
            }
            return HttpResponse{200, cookie_xml, ""};
        };
        MSStoreAPI api404(std::move(mock404));
        bool caught_404 = false;
        try {
            api404.search("9NOTFOUND000");
        } catch (const StoreError& se) {
            caught_404 = (se.key() == "err_app_not_found");
        }
        CHECK(caught_404);
    }

    // Missing WuCategoryId error
    mock_ptr->on_send = [](const HttpRequest&) -> HttpResponse {
        return HttpResponse{200, R"({"Product":{"LocalizedProperties":[{"ProductTitle":"NoCat","PublisherName":"Pub"}]}})", ""};
    };
    bool caught_wucat = false;
    try {
        api.get_product_info("9WZDNCRFHVN5");
    } catch (const StoreError& se) {
        caught_wucat = (se.key() == "err_no_wucat");
    }
    CHECK(caught_wucat);

    // CDN transient 500 -> retry -> fallback <Url>
    int calls = 0;
    mock_ptr->on_send = [&](const HttpRequest&) -> HttpResponse {
        ++calls;
        if (calls == 1) return HttpResponse{500, "err", ""};
        return HttpResponse{200, "<Envelope><Body><Url>https://cdn.example.com/fallback.msix</Url></Body></Envelope>", ""};
    };
    auto [dmap, urls] = api.get_download_locations_for_update("uid-1", "1", "Retail");
    CHECK(dmap.empty());
    CHECK(urls.size() == 1 && urls[0] == "https://cdn.example.com/fallback.msix");
    CHECK(calls == 2);
    std::cout << "    OK\n";
}

void test_download_resume_integrity_and_cancel() {
    std::cout << "[6] Testing atomic download, Range resume (206), 416, corruption & cancellation...\n";
    std::string full_payload;
    for (int i = 0; i < 200; ++i) full_payload += "MSStore_Range_Resume_Feature_Payload_Chunk_";
    const uint64_t total_len = full_payload.size();
    std::string valid_sha1 = sha1_b64_of(full_payload);
    std::string valid_sha256 = sha256_b64_of(full_payload);

    std::wstring target = join_path(temp_dir_path(), L"resume_test.msix");
    std::wstring part = target + L".part";
    DeleteFileW(target.c_str());
    DeleteFileW(part.c_str());

    auto mock = std::make_unique<MockHttpClient>();
    auto* mock_ptr = mock.get();
    MSStoreAPI api(std::move(mock));

    // A. Fresh download with SHA-256 verification
    mock_ptr->on_stream = [&](const std::string&, const std::map<std::string, std::string>& hdrs,
                              StreamHeaderCallback on_h, StreamChunkCallback on_c, HttpCancelCheck) -> int {
        CHECK(hdrs.find("Range") == hdrs.end());
        CHECK(on_h(StreamMeta{200, static_cast<int64_t>(total_len)}));
        on_c(reinterpret_cast<const uint8_t*>(full_payload.data()), full_payload.size());
        return 200;
    };
    api.download_file("http://example.com/a.msix", target, nullptr, nullptr, total_len, valid_sha1, valid_sha256);
    CHECK(file_exists(target));
    CHECK(!file_exists(part));
    CHECK(read_bytes(target) == full_payload);

    // B. Corrupted SHA-256 deletes .part and preserves existing target intact
    bool caught_hash = false;
    try {
        api.download_file("http://example.com/a.msix", target, nullptr, nullptr, total_len, valid_sha1, "BAD_SHA256");
    } catch (const std::runtime_error&) {
        caught_hash = true;
    }
    CHECK(caught_hash);
    CHECK(!file_exists(part));
    CHECK(file_exists(target) && read_bytes(target) == full_payload);

    // C. Truncated stream throws and keeps .part for resume
    mock_ptr->on_stream = [&](const std::string&, const std::map<std::string, std::string>&,
                              StreamHeaderCallback on_h, StreamChunkCallback on_c, HttpCancelCheck) -> int {
        CHECK(on_h(StreamMeta{200, static_cast<int64_t>(total_len)}));
        on_c(reinterpret_cast<const uint8_t*>(full_payload.data()), 1200);
        return 200;
    };
    bool caught_trunc = false;
    try {
        api.download_file("http://example.com/a.msix", target, nullptr, nullptr, total_len, valid_sha1, valid_sha256);
    } catch (const std::runtime_error&) {
        caught_trunc = true;
    }
    CHECK(caught_trunc);
    uint64_t part_sz = 0;
    CHECK(get_file_size(part, part_sz) && part_sz == 1200);

    // D. Resume from .part (Range: bytes=1200- -> HTTP 206)
    DeleteFileW(target.c_str());
    std::string range_seen;
    mock_ptr->on_stream = [&](const std::string&, const std::map<std::string, std::string>& hdrs,
                              StreamHeaderCallback on_h, StreamChunkCallback on_c, HttpCancelCheck) -> int {
        auto it = hdrs.find("Range");
        CHECK(it != hdrs.end());
        range_seen = it->second;
        std::string rem = full_payload.substr(1200);
        CHECK(on_h(StreamMeta{206, static_cast<int64_t>(rem.size())}));
        on_c(reinterpret_cast<const uint8_t*>(rem.data()), rem.size());
        return 206;
    };
    std::vector<std::pair<uint64_t, uint64_t>> prog;
    api.download_file("http://example.com/a.msix", target,
                      [&](uint64_t d, uint64_t t) { prog.push_back({d, t}); },
                      nullptr, total_len, valid_sha1, valid_sha256);
    CHECK(range_seen == "bytes=1200-");
    CHECK(!file_exists(part));
    CHECK(read_bytes(target) == full_payload);
    CHECK(!prog.empty() && prog.front().first == 1200 && prog.back().first == total_len);

    // E. Cancellation preserves .part
    DeleteFileW(target.c_str());
    write_bytes(part, full_payload.substr(0, 500));
    bool caught_cancel = false;
    try {
        api.download_file("http://example.com/a.msix", target, nullptr, []() { return true; }, total_len);
    } catch (const DownloadCancelledError&) {
        caught_cancel = true;
    }
    CHECK(caught_cancel);
    CHECK(get_file_size(part, part_sz) && part_sz == 500);

    // F. HTTP 416 when .part is already complete & valid hash -> atomic rename
    write_bytes(part, full_payload);
    mock_ptr->on_stream = [](const std::string&, const std::map<std::string, std::string>&,
                             StreamHeaderCallback on_h, StreamChunkCallback, HttpCancelCheck) -> int {
        on_h(StreamMeta{416, 0});
        return 416;
    };
    api.download_file("http://example.com/a.msix", target, nullptr, nullptr, total_len, valid_sha1, valid_sha256);
    CHECK(!file_exists(part));
    CHECK(read_bytes(target) == full_payload);

    DeleteFileW(target.c_str());
    DeleteFileW(part.c_str());
    std::cout << "    OK\n";
}

void test_zip_extractor() {
    std::cout << "[7] Testing ZIP/MSIX extractor (STORED, nested dirs, invalid zip, cancel, zip-slip)...\n";
    std::wstring zip_path = join_path(temp_dir_path(), L"MockPkg_1.0_x64.msix");
    std::wstring out_dir = join_path(temp_dir_path(), L"MockPkg_1.0_x64");
    std::error_code ec;
    fs::remove_all(fs::path(out_dir), ec);

    std::string manifest = "<Package><Identity Name='TestPkg'/></Package>";
    std::string logo = "PNG_FAKE_IMAGE_DATA_1234567890";
    create_stored_zip(zip_path, {
        {"AppxManifest.xml", manifest},
        {"Assets/Logo.png", logo}
    });

    int prog_calls = 0;
    uint64_t last_done = 0, last_total = 0;
    std::wstring extracted = extract_package(zip_path, out_dir, [&](uint64_t d, uint64_t t) {
        ++prog_calls;
        last_done = d;
        last_total = t;
    });

    CHECK(dir_exists(extracted));
    CHECK(read_bytes(join_path(extracted, L"AppxManifest.xml")) == manifest);
    CHECK(read_bytes(join_path(join_path(extracted, L"Assets"), L"Logo.png")) == logo);
    CHECK(prog_calls == 2 && last_done == last_total);

    // Invalid archive throws StoreError
    std::wstring bad_zip = join_path(temp_dir_path(), L"bad.msix");
    write_bytes(bad_zip, "NOT A ZIP ARCHIVE");
    bool bad_caught = false;
    try {
        extract_package(bad_zip);
    } catch (const StoreError&) {
        bad_caught = true;
    }
    CHECK(bad_caught);
    DeleteFileW(bad_zip.c_str());

    // Cancellation throws DownloadCancelledError
    bool cancel_caught = false;
    try {
        extract_package(zip_path, out_dir, nullptr, []() { return true; });
    } catch (const DownloadCancelledError&) {
        cancel_caught = true;
    }
    CHECK(cancel_caught);

    // Zip-slip path traversal protection
    std::wstring slip_zip = join_path(temp_dir_path(), L"slip.msix");
    create_stored_zip(slip_zip, {{"../../evil.txt", "pwn"}});
    bool slip_caught = false;
    try {
        extract_package(slip_zip, out_dir);
    } catch (const StoreError&) {
        slip_caught = true;
    }
    CHECK(slip_caught);
    DeleteFileW(slip_zip.c_str());

    DeleteFileW(zip_path.c_str());
    fs::remove_all(fs::path(out_dir), ec);
    std::cout << "    OK\n";
}

// Helper to build a single-entry Deflate (method 8) ZIP archive for Inflater regression tests
void create_deflate_zip(const std::wstring& zip_path,
                        const std::string& entry_name,
                        const std::vector<uint8_t>& comp_bytes,
                        uint32_t declared_crc,
                        uint32_t declared_uncomp_size) {
    auto push_u16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    };
    auto push_u32 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back(static_cast<uint8_t>(x & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
        v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
    };
    std::vector<uint8_t> out;
    // Local file header
    push_u32(out, 0x04034B50U);
    push_u16(out, 20); // version
    push_u16(out, 0);  // flags
    push_u16(out, 8);  // method = Deflate
    push_u16(out, 0);
    push_u16(out, 0);
    push_u32(out, declared_crc);
    push_u32(out, static_cast<uint32_t>(comp_bytes.size()));
    push_u32(out, declared_uncomp_size);
    push_u16(out, static_cast<uint16_t>(entry_name.size()));
    push_u16(out, 0);
    out.insert(out.end(), entry_name.begin(), entry_name.end());
    out.insert(out.end(), comp_bytes.begin(), comp_bytes.end());

    uint32_t cd_off = static_cast<uint32_t>(out.size());
    push_u32(out, 0x02014B50U);
    push_u16(out, 20);
    push_u16(out, 20);
    push_u16(out, 0);
    push_u16(out, 8);
    push_u16(out, 0);
    push_u16(out, 0);
    push_u32(out, declared_crc);
    push_u32(out, static_cast<uint32_t>(comp_bytes.size()));
    push_u32(out, declared_uncomp_size);
    push_u16(out, static_cast<uint16_t>(entry_name.size()));
    push_u16(out, 0);
    push_u16(out, 0);
    push_u16(out, 0);
    push_u16(out, 0);
    push_u32(out, 0);
    push_u32(out, 0); // local header offset
    out.insert(out.end(), entry_name.begin(), entry_name.end());
    uint32_t cd_sz = static_cast<uint32_t>(out.size()) - cd_off;

    // EOCD
    push_u32(out, 0x06054B50U);
    push_u16(out, 0);
    push_u16(out, 0);
    push_u16(out, 1);
    push_u16(out, 1);
    push_u32(out, cd_sz);
    push_u32(out, cd_off);
    push_u16(out, 0);

    std::ofstream ofs(fs::path(zip_path), std::ios::binary | std::ios::trunc);
    ofs.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
}

void test_security_xml_and_deflate() {
    std::cout << "[8] Testing security hardening, XML edge cases & RFC 1951 Deflate...\n";

    // 1. Filename sanitization (traversal, reserved Windows devices, control chars)
    CHECK(sanitize_filename("..") == "package.bin");
    CHECK(sanitize_filename(".") == "package.bin");
    CHECK(sanitize_filename("   ...  ") == "package.bin");
    CHECK(sanitize_filename("CON.txt") == "_CON.txt");
    CHECK(sanitize_filename("nul") == "_nul");
    CHECK(sanitize_filename("bad\x01name.msix.") == "badname.msix");

    // 2. SOAP XML escaping & single-pass placeholder safety
    std::string soap = build_sync_updates_soap("{1}<bad>&\"", "cat-id", "<User />", "Retail");
    CHECK(soap.find("&lt;bad&gt;&amp;&quot;") != std::string::npos);
    CHECK(soap.find("{1}&lt;bad&gt;") != std::string::npos); // {1} inside cookie was NOT substituted with cat-id!

    // 3. XML parser: AdditionalDigest Algorithm discrimination, attribute boundaries, comments, case-insensitive ext
    std::string xml =
        "<Envelope><Body><SyncUpdatesResponse><SyncUpdatesResult>"
        "<!-- <Update><ID>99</ID><File FileName=\"fake.msix\"/></Update> -->"
        "<NewUpdates><UpdateInfo><ID>10</ID>"
        "<Xml>&lt;UpdateIdentity UpdateID=\"aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee\" RevisionNumber=\"2\" /&gt;</Xml>"
        "</UpdateInfo></NewUpdates>"
        "<ExtendedUpdateInfo><Updates><Update><ID>10</ID><Xml>"
        "&lt;Files&gt;"
        "&lt;File MySize=\"999999\" Size=\"4096\" FileName=\"guid1.MSIX\" InstallerSpecificIdentifier=\"App_1.0.msix\" Digest=\"SHA1VAL\"&gt;"
        "&lt;AdditionalDigest Algorithm=\"SHA1\"&gt;WRONG_SHA1&lt;/AdditionalDigest&gt;"
        "&lt;AdditionalDigest Algorithm=\"SHA256\"&gt;RIGHT_SHA256&lt;/AdditionalDigest&gt;"
        "&lt;/File&gt;&lt;/Files&gt;"
        "</Xml></Update></Updates></ExtendedUpdateInfo>"
        "</SyncUpdatesResult></SyncUpdatesResponse></Body></Envelope>";
    auto pkgs = MSStoreAPI::parse_sync_updates_xml(xml);
    CHECK(pkgs.size() == 1);
    CHECK(pkgs[0].size == 4096);
    CHECK(pkgs[0].name == "App_1.0.msix"); // case-insensitive .msix vs .MSIX (no duplicate .msix.MSIX)
    CHECK(pkgs[0].digest == "SHA1VAL");
    CHECK(pkgs[0].digest_sha256 == "RIGHT_SHA256");

    // 4. RFC 1951 Fixed-Huffman Deflate (literals + LZ77 back-reference -> "ABCDABCDABCD")
    struct BitWriter {
        std::vector<uint8_t> bytes;
        uint32_t acc = 0;
        int cnt = 0;
        void write_lsb(uint32_t val, int n) {
            acc |= (val << cnt);
            cnt += n;
            while (cnt >= 8) {
                bytes.push_back(static_cast<uint8_t>(acc & 0xFF));
                acc >>= 8;
                cnt -= 8;
            }
        }
        void write_huff(uint32_t code, int n) {
            for (int i = n - 1; i >= 0; --i) {
                write_lsb((code >> i) & 1U, 1);
            }
        }
        void flush() {
            if (cnt > 0) {
                bytes.push_back(static_cast<uint8_t>(acc & 0xFF));
                acc = 0;
                cnt = 0;
            }
        }
    };

    auto encode_fixed_abcd12 = [](uint32_t dist_code) {
        BitWriter bw;
        bw.write_lsb(1, 1); // BFINAL = 1
        bw.write_lsb(1, 2); // BTYPE = 1 (fixed Huffman)
        for (char c : std::string("ABCD")) {
            bw.write_huff(0x30U + static_cast<uint32_t>(c), 8);
        }
        // Length = 8 -> symbol 262 -> 7-bit fixed code (262 - 256) = 6
        bw.write_huff(6, 7);
        // Distance code (5-bit fixed code; dist_code=3 -> distance 4)
        bw.write_huff(dist_code, 5);
        // End of block (symbol 256 -> 7-bit code 0)
        bw.write_huff(0, 7);
        bw.flush();
        return bw.bytes;
    };

    std::string expected = "ABCDABCDABCD";
    // Compute IEEE CRC-32 of "ABCDABCDABCD"
    uint32_t crc = 0xFFFFFFFFU;
    for (unsigned char b : expected) {
        crc ^= b;
        for (int k = 0; k < 8; ++k) crc = (crc & 1) ? (0xEDB88320U ^ (crc >> 1)) : (crc >> 1);
    }
    crc ^= 0xFFFFFFFFU;

    std::wstring def_zip = join_path(temp_dir_path(), L"deflate_ok.msix");
    std::wstring def_out = join_path(temp_dir_path(), L"deflate_ok_out");
    std::error_code ec;
    fs::remove_all(fs::path(def_out), ec);

    auto valid_stream = encode_fixed_abcd12(3); // distance = 4
    create_deflate_zip(def_zip, "hello.txt", valid_stream, crc, 12);
    std::wstring dest = extract_package(def_zip, def_out);
    CHECK(read_bytes(join_path(dest, L"hello.txt")) == expected);
    fs::remove_all(fs::path(def_out), ec);

    // 5. Zip-bomb guard: stream emits 12 bytes while header declares uncomp_size = 5 -> must fail & clean up file
    create_deflate_zip(def_zip, "bomb.txt", valid_stream, crc, 5);
    bool bomb_caught = false;
    try {
        extract_package(def_zip, def_out);
    } catch (const StoreError&) {
        bomb_caught = true;
    }
    CHECK(bomb_caught);
    CHECK(!file_exists(join_path(def_out, L"bomb.txt")));

    // 6. Invalid LZ77 back-reference distance > total_emitted -> must fail & clean up file
    auto bad_dist_stream = encode_fixed_abcd12(4); // distance = 5 (> 4 emitted bytes!)
    create_deflate_zip(def_zip, "baddist.txt", bad_dist_stream, crc, 12);
    bool baddist_caught = false;
    try {
        extract_package(def_zip, def_out);
    } catch (const StoreError&) {
        baddist_caught = true;
    }
    CHECK(baddist_caught);
    CHECK(!file_exists(join_path(def_out, L"baddist.txt")));

    // 7. Reserved Windows device name inside ZIP rejected
    std::wstring res_zip = join_path(temp_dir_path(), L"reserved.msix");
    create_stored_zip(res_zip, {{"sub/CON.txt", "nope"}});
    bool res_caught = false;
    try {
        extract_package(res_zip, def_out);
    } catch (const StoreError&) {
        res_caught = true;
    }
    CHECK(res_caught);

    DeleteFileW(def_zip.c_str());
    DeleteFileW(res_zip.c_str());
    fs::remove_all(fs::path(def_out), ec);
    std::cout << "    OK\n";
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--extract-test") {
        std::wstring zpath = utf8_to_wide(argv[2]);
        std::wstring outd = utf8_to_wide(argv[3]);
        extract_package(zpath, outd);
        std::cout << "EXTRACT_OK\n";
        return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--live-search") {
        MSStoreAPI live_api;
        auto [info, pkgs] = live_api.search(argv[2], "Retail", [](const SearchStatusEvent& ev) {
            std::cout << "  " << ev.message << "\n";
        });
        std::cout << "LIVE_OK: title='" << info.title << "' publisher='" << info.publisher
                  << "' packages=" << pkgs.size() << "\n";
        CHECK(!info.title.empty() && !pkgs.empty() && !pkgs[0].download_url.empty());
        return 0;
    }
    test_utilities();
    test_product_id_and_soap();
    test_json_and_config();
    test_crypto_dual_hash();
    test_search_pipeline_and_parsers();
    test_download_resume_integrity_and_cancel();
    test_zip_extractor();
    test_security_xml_and_deflate();
    std::cout << "\n=== ALL C++ AUTOMATED TESTS PASSED (8/8 suites) ===\n";
    return 0;
}
