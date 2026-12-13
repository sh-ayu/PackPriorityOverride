#pragma once
// Pure formatting helpers for the opt-in read-only ResourcePackManager::setStack
// observer (experimental diagnostics for the compose-blue/load-red question).
// LL-free so unit-testable: the mod layer passes the stack-type value as a
// plain int (copied BEFORE the unique_ptr is moved into origin), and these
// helpers only map that int to a short label. No game access, no addresses.
// Never throws.

#include <string>
#include <vector>

namespace ppo {

// Short name for a ResourcePackStackType value (LL 26.60.7:
// Level = 0, Global = 1, Treatment = 2, BaseGame = 3, Size = 4).
// Out-of-range values map to "Unknown". Never throws.
const char* setStackTypeName(int typeValue);

// "Name(value)" label for log lines, e.g. "Global(1)", "Unknown(99)".
// Never throws.
std::string setStackTypeLabel(int typeValue);

// Bounded payload label for log lines: "count=N first=[u0,u1,u2]" with at
// most the first 3 UUIDs (caller-enforced bound; also capped here).
// count < 0 means the snapshot failed -> "n/a". Never throws.
std::string setStackPayloadLabel(long long count, std::vector<std::string> const& firstUuids);

} // namespace ppo
