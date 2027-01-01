#pragma once

#include <string_view>

namespace frontend::library {

// A rich descriptor contains retained source whose semantics must match
// its native archive. Version 8 introduces component-wise pointer qualifiers;
// version 7 interpreted leading mut as the outermost designation and must
// never be reparsed under the new rule against its original native symbols.
inline constexpr std::string_view cbi_schema = "CINNABAR-CBI-8";

} // namespace frontend::library
