#pragma once
// PackPriorityOverride: per-server resource-pack priority override (client).
//
// How it works:
//  * load() stages packs from <modDir>/packs/ into <modDir>/resource_packs/.
//    This runs inside ll_mod_load, i.e. during ModRegistrar::loadAllMods(),
//    which leviLaminaMain() calls before the game creates pack sources, so
//    LeviLamina's own InitPacksHook (RepositorySources::initializePackSource)
//    already registers every mod's resource dir as a DirectoryPackSource.
//    No custom pack-source registration is needed.
//  * enable() installs the composeFullStack + ResourcePacksInfo hooks, the
//    _onActiveResourcePacksChanged observer hook, and the join/exit/command
//    event listeners. disable() removes them. safeMode skips hooks.
//  * The compose hook uses a layered strategy (config "composeStrategy"):
//    "auto" (default) first tries a non-destructive prepend — active packs
//    are added to an empty entry stack BEFORE origin runs, so vanilla/server
//    entries are never destroyed — and only falls back to the clear()+re-add
//    rebuild when the pre-added packs are not pinned at the FRONT (index 0 =
//    highest priority, Amethyst-verified) or managed-but-inactive packs
//    remain. "prepend" never rebuilds; "rebuild" always rebuilds.
//  * v0.2+: in-world hot reload via /ppo commands and config-file watching.
//    Deferred (default): saves + rebuilds the plan and sets pendingApply; the
//    proven join-time path applies it on next join/rejoin. /ppo apply forces
//    one live run. Live (experimental): notify path + repairSteps recipe —
//    plan rebuild, pre-notify steps, direct _onActiveResourcePacksChanged,
//    then post-steps at (our compose + settleMs). Compose hook observation is
//    the completion gate (v0.2.1 finish-gate was wrong: finish fires
//    synchronously, the compose lands ~1s later). All game calls happen on
//    the client thread and never while mMutex is held.

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <ll/api/event/ListenerBase.h>
#include <ll/api/mod/Mod.h>
#include <ll/api/mod/NativeMod.h>
#include <ll/api/data/CancellableCallback.h>

#include "core/Config.h"
#include "core/PackImporter.h"
#include "core/Resolve.h"
#include "core/UiPanel.h"

class ResourcePackManager;
class ResourcePackStack;
struct PackIdVersion;
class IResourcePackRepository;

