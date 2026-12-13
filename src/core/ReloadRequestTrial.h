#pragma once
// PackPriorityMod: bounded one-shot local-only reload-request trial
// (pure, no LL). Sibling of the tryvirtualnotify diagnostic
// (core/ExperimentTrial.h): same fail-closed shape, different single call.
//
// DISABLED (fail-closed pending verification): the `/ppo tryreloadrequest`
// command is NOT registered (see PpoCommands.cpp) and
// PackPriorityMod::commandTrialReloadRequest refuses unconditionally via
// kReloadRequestTrialCommandEnabled == false (asserted by unit test
// reload_request_disabled). The implementation below is retained but
// unreachable. Do NOT re-enable until BOTH are independently verified:
//   (1) the binary vtable ABI of ClientInstance::onRequestResourceReload
//       (header declaration alone is not proof of the runtime slot order),
//   (2) the client-thread executor lifecycle TOCTOU (a world exit or disable
//       between the gate check and the virtual call must be proven harmless,
//       not merely made unlikely by slot/seq checks).
// See the oracle follow-up: binary vtable unverified, lifecycle TOCTOU open.
//
// Background: the existing `/ppo tryvirtualnotify` trial calls ONLY the
// compiler-dispatched virtual
// `MinecraftGame::onActiveResourcePacksChanged(ResourcePackManager&)`
// (1-arg; LL 26.60.7 header, virtual) exactly once on the client thread.
// This trial instead calls ONLY the compiler-dispatched virtual
// `ClientInstance::onRequestResourceReload()` (0-arg; header-declared in
// the actual LL 26.60.7 SDK header
// `src-client/mc/client/game/ClientInstance.h`, virtual override at line
// 1155 — a header declaration, NOT an independent verification of the
// binary vtable ABI) exactly once, on the client thread, in a world whose
// join started as local singleplayer — no 2-arg non-virtual notify, no
// _composeFullStack, no repair steps, no second call, no config/pack
// changes, no protocol/graphics/device-lost/atlas calls, no patches.
//
// Lifetime note: the virtual is invoked through the compiler-dispatched
// call on a freshly resolved client object with no PPO mutex held. The
// surrounding C++ try/catch catches ONLY C++ exceptions; fail-fast
// terminations (stack-cookie /GS failures, access violations) CANNOT be
// caught — the process terminates. A prior stack-cookie crash seen while
// experimenting with this area has an UNCONFIRMED cause and NO proven fix.
//
// Purpose: compare observer events (notify/compose/finish counters and
// pinned status) between the two single-virtual trials under the SAME plan.
// The tryvirtualnotify run is the negative control (known purple/invisible
// texture outcome, rejoin restores); this run asks whether the
// reload-request virtual produces a different observer signature. Neither
// run claims visual proof: a compose observed afterwards is correlation,
// NOT causation, and NOT proof the reload completed.
//
// Fail-closed contract: every condition below must hold, otherwise the
// trial is refused with a human-readable reason. Unknown/unverifiable
// state (no mod, no client, no local player, non-client manager,
// joining/remote world, any in-progress live reload or trial) always
// refuses. The trial never reads or writes config.json and never touches
// packs: the plan is used as-is so both trials compare under identical
// activation state.
//
// EXPERIMENTAL: may crash or leave visual corruption (purple/invisible
// textures; rejoin restores via the proven join-time path). A prior
// stack-cookie crash seen while experimenting with this area has an
// UNCONFIRMED cause and NO proven fix. Default deferred behavior is
// unchanged: this trial never arms the live repair-step machinery and
// never alters hotReload.mode.

#include <string>

