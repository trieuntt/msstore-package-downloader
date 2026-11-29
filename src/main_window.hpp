#pragma once

#include "config.hpp"
#include "ms_store_api.hpp"
#include "types.hpp"

#include <windows.h>
#include <commctrl.h>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace msstore {

enum class NoticeKind {
    None = 0,
    Info,
    Working,
    Success,
    Warning,
    Error
};

class MainWindow {
public:
    explicit MainWindow(HINSTANCE hInstance,
                        std::wstring config_path = ConfigStore::default_config_path());
    ~MainWindow();

    bool create(int nCmdShow);
    HWND hwnd() const noexcept { return hwnd_; }

private:
    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK edit_subclass_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                               UINT_PTR uIdSubclass, DWORD_PTR dwRefData);
    LRESULT handle_message(UINT msg, WPARAM wParam, LPARAM lParam);

    // Creation & layout
    void create_fonts(UINT dpi);
    void apply_all_fonts();
    void destroy_fonts();
    void setup_checkbox_images();
    void destroy_checkbox_images();
    void create_controls();
    void layout_controls(int client_w, int client_h);
    int scale(int px) const noexcept { return MulDiv(px, static_cast<int>(dpi_), 96); }

    // Thread-safe UI dispatch & managed worker threads
    void run_on_ui(std::function<void()> fn);
    void drain_ui_queue();
    void spawn_worker(std::function<void()> fn);
    void reap_finished_workers();
    void join_all_workers();

    // Controls & status rendering
    void set_controls_busy(bool busy, const char* search_text = nullptr, bool lock_dir = false);
    void render_info();
    void render_status();
    void notify(NoticeKind kind, const std::string& text, const std::string& reason = "");
    void update_summary();
    void refresh_save_dir_label();
    void add_tooltip(HWND ctrl, const wchar_t* text);
    void update_tooltip(HWND ctrl, const wchar_t* text);
    size_t reconcile_row_states(const std::vector<RowStatus>* saved_states = nullptr);

    // Table operations
    void reset_table_data();
    void apply_arch_filter();
    void sync_header_checkbox();
    void set_row_checked(size_t pkg_idx, bool checked, bool update_ui = true);
    void set_all_visible_checked(bool checked);
    void toggle_all_checked();
    void render_row_status(size_t pkg_idx);
    std::vector<size_t> get_visible_checked_rows() const;
    int find_listview_row_for_pkg(size_t pkg_idx) const;
    std::wstring get_package_save_path(size_t pkg_idx) const;
    bool can_open_row_file(std::optional<size_t> pkg_idx) const;
    bool can_extract_row_file(std::optional<size_t> pkg_idx) const;
    std::optional<size_t> resolve_target_row() const;

    // Actions
    void start_search();
    void on_search_step(const SearchStatusEvent& ev);
    void on_search_ok(ProductInfo info, std::vector<PackageFile> packages);
    void on_search_error(const std::string& message);

    void start_download();
    void download_single_row(size_t pkg_idx);
    void cancel_download();
    void on_file_download_start(size_t pkg_idx, const std::string& msg);
    void on_progress(size_t pkg_idx, int pct, uint64_t dl, uint64_t total,
                     size_t file_idx, size_t total_tasks, const std::string& pkg_name);
    void on_row_state(size_t pkg_idx, RowStatus status, bool save_after = true);
    void on_download_done(size_t ok, size_t fail, bool cancelled);

    void show_context_menu(POINT screen_pt);
    bool copy_text_to_clipboard(const std::string& text);
    void copy_selected_url();
    void copy_selected_name();
    void open_selected_file_location();
    void extract_selected_package();
    void change_download_dir();
    void open_download_dir();
    void clear_list();

    // Session persistence
    void apply_initial_window_state(int& nCmdShow);
    void capture_window_state();
    void save_session(bool force_write = false);
    void restore_session();
    std::string format_dl_start_msg(size_t idx, size_t total,
                                    const PackageFile& pkg, const std::wstring& save_path) const;

    // Notifications
    LRESULT on_notify(NMHDR* nm);
    LRESULT on_listview_custom_draw(NMLVCUSTOMDRAW* cd);
    LRESULT on_ctl_color_static(HDC hdc, HWND hCtrl);

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    UINT dpi_ = 96;

    // Fonts & images
    HFONT font_ui_ = nullptr;
    HFONT font_ui_bold_ = nullptr;
    HFONT font_title_ = nullptr;
    HIMAGELIST check_img_list_ = nullptr;

    // Child controls
    HWND lbl_title_ = nullptr;
    HWND lbl_subtitle_ = nullptr;
    HWND edit_query_ = nullptr;
    HWND combo_ring_ = nullptr;
    HWND btn_search_ = nullptr;
    HWND edit_status_ = nullptr;
    HWND lbl_arch_ = nullptr;
    HWND combo_arch_ = nullptr;
    HWND btn_download_ = nullptr;
    HWND edit_app_info_ = nullptr;
    HWND lbl_summary_ = nullptr;
    HWND list_packages_ = nullptr;
    HWND lbl_save_dir_ = nullptr;
    HWND btn_change_dir_ = nullptr;
    HWND btn_open_dir_ = nullptr;
    HWND btn_clear_ = nullptr;
    HWND sep_top_ = nullptr;
    HWND sep_bottom_ = nullptr;
    HWND tooltip_ = nullptr;

    // Core services & data
    ConfigStore config_store_;
    AppConfig config_;
    std::wstring download_dir_;
    MSStoreAPI api_;

    std::vector<PackageFile> packages_;
    std::optional<ProductInfo> product_info_;
    std::vector<RowState> row_states_;
    std::set<size_t> checked_rows_;
    std::vector<size_t> visible_rows_; // maps ListView index -> packages_ index

    std::optional<size_t> last_clicked_row_;
    std::optional<size_t> context_row_;

    // UI state
    enum class InfoState { Idle, Connecting, Error, Result };
    InfoState info_state_ = InfoState::Idle;
    std::string info_text_;
    std::string progress_text_;
    NoticeKind notice_kind_ = NoticeKind::None;
    std::string notice_text_;
    std::string notice_reason_;
    COLORREF status_color_ = RGB(92, 92, 92);
    bool status_bold_ = false;
    std::string last_status_text_;
    COLORREF last_status_color_ = CLR_INVALID;
    HFONT last_status_font_ = nullptr;

    COLORREF app_info_color_ = RGB(109, 109, 109);
    bool app_info_bold_ = false;
    std::string last_app_info_text_;
    COLORREF last_app_info_color_ = CLR_INVALID;
    HFONT last_app_info_font_ = nullptr;

    COLORREF summary_color_ = RGB(92, 92, 92);
    bool summary_bold_ = false;
    std::string last_summary_text_;
    COLORREF last_summary_color_ = CLR_INVALID;
    HFONT last_summary_font_ = nullptr;

    bool high_contrast_ = false;
    bool session_restored_ = false;
    bool restoring_ = false;
    bool suppress_check_events_ = false;
    bool worker_active_ = false;
    bool downloading_ = false;
    std::set<std::wstring> extracting_paths_;

    struct WorkerSlot {
        std::thread thread;
        std::atomic<bool> done{false};
    };
    std::vector<std::unique_ptr<WorkerSlot>> workers_;

    std::atomic<bool> closing_{false};
    std::atomic<bool> cancel_requested_{false};

    std::mutex queue_mu_;
    std::deque<std::function<void()>> ui_queue_;
};

} // namespace msstore