namespace ppo {

struct ServerPackInfo {
    std::string uuid;
    std::string version;
};

// In-world hot-reload state (v0.2+). Config-sourced fields (enabled, method,
// mode, watchConfig, minIntervalMs, rebuildChunks, allowRescan,
// atlasTimeoutMs, settleMs, repairSteps) are re-synced from config on every
// plan rebuild; runtime stats survive rebuilds. Guarded by
// PackPriorityMod::mMutex, like the rest of PlanSnapshot.
// Flow (v0.2.2 live): plan rebuild -> pre-notify steps (beginFirst) ->
// _onActiveResourcePacksChanged (notify directly) -> wait for OUR compose
// (the async pipeline recomposes ~1s later; the compose hook observes it) ->
// post-steps at compose+settleMs -> finalize. inProgress stays true from
// notify until post-steps/timeout. Deferred mode: save + rebuild plan +
// pendingApply (join applies it); /ppo apply forces one live run.
struct HotStepResult {
    std::string name;
    bool        ok    = false;
    long long   ms    = 0;
    std::string error;
};

struct HotInfo {
    // From config:
    bool            enabled       = true;
    HotReloadMethod method        = HotReloadMethod::Auto;
    HotReloadMode   mode          = HotReloadMode::Deferred;
    bool            watchConfig   = true;
    long long       minIntervalMs = 5000;
    bool            rebuildChunks = true;
    bool            allowRescan   = true;
    long long       atlasTimeoutMs = 15000; // compose-observation timeout
    long long       settleMs       = 800;   // compose -> post-steps delay
    std::vector<std::string> repairSteps;   // effective recipe for this plan
    // Runtime stats:
    long long   count                  = 0;
    std::string lastReason;
    std::string lastMethodUsed; // "compose" | "notify" | "live" | ""
    bool        composeRan             = false;
    bool        listenerFiredByCompose = false;
    long long   lastDurationMs         = 0;
    std::string lastError;
    bool        failed = false; // hot-reload session latch (independent of compose failed)
    bool        pendingApply = false; // deferred save waiting for next join
    // Per-request timings, ms relative to the request (t0). -1 = not observed:
    long long lastNotifyMs      = -1; // direct notify call duration
    long long atlasReloadedAt   = -1; // reload finish observed (implies atlas done)
    long long finishReloadingAt = -1; // _finishReloadingResources fired (diagnostic)
    long long composeObservedAt = -1; // our compose ran after the notify
    long long chunkRebuildAt    = -1; // rebuildChunksLate ran
    long long stepsDoneAt       = -1; // post-steps finished
    std::vector<HotStepResult> stepResults;
    // Transient (client-thread) state:
    bool                                      inProgress     = false;
    bool                                      pendingCoalesce = false;
    std::chrono::steady_clock::time_point     lastRun{};
    // Compose handoff: the compose hook (any thread) only arms these; the
    // client-thread watch tick consumes them. Never posts executor work from
    // foreign threads (see noteComposeObserved).
    long long                                 composeReadySeq = -1;
    std::chrono::steady_clock::time_point     composeReadyAt{};
    // Current request tracking:
    long long                                 seq = 0; // increments per accepted reload
    std::chrono::steady_clock::time_point     requestAt{};
    long long                                 composeBase = 0; // mComposeCount at notify time
    bool                                      useFlagTrue = false; // notify flag for this request
    bool                                      stepsScheduled = false; // post-steps posted for 1st compose
    bool                                      secondComposePending = false; // waiting for 2nd compose
    std::chrono::steady_clock::time_point     firstNotifyAt{};
    std::vector<std::string>                  stepQueue; // remaining post-steps
};

struct PlanSnapshot {
    AppConfig                   cfg;
    std::vector<StagedPack>     staged;
    ResolveResult               resolved;
    std::vector<std::string>    serverKeys;
    std::string                 serverLabel; // display string for current connection
    bool                        localWorld = false;
    bool                        failed     = false; // session latch: no more rebuilds (prepend-only / nothing)
    std::string                 lastError;
    long long                   rebuildLostTotal = 0; // sticky count of kept entries lost by rebuilds
    std::vector<ServerPackInfo> serverPacks;
    std::vector<std::string> lastStackUuids;
    std::vector<std::string> lastStackNames;
    bool                        serverPacksRequired = false;
    std::vector<std::string>    importErrors;
    std::vector<std::string>    importWarnings;
    std::set<std::string>       warnedMissing; // warn-once bookkeeping
    bool                        lastPinned       = false; // last compose pin result
    std::string                 lastStrategyUsed = "none"; // "prepend" | "rebuild" | "none"
};

// What the pause-screen panel shows (v0.3). Built from config.json on disk
// (not the plan's cfg): a panel edit is visible immediately, even while a
// singleplayer pause stops the client-thread executor.
struct UiView {
    AppConfig               cfg;
    std::vector<StagedPack> staged;
    std::vector<ui::ServerDisplayInfo> serverPacks;
    std::vector<std::string> stackUuids;
    EditTarget              target;
    std::string             serverLabel;
    bool                    inWorld      = false;
    bool                    localWorld   = false;
    bool                    pendingApply = false;
    std::string             configError; // non-empty: config.json unreadable, cfg = plan's copy
};

// State captured BEFORE ResourcePackManager::composeFullStack runs.
struct ComposeEntryInfo {
    bool        applies     = false; // true when this compose targets the client manager
    std::size_t sizeAtEntry = 0;     // output.mStack size before origin ran
    bool        preAdded    = false; // true when active packs were pre-added before origin
    std::set<std::string> globalUuids;
    bool globalIdentitiesKnown = true;
};

class PackPriorityMod {
public:
    static PackPriorityMod& getInstance();

    bool load();
    bool enable();
    bool disable();

    // --- called from hooks / listeners (all thread-safe, never throws) ---
    // beforeCompose runs BEFORE origin: client-manager check + non-destructive
    // prepend attempt. afterCompose runs AFTER origin: pinned verification and,
    // when needed, the rebuild fallback.
    ComposeEntryInfo beforeCompose(ResourcePackManager const* mgr, ResourcePackStack& output, ResourcePackStack const& globalStack);
    void afterCompose(
        ResourcePackManager const* mgr,
        ResourcePackStack&         output,
        ComposeEntryInfo const&    entry
    );
    void updateServerUiProtection(ResourcePackStack const& stack);
    void onResourcePacksInfo(std::vector<ServerPackInfo> packs, bool required);
    void onJoinLevel(std::string serverName, std::string worldName, bool joiningLocal);
    void onExitLevel();
    // ClientJoinLevelEvent: local player exists from here on (unlike StartJoin).
    void onClientJoined();
    // ClientCommandRegisterEvent (every join): register /ppo.
    void onClientCommandRegister();

