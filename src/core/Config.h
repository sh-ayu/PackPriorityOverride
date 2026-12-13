#pragma once
// PackPriorityOverride core: configuration model + tolerant JSON parsing.
// This header (and the whole src/core tree) must NOT include any LeviLamina
// headers so it can be unit-tested standalone.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ppo {

struct PackEntry {
    std::string source;   // file/folder name inside <modDir>/packs/, or a pack header UUID
    bool        enabled = true;
};

struct ServerEntry {
    std::string match; // case-insensitive server name/address, exact or '*' wildcard glob
    bool        enabled = true;
    // nullopt = use the global packs list; set (possibly empty) = override for this server.
    std::optional<std::vector<std::string>> packs = std::nullopt;
};

struct ImportLimits {
    std::uint64_t maxArchiveBytes      = 268435456ULL;  // 256 MiB
    std::uint64_t maxUncompressedBytes = 1073741824ULL; // 1 GiB
    std::uint64_t maxEntries           = 20000ULL;
    std::uint64_t maxEntryBytes        = 268435456ULL; // 256 MiB
    std::uint64_t maxCompressionRatio  = 200ULL;
};

// How the compose hook treats the vanilla-composed ResourcePackStack.
//  Auto    = try non-destructive prepend first, fall back to rebuild when the
//            pre-added packs are not pinned at the front or when
//            managed-but-inactive packs are present (default).
//  Prepend = only ever prepend (when the entry stack is empty); never rebuild.
//  Rebuild = always use the clear() + re-add path.
enum class ComposeStrategy { Auto, Prepend, Rebuild };

// Parse a composeStrategy value (case-insensitive). ok=false when unknown.
ComposeStrategy composeStrategyFromString(std::string_view s, bool& ok);
// Canonical lowercase name ("auto" | "prepend" | "rebuild").
const char* composeStrategyName(ComposeStrategy s);

// How an in-world hot reload escalates (client only, v0.2+).
//  Auto    = run _composeFullStack(); if the game's own
//            _onActiveResourcePacksChanged did not fire as a result, call it
//            directly (default).
//  Compose = only run _composeFullStack().
//  Notify  = run _composeFullStack(), then always call
//            _onActiveResourcePacksChanged directly.
enum class HotReloadMethod { Auto, Compose, Notify };

// Parse a hotReload.method value (case-insensitive). ok=false when unknown.
HotReloadMethod hotReloadMethodFromString(std::string_view s, bool& ok);
// Canonical lowercase name ("auto" | "compose" | "notify").
const char* hotReloadMethodName(HotReloadMethod m);

// Live vs deferred in-world hot reload (v0.2.2+).
//  Live     = /ppo and the config watch run the notify path + repairSteps
//             immediately (experimental: purple/black textures are the known
//             risk being investigated).
//  Deferred = /ppo and the config watch only save + rebuild the plan and set
//             pendingApply (applies on next join/rejoin via the proven
//             join-time path). /ppo apply forces one live reload.
enum class HotReloadMode { Live, Deferred };

// Parse a hotReload.mode value (case-insensitive). ok=false when unknown.
HotReloadMode hotReloadModeFromString(std::string_view s, bool& ok);
// Canonical lowercase name ("live" | "deferred").
const char* hotReloadModeName(HotReloadMode m);

// Ordered repair-step recipe for live reloads (v0.2.2 experiment). Unknown
// names are dropped with a warning at parse time. Canonical camelCase names:
//   pre-notify:  "flagTrue" (pass fullVanillaPackOnStack=true to the notify),
//                "beginFirst" (_beginReloadingResources right before notify)
//   post-compose:"cleanMaterials", "deviceLost", "deviceLostPlayer",
//                "secondNotify", "rebuildChunksLate"
// Disabled (recognized but rejected with an explicit warning, never executed):
//   "resumeReloadActors" (MCNAPI target, unlinkable in this build),
//   "gameDeviceLost" (unsafe: whole-game device loss without a proven restore),
//   "reloadBlockTextures" (unsafe: needs the level Experiments pointer whose
//   lifetime cannot be established from headers — no raw pointer retained).
bool isKnownRepairStep(std::string_view s);
bool isUnsupportedRepairStep(std::string_view s);
// Why an unsupported step is rejected (empty when not unsupported).
const char* unsupportedRepairStepReason(std::string_view s);
// Canonical name for a known step (empty when unknown/unsupported).
std::string canonicalRepairStepName(std::string_view s);

// Pure auto-fallback decision (unit-testable): resolve the effective strategy.
// Prepend/Rebuild modes always win; Auto uses prepend only when the pre-added
// packs are pinned at the front AND no managed-but-inactive packs remain.
ComposeStrategy decideEffectiveStrategy(
    ComposeStrategy cfg,
    bool            pinned,
    bool            hasManagedInactive
);

// In-world hot-reload settings (client only, v0.2+). Ignored when the mod
// hooks are not installed; toggling these needs a restart only when the
// game is not running (config is re-read from disk on every hot reload).
// Mirrors ClientThreadExecutor::executeAfter tick math (1 tick = 1/20 s):
// the executor schedules delays in whole ticks, rounded up; tick <= 0 runs
// immediately. Delays only elapse while ClientLevelTickEvents are pumped
// (i.e. NOT while a singleplayer world is paused). Used for honest logging
// of settle/timeout delays.
inline long long hotReloadDelayTicks(long long ms) {
    if (ms <= 0) return 0;
    return (ms + 49) / 50;
}

