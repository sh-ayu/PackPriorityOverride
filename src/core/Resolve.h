#pragma once
// PackPriorityOverride core: resolve the ordered active pack list for the
// current server from config + staged packs. No LeviLamina includes.

#include <set>
#include <string>
#include <vector>

#include "Config.h"
#include "PackImporter.h"

namespace ppo {

struct ActivePack {
    std::string uuid;    // lowercase canonical
    std::string version; // "a.b.c"
    std::string source;  // original source name (for diagnostics)
};

struct ResolveResult {
    std::vector<ActivePack> active; // index 0 = highest priority
    std::set<std::string>   managedUuids; // all staged UUIDs (lowercase), for stack cleanup
    bool        enabled    = true;  // global switch
    bool        overridden = false; // true when a server profile replaced the global list
    std::string profile;            // matched server match string, or "default"
    std::vector<std::string> warnings;
};

// serverKeys: candidate identities for the current connection (e.g. server
// name and world name); a server entry matches if ANY key matches.
ResolveResult resolveActive(
    AppConfig const&              cfg,
    std::vector<StagedPack> const& staged,
    std::vector<std::string> const& serverKeys
);

} // namespace ppo