    // --- hot reload (v0.2+, thread-safe, never throws) ---
    // Queue a hot reload for `reason`. The actual work runs on the client
    // thread. Returns false (with a human-readable note) when the request is
    // refused; the note always explains what happens next. In deferred mode
    // this only saves + rebuilds the plan and sets pendingApply (applies on
    // next join), unless forceLive is true (/ppo apply).
    bool requestHotReload(std::string const& reason, std::string& note);
    bool forceLiveReload(std::string const& reason, std::string& note);

    // --- /ppo command back-ends (called on the client thread, never throw) ---
    std::string describeList();   // staged packs + active state + profile
    std::string describeStatus(); // short status incl. hot-reload info
    // Save a config edit (global or per-server list) and hot-reload.
    bool commandSetEnabled(std::string const& source, bool enabled, std::string& msg);
    bool commandMove(std::string const& source, PackMove mv, std::string& msg);
    bool commandReload(std::string& msg);
    // EXPERIMENTAL: one forced live reload regardless of hotReload.mode.
    bool commandApply(std::string& msg);
    // DISABLED (fail-closed): LL 26.60.7 MinecraftGame header has an 8-byte
    // multiple-inheritance offset mismatch (+0xB0 vs real +0xB8). Unregistered
    // and unconditionally refused via kExperimentTrialCommandEnabled == false.
    bool commandTrialVirtualNotify(std::string& msg);
    // DISABLED (fail-closed): ClientInstance::onRequestResourceReload() is a
    // single-byte `ret` no-op in 1.26.60.05. Unregistered and refused via
    // kReloadRequestTrialCommandEnabled == false.
    bool commandTrialReloadRequest(std::string& msg);
    // EXPERIMENTAL, LOCAL-WORLD ONLY, ONE-SHOT: invokes
    // ResourcePackManager::_composeFullStack() once on the client thread with
    // a thread-local scoped bypass of MinecraftGame::$isInGame() strictly
    // inside MinecraftGame::$onFullPackStackInvalid(). Preserves vanilla's
    // mSupportsCancel guard, task cancellation, mFullStack update under lock,
    // and full in-game reload pipeline. Default deferred mode is untouched;
    // the pause-screen panel never triggers this.
    bool commandTrialFullRestack(std::string& msg, bool allowRemote = false, bool external = false);
    // EXPERIMENTAL, LOCAL-WORLD ONLY, READ-ONLY: resolve what the resource
    // LOADER serves for known test texture keys (never the renderer).
    // Explicitly invoked via its own command; never triggers reloads or
    // config changes. SafeMode and deferred defaults are untouched; the
    // pause-screen panel never triggers this.
    bool commandProbeAssets(std::string& msg);
    // EXPERIMENTAL: re-import packs/ (deferring deletions), refreshPacks(), reload.
    bool commandRescan(std::string& msg);

    // --- pause-screen panel back-ends (v0.3; client thread, never throw) ---
    // Same edits as commandSetEnabled/commandMove, but ALWAYS deferred: the
    // change is saved and applies on the next join/rejoin. Never runs the
    // live (experimental) path, regardless of hotReload.mode. msg is
    // user-facing Japanese text.
    bool uiLoadView(UiView& out);
    bool uiSetEnabled(std::string const& source, bool enabled, std::string& msg);
    bool uiMove(std::string const& source, PackMove mv, std::string& msg);
    bool uiMoveTo(std::string const& source, std::string const& destination, std::string& msg);
    // True when the pause-screen hook is installed (button is shown).
    bool uiHookInstalled() const { return mUiHookInstalled.load(std::memory_order_relaxed); }
    // One info line for the pause-panel diagnostics (any thread, never
    // throws, takes no mod lock). Callers rate-limit (one-time flags).
    void uiDiagLog(std::string const& msg);

