#pragma once

// stderr logging for the helper and its self-test: one line per call, prefixed and timestamped
// (monotonic seconds), so the compositor can forward helper output into its own log verbatim.

#include <string_view>

namespace SrWeave::Log {
    void setPrefix(std::string_view prefix);
    void line(std::string_view text);
}
