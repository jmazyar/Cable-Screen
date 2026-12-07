#pragma once

#include <string_view>

// Files compiled into the executable by cmake/embed.cmake.
namespace resources {
extern const std::string_view viewer_html;
extern const std::string_view manage_driver_script;
}
