#pragma once
// PackPriorityOverride: opt-in read-only asset probe (pure core part, no LL).
// This header (like the rest of src/core) must NOT include any LeviLamina
// headers so it can be unit-tested standalone via ppo_tests.
//
// Goal: distinguish what the RESOURCE LOADER resolves for a known test
// texture (e.g. textures/blocks/stone.png) from what the renderer shows.
// The mod side (PackPriorityMod::commandProbeAssets/doAssetProbe) calls ONLY
// const resource-loader entry points on the client thread, in a verifiably
// local world, with fresh client+manager objects and no PPO mutex held:
//   * ResourcePackManager (IS-A ResourcePackLoader) virtual
//     `load(ResourceLocation const&, std::string&) const` (winning-asset
//     bytes, read-only), and virtual
//     `getPackStackIndexOfResource(ResourceLocation const&,
//     span<string const>) const` (winning stack index, if feasible).
//   * ResourcePack::hasResource/getResource are NOT used (kept minimal: one
//     loader path per key); no PackAccessStrategy calls, no hooks, no
//     network/protocol writes, no graphics calls, no live reload, no config
//     changes.
// ResourceLocation construction and extension-list semantics are UNCERTAIN
// (bare key vs ".png"-suffixed key, empty vs populated extension list), so
// the probe tries a small fixed candidate list and treats every miss as a
// diagnostic result, never as success. Nothing is written; only the logical
// asset key, byte size, a stable NON-CRYPTOGRAPHIC FNV-1a hash, and the
// loader-reported stack index are logged — never raw bytes, never
// filesystem paths.

#include <cstdint>
#include <string>
#include <vector>

namespace ppo {

// Explicit, separately named experimental client subcommand. Must stay
// distinct from every other /ppo verb (incl. tryvirtualnotify and tryreloadrequest); the GUI
// panel never references it.
inline constexpr const char* kAssetProbeCommand = "probeassets";

// Fixed, bounded candidates for the observed stone, wooden spear, and player
// rendering symptoms. Misses may reflect resource-location semantics; these
// loader results do not establish whether GPU or model resources are valid.
inline std::vector<std::string> assetProbeKeys() {
    return {
        "textures/blocks/stone", "textures/blocks/stone.png",
        "textures/items/wooden_spear_in_hand.png", "textures/items/spear/wood_spear.png",
        "textures/item_texture.json", "entity/player.entity.json",
        "render_controllers/player.render_controllers.json", "animations/player.animation.json"
    };
}

// 64-bit FNV-1a. STABLE and NON-CRYPTOGRAPHIC: content fingerprint for log
// comparison only (e.g. loader bytes vs expected test-pack bytes), never for
// security. Pure and unit-testable.
inline std::uint64_t fnv1a64(void const* data, std::size_t len) {
    std::uint64_t h = 14695981039346656037ULL;
    auto const*   p = static_cast<unsigned char const*>(data);
    for (std::size_t i = 0; i < len; ++i) {
        h ^= static_cast<std::uint64_t>(p[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

inline std::uint64_t fnv1a64(std::string const& s) {
    return fnv1a64(s.data(), s.size());
}

// Gate snapshot for the probe. Lighter than the live-trial gate (read-only,
// no game mutation), but still: local world only, and never alongside an
// in-flight live reload or trial (avoid confounding concurrent experiments).
struct AssetProbeGateState {
    bool modLoaded      = false;
    bool inWorld        = false;
    bool localWorld     = false; // isJoiningLocalServer snapshot: the verifiable local proof
    bool hotInProgress  = false; // live reload in flight => refuse
    bool trialActive    = false; // trial slot held => refuse
    bool hasLocalPlayer = false; // proven fresh on the client thread
    bool managerValid   = false; // fresh client+manager resolved, manager is client's
};

inline bool assetProbeAllowed(AssetProbeGateState const& s, std::string& reason); // full gate, below

// Schedule-time subset (command thread): everything provable without touching
// game objects. Execution re-proves all of this plus player/manager freshness.
inline bool assetProbeScheduleAllowed(AssetProbeGateState const& s, std::string& reason) {
    if (!s.modLoaded) {
        reason = "mod is not loaded";
        return false;
    }
    if (!s.inWorld) {
        reason = "join a local singleplayer world first; probe refused";
        return false;
    }
    if (!s.localWorld) {
        reason = "not a verifiably local singleplayer world; remote/server joins are rejected";
        return false;
    }
    if (s.hotInProgress) {
        reason = "a live reload is in progress; probe refused (one at a time)";
        return false;
    }
    if (s.trialActive) {
        reason = "an experimental trial is in progress; probe refused (one at a time)";
        return false;
    }
    reason.clear();
    return true;
}

// Execution-time gate (client thread): the schedule gate plus freshly
// proven local player and a freshly resolved client manager.
inline bool assetProbeAllowed(AssetProbeGateState const& s, std::string& reason) {
    if (!assetProbeScheduleAllowed(s, reason)) return false;
    if (!s.hasLocalPlayer) {
        reason = "no local player (join not finished?); probe refused";
        return false;
    }
    if (!s.managerValid) {
        reason = "client pack manager not established; probe refused (fail closed)";
        return false;
    }
    reason.clear();
    return true;
}

} // namespace ppo
