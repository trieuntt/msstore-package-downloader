#pragma once

#include <cstddef>
#include <string>

namespace msstore::strings {

// Static UI strings
inline constexpr const char* APP_TITLE           = "Microsoft Store Package Downloader";
inline constexpr const char* APP_SUBTITLE        = "Direct Microsoft FE3 SOAP connection \xE2\x80\xA2 Official .msix / .appx packages";
inline constexpr const char* OPEN_FOLDER         = "&Open save folder";
inline constexpr const char* CHANGE_FOLDER       = "&Change...";
inline constexpr const char* CLEAR_LIST          = "C&lear session";
inline constexpr const char* CHOOSE_FOLDER_TITLE = "Choose save folder";
inline constexpr const char* SEARCH              = "&Search";
inline constexpr const char* SEARCHING           = "Searching...";
inline constexpr const char* INFO_IDLE_TITLE     = "No application loaded";
inline constexpr const char* INFO_IDLE_META      = "Enter a Product ID or Microsoft Store link above, then press Search.";
inline constexpr const char* EMPTY_TABLE_IDLE_TITLE   = "No packages loaded";
inline constexpr const char* EMPTY_TABLE_IDLE_HINT    = "Enter a Product ID or Microsoft Store URL above and click Search.";
inline constexpr const char* EMPTY_TABLE_FILTER_TITLE = "No matching packages";
inline constexpr const char* INFO_INIT           = "Initializing Microsoft FE3 SOAP session...";
inline constexpr const char* STATUS_READY_SELECT = "Search complete \xE2\x80\xA2 Select packages below to download.";
inline constexpr const char* STATUS_SESSION_RESTORED = "Previous session restored \xE2\x80\xA2 Select packages below to download.";
inline constexpr const char* NO_FILES_FOUND      = "No downloadable packages found for this ring.";
inline constexpr const char* ARCH_LABEL          = "&Architecture:";
inline constexpr const char* ARCH_ALL            = "All";
inline constexpr const char* ARCH_OTHER          = "Other";
inline constexpr const char* DOWNLOAD            = "&Download selected";
inline constexpr const char* BTN_CANCEL          = "&Cancel";
inline constexpr const char* BTN_CANCELLING      = "Cancelling...";

inline constexpr const char* COL_NAME            = "Package name";
inline constexpr const char* COL_FORMAT          = "Format";
inline constexpr const char* COL_ARCH            = "Architecture";
inline constexpr const char* COL_SIZE            = "Size";
inline constexpr const char* COL_STATUS          = "Status";

inline constexpr const char* ST_READY            = "";
inline constexpr const char* ST_WAITING          = "Waiting";
inline constexpr const char* ST_DOWNLOADING      = "Downloading";
inline constexpr const char* ST_DONE             = "Done";
inline constexpr const char* ST_ERROR            = "Error";
inline constexpr const char* ST_CANCELLED        = "Cancelled";

inline constexpr const char* CTX_DOWNLOAD_ONE    = "Download this package";
inline constexpr const char* CTX_CANCEL          = "Cancel download";
inline constexpr const char* CTX_COPY_URL        = "Copy download link";
inline constexpr const char* CTX_COPY_NAME       = "Copy package name";
inline constexpr const char* CTX_OPEN_LOCATION   = "Open file location";
inline constexpr const char* CTX_EXTRACT         = "Extract package files";

inline constexpr const char* MSG_COPIED_URL      = "Copied download link to clipboard";
inline constexpr const char* MSG_COPIED_NAME     = "Copied package name to clipboard";
inline constexpr const char* MSG_DL_CANCELLING   = "Cancelling active download...";

inline constexpr const char* WARN_MISSING_CONTENT = "Please enter a Product ID (e.g. 9WZDNCRFJBMP) or a Microsoft Store link.";
inline constexpr const char* WARN_NOSEL_CONTENT   = "Please select at least one file in the table to download.";
inline constexpr const char* ERR_COOKIE           = "Could not obtain a session token from Microsoft FE3 server.";

inline constexpr const char* PROG_COOKIE          = "Step 2/4 \xE2\x80\xA2 Requesting session token from Microsoft FE3...";
inline constexpr const char* PROG_COOKIE_OK       = "Step 2/4 \xE2\x80\xA2 Session token received";

inline constexpr const char* RING_DISPLAY_NAMES[4] = {
    "Retail (Stable)",
    "Release Preview",
    "Insider Slow (Beta)",
    "Insider Fast (Dev/Canary)"
};

inline constexpr const char* RING_API_NAMES[4] = {
    "Retail",
    "Release Preview",
    "Insider Slow",
    "Insider Fast"
};

inline constexpr const char* ARCH_FILTERS[5] = {
    "x64", "x86", "ARM64", "ARM", "Neutral"
};

// Formatted message helpers
inline std::string empty_table_filtered(const std::string& arch) {
    return "No packages match the '" + arch + "' architecture filter.";
}
inline std::string info_connecting(const std::string& query) {
    return "Searching Microsoft Store: " + query + "...";
}
inline std::string files_ready(size_t n) {
    return std::to_string(n) + " files ready";
}
inline std::string files_ready_filtered(size_t vis, size_t n, const std::string& arch) {
    return std::to_string(vis) + " of " + std::to_string(n) + " files ready (Filtered by " + arch + ")";
}
inline std::string status_session_resumable(size_t n) {
    return "Previous session restored \xE2\x80\xA2 " + std::to_string(n) + " interrupted/partial package(s) ready to resume.";
}
inline std::string selected_summary(size_t sel, size_t vis, const std::string& size_str) {
    return "Selected: " + std::to_string(sel) + "/" + std::to_string(vis) + " files (" + size_str + ")";
}
inline std::string ctx_download(size_t n) {
    return "Download selected (" + std::to_string(n) + ")";
}
inline std::string msg_dl_starting(size_t idx, size_t total, const std::string& name) {
    return "Downloading (" + std::to_string(idx) + "/" + std::to_string(total) + "): " + name + "...";
}
inline std::string msg_dl_resuming(size_t idx, size_t total, const std::string& name,
                                   int pct, const std::string& dl, const std::string& size) {
    return "Resuming (" + std::to_string(idx) + "/" + std::to_string(total) + "): " + name +
           " from " + dl + " \xE2\x80\x94 " + std::to_string(pct) + "% (" + dl + " / " + size + ")";
}
inline std::string msg_dl_progress(size_t idx, size_t total, const std::string& name,
                                   int pct, const std::string& dl, const std::string& size) {
    return "Downloading (" + std::to_string(idx) + "/" + std::to_string(total) + "): " + name +
           " \xE2\x80\x94 " + std::to_string(pct) + "% (" + dl + " / " + size + ")";
}
inline std::string msg_dl_cancelled(size_t ok) {
    return "Download cancelled (" + std::to_string(ok) + " completed)";
}
inline std::string msg_extracting(const std::string& name) {
    return "Extracting: " + name + "...";
}
inline std::string ok_extract(const std::string& folder) {
    return "Extracted package successfully to: " + folder;
}
inline std::string err_extract(const std::string& msg) {
    return "Extraction failed: " + msg;
}
inline std::string save_dir_label(const std::string& path) {
    return "Save folder: " + path;
}
inline std::string ok_dl_content(size_t ok, const std::string& folder) {
    return "Download complete: Saved " + std::to_string(ok) + " file(s) to " + folder;
}
inline std::string err_dl_content(size_t ok, size_t fail, const std::string& folder) {
    return "Download finished: " + std::to_string(ok) + " succeeded, " +
           std::to_string(fail) + " failed (Folder: " + folder + ")";
}
inline std::string err_dl_all_failed(size_t fail) {
    return "Download failed: " + std::to_string(fail) + " file(s) could not be downloaded.";
}
inline std::string err_app_not_found(const std::string& id) {
    return "No application found matching Product ID: " + id;
}
inline std::string err_no_wucat(const std::string& title) {
    return "'" + title + "' does not expose a WuCategoryId for offline package download.";
}
inline std::string err_network(const std::string& msg) {
    return "Network / server error: " + msg;
}
inline std::string prog_lookup(const std::string& id) {
    return "Step 1/4 \xE2\x80\xA2 Looking up product metadata (" + id + ")...";
}
inline std::string prog_found(const std::string& title, const std::string& publisher) {
    return "Step 1/4 \xE2\x80\xA2 Found: " + title + " (" + publisher + ")";
}
inline std::string prog_sync(const std::string& ring) {
    return "Step 3/4 \xE2\x80\xA2 Syncing package catalog (Ring: " + ring + ")...";
}
inline std::string prog_sync_ok(size_t n) {
    return "Step 3/4 \xE2\x80\xA2 Synced " + std::to_string(n) + " package entries";
}
inline std::string prog_resolve(size_t n) {
    return "Step 4/4 \xE2\x80\xA2 Resolving CDN links for " + std::to_string(n) + " package groups...";
}
inline std::string prog_cdn(size_t done, size_t total) {
    return "Step 4/4 \xE2\x80\xA2 Resolving Microsoft CDN links (" + std::to_string(done) + "/" + std::to_string(total) + ")...";
}
inline std::string prog_done(size_t n) {
    return "Completed \xE2\x80\xA2 " + std::to_string(n) + " files ready to download.";
}

} // namespace msstore::strings
