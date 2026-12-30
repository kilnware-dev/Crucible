#pragma once

namespace driver {

// Advisory native runner records. The record separator also permits framing
// immediately after arbitrary child output without a trailing newline.
inline constexpr char test_progress_mode[] = "P";
inline constexpr char test_progress_prefix[] = "\x1e" "crucible-test-v1 ";

} // namespace driver