namespace ppo {

// DISABLED (fail-closed — confirmed no-op in 1.26.60.05 binary):
// Disassembly of Minecraft.Windows.exe.orig proved ClientInstance's
// GameCallbacks subobject at +0x88 (vtable 0x0F2BA080) maps slot 8
// (onRequestResourceReload, +0x40) to RVA 0x000768F0, which is a single-byte
// `ret` (0xC3) empty function. The command remains unregistered and refused.
inline constexpr bool kReloadRequestTrialCommandEnabled = false;

// Explicit, separately named experimental client subcommand. Must stay
// distinct from every other /ppo verb (list/status/enable/disable/
// top/up/down/reload/apply/rescan/tryvirtualnotify/probeassets); the GUI
// panel never references it.
inline constexpr const char* kReloadRequestTrialCommand = "tryreloadrequest";

// Snapshot of everything the trial gate needs. Schedule-time fields are
// provable from mod state alone; execution-time fields (hasLocalPlayer,
// managerIsClient) are re-proven on the client thread immediately before
// the virtual call. Unlike tryvirtualnotify there is deliberately NO
// configParseOk field: this trial never re-reads config (no config/pack
// changes by design).
struct ReloadRequestGateState {
    bool modLoaded         = false;
    bool modEnabled        = false;
    bool safeMode          = false; // true => reject (hooks not installed)
    bool hooksInstalled    = false;
    bool hotFailed         = false; // session latch (hot or compose) => reject
    bool hotInProgress     = false; // another live run in flight => reject
    bool trialInProgress   = false; // the sibling virtual-notify trial running => reject
    bool reloadInProgress  = false; // this trial already running => reject (no recursion)
    bool cooldownActive    = false; // within minInterval of last trial => reject (no coalesced retry)
    bool probeActive       = false; // a read-only asset probe is running => reject (one at a time)
    bool inWorld           = false;
    bool localWorld        = false; // isJoiningLocalServer snapshot TAKEN AT JOIN TIME: proves the
                                    // session STARTED as a local-singleplayer join. It does NOT prove
                                    // no LAN guests joined later (fail-closed only against joins that
                                    // did not start local, e.g. remote/server joins).
    bool hasActivePacks    = false; // resolved.active non-empty: both trials compare
                                    // pack *activation* under the same plan; empty/disable
                                    // experiments are intentionally unsupported (fail closed)
    // Execution-time only (proven fresh on the client thread):
    bool hasLocalPlayer  = false;
    bool managerIsClient = false;
};

// Pure cooldown check (unit-testable): true while a new trial must wait.
inline bool reloadRequestCooldownActive(long long elapsedMs, long long minIntervalMs) {
    if (minIntervalMs <= 0) return false;
    if (elapsedMs < 0) return true; // clock went backwards: fail closed
    return elapsedMs < minIntervalMs;
}

// Schedule-time gate (command thread): everything provable without touching
// game objects. Execution re-proves all of this.
inline bool reloadRequestScheduleAllowed(ReloadRequestGateState const& s, std::string& reason) {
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
        reason = "the sibling virtual-notify trial is already running; trial refused (one at a time)";
        return false;
    }
    if (s.reloadInProgress) {
        reason = "the reload-request trial is already running; trial refused (no recursion)";
        return false;
    }
    if (s.cooldownActive) {
        reason = "cooling down after the last trial; wait before retrying (no queued retry)";
        return false;
    }
    if (s.probeActive) {
        reason = "a read-only asset probe is running; trial refused (one at a time)";
        return false;
    }
    if (!s.inWorld) {
        reason = "join a local singleplayer world first; trial refused";
        return false;
    }
    if (!s.localWorld) {
        // "Local" here means only that the join started as local singleplayer
        // (isJoiningLocalServer snapshot); it cannot prove no LAN guests
        // joined later.
        reason = "not a join that started as local singleplayer; remote/server joins are "
                 "rejected (note: this flag cannot prove no LAN guests joined later)";
        return false;
    }
    if (!s.hasActivePacks) {
        reason = "no active packs in the resolved plan; this trial compares activation under the "
                 "same plan as tryvirtualnotify, empty/disable experiments are not supported";
        return false;
    }
    reason.clear();
    return true;
}

// Execution-time gate (client thread): the schedule gate plus freshly
// proven game-object lifetime. No config parsing here by design (the trial
// never touches config or packs).
inline bool reloadRequestAllowed(ReloadRequestGateState const& s, std::string& reason) {
    if (!reloadRequestScheduleAllowed(s, reason)) return false;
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
