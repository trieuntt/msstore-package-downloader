#pragma once

#include "http_client.hpp"
#include "types.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace msstore {

struct SearchStatusEvent {
    std::string key;
    std::string message;
    // Populated for "prog_found"
    std::string product_id;
    std::string title;
    std::string publisher;
};

using SearchStatusCallback = std::function<void(const SearchStatusEvent&)>;
using DownloadProgressCallback = std::function<void(uint64_t downloaded, uint64_t total)>;
using DownloadCancelCheck = std::function<bool()>;

class MSStoreAPI {
public:
    explicit MSStoreAPI(std::unique_ptr<IHttpClient> http = nullptr);
    ~MSStoreAPI() = default;

    void close();

    // Pure helpers (public for direct unit testing)
    static std::string extract_product_id(std::string_view raw);
    static std::string match_package_url(const PackageFile& pkg,
                                         const std::map<std::string, std::string>& digest_map,
                                         const std::vector<std::string>& urls);
    static std::vector<PackageFile> parse_sync_updates_xml(std::string_view raw_xml);
    static std::pair<std::map<std::string, std::string>, std::vector<std::string>>
        parse_file_locations_xml(std::string_view raw_xml);
    static std::string parse_cookie_xml(std::string_view raw_xml);
    static ProductInfo parse_product_info_json(std::string_view product_id, std::string_view json_text);

    // Network steps
    ProductInfo get_product_info(const std::string& product_id);
    std::string get_cookie();
    std::vector<PackageFile> sync_updates(const std::string& cookie,
                                          const std::string& wu_cat_id,
                                          const std::string& ring);
    std::pair<std::map<std::string, std::string>, std::vector<std::string>>
        get_download_locations_for_update(const std::string& update_id,
                                          const std::string& revision,
                                          const std::string& ring);

    // Full parallel search pipeline
    std::pair<ProductInfo, std::vector<PackageFile>> search(
        const std::string& query,
        const std::string& ring = "Retail",
        SearchStatusCallback on_status = nullptr);

    // Re-resolve expired CDN link for a single package
    std::string refresh_package_url(const PackageFile& pkg, const std::string& ring = "Retail");

    // Download with HTTP Range resume, atomic .part rename, and SHA-256/SHA-1 integrity check
    void download_file(const std::string& url,
                       const std::wstring& save_path,
                       DownloadProgressCallback on_progress = nullptr,
                       DownloadCancelCheck cancel_check = nullptr,
                       uint64_t expected_size = 0,
                       const std::string& expected_digest = "",
                       const std::string& expected_digest_sha256 = "");

    // Package sorting matching Python app.py
    static void sort_packages(std::vector<PackageFile>& packages);

private:
    std::shared_ptr<IHttpClient> http_;
};

} // namespace msstore
