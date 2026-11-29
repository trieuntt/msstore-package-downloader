#include "http_client.hpp"
#include "types.hpp"
#include "utils.hpp"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace msstore {

namespace {

constexpr size_t kMaxBufferedResponseBytes = 64ULL * 1024ULL * 1024ULL; // 64 MB

bool is_retryable_status(int code) {
    return code == 429 || code == 500 || code == 502 || code == 503 || code == 504;
}

struct ParsedUrl {
    bool is_https = false;
    std::wstring host;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTP_PORT;
    std::wstring path_and_query;
};

bool crack_url(const std::string& url, ParsedUrl& out) {
    std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        return false;
    }
    if (uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) {
        return false;
    }
    out.is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    if (out.host.empty()) return false;
    out.port = uc.nPort;
    out.path_and_query.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0 && uc.lpszExtraInfo) {
        out.path_and_query.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }
    if (out.path_and_query.empty()) {
        out.path_and_query = L"/";
    }
    return true;
}

std::string format_win32_error(DWORD err) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "WinHTTP error %lu", static_cast<unsigned long>(err));
    return buf;
}

class WinHttpClient final : public IHttpClient {
public:
    WinHttpClient() {
        session_ = WinHttpOpen(L"MSStoreDownloader/2.0",
                               WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                               WINHTTP_NO_PROXY_NAME,
                               WINHTTP_NO_PROXY_BYPASS,
                               0);
        if (!session_) {
            session_ = WinHttpOpen(L"MSStoreDownloader/2.0",
                                   WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                   WINHTTP_NO_PROXY_NAME,
                                   WINHTTP_NO_PROXY_BYPASS,
                                   0);
        }
        if (session_) {
            DWORD max_conns = 16;
            WinHttpSetOption(session_, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &max_conns, sizeof(max_conns));
            DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
            if (!WinHttpSetOption(session_, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
                protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
                WinHttpSetOption(session_, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
            }
        }
    }

    ~WinHttpClient() override {
        close_all();
        {
            std::unique_lock<std::mutex> lk(mu_);
            cv_.wait(lk, [this]() { return in_flight_ == 0; });
        }
        if (session_) {
            WinHttpCloseHandle(session_);
            session_ = nullptr;
        }
    }

    void close_all() override {
        std::vector<HINTERNET> reqs_to_close;
        std::vector<HINTERNET> conns_to_close;
        {
            std::lock_guard<std::mutex> lk(mu_);
            closed_.store(true, std::memory_order_release);
            reqs_to_close.assign(active_reqs_.begin(), active_reqs_.end());
            conns_to_close.assign(active_conns_.begin(), active_conns_.end());
            active_reqs_.clear();
            active_conns_.clear();
        }
        cv_.notify_all();
        // Close child request handles before parent connection handles
        for (HINTERNET h : reqs_to_close) {
            WinHttpCloseHandle(h);
        }
        for (HINTERNET h : conns_to_close) {
            WinHttpCloseHandle(h);
        }
    }

    HttpResponse send(const HttpRequest& req) override {
        HttpResponse last_resp;
        int attempts = std::max(1, req.max_retries + 1);
        for (int attempt = 0; attempt < attempts; ++attempt) {
            if (closed_.load(std::memory_order_acquire)) {
                last_resp.error_message = "HTTP client closed";
                return last_resp;
            }
            last_resp = send_once(req);
            bool transient_err = (last_resp.status_code == 0 && !last_resp.error_message.empty());
            bool retry_http = is_retryable_status(last_resp.status_code);
            if (!transient_err && !retry_http) {
                return last_resp;
            }
            if (attempt + 1 < attempts) {
                int shift = std::min(attempt, 10);
                int sleep_ms = 500 * (1 << shift);
                std::unique_lock<std::mutex> lk(mu_);
                if (cv_.wait_for(lk, std::chrono::milliseconds(sleep_ms),
                                 [this]() { return closed_.load(std::memory_order_acquire); })) {
                    last_resp.error_message = "HTTP client closed";
                    return last_resp;
                }
            }
        }
        return last_resp;
    }

    int stream_get(const std::string& url,
                   const std::map<std::string, std::string>& headers,
                   bool ignore_ssl_errors,
                   int connect_timeout_ms,
                   int receive_timeout_ms,
                   StreamHeaderCallback on_headers,
                   StreamChunkCallback on_chunk,
                   HttpCancelCheck cancel_check) override {
        InFlightGuard flight(*this);
        if (!flight.entered() || !session_) {
            throw std::runtime_error("Network error: HTTP session unavailable");
        }

        ParsedUrl pu;
        if (!crack_url(url, pu)) {
            throw std::runtime_error("Network error: Invalid URL");
        }

        HINTERNET hConn = WinHttpConnect(session_, pu.host.c_str(), pu.port, 0);
        if (!hConn) {
            throw std::runtime_error("Network error: " + format_win32_error(GetLastError()));
        }
        HandleGuard conn_guard(*this, hConn, /*is_req=*/false);
        if (!conn_guard.tracked()) {
            throw DownloadCancelledError();
        }

        DWORD flags = pu.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, L"GET", pu.path_and_query.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hReq) {
            throw std::runtime_error("Network error: " + format_win32_error(GetLastError()));
        }
        HandleGuard req_guard(*this, hReq, /*is_req=*/true);
        if (!req_guard.tracked()) {
            throw DownloadCancelledError();
        }

        WinHttpSetTimeouts(hReq, connect_timeout_ms, connect_timeout_ms, 15000, receive_timeout_ms);
        if (pu.is_https && ignore_ssl_errors) {
            DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                              SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE |
                              SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                              SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags, sizeof(sec_flags));
        }

        std::wstring header_block = build_header_block(headers);
        if (!WinHttpSendRequest(hReq,
                                header_block.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : header_block.c_str(),
                                header_block.empty() ? 0 : static_cast<DWORD>(header_block.size()),
                                WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) {
            if (cancel_check && cancel_check()) throw DownloadCancelledError();
            throw std::runtime_error("Network error: " + format_win32_error(GetLastError()));
        }

        if (!WinHttpReceiveResponse(hReq, nullptr)) {
            if (cancel_check && cancel_check()) throw DownloadCancelledError();
            throw std::runtime_error("Network error: " + format_win32_error(GetLastError()));
        }

        DWORD status_code = 0;
        DWORD status_len = sizeof(status_code);
        if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_len,
                                 WINHTTP_NO_HEADER_INDEX)) {
            throw std::runtime_error("Network error: Failed to read HTTP status");
        }

