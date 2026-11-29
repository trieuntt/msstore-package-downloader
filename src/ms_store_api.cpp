#include "ms_store_api.hpp"
#include "crypto.hpp"
#include "json.hpp"
#include "soap_templates.hpp"
#include "strings.hpp"
#include "utils.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace msstore {

namespace {

constexpr const char* FE3_URL = "https://fe3.delivery.mp.microsoft.com/ClientWebService/client.asmx";
constexpr const char* FE3_SECURED_URL = "https://fe3.delivery.mp.microsoft.com/ClientWebService/client.asmx/secured";
constexpr size_t CDN_WORKERS = 8;

std::map<std::string, std::string> soap_headers() {
    return {
        {"Content-Type", "application/soap+xml; charset=utf-8"},
        {"Cache-Control", "no-cache, no-store"},
        {"Pragma", "no-cache"}
    };
}

std::map<std::string, std::string> rest_headers() {
    return {
        {"Cache-Control", "no-cache, no-store"},
        {"Pragma", "no-cache"}
    };
}

bool is_alnum_ascii(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

bool is_word_char(char c) {
    return is_alnum_ascii(c) || c == '_';
}

bool is_hex_or_dash(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '-';
}

bool is_delim_or_end(std::string_view s, size_t idx) {
    if (idx >= s.size()) return true;
    char c = s[idx];
    return c == '/' || c == '?' || c == '#' || c == '&';
}

bool is_delim_no_slash_or_end(std::string_view s, size_t idx) {
    if (idx >= s.size()) return true;
    char c = s[idx];
    return c == '?' || c == '#' || c == '&';
}

bool is_12_alnum(std::string_view s, size_t pos) {
    if (pos + 12 > s.size()) return false;
    for (size_t i = 0; i < 12; ++i) {
        if (!is_alnum_ascii(s[pos + i])) return false;
    }
    return true;
}

bool is_guid_36(std::string_view s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        if (!is_hex_or_dash(s[i])) return false;
    }
    return true;
}

std::string url_encode_path_segment(std::string_view s) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0x0F]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

bool is_ws_ascii(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Find end '>' of an XML tag, respecting quoted attribute values
size_t find_xml_tag_end(std::string_view xml, size_t start) {
    char quote = 0;
    for (size_t i = start; i < xml.size(); ++i) {
        char c = xml[i];
        if (quote != 0) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            return i;
        }
    }
    return std::string_view::npos;
}

// Extract attribute value like Name="..." or Name='...' with proper word boundary before attr_name
std::string extract_xml_attr(std::string_view attrs, std::string_view attr_name) {
    if (attr_name.empty()) return {};
    size_t pos = 0;
    while (pos < attrs.size()) {
        size_t found = attrs.find(attr_name, pos);
        if (found == std::string_view::npos) return {};
        bool left_ok = (found == 0 || is_ws_ascii(attrs[found - 1]));
        size_t after = found + attr_name.size();
        if (left_ok) {
            while (after < attrs.size() && is_ws_ascii(attrs[after])) ++after;
            if (after < attrs.size() && attrs[after] == '=') {
                ++after;
                while (after < attrs.size() && is_ws_ascii(attrs[after])) ++after;
                if (after < attrs.size() && (attrs[after] == '"' || attrs[after] == '\'')) {
                    char q = attrs[after++];
                    size_t end = attrs.find(q, after);
                    if (end != std::string_view::npos) {
                        return std::string(attrs.substr(after, end - after));
                    }
                    return {};
                }
            }
        }
        pos = found + 1;
    }
    return {};
}

