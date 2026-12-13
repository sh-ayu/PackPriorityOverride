#pragma once
// PackPriorityOverride core: import .mcpack/.zip packs and folder packs from
// <modDir>/packs/ into <modDir>/resource_packs/ with zip-slip protections,
// size/ratio limits, duplicate-UUID handling and stale-dir cleanup.
// No LeviLamina includes; standalone-testable (depends on miniz + nlohmann).

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "Config.h"

namespace ppo {

struct StagedPack {
    std::string source; // original file/folder name in packs/
    std::vector<std::string> aliases; // other sources that map to the same UUID (lower priority)
    std::string uuid;   // lowercase canonical
    std::string version; // "a.b.c"
    std::string name;
    std::filesystem::path stagedPath;
    std::vector<std::string> dependencies; // "uuid@a.b.c" or "module:name@a.b.c"
    std::vector<std::string> warnings;
};

struct ImportOptions {
    std::filesystem::path srcDir;
    std::filesystem::path stageDir;
    ImportLimits          limits;
    // Sources ordered high -> low priority (config packs order). Sources not
    // listed rank after listed ones, in enumeration order.
    std::vector<std::string> priorityOrder;
    // Global kill switch: when false, all managed staged dirs are removed.
    bool enabled = true;
    // In-world rescan safety (v0.2+): when true, no staged dir is ever
    // deleted. Removed packs are dropped from the plan but left on disk (and
    // kept in the managed-state file) so their deletion is deferred to the
    // next startup import, which runs with keepRemoved=false again.
    bool keepRemoved = false;
};

struct ImportResult {
    std::vector<StagedPack>   packs;
    std::vector<std::string>  errors;
    std::vector<std::string>  warnings;
};

// Run one import pass. Never throws (all errors are captured in the result).
ImportResult importPacks(ImportOptions const& opts);

// Managed-state file name inside stageDir.
inline constexpr char kManagedFileName[] = ".ppo_managed.json";

} // namespace ppo
