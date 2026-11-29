#pragma once

#include "json.hpp"
#include "types.hpp"

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace msstore {

struct SessionData {
    std::string query;
    int ring_idx = 0;
    int arch_idx = 0;
    std::optional<ProductInfo> product_info;
    std::vector<PackageFile> packages;
    std::set<size_t> checked_rows;
    std::vector<RowStatus> row_states;
};

struct WindowState {
    int width = 1060;       // logical 96-DPI pixels (restored size)
    int height = 680;       // logical 96-DPI pixels (restored size)
    bool maximized = false;
};

struct AppConfig {
    std::wstring download_dir;
    std::optional<WindowState> window;
    std::optional<SessionData> session;
};

class ConfigStore {
public:
    static std::wstring default_config_path();

    explicit ConfigStore(std::wstring path = default_config_path());

    JsonValue load_raw() const;
    bool save_raw(const JsonValue& root) const;

    AppConfig load() const;
    bool save(const AppConfig& cfg) const;

private:
    std::wstring path_;
};

} // namespace msstore
