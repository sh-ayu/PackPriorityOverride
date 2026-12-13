#include "Resolve.h"

#include <map>

namespace ppo {

ResolveResult resolveActive(
    AppConfig const&                 cfg,
    std::vector<StagedPack> const&   staged,
    std::vector<std::string> const&  serverKeys
) {
    ResolveResult r;
    r.enabled = cfg.enabled;
    r.profile = "default";

    std::map<std::string, StagedPack const*> bySource; // lowercased source -> pack
    std::map<std::string, StagedPack const*> byUuid;
    for (auto const& s : staged) {
        bySource[toLower(s.source)] = &s;
        byUuid[toLower(s.uuid)]     = &s;
        r.managedUuids.insert(toLower(s.uuid));
    }
    // Aliases resolve to the same pack.
    for (auto const& s : staged) {
        for (auto const& a : s.aliases) bySource[toLower(a)] = &s;
    }

    if (!cfg.enabled) return r;

    // Find first matching server entry.
    ServerEntry const* matched = nullptr;
    for (auto const& se : cfg.servers) {
        for (auto const& key : serverKeys) {
            if (!key.empty() && serverPatternMatches(se.match, key)) {
                matched = &se;
                break;
            }
        }
        if (matched) break;
    }

    std::vector<std::string> list; // ordered sources/uuids
    if (matched) {
        r.profile = matched->match;
        if (!matched->enabled) {
            r.overridden = true;
            r.warnings.emplace_back("server profile '" + matched->match + "' disables override");
            return r; // active stays empty, but managedUuids still cleaned from stack
        }
        if (matched->packs.has_value()) {
            r.overridden = true;
            list         = *matched->packs;
        }
    }
    if (!matched || !matched->packs.has_value()) {
        for (auto const& p : cfg.packs) {
            if (p.enabled) list.push_back(p.source);
        }
    }

    for (auto const& item : list) {
        std::string key = toLower(item);
        StagedPack const* sp = nullptr;
        if (auto it = bySource.find(key); it != bySource.end()) sp = it->second;
        else if (auto it = byUuid.find(key); it != byUuid.end())
            sp = it->second;
        if (!sp) {
            r.warnings.emplace_back("configured pack not staged (missing or invalid): " + item);
            continue;
        }
        ActivePack ap{toLower(sp->uuid), sp->version, sp->source};
        // De-dup while keeping first (highest priority) occurrence.
        bool dup = false;
        for (auto const& a : r.active) {
            if (a.uuid == ap.uuid) {
                dup = true;
                break;
            }
        }
        if (!dup) r.active.push_back(std::move(ap));
    }
    return r;
}

} // namespace ppo
