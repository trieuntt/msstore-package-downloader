#pragma once

#include <string>
#include <string_view>

namespace msstore {

inline constexpr const char* RELEASE_TYPE_RETAIL = "<User />";

std::string ring_to_flight_ring(std::string_view ring);

std::string build_get_cookie_soap();

std::string build_sync_updates_soap(std::string_view cookie,
                                    std::string_view wu_cat_id,
                                    std::string_view release_type,
                                    std::string_view flight_ring);

std::string build_get_file_url_soap(std::string_view update_id,
                                    std::string_view revision,
                                    std::string_view release_type,
                                    std::string_view flight_ring);

} // namespace msstore
