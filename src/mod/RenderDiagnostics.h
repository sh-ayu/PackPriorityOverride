#pragma once

#include <cstdint>

namespace ppo::renderdiag {

struct Snapshot {
    bool handHook = false;
    bool skinHook = false;
    std::uint64_t handCalls = 0;
    std::uint64_t skinReloadCalls = 0;
};

// Opt-in, read-only observers. Installation and removal must run without the
// mod mutex held. Failure of either observer leaves the other usable.
void install() noexcept;
bool uninstall() noexcept;
Snapshot snapshot() noexcept;

} // namespace ppo::renderdiag