    std::shared_ptr<PlanSnapshot const> snapshot() const;
    void markFailed(std::string const& msg);
    bool isFailed() const { return mFailed.load(std::memory_order_acquire); }
    bool missingWarned(std::string const& uuid) const;
    void noteMissingWarned(std::string const& uuid);
    // Called by the _onActiveResourcePacksChanged observer hook (any thread).
    void notifyFired() { mNotifyCount.fetch_add(1, std::memory_order_relaxed); }
    long long notifyCount() const { return mNotifyCount.load(std::memory_order_relaxed); }
    // Called by the _finishReloadingResources observer hook (any game thread):
    // diagnostic only (counter + timestamp + one log line). The live
    // completion gate is our compose hook (see noteComposeObserved), because
    // _finishReloadingResources fires synchronously inside the notify while
    // the recompose lands ~1s later. Never throws.
    void onFinishReloading();
    // Called at the end of every client-manager compose (any thread, never
    // throws): observes OUR compose for an in-flight live request and posts
    // the post-steps at compose+settleMs. This is a HEURISTIC, not proof: any
    // client-manager compose (server-triggered, join-time, other mods) also
    // lands here, so a compose that does not pin our packs is treated as a
    // possibly unrelated restack and does NOT schedule post-steps (logged).
    // `pinned` is the pin verification from afterCompose (our packs at front).
    void noteComposeObserved(bool pinned);
    // Opt-in compose tracing (any thread, never throws, read-only):
    bool diagTrace() const { return mDiagTrace.load(std::memory_order_relaxed); }
    // True when mgr is the client instance's manager (never throws; false on
    // any error, including no client instance).
    bool isClientManager(::ResourcePackManager const* mgr);
    // Log one diagnostic compose/notify observation line (never throws).
    // elapsedUs < 0 marks an entry event; depth tracks hook nesting.
    void traceComposeEvent(
        char const*                  kind,
        char const*                  phase,
        ::ResourcePackManager const* mgr,
        long long                    elapsedUs,
        int                          depth
    );
    void traceNotifyEvent(::ResourcePackManager const* mgr, bool flag);
    // Opt-in setStack observer trace (any thread, never throws, read-only):
    // one log line per phase ("enter"/"exit") with the stack-type label
    // (copied before the unique_ptr move), the bounded payload snapshot
    // (entry count + at most first 3 UUIDs, "n/a" on snapshot failure),
    // manager identity, nesting depth, and — on exit only — the bool result.
    // hasResult=false marks entry lines where no result exists yet. Never
    // touches the moved stack; payload is a pre-move string snapshot.
    void traceSetStackEvent(
        int                            typeValue,
        char const*                    phase,
        ::ResourcePackManager const*   mgr,
        long long                      elapsedUs,
        int                            depth,
        bool                           hasResult,
        bool                           result,
        std::string const&             payload
    );
    // Opt-in runtime address diagnostics (any thread, never throws,
    // strictly read-only): resolves candidate symbol strings and logs
    // module+RVA only. No calls, hooks, patches, byte reads, or vtable
    // access. mMutex must be held by the caller (called once from enable()).
    void logRuntimeAddressDiagnosticsLocked();

    void setSelf(ll::mod::NativeMod* mod) { mSelf = mod; }
    void setSelfWeak(std::weak_ptr<ll::mod::Mod> mod) { mSelfWeak = std::move(mod); }

private:
    PackPriorityMod() = default;

    bool rebuildPlanLocked(
        std::vector<std::string> const& serverKeys,
        std::string const&              serverLabel,
        bool                            localWorld
    );
    // Rebuild from an already-parsed config (hot path: no file backup, no
    // default rewrite). Caller must hold mMutex.
    void rebuildPlanWithConfigLocked(
        AppConfig const&                cfg,
        std::vector<std::string> const& serverKeys,
        std::string const&              serverLabel,
        bool                            localWorld
    );
    // Hot path: re-read config from disk; on parse failure keep the old plan
    // and return false (err set). Caller must hold mMutex. Never throws.
    bool refreshPlanFromDiskLocked(std::string& err);