// Pure gate for the client-thread pickup of armed post-steps (unit-testable).
// Run when a request is in flight, the armed compose belongs to it, and the
// wall-clock settle delay has elapsed. Wall-clock is used deliberately: after
// a tick stall resumes, pending work must run even though tick counts lag.
inline bool hotReloadShouldRunPostSteps(
    bool      inProgress,
    long long armedSeq,
    long long seq,
    long long elapsedMs,
    long long settleMs
) {
    return inProgress && armedSeq == seq && armedSeq >= 0 && elapsedMs >= settleMs;
}

struct HotReloadConfig {
    bool            enabled      = true;  // false = /ppo edits only save (restart to apply)
    HotReloadMethod method       = HotReloadMethod::Auto; // "auto" | "compose" | "notify"
    HotReloadMode   mode         = HotReloadMode::Deferred; // "live" | "deferred"
    bool            watchConfig  = true;  // auto-reload when config.json changes on disk
    long long       minIntervalMs = 5000; // min time between live reloads (coalesced, not dropped)
    bool            rebuildChunks = true; // legacy: empty repairSteps behaves as ["rebuildChunksLate"]
    bool            allowRescan   = true; // allow /ppo rescan (experimental)
    long long       atlasTimeoutMs = 15000; // wait this long for the compose, then give up
    long long       settleMs       = 800; // post-compose settle before post-steps run
    std::vector<std::string> repairSteps; // ordered experiment recipe (canonical names)
    bool diagComposeTrace = false; // opt-in: trace compose entry/exit + notify (experimental diagnostics)
    bool allowExternalRestack = false; // opt-in: allow other mods to request the local-world trial
};

// Effective post-plan steps: the configured list, or ["rebuildChunksLate"]
// when the list is empty and rebuildChunks is true (legacy behavior).
std::vector<std::string> effectiveRepairSteps(HotReloadConfig const& hr);

struct AppConfig {
    int                   version    = 1;
    bool                  enabled    = true;
    bool                  verboseLog = false;
    bool                  safeMode   = false;
    bool                  serverUiPriority = true;
    ComposeStrategy       composeStrategy = ComposeStrategy::Auto;
    HotReloadConfig       hotReload;
    std::vector<PackEntry>   packs;
    std::vector<ServerEntry> servers;
    ImportLimits               limits;
};

struct ConfigLoadResult {
    AppConfig              config;
    std::vector<std::string> errors;   // fatal problems (e.g. JSON syntax error -> defaults used)
    std::vector<std::string> warnings; // non-fatal (wrong-typed value replaced by default, etc.)
    bool fileMissing = false;
    bool parseFailed = false; // true when the whole document failed to parse (defaults in use)
};

// Parse config JSON text. Never throws; on any error returns defaults + error list.
ConfigLoadResult parseConfig(std::string_view text);

// Load config from a file. Missing file -> defaults + fileMissing=true (caller writes defaults).
// Unparseable file -> defaults + parseFailed=true (caller backs the file up and rewrites it).
ConfigLoadResult loadConfig(std::filesystem::path const& path);

// Canonical default config document text (also used when creating config.json on first run).
std::string defaultConfigText();

// Case-insensitive '*' wildcard glob match. '*' matches any (possibly empty) sequence.
bool serverPatternMatches(std::string_view pattern, std::string_view key);

std::string toLower(std::string_view s);

// ---- /ppo config-edit helpers (pure, unit-testable) ----

// Which pack list a pack command edits: the first matching server profile
// that has its own packs list, otherwise the global list.
enum class PackMove { Top, Up, Down };

struct EditTarget {
    bool        perServer = false; // true = edit that profile's own packs list
    std::string profile;           // server match string (only when perServer)
};

EditTarget resolveEditTarget(
    AppConfig const&                cfg,
    std::vector<std::string> const& serverKeys
);

// True when the edit target is a server profile whose own `enabled` is false.
// Such a profile is still returned by resolveEditTarget (it has its own packs
// list, so edits go there) but resolveActive() disables the override for it,
// so edits are saved yet never applied. The panel surfaces this via its state
// line instead of silently accepting edits.
bool isEditTargetDisabled(AppConfig const& cfg, EditTarget const& target);

// True when the target list already contains `source` (case-insensitive).
bool editTargetContains(AppConfig const& cfg, EditTarget const& target, std::string const& source);

// Toggle a pack in the target list. Matching is case-insensitive against the
// entry's source string. When enabling and the source is not listed,
// addIfMissing appends it at the lowest priority (added=true). Returns true
// when the config was changed.
bool configSetPackEnabled(
    AppConfig&       cfg,
    EditTarget const& target,
    std::string const& source,
    bool             enabled,
    bool             addIfMissing,
    bool&            added // true when a new entry was appended
);

// Reorder a pack inside the target list. Missing entries and no-op moves
// (already top/bottom) return false.
bool configMovePack(AppConfig& cfg, EditTarget const& target, std::string const& source, PackMove mv);

struct JsonEditResult {
    std::string text;    // new document text (== input when !changed or on error)
    bool        changed = false;
    std::string error;   // non-empty when nothing was applied
};

// Same mutations as above but applied to raw config JSON text, preserving
// unknown keys and key order (ordered JSON round-trip). Used by /ppo so
// hand-written comments-adjacent keys survive (JSON has no comments, but
// unknown keys do).
JsonEditResult editConfigJsonToggle(
    std::string_view text,
    EditTarget const& target,
    std::string const& source,
    bool             enabled,
    bool             addIfMissing
);
JsonEditResult editConfigJsonMove(
    std::string_view text,
    EditTarget const& target,
    std::string const& source,
    PackMove         mv
);
// Move source to target's original position in the same list, atomically.
JsonEditResult editConfigJsonMoveTo(std::string_view text, EditTarget const& target, std::string const& source, std::string const& destination);

} // namespace ppo