        StreamMeta meta;
        meta.status_code = static_cast<int>(status_code);
        meta.content_length = query_content_length(hReq);
        if (meta.status_code == 206) {
            meta.content_range = query_content_range(hReq);
        }

        if (on_headers && !on_headers(meta)) {
            return meta.status_code;
        }

        constexpr DWORD kChunkSize = 256 * 1024; // 256 KB
        std::vector<uint8_t> buf(kChunkSize);
        for (;;) {
            if (cancel_check && cancel_check()) {
                throw DownloadCancelledError();
            }
            DWORD bytes_read = 0;
            if (!WinHttpReadData(hReq, buf.data(), kChunkSize, &bytes_read)) {
                if (cancel_check && cancel_check()) {
                    throw DownloadCancelledError();
                }
                throw std::runtime_error("Network error: " + format_win32_error(GetLastError()));
            }
            if (bytes_read == 0) {
                break;
            }
            if (on_chunk && !on_chunk(buf.data(), bytes_read)) {
                break;
            }
        }
        return meta.status_code;
    }

private:
    class InFlightGuard {
    public:
        explicit InFlightGuard(WinHttpClient& self) : self_(self) {
            std::lock_guard<std::mutex> lk(self_.mu_);
            if (!self_.closed_.load(std::memory_order_acquire)) {
                ++self_.in_flight_;
                entered_ = true;
            }
        }
        ~InFlightGuard() {
            if (entered_) {
                std::lock_guard<std::mutex> lk(self_.mu_);
                --self_.in_flight_;
                if (self_.in_flight_ == 0) {
                    self_.cv_.notify_all();
                }
            }
        }
        InFlightGuard(const InFlightGuard&) = delete;
        InFlightGuard& operator=(const InFlightGuard&) = delete;
        bool entered() const noexcept { return entered_; }
    private:
        WinHttpClient& self_;
        bool entered_ = false;
    };

    class HandleGuard {
    public:
        HandleGuard(WinHttpClient& self, HINTERNET h, bool is_req)
            : self_(self), h_(h), is_req_(is_req) {
            bool close_now = false;
            {
                std::lock_guard<std::mutex> lk(self_.mu_);
                if (self_.closed_.load(std::memory_order_acquire)) {
                    close_now = true;
                } else {
                    auto& bucket = is_req_ ? self_.active_reqs_ : self_.active_conns_;
                    bucket.insert(h_);
                    tracked_ = true;
                }
            }
            if (close_now && h_) {
                WinHttpCloseHandle(h_);
                h_ = nullptr;
            }
        }
        ~HandleGuard() {
            if (tracked_ && h_) {
                self_.untrack_and_close(h_, is_req_);
            }
        }
        HandleGuard(const HandleGuard&) = delete;
        HandleGuard& operator=(const HandleGuard&) = delete;
        bool tracked() const noexcept { return tracked_; }
    private:
        WinHttpClient& self_;
        HINTERNET h_ = nullptr;
        bool is_req_ = false;
        bool tracked_ = false;
    };

    void untrack_and_close(HINTERNET h, bool is_req) {
        bool should_close = false;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto& bucket = is_req ? active_reqs_ : active_conns_;
            auto it = bucket.find(h);
            if (it != bucket.end()) {
                bucket.erase(it);
                should_close = true;
            }
        }
        if (should_close) {
            WinHttpCloseHandle(h);
        }
    }

    static std::wstring build_header_block(const std::map<std::string, std::string>& headers) {
        std::wstring out;
        for (const auto& [k, v] : headers) {
            out += utf8_to_wide(k);
            out += L": ";
            out += utf8_to_wide(v);
            out += L"\r\n";
        }
        return out;
    }

    static int64_t query_content_length(HINTERNET hReq) {
        wchar_t buf[64]{};
        DWORD len = sizeof(buf);
        if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH,
                                 WINHTTP_HEADER_NAME_BY_INDEX, buf, &len,
                                 WINHTTP_NO_HEADER_INDEX)) {
            return -1;
        }
        std::string s = trim(wide_to_utf8(buf));
        if (s.empty()) return -1;
        errno = 0;
        char* endp = nullptr;
        long long val = std::strtoll(s.c_str(), &endp, 10);
        if (!endp || *endp != '\0' || errno == ERANGE || val < 0) return -1;
        return static_cast<int64_t>(val);
    }

    static std::string query_content_range(HINTERNET hReq) {
        wchar_t buf[128]{};
        DWORD len = sizeof(buf);
        if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE,
                                 WINHTTP_HEADER_NAME_BY_INDEX, buf, &len,
                                 WINHTTP_NO_HEADER_INDEX)) {
            return {};
        }
        return trim(wide_to_utf8(buf));
    }

    HttpResponse send_once(const HttpRequest& req) {
        HttpResponse resp;
        InFlightGuard flight(*this);
        if (!flight.entered() || !session_) {
            resp.error_message = "HTTP session unavailable";
            return resp;
        }

        ParsedUrl pu;
        if (!crack_url(req.url, pu)) {
            resp.error_message = "Invalid URL: " + req.url;
            return resp;
        }

        HINTERNET hConn = WinHttpConnect(session_, pu.host.c_str(), pu.port, 0);
        if (!hConn) {
            resp.error_message = format_win32_error(GetLastError());
            return resp;
        }
        HandleGuard conn_guard(*this, hConn, /*is_req=*/false);
        if (!conn_guard.tracked()) {
            resp.error_message = "HTTP client closed";
            return resp;
        }

        std::wstring wmethod = utf8_to_wide(req.method);
        DWORD flags = pu.is_https ? WINHTTP_FLAG_SECURE : 0;
        HINTERNET hReq = WinHttpOpenRequest(hConn, wmethod.c_str(), pu.path_and_query.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
        if (!hReq) {
            resp.error_message = format_win32_error(GetLastError());
            return resp;
        }
        HandleGuard req_guard(*this, hReq, /*is_req=*/true);
        if (!req_guard.tracked()) {
            resp.error_message = "HTTP client closed";
            return resp;
        }

        WinHttpSetTimeouts(hReq, req.connect_timeout_ms, req.connect_timeout_ms,
                           15000, req.receive_timeout_ms);
        if (pu.is_https && req.ignore_ssl_errors) {
            DWORD sec_flags = SECURITY_FLAG_IGNORE_UNKNOWN_CA |
                              SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE |
                              SECURITY_FLAG_IGNORE_CERT_CN_INVALID |
                              SECURITY_FLAG_IGNORE_CERT_DATE_INVALID;
            WinHttpSetOption(hReq, WINHTTP_OPTION_SECURITY_FLAGS, &sec_flags, sizeof(sec_flags));
        }

        std::wstring header_block = build_header_block(req.headers);
        LPVOID body_ptr = req.body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(req.body.data());
        DWORD body_len = static_cast<DWORD>(req.body.size());

        if (!WinHttpSendRequest(hReq,
                                header_block.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : header_block.c_str(),
                                header_block.empty() ? 0 : static_cast<DWORD>(header_block.size()),
                                body_ptr, body_len, body_len, 0)) {
            resp.error_message = format_win32_error(GetLastError());
            return resp;
        }

        if (!WinHttpReceiveResponse(hReq, nullptr)) {
            resp.error_message = format_win32_error(GetLastError());
            return resp;
        }

        DWORD status_code = 0;
        DWORD status_len = sizeof(status_code);
        if (!WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_len,
                                 WINHTTP_NO_HEADER_INDEX)) {
            resp.error_message = format_win32_error(GetLastError());
            return resp;
        }
        resp.status_code = static_cast<int>(status_code);

        int64_t cl = query_content_length(hReq);
        if (cl > static_cast<int64_t>(kMaxBufferedResponseBytes)) {
            resp.error_message = "Response exceeds maximum buffered size";
            resp.status_code = 0;
            return resp;
        }
        if (cl > 0) {
            resp.body.reserve(static_cast<size_t>(cl));
        }

        std::vector<char> buf(16384);
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                resp.error_message = format_win32_error(GetLastError());
                resp.status_code = 0;
                return resp;
            }
            if (avail == 0) break;
            DWORD to_read = avail < buf.size() ? avail : static_cast<DWORD>(buf.size());
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf.data(), to_read, &got)) {
                resp.error_message = format_win32_error(GetLastError());
                resp.status_code = 0;
                return resp;
            }
            if (got == 0) break;
            if (resp.body.size() + got > kMaxBufferedResponseBytes) {
                resp.error_message = "Response exceeds maximum buffered size";
                resp.status_code = 0;
                resp.body.clear();
                return resp;
            }
            resp.body.append(buf.data(), got);
        }

        return resp;
    }

    HINTERNET session_ = nullptr;
    std::mutex mu_;
    std::condition_variable cv_;
    std::set<HINTERNET> active_conns_;
    std::set<HINTERNET> active_reqs_;
    size_t in_flight_ = 0;
    std::atomic<bool> closed_{false};
};

} // namespace

std::unique_ptr<IHttpClient> create_winhttp_client() {
    return std::make_unique<WinHttpClient>();
}

} // namespace msstore
