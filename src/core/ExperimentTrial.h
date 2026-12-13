#pragma once
// PackPriorityOverride: one-shot local-only live trial guard (pure, no LL).
// This header (like the rest of src/core) must NOT include any LeviLamina
// headers so it can be unit-tested standalone via ppo_tests.
//
// Background: previous `/ppo apply` runs invoked the non-virtual
// `MinecraftGame::_onActiveResourcePacksChanged(mgr, bool)` directly, with
// both flag=false and flag=true, and both left the world purple/invisible
// (correct compose, textures never recovered without rejoin). The Bedrock
// 1.26.40.5 (Android) resload path instead reaches a distinct
// compiler-dispatched virtual `MinecraftGame::onActiveResourcePacksChanged
// (ResourcePackManager&)` (LL 26.60.7 header, virtual at line 1193). The
// trial command (`kExperimentTrialCommand`) calls ONLY that 1-arg virtual,
// once, on the client thread, in a world whose join started as local
// singleplayer (join-time locality only; NOT proof of no later LAN guests) —
// no non-virtual notify, no _composeFullStack, no repair steps, no second
// notify, no patches/packets/graphics/device-lost/atlas calls.
//
// Fail-closed contract: every condition below must hold, otherwise the
// trial is refused with a human-readable reason. Unknown/unverifiable
// state (null plan, no client, no local player, non-client manager,
// unparsable config) always refuses.

#include <string>

namespace ppo {

// DISABLED (fail-closed): binary disassembly of 1.26.60.05
// Minecraft.Windows.exe.orig + PackPriorityOverride.dll proved that LL 26.60.7
// headers place ResourcePackListener at MinecraftGame+0xB0 instead of the real
// +0xB8 (8-byte multiple-inheritance mismatch), so compiler-dispatched
// game->onActiveResourcePacksChanged(*mgr) invokes LevelListener vtable slot 1
// with mismatched this/arguments (0ms no-op + stack-corruption / /GS risk).
// The command is unregistered and the back-end refuses unconditionally.
inline constexpr bool kExperimentTrialCommandEnabled = false;

// Explicit, separately named experimental client subcommand. Must stay
// distinct from every other /ppo verb (list/status/enable/disable/
// top/up/down/reload/apply/rescan/tryreloadrequest/tryfullrestack/probeassets);
// the GUI panel never references it.
inline constexpr const char* kExperimentTrialCommand = "tryvirtualnotify";

// Snapshot of everything the trial gate needs. Schedule-time fields are
// provable from mod state alone; execution-time fields (configParseOk,
// hasLocalPlayer, managerIsClient) are re-proven on the client thread
// immediately before the virtual call.
struct TrialGateState {
    bool modLoaded       = false;
    bool modEnabled      = false;
    bool safeMode        = false; // true => reject (hooks not installed)
    bool hooksInstalled  = false;
    bool hotFailed       = false; // session latch (hot or compose) => reject
    bool hotInProgress   = false; // another live run in flight => reject
    bool trialInProgress = false; // this trial already running => reject (no recursion)
    bool cooldownActive  = false; // within minInterval of last trial => reject (no coalesced retry)
    bool inWorld         = false;
    bool localWorld      = false; // isJoiningLocalServer snapshot TAKEN AT JOIN TIME: proves the
                                    // session STARTED as a local-singleplayer join. It does NOT prove
                                    // no LAN guests joined later.
    bool hasActivePacks  = false; // resolved.active non-empty: this trial tests
                                 // pack *activation* only; empty/disable experiments
                                 // are intentionally unsupported (fail closed)
    // Execution-time only (proven fresh on the client thread):
    bool configParseOk   = false; // config re-read + re-validated before the experiment
    bool hasLocalPlayer  = false;
    bool managerIsClient = false;
};

// Pure cooldown check (unit-testable): true while a new trial must wait.
inline bool experimentTrialCooldownActive(long long elapsedMs, long long minIntervalMs) {
    if (minIntervalMs <= 0) return false;
    if (elapsedMs < 0) return true; // clock went backwards: fail closed
    return elapsedMs < minIntervalMs;
}

// Schedule-time gate (command thread): everything provable without touching
// game objects or re-reading config. Execution re-proves all of this.
inline bool experimentTrialScheduleAllowed(TrialGateState const& s, std::string& reason) {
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
        reason = "pack override hooks are not installed; trial refused";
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
    if (s.trialInProgress) {
        reason = "the trial is already running; trial refused (no recursion)";
        return false;
    }
    if (s.cooldownActive) {
        reason = "cooling down after the last trial; wait before retrying (no queued retry)";
        return false;
    }
    if (!s.inWorld) {
        reason = "join a local singleplayer world first; trial refused";
        return false;
    }
    if (!s.localWorld) {
        // "Local" means only that the join started as local singleplayer
        // (isJoiningLocalServer snapshot); it cannot prove no LAN guests
        // joined later.
        reason = "not a join that started as local singleplayer; remote/server joins are "
                 "rejected (note: this flag cannot prove no LAN guests joined later)";
        return false;
    }
    if (!s.hasActivePacks) {
        reason = "no active packs in the resolved plan; this trial tests pack activation only, "
                 "empty/disable experiments are not supported";
        return false;
    }
    reason.clear();
    return true;
}

// Execution-time gate (client thread): the schedule gate plus freshly
// proven game-object lifetime and a freshly validated config.
inline bool experimentTrialAllowed(TrialGateState const& s, std::string& reason) {
    if (!experimentTrialScheduleAllowed(s, reason)) return false;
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