    // Runs on the client thread (posted by requestHotReload). Never throws,
    // never touches the compose 'failed' latch.
    void doHotReload(std::string reason);
    // One-shot local-only trial body (client thread, posted by
    // commandTrialVirtualNotify). Never throws, never touches mHot runtime
    // progress (no inProgress, no step queue, no timeouts) so it cannot
    // combine with the live repair-step machinery. Re-validates config +
    // local-world + game objects, then calls ONLY the 1-arg virtual.
    void doExperimentTrial(std::string reason);
    // Bounded read-only delayed observation for one trial (client thread,
    // posted once by doExperimentTrial ~15s after the virtual call). Never
    // throws, never touches mHot or game objects: compares the compose
    // counter against the recorded baseline and reads the current pinned
    // status. A compose observed here is correlation, NOT proof the virtual
    // caused it, and NOT visual proof. No post-steps, no retries.
    void observeExperimentTrial(
        long long                                   seq,
        long long                                   composeBefore,
        std::chrono::steady_clock::time_point       callEnd
    );
    // Bounded one-shot reload-request trial body (client thread, posted by
    // commandTrialReloadRequest). Never throws, never touches mHot runtime
    // progress (no inProgress, no step queue, no timeouts) and never
    // reads/writes config or touches packs, so it cannot combine with the
    // live repair-step machinery or alter the deferred default. Re-validates
    // local-world + fresh client/local-player/client-manager lifetime with
    // no PPO mutex held across the call, then calls ONLY the 0-arg virtual
    // ClientInstance::onRequestResourceReload() exactly once.
    void doReloadRequestTrial(std::string reason);
    // Bounded read-only delayed observation for one reload-request trial
    // (client thread, posted once by doReloadRequestTrial ~15s after the
    // virtual call). Same negative-control shape as observeExperimentTrial:
    // compares the compose counter against the recorded baseline and reads
    // the current pinned status. Correlation only, never causation or visual
    // proof. Never throws, never touches mHot or game objects. No retries.
    void observeReloadRequestTrial(
        long long                                   seq,
        long long                                   composeBefore,
        std::chrono::steady_clock::time_point       callEnd
    );
    // One-shot local-only full-restack trial body (client thread, posted by
    // commandTrialFullRestack). Re-reads config, re-proves local-world +
    // client/player/manager lifetime, then invokes mgr->_composeFullStack()
    // once with a thread-local scoped bypass of MinecraftGame::$isInGame()
    // strictly inside MinecraftGame::$onFullPackStackInvalid(). Never touches
    // mHot runtime progress or deferred defaults.
    void doFullRestackTrial(std::string reason, bool allowRemote = false, bool external = false);
    void pollFullRestackPostReload(
        long long                             seq,
        std::chrono::steady_clock::time_point callEnd,
        long long                             composeAfterSync,
        bool                                  allowRemote,
        bool                                  sawAsyncCompose
    );
    void runFullRestackSkinReload(
        long long                             seq,
        std::chrono::steady_clock::time_point callEnd,
        bool                                  allowRemote,
        char const*                           triggerReason
    );
    void observeFullRestackTrial(
        long long                                   seq,
        long long                                   composeBefore,
        long long                                   notifyBefore,
        long long                                   finishBefore,
        std::chrono::steady_clock::time_point       callEnd
    );
    // Read-only asset probe body (client thread, posted by commandProbeAssets).
    // Never throws, never touches mHot/trial progress, config, hooks, network
    // or graphics. Calls ONLY const resource-loader entry points with no PPO
    // mutex held; logs sizes + FNV-1a hashes, never content or fs paths.
    void doAssetProbe(std::string reason);
    // Shared request gate; forceLive bypasses deferred mode (/ppo apply).
    bool requestHotReloadEx(std::string const& reason, std::string& note, bool forceLive);    // Deferred path (client thread): refresh plan, set pendingApply. Never throws.
    void doDeferredApply(std::string reason);
    // Compose-observation timeout path (client thread). Never throws.
    void hotReloadTimeout(long long seq);
    // Post-compose steps + finalize (client thread). Never throws.
    void runPostSteps(long long seq);
    // Second-compose watchdog (client thread). Never throws.
    void secondComposeWatchdog(long long seq);
    void logSummaryLocked(); // mMutex must be held; never throws
    void finalizeHotReload(long long seq);
    void setHotFailedLocked(std::string const& msg);

    // Config-file watch (client thread, cheap stat only).
    void scheduleWatchTickLocked();
    void watchTick();
    void noteConfigSavedLocked();

    struct PendingStatusWrite {
        std::filesystem::path dataDir;
        std::filesystem::path path;
        std::string           body;
    };

