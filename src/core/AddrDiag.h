#pragma once
// Pure formatting/validation helpers for opt-in runtime address diagnostics.
// LL-free and Windows-header-free so unit-testable. The mod layer performs
// the actual Win32 queries (GetModuleHandleEx/VirtualQuery); these helpers
// only classify protection flags and format module+RVA evidence lines.
// No absolute addresses are ever formatted here (RVAs are module-relative).
// Never throws.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace ppo {

// Extract the file basename from a module path ("C:\\a\\b.dll" -> "b.dll").
// Returns "" on empty input. Never throws.
std::string addrDiagBaseName(std::string_view path);

// True when a VirtualQuery Protect value describes committed executable
// memory (any PAGE_EXECUTE* variant; guard/cache flags ignored).
// Never throws.
bool addrDiagIsExecutableProtect(std::uint32_t protect);

// Format an RVA as uppercase hex with 0x prefix ("0x1A2B3C").
// RVAs are module-relative, not ASLR-sensitive. Never throws.
std::string addrDiagFormatRva(std::uint64_t rva);

// VirtualQuery State/Type/Protect names for region metadata lines
// (MEM_COMMIT=0x1000, MEM_RESERVE=0x2000, MEM_FREE=0x10000;
// MEM_IMAGE=0x1000000, MEM_MAPPED=0x40000, MEM_PRIVATE=0x20000).
// Never throws.
std::string addrDiagStateName(std::uint32_t state);
std::string addrDiagTypeName(std::uint32_t type);
std::string addrDiagProtectName(std::uint32_t protect);
// Region classification: "image" | "private" | "mapped" | "free" |
// "reserved" | "unknown". Never throws.
std::string addrDiagClassifyRegion(std::uint32_t state, std::uint32_t type);
// "candidate <name> region=<class> state=<S> type=<T> protect=<P>".
// No addresses. Never throws.
std::string addrDiagFormatRegion(
    std::string_view name,
    std::uint32_t    state,
    std::uint32_t    type,
    std::uint32_t    protect
);

// One resolved-candidate evidence line: label + module basename + RVA.
// No absolute addresses. Never throws.
std::string addrDiagFormatResolved(
    std::string_view name,
    std::string_view module,
    std::uint64_t    rva
);

// One miss line: candidate label + short reason (no addresses). Never throws.
std::string addrDiagFormatMiss(std::string_view name, std::string_view reason);

// Platform-neutral per-candidate diagnostic pipeline (unit-testable).
// Query/module operations are injected so tests can mock them; the mod
// passes real Win32-backed lambdas. Ordering is the contract: for every
// non-null address the query runs and a region line is emitted BEFORE any
// module check. Never throws.
struct AddrDiagQueryResult {
    bool         queried = false;
    std::uint32_t state   = 0;
    std::uint32_t type    = 0;
    std::uint32_t protect = 0;
};

struct AddrDiagModuleResult {
    bool         known = false;
    std::string  module;     // basename, valid only when known
    std::uint64_t rva    = 0;
    std::string  missReason; // used when !known (e.g. "module-unknown")
};

struct AddrDiagCandidateReport {
    std::string regionLine; // "" when the query failed or no address
    std::string finalLine;  // resolved or miss line (always non-empty)
    bool        resolved = false;
};

AddrDiagCandidateReport addrDiagRunCandidate(
    std::string_view                  name,
    bool                              hasAddress,
    std::function<AddrDiagQueryResult()>  query,
    std::function<AddrDiagModuleResult()> module
);

} // namespace ppo
