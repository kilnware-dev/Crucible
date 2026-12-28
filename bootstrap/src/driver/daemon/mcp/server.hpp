#pragma once
#include <string_view>

namespace driver::daemon {
int run_mcp_proxy(std::string_view workspace);
}