    std::optional<PendingStatusWrite> prepareStatusLocked() const;
    std::optional<PendingStatusWrite> prepareStatusWithStackLocked(
        std::vector<std::string> const& stackOrder,
        std::vector<std::string> const& stackNames,
        bool                            pinned,
        std::string const&              strategyUsed           = "none",
        long long                       outputSizeAtEntry      = 0,
        long long                       duplicateManagedLower  = 0
    ) const;
    void flushStatusWrite(std::optional<PendingStatusWrite> const& pending) const;
    void flushPendingStatus();
    // Adds the plan's active packs (priority order, index 0 = highest) through
    // ResourcePackStack::add. Returns the number added. Never throws; warns
    // once per missing pack. Must NOT be called with mMutex held.
    std::size_t addActivePacks(
        ResourcePackStack&       output,
        PlanSnapshot const&      plan,
        ::IResourcePackRepository& repo,
        std::set<std::string> const& globalUuids
    );
    std::filesystem::path modRoot() const;
    std::filesystem::path configPath() const;
    std::filesystem::path packsDir() const;
    std::filesystem::path stagedDir() const;
    std::filesystem::path myDataDir() const;
    std::filesystem::path statusPath() const;

    // Shared panel edit: read config.json, apply toggle/move to the edit
    // target resolved from the on-disk config, save atomically, mark the
    // deferred apply. isMove selects mv, otherwise enabled is used.
    bool uiEdit(std::string const& source, bool isMove, bool enabled, PackMove mv, std::string& msg, std::string const& destination = {});
    // Writes <modDir>/resource_packs/PackPriorityOverride_UI (only changed
    // files). Never throws; failures are logged and the button stays hidden.
    void writeUiPackLocked();

    // Find a staged pack by source file/folder name, alias or UUID
    // (case-insensitive). Returns the canonical staged source name, or "".
    std::string findStagedSource(PlanSnapshot const& plan, std::string const& input) const;