// Extract inner text (and optional open-tag attributes) of first <...TagName...>TEXT</...TagName>
bool find_xml_tag_ex(std::string_view xml, std::string_view local_name,
                     size_t start_pos, std::string& out_content,
                     std::string* out_attrs, size_t& next_pos) {
    size_t pos = start_pos;
    while (pos < xml.size()) {
        size_t lt = xml.find('<', pos);
        if (lt == std::string_view::npos) return false;
        // Skip XML comments <!-- ... -->
        if (lt + 4 <= xml.size() && xml.substr(lt, 4) == "<!--") {
            size_t cend = xml.find("-->", lt + 4);
            if (cend == std::string_view::npos) return false;
            pos = cend + 3;
            continue;
        }
        if (lt + 1 < xml.size() && (xml[lt + 1] == '/' || xml[lt + 1] == '?' || xml[lt + 1] == '!')) {
            size_t gt = find_xml_tag_end(xml, lt + 1);
            if (gt == std::string_view::npos) return false;
            pos = gt + 1;
            continue;
        }
        size_t gt = find_xml_tag_end(xml, lt + 1);
        if (gt == std::string_view::npos) return false;

        // Tag name ends at whitespace, '/', or '>'
        size_t name_end = lt + 1;
        while (name_end < gt && !is_ws_ascii(xml[name_end]) && xml[name_end] != '/') {
            ++name_end;
        }
        std::string_view full_tag = xml.substr(lt + 1, name_end - (lt + 1));
        size_t colon = full_tag.rfind(':');
        std::string_view lname = (colon == std::string_view::npos) ? full_tag : full_tag.substr(colon + 1);

        if (lname == local_name) {
            bool self_closing = (gt > lt + 1 && xml[gt - 1] == '/');
            if (out_attrs) {
                size_t attr_end = self_closing ? (gt - 1) : gt;
                out_attrs->assign(name_end < attr_end ? xml.substr(name_end, attr_end - name_end) : std::string_view{});
            }
            if (self_closing) {
                out_content.clear();
                next_pos = gt + 1;
                return true;
            }
            // Find matching closing tag </...local_name> (skipping comments)
            size_t search = gt + 1;
            while (search < xml.size()) {
                size_t clt = xml.find('<', search);
                if (clt == std::string_view::npos) return false;
                if (clt + 4 <= xml.size() && xml.substr(clt, 4) == "<!--") {
                    size_t cend = xml.find("-->", clt + 4);
                    if (cend == std::string_view::npos) return false;
                    search = cend + 3;
                    continue;
                }
                if (clt + 1 < xml.size() && xml[clt + 1] == '/') {
                    size_t cgt = xml.find('>', clt + 2);
                    if (cgt == std::string_view::npos) return false;
                    std::string_view ctag = xml.substr(clt + 2, cgt - (clt + 2));
                    while (!ctag.empty() && is_ws_ascii(ctag.back())) ctag.remove_suffix(1);
                    size_t ccolon = ctag.rfind(':');
                    std::string_view clname = (ccolon == std::string_view::npos) ? ctag : ctag.substr(ccolon + 1);
                    if (clname == local_name) {
                        out_content.assign(xml.substr(gt + 1, clt - (gt + 1)));
                        next_pos = cgt + 1;
                        return true;
                    }
                    search = cgt + 1;
                } else {
                    search = clt + 1;
                }
            }
            return false;
        }
        pos = gt + 1;
    }
    return false;
}

bool find_xml_tag_content(std::string_view xml, std::string_view local_name,
                          size_t start_pos, std::string& out_content, size_t& next_pos) {
    return find_xml_tag_ex(xml, local_name, start_pos, out_content, nullptr, next_pos);
}

std::string find_wu_category_id_in_json(const JsonValue& node) {
    if (node.is_object()) {
        if (const auto* wu = node.get("WuCategoryId"); wu && wu->is_string()) {
            const std::string& cand = wu->as_string();
            if (is_guid_36(cand)) return cand;
        }
        for (const auto& [k, v] : node.as_object()) {
            if (k == "WuCategoryId") continue;
            std::string found = find_wu_category_id_in_json(v);
            if (!found.empty()) return found;
        }
    } else if (node.is_array()) {
        for (const auto& elem : node.as_array()) {
            std::string found = find_wu_category_id_in_json(elem);
            if (!found.empty()) return found;
        }
    }
    return {};
}

std::string get_cookie_with_client(const std::shared_ptr<IHttpClient>& client) {
    HttpRequest req;
    req.method = "POST";
    req.url = FE3_URL;
    req.headers = soap_headers();
    req.body = build_get_cookie_soap();
    req.connect_timeout_ms = 10000;
    req.receive_timeout_ms = 15000;

    HttpResponse resp = client->send(req);
    if (resp.status_code == 0) {
        throw std::runtime_error(resp.error_message.empty() ? "Network request failed" : resp.error_message);
    }
    if (resp.status_code >= 400) {
        throw HttpStatusError(resp.status_code, "HTTP " + std::to_string(resp.status_code));
    }
    return MSStoreAPI::parse_cookie_xml(resp.body);
}

} // namespace

MSStoreAPI::MSStoreAPI(std::unique_ptr<IHttpClient> http)
    : http_(http ? std::shared_ptr<IHttpClient>(std::move(http))
                 : std::shared_ptr<IHttpClient>(create_winhttp_client())) {}

void MSStoreAPI::close() {
    if (http_) http_->close_all();
}

