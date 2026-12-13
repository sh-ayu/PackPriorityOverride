#pragma once
// PackPriorityOverride: one-shot local-only full-restack trial guard
// (pure, no LL). Sibling of ExperimentTrial.h / ReloadRequestTrial.h,
// targeting the verified 1.26.60.05 vanilla full-stack recomposition path.
//
// Background (verified directly against 1.26.60.05 Minecraft.Windows.exe.orig):
//  * ResourcePackManager::_composeFullStack() (RVA 0x017CC040) queries every
//    listener's onFullPackStackInvalid() before touching mFullStack (+0x58).
//    MinecraftGame::onFullPackStackInvalid() (RVA 0x008C1B10) calls
//    this->isInGame() (RVA 0x00896430) and returns false while in-world,
//    aborting mFullStack updates completely.
//  * Immediately after the isInGame() check, onFullPackStackInvalid() enforces
//    ResourceLoadManager::mSupportsCancel == 1 (re-entrancy / in-flight reload
//    guard) and cancels pending task groups. Returning true unconditionally
//    would bypass those guards; instead, the trial scopes a one-shot
//    thread-local bypass around MinecraftGame::$isInGame() ONLY inside
//    MinecraftGame::$onFullPackStackInvalid() while our explicit
//    mgr->_composeFullStack() call is on the stack.
//  * Once onFullPackStackInvalid() passes, _composeFullStack() updates
//    mFullStack under mFullStackAccess (our compose hook pins active packs),
//    and then notifies listeners via the real +0xB8 ResourcePackListener
//    vtable -> MinecraftGame::_onActiveResourcePacksChanged(mgr, true) with
//    isInGame() ALREADY restored to true, triggering vanilla's 10 in-game
//    async reload tasks (atlas.terrain, items, entities, particles, colormaps).
//
// Fail-closed contract: every condition below must hold, otherwise the trial
// is refused with a human-readable reason. Default deferred behavior is
// unchanged; the GUI panel never triggers this trial.

#include <string>

namespace ppo {

inline constexpr const char* kFullRestackTrialCommand = "tryfullrestack";

struct FullRestackGateState {
    bool modLoaded            = false;
    bool modEnabled           = false;
    bool safeMode             = false;
    bool hooksInstalled       = false; // compose + notify + bypass hooks all installed
    bool hotFailed            = false; // session latch (hot or compose)
    bool hotInProgress        = false; // live reload in flight
    bool otherTrialInProgress = false; // sibling trial slot held
    bool restackInProgress    = false; // this trial already running
    bool cooldownActive       = false; // within minInterval of last trial
    bool probeActive          = false; // asset probe body in flight
    bool inWorld              = false;
    bool localWorld           = false; // join-time isJoiningLocalServer snapshot only
    bool allowRemote          = false; // explicit opt-in for remote/multiplayer testing
    // Execution-time only (proven fresh on the client thread):
    bool configParseOk        = false; // config re-read + re-validated before restack
    bool hasLocalPlayer       = false;
    bool managerIsClient      = false;
};

inline bool fullRestackCooldownActive(long long elapsedMs, long long minIntervalMs) {
    if (minIntervalMs <= 0) return false;
    if (elapsedMs < 0) return true; // clock skew: fail closed
    return elapsedMs < minIntervalMs;
}

inline bool fullRestackScheduleAllowed(FullRestackGateState const& s, std::string& reason) {
    if (!s.modLoaded) {
        reason = "mod is not loaded";
        return false;
    }
    if (!s.modEnabled) {
        reason = "mod is disabled (enabled=false); trial refused";
        return false;
    }
    if (s.safeMode) {
        reason = "safe mode is on (hooks not installed); trial refused";
        return false;
    }
    if (!s.hooksInstalled) {
        reason = "required pack override / full-restack hooks are not installed; trial refused";
        return false;
    }
    if (s.hotFailed) {
        reason = "a previous failure latched this session; restart the game before any live experiment";
        return false;
    }
    if (s.hotInProgress) {
        reason = "a live reload is already in progress; trial refused (one at a time)";
        return false;
    }
    if (s.otherTrialInProgress) {
        reason = "a sibling experimental trial is already in progress; trial refused (one at a time)";
        return false;
    }
    if (s.restackInProgress) {
        reason = "the full-restack trial is already running; trial refused (no recursion)";
        return false;
    }
    if (s.cooldownActive) {
        reason = "cooling down after the last full-restack trial; wait before retrying (no queued retry)";
        return false;
    }
    if (s.probeActive) {
        reason = "an asset probe is currently running; wait and retry";
        return false;
    }
    if (!s.inWorld) {
        reason = "join a local singleplayer world first; trial refused";
        return false;
    }
    if (!s.localWorld && !s.allowRemote) {
        reason = "not a join that started as local singleplayer; remote/server joins are "
                 "rejected (note: this flag cannot prove no LAN guests joined later; "
                 "use /ppo tryfullrestack remote to opt in)";
        return false;
    }
    reason.clear();
    return true;
}

inline bool fullRestackAllowed(FullRestackGateState const& s, std::string& reason) {
    if (!fullRestackScheduleAllowed(s, reason)) return false;
    if (!s.configParseOk) {
        reason = "config refresh failed (keeping old plan); trial aborted";
        return false;
    }
    if (!s.hasLocalPlayer) {
        reason = "no local player (join not finished?); trial aborted";
        return false;
    }
    if (!s.managerIsClient) {
        reason = "not the client pack manager; trial aborted (fail closed)";
        return false;
    }
    reason.clear();
    return true;
}

} // namespace ppo