    ll::mod::NativeMod*           mSelf = nullptr;
    std::weak_ptr<ll::mod::Mod>   mSelfWeak;
    mutable std::mutex            mMutex;
    // Serializes all in-process config.json writers (GUI panel edits and
    // /ppo commands). Each writer holds this across its FULL
    // read -> parse -> edit -> atomic-write sequence so two concurrent
    // writers cannot interleave (read-read, edit-edit, last-write-wins with
    // a lost edit). LOCK ORDER: mConfigWriteMutex is always the OUTER lock;
    // mMutex is only ever taken NESTED inside it (snapshot(), status/
    // watch bookkeeping). Readers (plan rebuilds, watch ticks, status)
    // take mMutex only and never touch mConfigWriteMutex, so no cycle.
    // Audit note (EventBus): disable() detaches listeners WITHOUT holding
    // mMutex (copies shared_ptrs under mMutex, then removeListener outside),
    // because removeListener takes the EventBus impl->infoMutex
    // (recursive_mutex; EventBus.cpp). In-flight listener callbacks take
    // mMutex but never the EventBus lock (CallbackStream::publish snapshots
    // under its own short lock, then calls WITHOUT holding it), so neither
    // order nests and no inversion is possible.
    // External-edits caveat: this mutex only serializes writers INSIDE this
    // process. A hand edit (or another process) racing our save can still
    // last-write-win; our own save suppresses the config-watch retrigger
    // (noteConfigSavedLocked) and the panel re-reads from disk on every
    // open/action, so the next open/join converges to whatever is on disk.
    std::mutex                  mConfigWriteMutex;
    std::shared_ptr<PlanSnapshot> mPlan;
    bool                          mHooksInstalled      = false;
    bool                          mNotifyHookInstalled = false;
    bool                          mFinishHookInstalled = false;
    bool                          mFullHookInstalled   = false; // opt-in no-arg compose tracer
    bool                          mSetStackHookInstalled = false; // opt-in setStack observer (same diag gate)
    bool                          mRestackBypassHooksInstalled = false; // $onFullPackStackInvalid + $isInGame scoped bypass hooks
    bool                          mListenersInstalled  = false;
    bool                          mCmdListenerInstalled = false;
    bool                          mLoaded              = false;
    // Hot-reload state (all under mMutex; never published via snapshot()):
    HotInfo                       mHot;
    // One-shot trial state (all under mMutex): separate from mHot so the
    // trial can never arm the live post-step/timeout machinery. Cooldown
    // reuses hotReload.minIntervalMs (no new config key).
    bool                                        mTrialInProgress = false;
    bool                                        mTrialEverRan    = false;
    std::chrono::steady_clock::time_point       mTrialLastRun{};
    long long                                   mTrialSeq        = 0; // increments per accepted trial
    // Bounded reload-request trial state (all under mMutex): sibling of the
    // virtual-notify trial, likewise separate from mHot (never arms live
    // post-steps/timeouts). Cooldown likewise reuses hotReload.minIntervalMs
    // (no new config key). The two trial slots are mutually exclusive.
    // mReloadRequestObsHandle is the cancellable 15s observation (if any);
    // disable()/exit cancel it so no stale observation outlives the world or
    // the enabled session. The initial execute() post has no LL cancel
    // handle (API returns void): it stays queued, but the DLL cannot be
    // unloaded at runtime (LL refuses unload without ll_mod_unload, which
    // this mod does not export), so it still lands in valid code and no-ops
    // via the slot/seq checks below. mProbeInProgress marks a synchronous
    // read-only probe body in flight (set/cleared on the client thread);
    // the reload trial refuses while it is set.
    bool                                        mReloadRequestInProgress = false;
    bool                                        mReloadRequestEverRan    = false;
    std::chrono::steady_clock::time_point       mReloadRequestLastRun{};
    long long                                   mReloadRequestSeq        = 0; // increments per accepted trial
    std::shared_ptr<ll::data::CancellableCallback> mReloadRequestObsHandle; // pending observation, if any
    // Bounded full-restack trial state (all under mMutex): separate from mHot
    // (never arms live repair steps/timeouts). Mutually exclusive with mHot
    // and sibling trial slots.
    bool                                        mFullRestackInProgress = false;
    bool                                        mFullRestackEverRan    = false;
    std::chrono::steady_clock::time_point       mFullRestackLastRun{};
    long long                                   mFullRestackSeq        = 0;
    std::shared_ptr<ll::data::CancellableCallback> mFullRestackObsHandle;
    std::shared_ptr<ll::data::CancellableCallback> mFullRestackSkinHandle;
    bool                                        mProbeInProgress = false;
    bool                          mInWorld          = false;
    bool                          mDeferDeletions   = false; // session latch (rescan safety)
    bool                          mWatchScheduled   = false;
    bool                          mHaveLastMtime    = false;
    std::filesystem::file_time_type mLastConfigMtime{};
    bool                          mWatchArmed       = false;
    std::chrono::steady_clock::time_point mWatchArmedAt{};
    std::chrono::steady_clock::time_point mSuppressWatchUntil{};
    // Hook observation counters (atomics: hooks run on game threads):
    std::atomic<long long> mComposeCount{0};
    std::atomic<long long> mNotifyCount{0};
    std::atomic<long long> mFinishReloadCount{0};
    // Session failure latch (checked lock-free by hooks for immediate bypass without self-unhook):
    std::atomic<bool> mFailed{false};
    // Opt-in diagnostics & verbose logging gates (set from config on plan rebuild; read lock-free):
    std::atomic<bool> mDiagTrace{false};
    std::atomic<bool> mVerboseLog{false};
    // Pending status.json payload built under mMutex and flushed outside mMutex under mStatusIoMutex.
    mutable std::mutex                mStatusIoMutex;
    std::optional<PendingStatusWrite> mPendingStatus;
    // Pause-screen panel (v0.3):
    std::atomic<bool> mUiHookInstalled{false};
    bool              mUiRefreshQueued = false; // one coalesced plan refresh at a time (mMutex)
    // EventBus listeners: stored as members (not function-statics) so
    // disable() can explicitly removeListener(). Relying on unload-time
    // clearMod alone is insufficient: normal publish() does NOT skip expired
    // listeners (EventBus.cpp CallbackStream::publish calls l->call()
    // unconditionally), and the callback body itself is unloaded code that a
    // weak_ptr guard cannot protect. Explicit removal before unload is the
    // only safe path; see PpoPauseUi.cpp UNLOAD LIFETIME for the remaining
    // ScreenController hard blocker.
    ll::event::ListenerPtr mJoinListener;
    ll::event::ListenerPtr mJoinLevelListener;
    ll::event::ListenerPtr mExitListener;
    ll::event::ListenerPtr mCmdListener;
};

// Pause-screen panel hook (PpoPauseUi.cpp). Never throw; false = not installed.
bool installPauseUiHook();
void uninstallPauseUiHook();

} // namespace ppo