std::string MSStoreAPI::extract_product_id(std::string_view raw_in) {
    std::string raw = trim(raw_in);
    if (raw.size() == 12 && is_12_alnum(raw, 0)) {
        return to_upper_ascii(raw);
    }

    std::string lower = to_lower_ascii(raw);

    // 1. /detail/<12>(?:[/?#&]|$)
    {
        size_t pos = 0;
        while ((pos = lower.find("/detail/", pos)) != std::string::npos) {
            size_t id_pos = pos + 8;
            if (is_12_alnum(raw, id_pos) && is_delim_or_end(raw, id_pos + 12)) {
                return to_upper_ascii(std::string_view(raw).substr(id_pos, 12));
            }
            pos += 8;
        }
    }

    // 2. productId[=/]<12>(?:[/?#&]|$)
    {
        size_t pos = 0;
        while ((pos = lower.find("productid", pos)) != std::string::npos) {
            size_t sep = pos + 9;
            if (sep < raw.size() && (raw[sep] == '=' || raw[sep] == '/')) {
                size_t id_pos = sep + 1;
                if (is_12_alnum(raw, id_pos) && is_delim_or_end(raw, id_pos + 12)) {
                    return to_upper_ascii(std::string_view(raw).substr(id_pos, 12));
                }
            }
            pos += 9;
        }
    }

    // 3. /<12>(?:[?#&]|$)
    {
        size_t pos = 0;
        while ((pos = raw.find('/', pos)) != std::string::npos) {
            size_t id_pos = pos + 1;
            if (is_12_alnum(raw, id_pos) && is_delim_no_slash_or_end(raw, id_pos + 12)) {
                return to_upper_ascii(std::string_view(raw).substr(id_pos, 12));
            }
            pos += 1;
        }
    }

    // 4. \b(9[A-Za-z0-9]{11})\b
    for (size_t i = 0; i + 12 <= raw.size(); ++i) {
        if (raw[i] == '9' && is_12_alnum(raw, i)) {
            bool left_ok = (i == 0 || !is_word_char(raw[i - 1]));
            bool right_ok = (i + 12 == raw.size() || !is_word_char(raw[i + 12]));
            if (left_ok && right_ok) {
                return to_upper_ascii(std::string_view(raw).substr(i, 12));
            }
        }
    }

    // 5. Strip scheme://host and scan \b([A-Za-z0-9]{12})\b
    std::string_view target = raw;
    size_t scheme_sep = target.find("://");
    if (scheme_sep != std::string_view::npos) {
        bool valid_scheme = scheme_sep > 0;
        for (size_t i = 0; i < scheme_sep && valid_scheme; ++i) {
            char c = target[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) valid_scheme = false;
        }
        if (valid_scheme) {
            size_t slash = target.find('/', scheme_sep + 3);
            target = (slash == std::string_view::npos) ? std::string_view{} : target.substr(slash);
        }
    }

    for (size_t i = 0; i + 12 <= target.size(); ++i) {
        if (is_12_alnum(target, i)) {
            bool left_ok = (i == 0 || !is_word_char(target[i - 1]));
            bool right_ok = (i + 12 == target.size() || !is_word_char(target[i + 12]));
            if (left_ok && right_ok) {
                return to_upper_ascii(target.substr(i, 12));
            }
        }
    }

    return to_upper_ascii(raw);
}

ProductInfo MSStoreAPI::parse_product_info_json(std::string_view product_id, std::string_view json_text) {
    JsonValue root;
    if (!JsonValue::parse(json_text, root) || !root.is_object()) {
        throw std::runtime_error("Invalid DisplayCatalog JSON response");
    }

    std::string title = "Unknown";
    std::string publisher;

    if (const auto* prod = root.get("Product"); prod && prod->is_object()) {
        if (const auto* locs = prod->get("LocalizedProperties"); locs && locs->is_array() && !locs->as_array().empty()) {
            const auto& first = locs->as_array()[0];
            if (first.is_object()) {
                if (const auto* t = first.get("ProductTitle"); t && t->is_string() && !t->as_string().empty()) {
                    title = t->as_string();
                }
                if (const auto* p = first.get("PublisherName"); p && p->is_string()) {
                    publisher = p->as_string();
                }
            }
        }
    }

    // Search parsed JSON tree for "WuCategoryId" : "<36-char-guid>"
    std::string wu_cat_id = find_wu_category_id_in_json(root);

    if (wu_cat_id.empty()) {
        throw StoreError("err_no_wucat", strings::err_no_wucat(title));
    }

    ProductInfo info;
    info.product_id = std::string(product_id);
    info.title = std::move(title);
    info.publisher = std::move(publisher);
    info.wu_category_id = std::move(wu_cat_id);
    return info;
}

