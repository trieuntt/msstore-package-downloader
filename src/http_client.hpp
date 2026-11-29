#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>

namespace msstore {

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::map<std::string, std::string> headers;
    std::string body;
    int connect_timeout_ms = 10000;
    int receive_timeout_ms = 20000;
    bool ignore_ssl_errors = false;
    int max_retries = 3;
};

struct HttpResponse {
    int status_code = 0;
    std::string body;
    std::string error_message;
};

struct StreamMeta {
    int status_code = 0;
    int64_t content_length = -1; // -1 if missing/empty
    std::string content_range;   // e.g. "bytes 1024-2047/2048"
};

using StreamChunkCallback = std::function<bool(const uint8_t* data, size_t len)>; // return false to abort
using StreamHeaderCallback = std::function<bool(const StreamMeta& meta)>;         // return false to stop reading body
using HttpCancelCheck = std::function<bool()>;

class IHttpClient {
public:
    virtual ~IHttpClient() = default;

    // Buffered request with retries on transient errors / 429, 500, 502, 503, 504
    virtual HttpResponse send(const HttpRequest& req) = 0;

    // Streaming GET (supports HTTP Range, cancellation, returns HTTP status code or throws on network error)
    virtual int stream_get(const std::string& url,
                           const std::map<std::string, std::string>& headers,
                           bool ignore_ssl_errors,
                           int connect_timeout_ms,
                           int receive_timeout_ms,
                           StreamHeaderCallback on_headers,
                           StreamChunkCallback on_chunk,
                           HttpCancelCheck cancel_check) = 0;

    // Abort all active in-flight HTTP requests immediately (used on shutdown)
    virtual void close_all() = 0;
};

std::unique_ptr<IHttpClient> create_winhttp_client();

} // namespace msstore
