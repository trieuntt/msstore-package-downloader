#include "config.hpp"
#include "utils.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace msstore {

std::wstring ConfigStore::default_config_path() {
    return join_path(get_user_home_dir(), L".msstore_downloader.json");
}

ConfigStore::ConfigStore(std::wstring path) : path_(std::move(path)) {}

JsonValue ConfigStore::load_raw() const {
    std::ifstream ifs(std::filesystem::path(path_), std::ios::binary);
    if (!ifs) return JsonValue::make_object();
    std::ostringstream oss;
    oss << ifs.rdbuf();
    JsonValue val;
    if (!JsonValue::parse(oss.str(), val) || !val.is_object()) {
        return JsonValue::make_object();
    }
    return val;
}

bool ConfigStore::save_raw(const JsonValue& root) const {
    try {
        std::filesystem::path p(path_);
        if (p.has_parent_path()) {
            ensure_directory(p.parent_path().wstring());
        }
        std::wstring tmp_path = path_ + L".tmp";
        std::string serialized = root.dump(2);
        {
            std::ofstream ofs(std::filesystem::path(tmp_path), std::ios::binary | std::ios::trunc);
            if (!ofs) return false;
            ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
            ofs.flush();
            if (!ofs) {
                ofs.close();
                remove_file_if_exists(tmp_path);
                return false;
            }
        }
        if (!atomic_replace_file(tmp_path, path_)) {
            remove_file_if_exists(tmp_path);
            return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

AppConfig ConfigStore::load() const {
    AppConfig cfg;
    JsonValue root = load_raw();

    if (const auto* d = root.get("download_dir"); d && d->is_string() && !d->as_string().empty()) {
        cfg.download_dir = normalize_path(utf8_to_wide(d->as_string()));
    } else {
        cfg.download_dir = get_default_download_dir();
    }

    if (const auto* win = root.get("window"); win && win->is_object()) {
        WindowState ws;
        if (const auto* w = win->get("width"); w && w->is_number()) {
            int v = static_cast<int>(w->as_int(ws.width));
            if (v >= 400 && v <= 16384) ws.width = v;
        }
        if (const auto* h = win->get("height"); h && h->is_number()) {
            int v = static_cast<int>(h->as_int(ws.height));
            if (v >= 300 && v <= 16384) ws.height = v;
        }
        if (const auto* m = win->get("maximized"); m && m->is_bool()) {
            ws.maximized = m->as_bool(false);
        }
        cfg.window = ws;
    }

    if (const auto* sess = root.get("session"); sess && sess->is_object()) {
        SessionData sd;
        if (const auto* q = sess->get("query"); q && q->is_string()) {
            sd.query = q->as_string();
        }
        if (const auto* r = sess->get("ring_idx"); r && r->is_number()) {
            sd.ring_idx = static_cast<int>(r->as_int(0));
        }
        if (const auto* a = sess->get("arch_idx"); a && a->is_number()) {
            sd.arch_idx = static_cast<int>(a->as_int(0));
        }
        if (const auto* pi = sess->get("product_info"); pi && pi->is_object()) {
            if (const auto* pid = pi->get("product_id"); pid && pid->is_string() && !pid->as_string().empty()) {
                ProductInfo info;
                info.product_id = pid->as_string();
                if (const auto* t = pi->get("title"); t && t->is_string()) info.title = t->as_string();
                if (const auto* pub = pi->get("publisher"); pub && pub->is_string()) info.publisher = pub->as_string();
                if (const auto* wu = pi->get("wu_category_id"); wu && wu->is_string()) info.wu_category_id = wu->as_string();
                sd.product_info = std::move(info);
            }
        }
        if (const auto* pkgs = sess->get("packages"); pkgs && pkgs->is_array()) {
            for (const auto& item : pkgs->as_array()) {
                if (!item.is_object()) continue;
                const auto* nm = item.get("name");
                if (!nm || !nm->is_string() || nm->as_string().empty()) continue;
                PackageFile pf;
                pf.name = nm->as_string();
                if (const auto* sz = item.get("size"); sz && sz->is_number()) {
                    int64_t v = sz->as_int(0);
                    pf.size = v > 0 ? static_cast<uint64_t>(v) : 0;
                }
                if (const auto* v = item.get("digest"); v && v->is_string()) pf.digest = v->as_string();
                if (const auto* v = item.get("digest_sha256"); v && v->is_string()) pf.digest_sha256 = v->as_string();
                if (const auto* v = item.get("update_id"); v && v->is_string()) pf.update_id = v->as_string();
                if (const auto* v = item.get("revision"); v && v->is_string() && !v->as_string().empty()) pf.revision = v->as_string();
                if (const auto* v = item.get("download_url"); v && v->is_string()) pf.download_url = v->as_string();
                if (const auto* v = item.get("file_guid"); v && v->is_string()) pf.file_guid = v->as_string();
                sd.packages.push_back(std::move(pf));
            }
        }
        if (const auto* chk = sess->get("checked_rows"); chk && chk->is_array()) {
            for (const auto& v : chk->as_array()) {
                if (v.is_int()) {
                    int64_t idx = v.as_int(-1);
                    if (idx >= 0 && static_cast<size_t>(idx) < sd.packages.size()) {
                        sd.checked_rows.insert(static_cast<size_t>(idx));
                    }
                }
            }
        }
        if (const auto* sts = sess->get("row_states"); sts && sts->is_array()) {
            for (const auto& v : sts->as_array()) {
                if (v.is_string()) {
                    sd.row_states.push_back(row_status_from_string(v.as_string()));
                } else {
                    sd.row_states.push_back(RowStatus::Ready);
                }
            }
        }
        cfg.session = std::move(sd);
    }

    return cfg;
}

bool ConfigStore::save(const AppConfig& cfg) const {
    JsonValue root = JsonValue::make_object();
    if (!cfg.download_dir.empty()) {
        root["download_dir"] = wide_to_utf8(cfg.download_dir);
    }

    if (cfg.window.has_value()) {
        JsonValue win = JsonValue::make_object();
        win["width"] = cfg.window->width;
        win["height"] = cfg.window->height;
        win["maximized"] = cfg.window->maximized;
        root["window"] = std::move(win);
    }

    if (cfg.session.has_value()) {
        const auto& sd = *cfg.session;
        JsonValue sess = JsonValue::make_object();
        sess["query"] = sd.query;
        sess["ring_idx"] = sd.ring_idx;
        sess["arch_idx"] = sd.arch_idx;

        if (sd.product_info.has_value()) {
            JsonValue pi = JsonValue::make_object();
            pi["product_id"] = sd.product_info->product_id;
            pi["title"] = sd.product_info->title;
            pi["publisher"] = sd.product_info->publisher;
            pi["wu_category_id"] = sd.product_info->wu_category_id;
            sess["product_info"] = std::move(pi);
        } else {
            sess["product_info"] = JsonValue(nullptr);
        }

        JsonValue pkgs = JsonValue::make_array();
        for (const auto& p : sd.packages) {
            JsonValue po = JsonValue::make_object();
            po["name"] = p.name;
            po["size"] = p.size;
            po["digest"] = p.digest;
            po["digest_sha256"] = p.digest_sha256;
            po["update_id"] = p.update_id;
            po["revision"] = p.revision;
            po["download_url"] = p.download_url;
            po["file_guid"] = p.file_guid;
            pkgs.push_back(std::move(po));
        }
        sess["packages"] = std::move(pkgs);

        JsonValue chks = JsonValue::make_array();
        for (size_t r : sd.checked_rows) {
            if (r < sd.packages.size()) {
                chks.push_back(static_cast<int64_t>(r));
            }
        }
        sess["checked_rows"] = std::move(chks);

        JsonValue sts = JsonValue::make_array();
        for (RowStatus st : sd.row_states) {
            if (st == RowStatus::Downloading || st == RowStatus::Waiting) {
                st = RowStatus::Cancelled;
            }
            sts.push_back(row_status_to_string(st));
        }
        sess["row_states"] = std::move(sts);

        root["session"] = std::move(sess);
    }

    return save_raw(root);
}

} // namespace msstore