ProductInfo MSStoreAPI::get_product_info(const std::string& product_id) {
    HttpRequest req;
    req.method = "GET";
    req.url = "https://displaycatalog.mp.microsoft.com/v7.0/products/" +
              url_encode_path_segment(product_id) + "?market=US&languages=en-us";
    req.headers = rest_headers();
    req.connect_timeout_ms = 10000;
    req.receive_timeout_ms = 15000;

    HttpResponse resp = http_->send(req);
    if (resp.status_code == 404) {
        throw StoreError("err_app_not_found", strings::err_app_not_found(product_id));
    }
    if (resp.status_code == 0) {
        throw std::runtime_error(resp.error_message.empty() ? "Network request failed" : resp.error_message);
    }
    if (resp.status_code >= 400) {
        throw HttpStatusError(resp.status_code, "HTTP " + std::to_string(resp.status_code));
    }
    return parse_product_info_json(product_id, resp.body);
}

std::string MSStoreAPI::parse_cookie_xml(std::string_view raw_xml) {
    std::string token;
    size_t next = 0;
    if (!find_xml_tag_content(raw_xml, "EncryptedData", 0, token, next) || token.empty()) {
        throw StoreError("err_cookie", strings::ERR_COOKIE);
    }
    return trim(token);
}

std::string MSStoreAPI::get_cookie() {
    return get_cookie_with_client(http_);
}

std::vector<PackageFile> MSStoreAPI::parse_sync_updates_xml(std::string_view raw_xml) {
    // 1. Parse UpdateIdentity (UpdateID, Revision) from <UpdateInfo> keyed by <ID>
    std::unordered_map<std::string, std::pair<std::string, std::string>> id_to_identity;
    {
        size_t pos = 0;
        std::string block;
        while (find_xml_tag_content(raw_xml, "UpdateInfo", pos, block, pos)) {
            std::string id_str;
            size_t dummy = 0;
            if (!find_xml_tag_content(block, "ID", 0, id_str, dummy)) continue;
            id_str = trim(id_str);
            if (id_str.empty()) continue;

            // Unescape block in case UpdateIdentity is inside <Xml>&lt;...&gt;</Xml>
            std::string unescaped = html_unescape(block);
            std::string uid = extract_xml_attr(unescaped, "UpdateID");
            if (!is_guid_36(uid)) continue;
            std::string rev = extract_xml_attr(unescaped, "RevisionNumber");
            if (rev.empty()) rev = "1";
            id_to_identity[id_str] = {std::move(uid), std::move(rev)};
        }
    }

    // 2. Parse <File ...> entries from <Update> blocks with matching <ID>
    std::vector<PackageFile> packages;
    {
        size_t pos = 0;
        std::string block;
        while (find_xml_tag_content(raw_xml, "Update", pos, block, pos)) {
            std::string id_str;
            size_t dummy = 0;
            if (!find_xml_tag_content(block, "ID", 0, id_str, dummy)) continue;
            id_str = trim(id_str);
            auto it = id_to_identity.find(id_str);
            if (it == id_to_identity.end()) continue;

            const auto& [update_id, revision] = it->second;
            std::string inner = html_unescape(block);

            // Scan every <File ...>...</File> or <File .../>
            size_t fpos = 0;
            while (fpos < inner.size()) {
                size_t tag_start = inner.find("<File", fpos);
                if (tag_start == std::string::npos) break;
                if (tag_start + 5 >= inner.size() ||
                    (inner[tag_start + 5] != ' ' && inner[tag_start + 5] != '\t' &&
                     inner[tag_start + 5] != '\r' && inner[tag_start + 5] != '\n')) {
                    fpos = tag_start + 5;
                    continue;
                }
                size_t gt = inner.find('>', tag_start + 5);
                if (gt == std::string::npos) break;

                bool self_closing = (inner[gt - 1] == '/');
                std::string_view attrs = self_closing
                    ? std::string_view(inner).substr(tag_start + 5, gt - 1 - (tag_start + 5))
                    : std::string_view(inner).substr(tag_start + 5, gt - (tag_start + 5));

                std::string_view file_body;
                if (self_closing) {
                    fpos = gt + 1;
                } else {
                    size_t close_pos = inner.find("</File>", gt + 1);
                    if (close_pos == std::string::npos) {
                        fpos = gt + 1;
                    } else {
                        file_body = std::string_view(inner).substr(gt + 1, close_pos - (gt + 1));
                        fpos = close_pos + 7;
                    }
                }

                std::string fn = extract_xml_attr(attrs, "FileName");
                std::string ins = extract_xml_attr(attrs, "InstallerSpecificIdentifier");
                std::string sz_str = extract_xml_attr(attrs, "Size");
                std::string dg = extract_xml_attr(attrs, "Digest");

                std::string dg256;
                if (!file_body.empty()) {
                    size_t ad_pos = 0;
                    std::string ad_val;
                    std::string ad_attrs;
                    while (find_xml_tag_ex(file_body, "AdditionalDigest", ad_pos, ad_val, &ad_attrs, ad_pos)) {
                        std::string alg = extract_xml_attr(ad_attrs, "Algorithm");
                        ad_val = trim(ad_val);
                        if (ad_val.empty()) continue;
                        if (alg.empty() || iequals_ascii(alg, "SHA256") || iequals_ascii(alg, "SHA-256")) {
                            dg256 = std::move(ad_val);
                            break;
                        } else if (dg.empty() && (iequals_ascii(alg, "SHA1") || iequals_ascii(alg, "SHA-1"))) {
                            dg = std::move(ad_val);
                        }
                    }
                }

                uint64_t sz = 0;
                if (!sz_str.empty()) {
                    sz = std::strtoull(sz_str.c_str(), nullptr, 10);
                }

                std::string ext;
                auto dot = fn.rfind('.');
                if (dot != std::string::npos && dot + 1 < fn.size()) {
                    ext = fn.substr(dot + 1);
                }

                std::string real_name;
                if (!ins.empty()) {
                    std::string dot_ext = "." + ext;
                    if (!ext.empty() &&
                        (ins.size() < dot_ext.size() ||
                         !iequals_ascii(std::string_view(ins).substr(ins.size() - dot_ext.size()), dot_ext))) {
                        real_name = ins + dot_ext;
                    } else {
                        real_name = ins;
                    }
                } else {
                    real_name = fn;
                }

                auto first_dot = fn.find('.');
                std::string file_guid = (first_dot != std::string::npos) ? fn.substr(0, first_dot) : fn;

                PackageFile pkg;
                pkg.name = std::move(real_name);
                pkg.size = sz;
                pkg.digest = std::move(dg);
                pkg.digest_sha256 = std::move(dg256);
                pkg.update_id = update_id;
                pkg.revision = revision;
                pkg.file_guid = std::move(file_guid);
                packages.push_back(std::move(pkg));
            }
        }
    }

    return packages;
}

std::vector<PackageFile> MSStoreAPI::sync_updates(const std::string& cookie,
                                                  const std::string& wu_cat_id,
                                                  const std::string& ring) {
    HttpRequest req;
    req.method = "POST";
    req.url = FE3_URL;
    req.headers = soap_headers();
    req.body = build_sync_updates_soap(cookie, wu_cat_id, RELEASE_TYPE_RETAIL, ring_to_flight_ring(ring));
    req.connect_timeout_ms = 10000;
    req.receive_timeout_ms = 30000;

    HttpResponse resp = http_->send(req);
    if (resp.status_code == 0) {
        throw std::runtime_error(resp.error_message.empty() ? "Network request failed" : resp.error_message);
    }
    if (resp.status_code >= 400) {
        throw HttpStatusError(resp.status_code, "HTTP " + std::to_string(resp.status_code));
    }
    return parse_sync_updates_xml(resp.body);
}

std::pair<std::map<std::string, std::string>, std::vector<std::string>>
MSStoreAPI::parse_file_locations_xml(std::string_view raw_xml) {
    std::map<std::string, std::string> digest_to_url;
    std::vector<std::string> urls;
    std::vector<std::string> fallback_urls;

    size_t pos = 0;
    std::string loc_block;
    while (find_xml_tag_content(raw_xml, "FileLocation", pos, loc_block, pos)) {
        std::string f_digest;
        std::string f_url;
        size_t dummy = 0;
        if (find_xml_tag_content(loc_block, "FileDigest", 0, f_digest, dummy)) {
            f_digest = trim(html_unescape(f_digest));
        }
        dummy = 0;
        if (find_xml_tag_content(loc_block, "Url", 0, f_url, dummy)) {
            f_url = trim(html_unescape(f_url));
        }
        if (f_url.rfind("http", 0) == 0) {
            urls.push_back(f_url);
            if (!f_digest.empty()) {
                digest_to_url[f_digest] = f_url;
            }
        }
    }

    if (urls.empty()) {
        size_t upos = 0;
        std::string uval;
        while (find_xml_tag_content(raw_xml, "Url", upos, uval, upos)) {
            uval = trim(html_unescape(uval));
            if (uval.rfind("http", 0) == 0) {
                fallback_urls.push_back(std::move(uval));
            }
        }
        urls = std::move(fallback_urls);
    }

    return {std::move(digest_to_url), std::move(urls)};
}

std::pair<std::map<std::string, std::string>, std::vector<std::string>>
MSStoreAPI::get_download_locations_for_update(const std::string& update_id,
                                              const std::string& revision,
                                              const std::string& ring) {
    std::string flight_ring = ring_to_flight_ring(ring);

    for (int attempt = 0; attempt < 2; ++attempt) {
        HttpRequest req;
        req.method = "POST";
        req.url = FE3_SECURED_URL;
        req.headers = soap_headers();
        req.body = build_get_file_url_soap(update_id, revision, RELEASE_TYPE_RETAIL, flight_ring);
        req.connect_timeout_ms = 10000;
        req.receive_timeout_ms = 20000;
        req.max_retries = 1;

        try {
            HttpResponse resp = http_->send(req);
            if (resp.status_code != 200) {
                if (attempt == 0) std::this_thread::sleep_for(std::chrono::milliseconds(400));
                continue;
            }
            auto parsed = parse_file_locations_xml(resp.body);
            if (!parsed.second.empty()) {
                return parsed;
            }
        } catch (...) {
            if (attempt == 0) std::this_thread::sleep_for(std::chrono::milliseconds(400));
        }
    }

    return {{}, {}};
}

std::string MSStoreAPI::match_package_url(const PackageFile& pkg,
                                          const std::map<std::string, std::string>& digest_map,
                                          const std::vector<std::string>& urls) {
    if (!pkg.digest.empty()) {
        auto it = digest_map.find(pkg.digest);
        if (it != digest_map.end()) {
            return it->second;
        }
    }
    if (!pkg.file_guid.empty()) {
        for (const auto& u : urls) {
            if (icontains_ascii(u, pkg.file_guid)) {
                return u;
            }
        }
    }
    if (urls.size() == 1) {
        return urls[0];
    }
    return {};
}

std::string MSStoreAPI::refresh_package_url(const PackageFile& pkg, const std::string& ring) {
    if (pkg.update_id.empty()) return {};
    auto [dmap, urls] = get_download_locations_for_update(pkg.update_id, pkg.revision, ring);
    return match_package_url(pkg, dmap, urls);
}

std::pair<ProductInfo, std::vector<PackageFile>> MSStoreAPI::search(
    const std::string& query,
    const std::string& ring,
    SearchStatusCallback on_status) {
    auto emit = [&](const std::string& key, const std::string& msg,
                    const std::string& pid = "", const std::string& title = "",
                    const std::string& pub = "") {
        if (on_status) {
            on_status(SearchStatusEvent{key, msg, pid, title, pub});
        }
    };

    std::string product_id = extract_product_id(query);
    emit("prog_lookup", strings::prog_lookup(product_id));

    // Steps 0 & 1 in parallel: DisplayCatalog || GetCookie
    // Capture shared_ptr<IHttpClient> by value so fast-fail never accesses `this` after return
    auto http_shared = http_;
    std::future<std::string> fut_cookie = std::async(std::launch::async, [http_shared]() {
        return get_cookie_with_client(http_shared);
    });

    ProductInfo info;
    try {
        info = get_product_info(product_id);
    } catch (...) {
        // Fast-fail: detach cookie wait safely (captures only shared_ptr, never `this`)
        std::thread([f = std::move(fut_cookie)]() mutable {
            try { (void)f.get(); } catch (...) {}
        }).detach();
        throw;
    }

    emit("prog_found", strings::prog_found(info.title, info.publisher),
         info.product_id, info.title, info.publisher);

    emit("prog_cookie", strings::PROG_COOKIE);
    std::string cookie = fut_cookie.get();
    emit("prog_cookie_ok", strings::PROG_COOKIE_OK);

    // Step 2: SyncUpdates
    emit("prog_sync", strings::prog_sync(ring));
    auto packages = sync_updates(cookie, info.wu_category_id, ring);
    emit("prog_sync_ok", strings::prog_sync_ok(packages.size()));

    // Step 3: Resolve unique (UpdateID, Revision) pairs in parallel (up to CDN_WORKERS threads)
    using UpdateKey = std::pair<std::string, std::string>;
    std::vector<UpdateKey> work_items;
    {
        std::map<UpdateKey, bool> seen;
        for (const auto& p : packages) {
            if (!p.update_id.empty()) {
                UpdateKey k{p.update_id, p.revision};
                if (seen.emplace(k, true).second) {
                    work_items.push_back(std::move(k));
                }
            }
        }
    }

    const size_t total = work_items.size();
    emit("prog_resolve", strings::prog_resolve(total));

    std::map<UpdateKey, std::pair<std::map<std::string, std::string>, std::vector<std::string>>> resolved;
    if (total > 0) {
        std::atomic<size_t> next_idx{0};
        size_t done_cnt = 0;
        std::mutex res_mu;
        size_t num_threads = std::min(CDN_WORKERS, total);
        std::vector<std::thread> workers;
        workers.reserve(num_threads);

        for (size_t t = 0; t < num_threads; ++t) {
            workers.emplace_back([&]() {
                for (;;) {
                    size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= total) break;
                    const auto& key = work_items[idx];
                    try {
                        auto locs = get_download_locations_for_update(key.first, key.second, ring);
                        std::lock_guard<std::mutex> lk(res_mu);
                        resolved[key] = std::move(locs);
                        ++done_cnt;
                        if (done_cnt % 5 == 0 || done_cnt == total) {
                            emit("prog_cdn", strings::prog_cdn(done_cnt, total));
                        }
                    } catch (...) {
                        std::lock_guard<std::mutex> lk(res_mu);
                        ++done_cnt;
                    }
                }
            });
        }
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
    }

    std::vector<PackageFile> ready;
    ready.reserve(packages.size());
    for (auto& pkg : packages) {
        UpdateKey key{pkg.update_id, pkg.revision};
        auto it = resolved.find(key);
        if (it != resolved.end()) {
            std::string matched = match_package_url(pkg, it->second.first, it->second.second);
            if (!matched.empty()) {
                pkg.download_url = std::move(matched);
                ready.push_back(std::move(pkg));
            }
        }
    }

    emit("prog_done", strings::prog_done(ready.size()));
    return {std::move(info), std::move(ready)};
}

void MSStoreAPI::download_file(const std::string& url,
                               const std::wstring& save_path,
                               DownloadProgressCallback on_progress,
                               DownloadCancelCheck cancel_check,
                               uint64_t expected_size,
                               const std::string& expected_digest,
                               const std::string& expected_digest_sha256) {
    if (cancel_check && cancel_check()) {
        throw DownloadCancelledError();
    }

    std::wstring temp_path = save_path + L".part";
    uint64_t have = 0;
    if (!get_file_size(temp_path, have)) {
        have = 0;
    }

    auto do_stream = [&](uint64_t start_have) -> int {
        std::map<std::string, std::string> headers;
        if (start_have > 0) {
            headers["Range"] = "bytes=" + std::to_string(start_have) + "-";
        }

        uint64_t total = expected_size;
        uint64_t downloaded = 0;
        bool is_partial = false;
        HANDLE hOut = INVALID_HANDLE_VALUE;
        std::string target_exp;
        HashAlgo algo = select_hash_algo(expected_digest, expected_digest_sha256, target_exp);
        StreamHasher hasher(algo);
        if (algo != HashAlgo::None && !hasher.valid()) {
            throw std::runtime_error("Failed to initialize cryptographic hash provider");
        }

        struct OutGuard {
            HANDLE& h;
            ~OutGuard() {
                if (h != INVALID_HANDLE_VALUE) {
                    FlushFileBuffers(h);
                    CloseHandle(h);
                    h = INVALID_HANDLE_VALUE;
                }
            }
        } out_guard{hOut};

        int status = http_->stream_get(
            url, headers, false, 10000, 30000,
            [&](const StreamMeta& meta) -> bool {
                if (meta.status_code == 416) {
                    return false; // Handle 416 outside
                }
                if (meta.status_code >= 400) {
                    throw HttpStatusError(meta.status_code, "HTTP " + std::to_string(meta.status_code));
                }

                is_partial = (meta.status_code == 206 && start_have > 0);
                if (is_partial && !meta.content_range.empty()) {
                    std::string expected_prefix = "bytes " + std::to_string(start_have) + "-";
                    if (!icontains_ascii(meta.content_range, expected_prefix)) {
                        throw std::runtime_error("Server returned mismatched Content-Range: " + meta.content_range);
                    }
                }
                if (is_partial) {
                    downloaded = start_have;
                    total = (meta.content_length > 0)
                        ? (start_have + static_cast<uint64_t>(meta.content_length))
                        : expected_size;
                } else {
                    downloaded = 0;
                    total = (meta.content_length > 0)
                        ? static_cast<uint64_t>(meta.content_length)
                        : expected_size;
                }

                // If resuming, hash existing .part bytes before appending
                if (is_partial && hasher.valid()) {
                    HANDLE hPrev = CreateFileW(temp_path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                               nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                    if (hPrev == INVALID_HANDLE_VALUE) {
                        throw std::runtime_error("Cannot read existing .part file for resume");
                    }
                    struct PrevGuard {
                        HANDLE h;
                        ~PrevGuard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
                    } prev_guard{hPrev};

                    std::vector<uint8_t> hbuf(256 * 1024);
                    uint64_t hashed_bytes = 0;
                    for (;;) {
                        DWORD got = 0;
                        if (!ReadFile(hPrev, hbuf.data(), static_cast<DWORD>(hbuf.size()), &got, nullptr)) {
                            throw std::runtime_error("I/O error reading existing .part file for resume");
                        }
                        if (got == 0) break;
                        if (!hasher.update(hbuf.data(), got)) {
                            throw std::runtime_error("Hash computation failed during resume");
                        }
                        hashed_bytes += got;
                    }
                    if (hashed_bytes != start_have) {
                        throw std::runtime_error("Partial file changed size during resume");
                    }
                }

                if (on_progress) {
                    on_progress(downloaded, total);
                }

                if (is_partial) {
                    hOut = CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (hOut != INVALID_HANDLE_VALUE) {
                        LARGE_INTEGER zero{};
                        if (!SetFilePointerEx(hOut, zero, nullptr, FILE_END)) {
                            CloseHandle(hOut);
                            hOut = INVALID_HANDLE_VALUE;
                        }
                    }
                } else {
                    hOut = CreateFileW(temp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                }
                if (hOut == INVALID_HANDLE_VALUE) {
                    throw std::runtime_error("Cannot open .part file for writing");
                }
                return true;
            },
            [&](const uint8_t* data, size_t len) -> bool {
                if (cancel_check && cancel_check()) {
                    throw DownloadCancelledError();
                }
                if (len > 0) {
                    const uint8_t* ptr = data;
                    size_t rem = len;
                    while (rem > 0) {
                        DWORD chunk = rem > 0x40000000ULL ? 0x40000000UL : static_cast<DWORD>(rem);
                        DWORD written = 0;
                        if (!WriteFile(hOut, ptr, chunk, &written, nullptr) || written == 0) {
                            throw std::runtime_error("Disk write failed while downloading");
                        }
                        ptr += written;
                        rem -= written;
                    }
                    if (hasher.valid() && !hasher.update(data, len)) {
                        throw std::runtime_error("Hash computation failed while downloading");
                    }
                    downloaded += len;
                    if (on_progress) {
                        on_progress(downloaded, total);
                    }
                }
                return true;
            },
            cancel_check);

        // Close output file handle before post-checks & atomic rename
        if (hOut != INVALID_HANDLE_VALUE) {
            FlushFileBuffers(hOut);
            CloseHandle(hOut);
            hOut = INVALID_HANDLE_VALUE;
        }

        if (status == 416) {
            return 416;
        }

        if (cancel_check && cancel_check()) {
            throw DownloadCancelledError();
        }

        // 1. Truncated stream check (preserve .part for resume)
        if (total > 0 && downloaded < total) {
            throw std::runtime_error("Incomplete download: received " + std::to_string(downloaded) +
                                     " of " + std::to_string(total) + " bytes");
        }

        // 2. Integrity hash check (delete .part on mismatch, preserve any existing final file)
        if (hasher.valid()) {
            std::string actual_b64;
            if (!hasher.matches(target_exp, actual_b64)) {
                remove_file_if_exists(temp_path);
                throw std::runtime_error(std::string(hasher.algo_name()) +
                                         " integrity check failed (expected " + target_exp +
                                         ", got " + actual_b64 + ")");
            }
        }

        // 3. Atomic rename from .part to final destination
        if (!atomic_replace_file(temp_path, save_path)) {
            throw std::runtime_error("Failed to rename downloaded file into place");
        }
        return status;
    };

    int st = do_stream(have);
    if (st == 416) {
        std::string exp_unused;
        bool has_digest = (select_hash_algo(expected_digest, expected_digest_sha256, exp_unused) != HashAlgo::None);
        bool size_ok = (expected_size == 0 || have == expected_size);
        bool can_promote = size_ok && (has_digest
            ? verify_file_digest(temp_path, expected_digest, expected_digest_sha256)
            : (expected_size > 0 && have == expected_size));
        if (can_promote) {
            if (!atomic_replace_file(temp_path, save_path)) {
                throw std::runtime_error("Failed to finalize completed .part file");
            }
            if (on_progress) {
                uint64_t sz = 0;
                get_file_size(save_path, sz);
                on_progress(sz, sz);
            }
            return;
        }
        // Corrupt/oversized .part -> delete and restart cleanly from byte 0
        remove_file_if_exists(temp_path);
        int retry_st = do_stream(0);
        if (retry_st == 416) {
            throw HttpStatusError(416, "HTTP 416 Range Not Satisfiable");
        }
    }
}

void MSStoreAPI::sort_packages(std::vector<PackageFile>& packages) {
    auto rank_of = [](const PackageFile& p) -> int {
        std::string ext = p.extension();
        if (ext == "msixbundle" || ext == "appxbundle") return 0;
        if (ext == "msix" || ext == "appx") return 1;
        if (ext == "blockmap" || ext == "xml" || ext == "cab") return 3;
        return 2;
    };

    std::stable_sort(packages.begin(), packages.end(), [&](const PackageFile& a, const PackageFile& b) {
        int ra = rank_of(a);
        int rb = rank_of(b);
        if (ra != rb) return ra < rb;
        if (ra != 3 && a.size != b.size) return a.size > b.size;
        return a.name < b.name;
    });
}

} // namespace msstore
