// PackPriorityMod implementation: load/enable/disable, plan rebuilds,
// compose hook body, packet observer, join/exit listeners, status.json.
//
// API verification notes (checked against %TEMP%\ll-research\LeviLamina):
//  * ResourcePackManager::composeFullStack(output, global, level) const -> int
//    is MCAPI (mc/resources/ResourcePackManager.h). Hook target.
//  * ResourcePackStack::add(PackInstance, NotNullNonOwnerPtr<...const>, bool)
//    is LLAPI (mc/resources/ResourcePackStack.h).
//  * PackInstance(shared_ptr<ResourcePack>, int, bool, PackSettings*) MCAPI.
//  * ResourcePackManager::setStack(unique_ptr<ResourcePackStack>,
//    ResourcePackStackType) -> bool is MCAPI
//    (src/mc/resources/ResourcePackManager.h). Read-only observer hook,
//    opt-in via hotReload.diagComposeTrace only; the unique_ptr is moved
//    exactly once into origin. Bounded pre-move snapshot only (entry count
//    + first 3 UUIDs via entryIdentity, strings only, never retained);
//    exclusive hook-frame ownership justifies the read. Stack-type values
//    (src/mc/deps/core/resource/ResourcePackStackType.h): Level = 0,
//    Global = 1, Treatment = 2, BaseGame = 3.
//  * PackSettingsFactory::getPackSettings(manifest, optional<string>) MCAPI.
//  * IResourcePackRepository::getResourcePacksByUUID / getResourcePackForPackId
//    / getPackSettingsFactory / forEachPack are pure virtuals (called through
//    the vtable, no import needed).
//  * Bedrock::NotNullNonOwnerPtr<T> = gsl::not_null<NonOwnerPointer<T>>; the
//    NonOwnerPointer(U const&) ctor works from IResourcePackRepository&
//    because it derives Bedrock::EnableNonOwnerReferences.
//  * ClientInstance::getResourcePackManager()/getResourcePackRepository() are
//    virtual const (callable directly); ll::service::getClientInstance()
//    returns optional_ref<ClientInstance>.
//  * ClientNetworkHandler::handle(..., ResourcePacksInfoPacket const&) has an
//    MCAPI $handle thunk; LegacyClientNetworkHandler does NOT override the
//    ResourcePacksInfoPacket overload, so hooking the base is sufficient.
//  * ResourcePacksInfoPacket IS-A ResourcePacksInfoPacketPayload (via
//    ll::PayloadPacket), so mResourcePacks / mResourcePackRequired are direct
//    members. PackInfoData carries mPackIdVersion (PackIdVersion).
//  * Manifest identity chain (as used by LL's own InitPacksHook2 in
//    src-client/ll/core/main_win.cpp):
//      pack.mImpl->mPack->mManifest->mIdentity (PackIdVersion),
//      ->mPackType (PackType), ->mName (std::string).
//  * MCNAPI == MCAPI + [[deprecated]] (mc/_HeaderOutputPredefine.h), i.e.
//    still exported and callable/hookable.
//  * Mod load timing: leviLaminaMain() calls ModRegistrar::loadAllMods()
//    before game init, and LL's InitPacksHook registers every mod's resource
//    dir as a DirectoryPackSource during RepositorySources::initializePackSource.
//    Staging <modDir>/resource_packs/ in load() is therefore picked up
//    automatically; LL's InitPacksHook2 additionally appends mod-dir packs.
//    (Verified in src-client/ll/core/main_win.cpp.)

#include "PackPriorityMod.h"
#include "RenderDiagnostics.h"

#include "core/AddrDiag.h"
#include "core/AssetProbe.h"
#include "core/ExperimentTrial.h"
#include "core/FullRestackTrial.h"
#include "core/GlobalPackPolicy.h"
#include "core/ReloadRequestTrial.h"
#include "core/SetStackTrace.h"
#include "core/UiPanel.h"
#include "PpoOverlay.h"
#include "ServerUiProtection.h"
#include "mod/LLCompat.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <string_view>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <ll/api/event/EventBus.h>
#include <ll/api/event/client/ClientExitLevelEvent.h>
#include <ll/api/event/client/ClientJoinLevelEvent.h>
#include <ll/api/event/client/ClientStartJoinLevelEvent.h>
#include <ll/api/event/command/ClientCommandRegisterEvent.h>
#include <ll/api/memory/Hook.h>
#include <ll/api/memory/Symbol.h>
#include <ll/api/service/TargetedBedrock.h>
#include <ll/api/thread/ClientThreadExecutor.h>
#include <nlohmann/json.hpp>

#include <mc/client/components/ClientSkinSystem.h>
#include <mc/client/game/ClientInstance.h>
#include <mc/client/game/MinecraftGame.h>
#include <mc/client/multiplayer/ClientLevel.h>
#include <mc/client/network/ClientNetworkHandler.h>
#include <mc/client/renderer/block/BlockGraphics.h>
#include <mc/client/renderer/game/LevelRenderer.h>
#include <mc/deps/core/file/PathView.h>
#include <mc/deps/core/resource/ResourceLocation.h>
#include <mc/client/renderer/game/LevelRendererCamera.h>
#include <mc/client/renderer/game/LevelRendererPlayer.h>
#include <mc/world/level/storage/Experiments.h>
#include <mc/world/level/storage/LevelData.h>
#include <mc/deps/core/resource/PackIdVersion.h>
#include <mc/deps/core/resource/PackType.h>
#include <mc/deps/core/resource/ResourcePackStackType.h>
#include <mc/deps/core/utility/NonOwnerPointer.h>
#include <mc/network/NetworkIdentifier.h>
#include <mc/network/packet/PackInfoData.h>
#include <mc/network/packet/ResourcePacksInfoPacket.h>
#include <mc/platform/UUID.h>
#include <mc/resources/IResourcePackRepository.h>
#include <mc/resources/Pack.h>
#include <mc/resources/PackInstance.h>
#include <mc/resources/PackSettingsFactory.h>
#include <mc/resources/ResourcePack.h>
#include <mc/resources/ResourcePackManager.h>
#include <mc/resources/ResourcePackStack.h>
#include <mc/scripting/modules/PackManifest.h>

using llcompat::raw;

namespace ppo {
namespace {

// Forward: atomic tmp+replace file writer (defined once below, above the
// config writers). Used by status.json too so every writer in this TU shares
// the same crash-safe, delete-first-free path.
bool writeFileAtomicSimple(std::filesystem::path const& p, std::string const& text);
bool readFileTextSimple(std::filesystem::path const& p, std::string& out);

using nlohmann::json;

PackPriorityMod& mod() { return PackPriorityMod::getInstance(); }

std::string nowIsoUtc() {
    auto t  = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    char b[32]{};
    std::tm tm_{};
#ifdef _WIN32
    gmtime_s(&tm_, &t);
#else
    gmtime_r(&t, &tm_);
#endif
    std::strftime(b, sizeof(b), "%Y-%m-%dT%H:%M:%SZ", &tm_);
    return b;
}

// Read identity of a composed stack entry. Returns false when unknown.
bool entryIdentity(PackInstance const& pi, std::string& uuidOut, std::string& nameOut) {
    try {
        ::ResourcePack const* rp = pi.mPack.get().get();
        if (!rp) return false;
        auto const& impl = rp->mImpl.get();
        if (!impl || !impl->mPack.get()) return false;
        auto const* manifest = impl->mPack.get()->mManifest.get();
        if (!manifest) return false;
        uuidOut = toLower(raw(raw(manifest->mIdentity).mId).asString());
        nameOut = raw(manifest->mName);
        return true;
    } catch (...) {
        return false;
    }
}

// ---- hooks ----
// NOTE: keep the plain overloaded name (like LL's own ClientPacketPeers.cpp):
// the hook macro resolves the overload from the detour signature NTTP.

// Diagnostic trace nesting depth (thread-local: hooks run on game threads).
// Shared by both compose hooks so nested no-arg -> three-arg calls indent.
thread_local int diagDepth = 0;

long long diagNowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()
    )
        .count();
}

LL_TYPE_INSTANCE_HOOK(
    PpoComposeHook,
    ::ll::memory::HookPriority::Normal,
    ResourcePackManager,
    &ResourcePackManager::composeFullStack,
    int,
    ResourcePackStack& output,
    ResourcePackStack const& globalStack,
    ResourcePackStack const& levelStack
) {
    // Immediate lock-free bypass when session has latched failed.
    if (mod().isFailed()) {
        return origin(output, globalStack, levelStack);
    }

    // Layered strategy: beforeCompose may non-destructively prepend the active
    // packs when the entry stack is empty; afterCompose verifies the pin and
    // falls back to the rebuild path only when needed.
    // Opt-in diagnostics: entry/exit timestamps + manager identity. Origin is
    // always called; no behavior changes when tracing is off (one atomic load).
    thread_local bool reentered = false;
    struct ReentryGuard {
        bool& flag;
        bool  owned = false;
        explicit ReentryGuard(bool& f) noexcept : flag(f) {
            if (!flag) {
                flag  = true;
                owned = true;
            }
        }
        ~ReentryGuard() {
            if (owned) flag = false;
        }
    };
    struct DiagDepthGuard {
        bool active = false;
        ~DiagDepthGuard() {
            if (active) --diagDepth;
        }
    };

    DiagDepthGuard dguard;
    long long      t0us = 0;
    if (mod().diagTrace()) {
        try {
            t0us = diagNowUs();
            mod().traceComposeEvent("compose3", "enter", this, -1, diagDepth++);
            dguard.active = true;
        } catch (...) {
            dguard.active = false;
        }
    }
    ReentryGuard            reentry(reentered);
    ::ppo::ComposeEntryInfo pre;
    if (reentry.owned) {
        try {
            pre = mod().beforeCompose(this, output, globalStack);
        } catch (...) {
            pre = ::ppo::ComposeEntryInfo{};
        }
    }
    int r = origin(output, globalStack, levelStack);
    if (dguard.active) {
        try {
            long long us = diagNowUs() - t0us;
            dguard.active = false;
            mod().traceComposeEvent("compose3", "exit", this, us, --diagDepth);
        } catch (...) {
        }
    }
    if (reentry.owned) {
        try {
            mod().afterCompose(this, output, pre);
            if (pre.applies) mod().updateServerUiProtection(output);
        } catch (std::exception const& e) {
            mod().markFailed(std::string("compose exception: ") + e.what());
        } catch (...) {
            mod().markFailed("compose exception: unknown");
        }
    }
    return r;
}

// Opt-in diagnostic observer on the no-arg ResourcePackManager::_composeFullStack
// (MCAPI). Entry/exit timestamps + manager identity. Origin always called;
// no behavior changes. Installed only when hotReload.diagComposeTrace is set
// (see enable()); logging is additionally gated at runtime, so the hook is
// inert unless the flag is on.
LL_TYPE_INSTANCE_HOOK(
    PpoComposeFullHook,
    ::ll::memory::HookPriority::Normal,
    ResourcePackManager,
    &ResourcePackManager::_composeFullStack,
    void
) {
    bool      dtrace = false;
    long long t0us   = 0;
    if (mod().diagTrace()) {
        try {
            dtrace = true;
            t0us   = diagNowUs();
            mod().traceComposeEvent("fullstack0", "enter", this, -1, diagDepth++);
        } catch (...) {
            dtrace = false;
        }
    }
    try {
        origin();
    } catch (...) {
        if (dtrace) {
            try {
                --diagDepth;
            } catch (...) {
            }
        }
        throw; // game exception propagates unchanged
    }
    if (dtrace) {
        try {
            long long us = diagNowUs() - t0us;
            mod().traceComposeEvent("fullstack0", "exit", this, us, --diagDepth);
        } catch (...) {
        }
    }
}

LL_TYPE_INSTANCE_HOOK(
    PpoSetStackHook,
    ::ll::memory::HookPriority::Normal,
    ResourcePackManager,
    &ResourcePackManager::setStack,
    bool,
    std::unique_ptr<ResourcePackStack> stack,
    ResourcePackStackType              stackType
) {
    // Bounded read-only observer for the compose-blue/load-red question:
    // strictly gated on the existing hotReload.diagComposeTrace flag, so the
    // hook is inert unless explicitly enabled (same install gate as the
    // no-arg compose tracer). Origin is always called exactly once; no game
    // behavior changes, no reload calls, no stack mutation here.
    //
    // unique_ptr ABI/lifetime contract: `stackType` is by-value (safe to copy
    // before origin). `stack` is exclusively owned by this hook frame until
    // the single std::move into origin (unique_ptr by-value transfer), so
    // reading the stack OBJECT (*stack, its vector size) cannot race with
    // another owner of the same object — there is none. Element identities
    // are read through the same entryIdentity() path the compose hooks use
    // (shared manifest state, effectively immutable after load, try/caught).
    // Bounded: entry count + at most the first 3 UUID strings, copied as
    // plain strings (no shared_ptr retained, no mutation). Any snapshot or
    // logging failure degrades to "n/a" and never affects origin. After the
    // move the local is never touched again; the exit trace reuses the
    // pre-move snapshots only.
    //
    // Exception contract: an origin exception propagates unchanged (after a
    // depth fixup) — diagnostics never swallow game errors. Logging failures
    // are caught separately and never reach the game.
    bool        dtrace    = false;
    long long   t0us      = 0;
    int         typeValue = -1;
    std::string payload   = "n/a";
    if (mod().diagTrace()) {
        try {
            dtrace    = true;
            t0us      = diagNowUs();
            typeValue = static_cast<int>(stackType); // snapshot BEFORE the move
            try {
                // Bounded payload snapshot (at most count + first 3 UUIDs).
                // `stack` is exclusively owned here; entryIdentity() only
                // reads, guarded internally. Never retained beyond strings.
                long long                 entryCount = -1;
                std::vector<std::string>  firstIds;
                if (stack) {
                    auto const& vec = raw(stack->mStack);
                    entryCount      = static_cast<long long>(vec.size());
                    for (std::size_t i = 0; i < vec.size() && i < 3; ++i) {
                        std::string uuid, name;
                        if (entryIdentity(vec[i], uuid, name)) firstIds.push_back(uuid);
                        else firstIds.emplace_back("?");
                    }
                }
                payload = ::ppo::setStackPayloadLabel(entryCount, firstIds);
            } catch (...) {
                payload = "n/a";
            }
            mod().traceSetStackEvent(typeValue, "enter", this, -1, diagDepth++, false, false, payload);
        } catch (...) {
            dtrace = false;
        }
    }
    bool r = false;
    try {
        r = origin(std::move(stack), stackType); // single origin call; `stack` untouched after
    } catch (...) {
        if (dtrace) {
            try {
                --diagDepth;
            } catch (...) {
            }
        }
        throw; // game exception propagates unchanged (diagnostics must not swallow it)
    }
    if (dtrace) {
        try {
            long long us = diagNowUs() - t0us;
            mod().traceSetStackEvent(typeValue, "exit", this, us, --diagDepth, true, r, payload);
        } catch (...) {
        }
    }
    return r;
}

LL_TYPE_INSTANCE_HOOK(
    PpoPacksInfoHook,
    ::ll::memory::HookPriority::Normal,
    ClientNetworkHandler,
    &ClientNetworkHandler::$handle,
    void,
    NetworkIdentifier const& source,
    ResourcePacksInfoPacket const& packet
) {
    origin(source, packet);
    if (mod().isFailed()) return;
    try {
        std::vector<ServerPackInfo> infos;
        for (auto const& e : raw(packet.mResourcePacks)) {
            ServerPackInfo si;
            try {
                si.uuid    = toLower(raw(raw(e.mPackIdVersion).mId).asString());
                si.version = raw(raw(e.mPackIdVersion).mVersion).asString();
            } catch (...) {
                continue;
            }
            infos.push_back(std::move(si));
        }
        mod().onResourcePacksInfo(std::move(infos), packet.mResourcePackRequired);
    } catch (...) {
        // Observer only: never disturb packet handling.
    }
}

// Read-only observer on MinecraftGame::_onActiveResourcePacksChanged.
// Counts how often the game applies a restack notification. Never modifies anything.
LL_TYPE_INSTANCE_HOOK(
    PpoActiveNotifyHook,
    ::ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::_onActiveResourcePacksChanged,
    void,
    ResourcePackManager& mgr,
    bool                 fullVanillaPackOnStack
) {
    try {
        mod().notifyFired();
    } catch (...) {
    }
    origin(mgr, fullVanillaPackOnStack);
    // Opt-in diagnostic: timestamp + manager identity. Never modifies anything.
    if (mod().diagTrace()) {
        try {
            mod().traceNotifyEvent(&mgr, fullVanillaPackOnStack);
        } catch (...) {
        }
    }
}

// Read-only observers for the async reload pipeline. Origin runs first, then
// we record (timestamps come from the game log line itself; one line each,
// always logged, not just verbose). Never modify anything, never run game
// work inline: the finish observer only posts client-thread work.
// NOTE: _onTerrainAtlasReloaded/_onItemAtlasReloaded are MCNAPI and have no
// thunk in the prelink symbol DB (LNK2019), so they cannot be hooked with
// this toolchain. _finishReloadingResources (MCAPI) is the terminal step of
// the same pipeline — the atlas callbacks run before it — so it is used as
// the completion gate: chunk re-meshing is safe once it fires.
LL_TYPE_INSTANCE_HOOK(
    PpoFinishReloadHook,
    ::ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::_finishReloadingResources,
    void,
    ResourcePackManager& mgr,
    bool                 fullVanillaPackOnStack
) {
    origin(mgr, fullVanillaPackOnStack);
    try {
        mod().onFinishReloading();
    } catch (...) {
    }
}

// Scoped thread-local state for the one-shot /ppo tryfullrestack diagnostic.
// Outside an explicit client-thread mgr->_composeFullStack() call initiated by
// doFullRestackTrial(), both hooks below are pure pass-throughs (single TLS
// check -> origin()).
//
// IMPORTANT ABI NOTE (verified on 1.26.60.05 Minecraft.Windows.exe.orig):
//  * MinecraftGame::onFullPackStackInvalid (RVA 0x008C1B10) is entered via the
//    ResourcePackListener subobject at [MinecraftGame + 0xB8], whereas LL
//    26.60.7 headers place ResourcePackListener at +0xB0. Therefore the hook
//    MUST NEVER dereference `this` through MinecraftGame members: it only
//    inspects `reinterpret_cast<uintptr_t>(this)` and forwards the original
//    `rcx` untouched to `origin()`.
//  * Inside onFullPackStackInvalid (0x008C1D1F), the game adjusts `rcx` back
//    by -0xB8 to primary MinecraftGame* and calls `this->isInGame()` (RVA
//    0x00896430). Returning false from that single call preserves vanilla's
//    mSupportsCancel == 1 guard, task-group cancellation, mFullStack update
//    under lock, and subsequent onActiveResourcePacksChanged(mgr, true) with
//    isInGame() already restored to true.
struct FullRestackTlsState {
    std::uintptr_t targetGameAddr           = 0;
    bool           inOnFullPackStackInvalid = false;
    bool           bypassConsumed           = false;
    int            invalidCalls             = 0;
    int            isInGameBypasses         = 0;
    long long      lastInvalidThisDelta     = -1;
    bool           lastInvalidResult        = false;
};

thread_local FullRestackTlsState gFullRestackTls;

LL_TYPE_INSTANCE_HOOK(
    PpoOnFullPackStackInvalidHook,
    ::ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::$onFullPackStackInvalid,
    bool
) {
    auto const target = gFullRestackTls.targetGameAddr;
    if (target == 0) {
        return origin();
    }
    auto const selfAddr = reinterpret_cast<std::uintptr_t>(this);
    bool const matches  = (selfAddr >= target) && ((selfAddr - target) <= 0x200u);
    if (!matches) {
        return origin();
    }
    gFullRestackTls.invalidCalls++;
    gFullRestackTls.lastInvalidThisDelta = static_cast<long long>(selfAddr - target);
    struct InnerBypassGuard {
        bool prevIn     = false;
        bool prevCons   = false;
        InnerBypassGuard() {
            prevIn                                   = gFullRestackTls.inOnFullPackStackInvalid;
            prevCons                                 = gFullRestackTls.bypassConsumed;
            gFullRestackTls.inOnFullPackStackInvalid = true;
            gFullRestackTls.bypassConsumed           = false;
        }
        ~InnerBypassGuard() {
            gFullRestackTls.inOnFullPackStackInvalid = prevIn;
            gFullRestackTls.bypassConsumed           = prevCons;
        }
    } guard;
    bool const res                   = origin();
    gFullRestackTls.lastInvalidResult = res;
    return res;
}

LL_TYPE_INSTANCE_HOOK(
    PpoIsInGameHook,
    ::ll::memory::HookPriority::Normal,
    MinecraftGame,
    &MinecraftGame::$isInGame,
    bool
) {
    if (!gFullRestackTls.inOnFullPackStackInvalid || gFullRestackTls.bypassConsumed) {
        return origin();
    }
    if (reinterpret_cast<std::uintptr_t>(this) == gFullRestackTls.targetGameAddr) {
        gFullRestackTls.bypassConsumed = true;
        gFullRestackTls.isInGameBypasses++;
        return false;
    }
    return origin();
}

} // namespace

PackPriorityMod& PackPriorityMod::getInstance() {
    static PackPriorityMod instance;
    return instance;
}

std::filesystem::path PackPriorityMod::modRoot() const { return mSelf->getModDir(); }
std::filesystem::path PackPriorityMod::configPath() const { return mSelf->getConfigDir() / "config.json"; }
std::filesystem::path PackPriorityMod::packsDir() const { return modRoot() / "packs"; }
std::filesystem::path PackPriorityMod::stagedDir() const { return modRoot() / "resource_packs"; }
std::filesystem::path PackPriorityMod::myDataDir() const { return mSelf->getDataDir(); }
std::filesystem::path PackPriorityMod::statusPath() const { return myDataDir() / "status.json"; }

void PackPriorityMod::rebuildPlanWithConfigLocked(
    AppConfig const&                cfg,
    std::vector<std::string> const& serverKeys,
    std::string const&              serverLabel,
    bool                            localWorld
) {
    auto plan         = std::make_shared<PlanSnapshot>();
    plan->serverKeys  = serverKeys;
    plan->serverLabel = serverLabel;
    plan->localWorld  = localWorld;
    if (mPlan) {
        plan->serverPacks         = mPlan->serverPacks;
        plan->lastStackUuids      = mPlan->lastStackUuids;
        plan->lastStackNames      = mPlan->lastStackNames;
        plan->serverPacksRequired = mPlan->serverPacksRequired;
        plan->warnedMissing       = mPlan->warnedMissing;
        plan->failed              = mPlan->failed;
        plan->lastError           = mPlan->lastError;
        plan->rebuildLostTotal    = mPlan->rebuildLostTotal;
        plan->lastPinned          = mPlan->lastPinned;
        plan->lastStrategyUsed    = mPlan->lastStrategyUsed;
    }
    plan->cfg = cfg;

    // Sync hot-reload config (runtime stats in mHot survive).
    mHot.enabled       = cfg.hotReload.enabled;
    mHot.method        = cfg.hotReload.method;
    mHot.mode          = cfg.hotReload.mode;
    mHot.watchConfig   = cfg.hotReload.watchConfig;
    mHot.minIntervalMs = cfg.hotReload.minIntervalMs;
    mHot.rebuildChunks = cfg.hotReload.rebuildChunks;
    mHot.allowRescan   = cfg.hotReload.allowRescan;
    mHot.atlasTimeoutMs = cfg.hotReload.atlasTimeoutMs;
    mHot.settleMs       = cfg.hotReload.settleMs;
    mHot.repairSteps    = effectiveRepairSteps(cfg.hotReload);
    mDiagTrace.store(cfg.hotReload.diagComposeTrace, std::memory_order_relaxed);
    mVerboseLog.store(cfg.verboseLog, std::memory_order_relaxed);

    ImportOptions opts;
    opts.srcDir        = packsDir();
    opts.stageDir      = stagedDir();
    opts.limits        = plan->cfg.limits;
    opts.enabled       = plan->cfg.enabled;
    // The game may still hold ResourcePacks pointing at staged dirs once an
    // import ran in-world (rescan, config hot reload, deferred apply), so latch
    // deferral for the rest of the session; startup import cleans up.
    if (mInWorld) mDeferDeletions = true;
    opts.keepRemoved   = mDeferDeletions;
    for (auto const& p : plan->cfg.packs) opts.priorityOrder.push_back(p.source);

    ImportResult imp = importPacks(opts);
    plan->staged         = imp.packs;
    plan->importErrors   = imp.errors;
    plan->importWarnings = imp.warnings;
    for (auto const& e : imp.errors) {
        try {
            mSelf->getLogger().error("import: {}", e);
        } catch (...) {
        }
    }
    for (auto const& w : imp.warnings) {
        try {
            mSelf->getLogger().warn("import: {}", w);
        } catch (...) {
        }
    }

    plan->resolved = resolveActive(plan->cfg, plan->staged, serverKeys);
    for (auto const& w : plan->resolved.warnings) {
        try {
            mSelf->getLogger().warn("resolve: {}", w);
        } catch (...) {
        }
    }
    if (plan->cfg.verboseLog) {
        try {
            mSelf->getLogger().info(
                "plan: server='{}' profile='{}' active={} staged={}",
                serverLabel,
                plan->resolved.profile,
                plan->resolved.active.size(),
                plan->staged.size()
            );
            for (size_t i = 0; i < plan->resolved.active.size(); ++i) {
                mSelf->getLogger().info(
                    "  [{}] {} {} ({})",
                    i,
                    plan->resolved.active[i].uuid,
                    plan->resolved.active[i].version,
                    plan->resolved.active[i].source
                );
            }
        } catch (...) {
        }
    }

    mPlan = std::move(plan);
    mPendingStatus = prepareStatusLocked();
}

bool PackPriorityMod::rebuildPlanLocked(
    std::vector<std::string> const& serverKeys,
    std::string const&              serverLabel,
    bool                            localWorld
) {
    // Copy old staged list for alias-continuity (not strictly needed).
    ConfigLoadResult cfg = loadConfig(configPath());
    for (auto const& w : cfg.warnings) {
        try {
            mSelf->getLogger().warn("config: {}", w);
        } catch (...) {
        }
    }
    if (cfg.parseFailed) {
        // Back up corrupt file, rewrite defaults.
        try {
            auto ts = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch()
            )
                          .count();
            std::error_code ec;
            std::filesystem::rename(
                configPath(),
                configPath().string() + ".corrupt-" + std::to_string(ts),
                ec
            );
            if (!ec) {
                std::ofstream f(configPath(), std::ios::binary | std::ios::trunc);
                f << defaultConfigText();
            }
            for (auto const& e : cfg.errors) mSelf->getLogger().error("config: {}", e);
            mSelf->getLogger().error("config: corrupt file backed up, defaults written");
        } catch (...) {
        }
        AppConfig fresh; // defaults (also refreshes the corrupt-file errors into status below)
        rebuildPlanWithConfigLocked(fresh, serverKeys, serverLabel, localWorld);
        if (mPlan) {
            mPlan->importErrors.insert(
                mPlan->importErrors.end(), cfg.errors.begin(), cfg.errors.end()
            );
            mPendingStatus = prepareStatusLocked();
        }
        return true;
    }
    if (cfg.fileMissing) {
        try {
            std::error_code ec;
            std::filesystem::create_directories(mSelf->getConfigDir(), ec);
            std::ofstream f(configPath(), std::ios::binary | std::ios::trunc);
            f << defaultConfigText();
            mSelf->getLogger().info("config: created default config.json");
        } catch (...) {
        }
    }
    rebuildPlanWithConfigLocked(cfg.config, serverKeys, serverLabel, localWorld);
    return true;
}

bool PackPriorityMod::refreshPlanFromDiskLocked(std::string& err) {
    ConfigLoadResult cfg = loadConfig(configPath());
    for (auto const& w : cfg.warnings) {
        try {
            mSelf->getLogger().warn("config: {}", w);
        } catch (...) {
        }
    }
    if (cfg.parseFailed) {
        // Hot path: keep the old plan, never back up or rewrite the file.
        err = cfg.errors.empty() ? "config: JSON parse error" : cfg.errors.front();
        return false;
    }
    std::vector<std::string> keys  = mPlan ? mPlan->serverKeys : std::vector<std::string>{};
    std::string              label = mPlan ? mPlan->serverLabel : "(no server)";
    bool                     local = mPlan ? mPlan->localWorld : false;
    rebuildPlanWithConfigLocked(cfg.config, keys, label, local);
    return true;
}

bool PackPriorityMod::load() {
    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        try {
            std::error_code ec;
            std::filesystem::create_directories(packsDir(), ec);
            std::filesystem::create_directories(stagedDir(), ec);
            std::filesystem::create_directories(myDataDir(), ec);
            if (!std::filesystem::exists(packsDir() / "README.txt", ec)) {
                std::ofstream f(packsDir() / "README.txt", std::ios::binary | std::ios::trunc);
                f << "Copy Bedrock resource packs here as folders, .mcpack or .zip files.\r\n"
                     "Restart Minecraft after adding a pack; extraction is not required.\r\n"
                     "In a world, enter /ppo menu to enable and order packs.\r\n"
                     "Changes are saved immediately and normally apply on the next world/server join.\r\n"
                     "For import errors, check data/status.json and the Minecraft log.\r\n";
            }
            rebuildPlanLocked({}, "(no server)", false);
            // Before the game builds pack sources, like the staged packs: LL's
            // InitPacksHook picks the UI pack up from our resource dir.
            // Retire the old generated pause-screen integration without touching
            // a user-modified definition file.
            {
                auto defs = stagedDir() / ui::kUiPackDir / "ui/_ui_defs.json";
                std::string current, currentScreen, generatedScreen;
                for (auto const& file : ui::uiPackFiles()) {
                    if (file.path == ui::kUiPauseScreenPath) generatedScreen = file.content;
                }
                for (auto const& file : ui::uiPackFiles()) {
                    if (file.path == "ui/_ui_defs.json" && readFileTextSimple(defs, current)
                        && current == file.content
                        && readFileTextSimple(stagedDir() / ui::kUiPackDir / ui::kUiPauseScreenPath, currentScreen)
                        && currentScreen == generatedScreen) {
                        if (!writeFileAtomicSimple(defs, "{\"ui_defs\": []}\n"))
                            mSelf->getLogger().warn("could not retire old pause UI definition");
                    }
                }
                // JSON UI files can be merged by their vanilla path even when
                // _ui_defs is empty. Retire only the exact file we generated,
                // preserving it outside resource_packs for recovery.
                auto oldScreen = stagedDir() / ui::kUiPackDir / ui::kUiPauseScreenPath;
                std::error_code statusError;
                auto status = std::filesystem::symlink_status(oldScreen, statusError);
                if (!statusError && std::filesystem::is_regular_file(status)
                    && readFileTextSimple(oldScreen, currentScreen) && currentScreen == generatedScreen) {
                    auto backup = myDataDir() / "retired_pause_screen.json";
                    for (int n = 1; std::filesystem::exists(backup, statusError) && !statusError; ++n)
                        backup = myDataDir() / ("retired_pause_screen_" + std::to_string(n) + ".json");
                    if (!statusError) std::filesystem::rename(oldScreen, backup, statusError);
                    if (statusError) mSelf->getLogger().warn("could not retire generated pause UI: {}", statusError.message());
                    else mSelf->getLogger().info("retired generated pause UI to data directory");
                }
            }
            mLoaded = true;
            mSelf->getLogger().info("PackPriorityOverride loaded (safeMode={})", mPlan->cfg.safeMode ? "on" : "off");
            ok = true;
        } catch (std::exception const& e) {
            try {
                mSelf->getLogger().error("load failed: {}", e.what());
            } catch (...) {
            }
            ok = false;
        }
    }
    flushPendingStatus();
    return ok;
}

bool PackPriorityMod::enable() {
    bool ok = false;
    bool wantRenderDiag = false;
    bool wantServerUi = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mLoaded || !mSelf) return false;
        try {
            if (mPlan && !mPlan->failed) {
                mFailed.store(false, std::memory_order_release);
            }
            bool wantHooks = mPlan && mPlan->cfg.enabled && !mPlan->cfg.safeMode && !mPlan->failed;
            wantServerUi = wantHooks;
            wantRenderDiag = wantHooks && mPlan->cfg.hotReload.diagComposeTrace;
            if (wantHooks && !mHooksInstalled) {
                PpoComposeHook::hook();
                PpoPacksInfoHook::hook();
                mHooksInstalled = true;
                mSelf->getLogger().info("hooks installed (composeFullStack, ResourcePacksInfo)");
            } else if (!wantHooks) {
                mSelf->getLogger().info(
                    "hooks NOT installed (enabled={} safeMode={} failed={})",
                    mPlan ? mPlan->cfg.enabled : false,
                    mPlan ? mPlan->cfg.safeMode : false,
                    mPlan ? mPlan->failed : false
                );
            }
            // The _onActiveResourcePacksChanged observer is read-only (counts
            // notifications) and is only useful together with the compose hook.
            if (wantHooks && !mNotifyHookInstalled) {
                PpoActiveNotifyHook::hook();
                mNotifyHookInstalled = true;
                mSelf->getLogger().info("hooks installed (_onActiveResourcePacksChanged observer)");
            }
            // The _finishReloadingResources observer is read-only (diagnostic only
            // in v0.2.2: the completion gate is our own compose hook).
            if (wantHooks && !mFinishHookInstalled) {
                PpoFinishReloadHook::hook();
                mFinishHookInstalled = true;
                mSelf->getLogger().info("hooks installed (_finishReloadingResources observer)");
            }
            // Opt-in no-arg compose tracer: installed only when explicitly enabled
            // in config (hotReload.diagComposeTrace). Takes effect on (re)enable;
            // toggling the flag needs a restart. Inert unless the flag is on.
            if (wantHooks && !mFullHookInstalled && mPlan->cfg.hotReload.diagComposeTrace) {
                PpoComposeFullHook::hook();
                mFullHookInstalled = true;
                mSelf->getLogger().info("hooks installed (_composeFullStack no-arg tracer)");
            }
            // Opt-in read-only setStack observer (compose-blue/load-red question):
            // same diagComposeTrace gate as the no-arg compose tracer. Installed
            // in its own try/catch so a partial failure here can never disrupt
            // the normal mod (hooks above stay installed, enable still succeeds).
            if (wantHooks && !mSetStackHookInstalled && mPlan->cfg.hotReload.diagComposeTrace) {
                try {
                    PpoSetStackHook::hook();
                    mSetStackHookInstalled = true;
                    mSelf->getLogger().info("hooks installed (setStack observer)");
                } catch (std::exception const& e) {
                    mSelf->getLogger().warn("setStack observer unavailable, continuing without it: {}", e.what());
                } catch (...) {
                    mSelf->getLogger().warn("setStack observer unavailable, continuing without it");
                }
            }
            // Scoped full-restack trial hooks ($onFullPackStackInvalid + $isInGame):
            // opt-in behind hotReload.diagComposeTrace so normal gameplay avoids
            // hot-path $isInGame interception overhead.
            if (wantHooks && !mRestackBypassHooksInstalled && mPlan->cfg.hotReload.diagComposeTrace) {
                bool hookedInvalid = false;
                try {
                    PpoOnFullPackStackInvalidHook::hook();
                    hookedInvalid = true;
                    PpoIsInGameHook::hook();
                    mRestackBypassHooksInstalled = true;
                    mSelf->getLogger().info(
                        "hooks installed (full-restack scoped bypass: $onFullPackStackInvalid, $isInGame)"
                    );
                } catch (std::exception const& e) {
                    if (hookedInvalid) {
                        try {
                            PpoOnFullPackStackInvalidHook::unhook();
                        } catch (...) {
                        }
                    }
                    mSelf->getLogger().warn("full-restack bypass hooks unavailable, continuing without them: {}", e.what());
                } catch (...) {
                    if (hookedInvalid) {
                        try {
                            PpoOnFullPackStackInvalidHook::unhook();
                        } catch (...) {
                        }
                    }
                    mSelf->getLogger().warn("full-restack bypass hooks unavailable, continuing without them");
                }
            }
            if (!mListenersInstalled) {
                auto& bus = ll::event::EventBus::getInstance();
                // Listeners are bound explicitly to our own mod (mSelfWeak:
                // NativeMod::current() inside a ModManager callback would resolve
                // to the wrong module) and stored as members so disable() can
                // explicitly removeListener(). Do NOT rely on unload-time
                // clearMod: normal publish() does not skip expired listeners, so
                // a weak_ptr guard inside the body cannot prevent an
                // unloaded-code call — only removal before unload is safe.
                using ll::event::client::ClientExitLevelEvent;
                using ll::event::client::ClientJoinLevelEvent;
                using ll::event::client::ClientStartJoinLevelEvent;
                using ll::event::command::ClientCommandRegisterEvent;
                mJoinListener = bus.emplaceListener<ClientStartJoinLevelEvent>(
                    [](ClientStartJoinLevelEvent& ev) {
                        try {
                            mod().onJoinLevel(
                                std::string(ev.serverName()),
                                std::string(ev.worldName()),
                                ev.isJoiningLocalServer()
                            );
                        } catch (...) {
                        }
                    },
                    ll::event::EventPriority::Normal,
                    mSelfWeak
                );
                // Fired once the local player exists (unlike StartJoin): from here
                // on, hot reload preconditions can be met.
                mJoinLevelListener = bus.emplaceListener<ClientJoinLevelEvent>(
                    [](ClientJoinLevelEvent&) {
                        try {
                            mod().onClientJoined();
                        } catch (...) {
                        }
                    },
                    ll::event::EventPriority::Normal,
                    mSelfWeak
                );
                mExitListener = bus.emplaceListener<ClientExitLevelEvent>(
                    [](ClientExitLevelEvent&) {
                        try {
                            mod().onExitLevel();
                        } catch (...) {
                        }
                    },
                    ll::event::EventPriority::Normal,
                    mSelfWeak
                );
                // Run AFTER LeviLamina's own registration listener (which uses
                // Normal priority and calls registrar.clear()): Low runs later.
                mCmdListener = bus.emplaceListener<ClientCommandRegisterEvent>(
                    [](ClientCommandRegisterEvent&) {
                        try {
                            mod().onClientCommandRegister();
                        } catch (...) {
                        }
                    },
                    ll::event::EventPriority::Low,
                    mSelfWeak
                );
                mListenersInstalled   = true;
                mCmdListenerInstalled = true;
            }
            // Opt-in runtime address diagnostics (research, module+RVA only):
            // gated by hotReload.diagComposeTrace; no calls/hooks/patches/reads.
            // Takes effect on (re)enable; inert unless the flag is on.
            try {
                logRuntimeAddressDiagnosticsLocked();
            } catch (...) {
            }
            mPendingStatus = prepareStatusLocked();
            ok = true;
        } catch (std::exception const& e) {
            try {
                mSelf->getLogger().error("enable failed: {}", e.what());
            } catch (...) {
            }
            ok = false;
        }
    }
    if (ok && wantServerUi && !serverui::install()) {
        mSelf->getLogger().warn("server UI priority unavailable: resource hooks could not be installed");
    }
    if (ok && !overlay::install(mSelfWeak)) {
        mSelf->getLogger().warn("independent panel unavailable; /ppo commands remain available");
    }
    if (ok && wantRenderDiag) {
        renderdiag::install();
        auto const s = renderdiag::snapshot();
        try { mSelf->getLogger().info("render diag: observers hand={} skinReload={} (counters only)", s.handHook, s.skinHook); } catch (...) {}
    }
    flushPendingStatus();
    return ok;
}

bool PackPriorityMod::disable() {
    if (!serverui::uninstall()) {
        try { if (mSelf) mSelf->getLogger().warn("server UI priority: could not drain or unhook resource handlers"); } catch (...) {}
        return false;
    }
    if (!overlay::uninstall()) {
        try { if (mSelf) mSelf->getLogger().warn("independent panel: could not drain or unhook mouse handler"); } catch (...) {}
        return false;
    }
    // Render callbacks never take mMutex. Drain and unhook outside it.
    if (!renderdiag::uninstall()) {
        try { if (mSelf) mSelf->getLogger().warn("render diag: could not drain or unhook observers"); } catch (...) {}
        return false;
    }
    // Listener shared_ptrs are detached under mMutex but removeListener()
    // runs WITHOUT holding mMutex (lock-order audit: EventBus removeListener
    // takes the EventBus impl->infoMutex; in-flight listener callbacks take
    // mMutex but never the EventBus lock, so the two are never nested).
    ll::event::ListenerPtr j1, j2, j3, j4;
    bool                   hadListeners = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        try {
            if (mHooksInstalled) {
                PpoPacksInfoHook::unhook();
                PpoComposeHook::unhook();
                mHooksInstalled = false;
            }
            if (mNotifyHookInstalled) {
                PpoActiveNotifyHook::unhook();
                mNotifyHookInstalled = false;
            }
            if (mFinishHookInstalled) {
                PpoFinishReloadHook::unhook();
                mFinishHookInstalled = false;
            }
            if (mFullHookInstalled) {
                PpoComposeFullHook::unhook();
                mFullHookInstalled = false;
            }
            // Own try/catch: a failing unhook here must not skip the UI
            // teardown below or fail disable() (same partial-failure rule
            // as install: the observer is optional diagnostics).
            if (mSetStackHookInstalled) {
                try {
                    PpoSetStackHook::unhook();
                } catch (...) {
                }
                mSetStackHookInstalled = false;
            }
            if (mRestackBypassHooksInstalled) {
                try {
                    PpoIsInGameHook::unhook();
                } catch (...) {
                }
                try {
                    PpoOnFullPackStackInvalidHook::unhook();
                } catch (...) {
                }
                mRestackBypassHooksInstalled = false;
            }
            if (mUiHookInstalled.load(std::memory_order_relaxed)) {
                uninstallPauseUiHook();
                mUiHookInstalled.store(false, std::memory_order_relaxed);
            }
            // Invalidate one-shot trials on disable: a disable with pending
            // client-thread work must not leave a stale slot, a stale
            // observation generation, or a pending observation behind.
            // Runtime DLL unload is refused by LL for this mod (no
            // ll_mod_unload export; NativeModManager::unload errors out), so
            // already-queued execute() lambdas (no LL cancel handle exists
            // for execute()) still land in valid code — they re-check the
            // slot/seq under lock and no-op. The cancellable 15s observation
            // IS cancelled here. After disable, the hooks gate refuses new
            // trials anyway (fail-closed availability).
            if (mTrialInProgress || mReloadRequestInProgress || mFullRestackInProgress || mProbeInProgress) {
                try {
                    mSelf->getLogger().warn(
                        "hotreload: disable with trial/probe work pending; invalidating slots and generations"
                    );
                } catch (...) {
                }
            }
            mTrialInProgress         = false;
            mReloadRequestInProgress = false;
            mFullRestackInProgress   = false;
            mProbeInProgress         = false;
            mTrialSeq++; // invalidate any pending 15s observation (it reports superseded)
            mReloadRequestSeq++;
            mFullRestackSeq++;
            mInWorld                  = false;
            mWatchScheduled           = false;
            mWatchArmed               = false;
            mUiRefreshQueued          = false;
            mHot.inProgress           = false;
            mHot.pendingCoalesce      = false;
            mHot.stepsScheduled       = false;
            mHot.secondComposePending = false;
            mHot.composeReadySeq      = -1;
            mHot.stepQueue.clear();
            mHot.seq++;
            mFailed.store(false, std::memory_order_release);
            if (mReloadRequestObsHandle) {
                try {
                    mReloadRequestObsHandle->cancel();
                } catch (...) {
                }
                mReloadRequestObsHandle.reset();
            }
            if (mFullRestackObsHandle) {
                try {
                    mFullRestackObsHandle->cancel();
                } catch (...) {
                }
                mFullRestackObsHandle.reset();
            }
            if (mFullRestackSkinHandle) {
                try {
                    mFullRestackSkinHandle->cancel();
                } catch (...) {
                }
                mFullRestackSkinHandle.reset();
            }
        // Detach listeners here (still loaded); actual EventBus removal
        // below, outside mMutex. The EventBus also clears them on mod
        // unload/disable (ModManagerRegistry hooks -> clearMod/
        // removeModListeners), but normal publish() does not check
        // expired(), so only removal guarantees no further unloaded-code
        // call. No mMutex is held during removeListener (audit above).
        // NOTE — ScreenController callbacks (bindBool/bindString/
        // registerButtonEventHandler in PpoPauseUi.cpp) are NOT removed here:
        // they live inside game-owned controllers with no unregister path,
        // so a runtime unload remains UNSAFE while any pause controller
        // exists (game restart required). See PpoPauseUi.cpp
        // UNLOAD LIFETIME. Unhooking the ctor only stops future attachments.
        if (mListenersInstalled) {
            j1 = std::move(mJoinListener);
            j2 = std::move(mJoinLevelListener);
            j3 = std::move(mExitListener);
            j4 = std::move(mCmdListener);
            mJoinListener.reset();
            mJoinLevelListener.reset();
            mExitListener.reset();
            mCmdListener.reset();
            mListenersInstalled   = false;
            mCmdListenerInstalled = false;
            hadListeners          = true;
        }
        } catch (...) {
            return false;
        }
    }
    if (hadListeners) {
        try {
            auto& bus = ll::event::EventBus::getInstance();
            if (j1) bus.removeListener(j1);
            if (j2) bus.removeListener(j2);
            if (j3) bus.removeListener(j3);
            if (j4) bus.removeListener(j4);
        } catch (...) {
        }
    }
    return true;
}

std::shared_ptr<PlanSnapshot const> PackPriorityMod::snapshot() const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mPlan;
}

void PackPriorityMod::updateServerUiProtection(ResourcePackStack const& stack) {
    std::set<std::string> managed;
    std::vector<std::string> servers;
    bool enabled = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mPlan) {
            managed = mPlan->resolved.managedUuids;
            for (auto const& p : mPlan->serverPacks) servers.push_back(toLower(p.uuid));
            enabled = mPlan->cfg.enabled && !mPlan->cfg.safeMode && mPlan->cfg.serverUiPriority && !mPlan->localWorld && !mPlan->failed;
        }
    }
    serverui::update(stack, managed, servers, enabled);
}

void PackPriorityMod::markFailed(std::string const& msg) {
    // Latch atomic failure flag immediately so in-flight and future hook calls
    // bypass safely without performing a self-unhook while inside a hook or
    // holding mMutex (hooks are unhooked cleanly during disable()).
    mFailed.store(true, std::memory_order_release);
    bool                              shouldLog = false;
    std::optional<PendingStatusWrite> pending;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) mPlan = std::make_shared<PlanSnapshot>();
        if (!mPlan->failed) {
            mPlan->failed    = true;
            mPlan->lastError = msg;
            shouldLog        = true;
            pending          = prepareStatusLocked();
        }
    }
    if (shouldLog) {
        try {
            if (mSelf) mSelf->getLogger().error("override disabled for session: {}", msg);
        } catch (...) {
        }
        flushStatusWrite(pending);
    }
}

bool PackPriorityMod::missingWarned(std::string const& uuid) const {
    std::lock_guard<std::mutex> lock(mMutex);
    return mPlan && mPlan->warnedMissing.count(uuid) != 0;
}

void PackPriorityMod::noteMissingWarned(std::string const& uuid) {
    std::lock_guard<std::mutex> lock(mMutex);
    if (mPlan) mPlan->warnedMissing.insert(uuid);
}

void PackPriorityMod::onResourcePacksInfo(std::vector<ServerPackInfo> packs, bool required) {
    std::optional<PendingStatusWrite> pending;
    std::size_t                       packCount = 0;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) mPlan = std::make_shared<PlanSnapshot>();
        mPlan->serverPacks         = std::move(packs);
        mPlan->serverPacksRequired = required;
        packCount                  = mPlan->serverPacks.size();
        pending                    = prepareStatusLocked();
    }
    try {
        if (mSelf) {
            mSelf->getLogger().info("server offers {} packs (required={})", packCount, required);
        }
    } catch (...) {
    }
    flushStatusWrite(pending);
}

void PackPriorityMod::onJoinLevel(std::string serverName, std::string worldName, bool joiningLocal) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        // A join applies any deferred save through the proven join-time path.
        mHot.pendingApply = false;
        std::vector<std::string> keys;
        std::string              label;
        if (!serverName.empty()) {
            keys.push_back(serverName);
            label = serverName;
        }
        if (!worldName.empty() && worldName != serverName) {
            keys.push_back(worldName);
            if (label.empty()) label = worldName;
        }
        if (label.empty()) label = "(unknown)";
        if (joiningLocal) label += " [local]";
        try {
            mSelf->getLogger().info("join: server='{}' world='{}' local={}", serverName, worldName, joiningLocal);
        } catch (...) {
        }
        rebuildPlanLocked(keys, label, joiningLocal);
    }
    flushPendingStatus();
}

void PackPriorityMod::onExitLevel() {
    try { if (mSelf) mSelf->getLogger().info("server UI priority: deferred {} resource lookups this session", serverui::deferredCount()); } catch (...) {}
    serverui::clear();
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mInWorld             = false;
        mWatchArmed          = false;
        mHot.pendingCoalesce = false;
        mHot.seq++;
        if (mHot.inProgress) {
            // World gone with a request in flight: stop waiting (a tick-driven
            // timeout/post-step could otherwise warn spuriously much later).
            // Log what was pending so an abandoned request is visible.
            // The next request starts fresh.
            try {
                mSelf->getLogger().warn(
                    "hotreload: abandoning in-flight request seq={} (composeObservedAt={} stepsDoneAt={} queuedSteps={})",
                    mHot.seq,
                    mHot.composeObservedAt,
                    mHot.stepsDoneAt,
                    (long long)mHot.stepQueue.size()
                );
            } catch (...) {
            }
            mHot.inProgress           = false;
            mHot.stepsScheduled       = false;
            mHot.secondComposePending = false;
            mHot.composeReadySeq      = -1;
            mHot.stepQueue.clear();
        }
        if (mTrialInProgress) {
            // Trial slot is synchronous on the client thread, but clear
            // defensively so a world exit never leaves it claimed.
            try {
                mSelf->getLogger().warn("hotreload: abandoning in-flight trial request");
            } catch (...) {
            }
            mTrialInProgress = false;
        }
        if (mReloadRequestInProgress) {
            // Sibling trial slot: same defensive clear (never leaves a world
            // exit with the slot claimed).
            try {
                mSelf->getLogger().warn("hotreload: abandoning in-flight reload-request trial");
            } catch (...) {
            }
            mReloadRequestInProgress = false;
        }
        if (mFullRestackInProgress) {
            try {
                mSelf->getLogger().warn("hotreload: abandoning in-flight full-restack trial");
            } catch (...) {
            }
            mFullRestackInProgress = false;
        }
        // Generation bump on EVERY exit (not just when a slot is held): the slot
        // is released the moment the virtual returns, but the 15s read-only
        // observation may still be queued. Without a bump it could fire after a
        // rejoin and misattribute a stale compose baseline to the new world; with
        // the bump it reports superseded and does nothing. The pending
        // observation handle is cancelled outright when possible.
        mTrialSeq++;
        mReloadRequestSeq++;
        mFullRestackSeq++;
        if (mReloadRequestObsHandle) {
            try {
                mReloadRequestObsHandle->cancel();
            } catch (...) {
            }
            mReloadRequestObsHandle.reset();
        }
        if (mFullRestackObsHandle) {
            try {
                mFullRestackObsHandle->cancel();
            } catch (...) {
            }
            mFullRestackObsHandle.reset();
        }
        if (mFullRestackSkinHandle) {
            try {
                mFullRestackSkinHandle->cancel();
            } catch (...) {
            }
            mFullRestackSkinHandle.reset();
        }
        mProbeInProgress = false; // a probe body never spans worlds; drop the flag defensively
        try {
            if (mSelf) mSelf->getLogger().info("exit level: resetting to default profile");
        } catch (...) {
        }
        rebuildPlanLocked({}, "(no server)", false);
        if (mPlan) { mPlan->serverPacks.clear(); mPlan->serverPacksRequired = false; mPlan->lastStackUuids.clear(); mPlan->lastStackNames.clear(); }
    }
    flushPendingStatus();
}

void PackPriorityMod::onClientJoined() {
    std::lock_guard<std::mutex> lock(mMutex);
    mInWorld = true;
    mWatchArmed = false;
    // Baseline for the config-file watch (prevents an instant false trigger).
    std::error_code ec;
    auto ft = std::filesystem::last_write_time(configPath(), ec);
    if (!ec) {
        mLastConfigMtime = ft;
        mHaveLastMtime   = true;
    }
    try {
        if (mSelf) mSelf->getLogger().info("joined level: hot reload available (/ppo), config watch armed");
    } catch (...) {
    }
    scheduleWatchTickLocked();
}

std::size_t PackPriorityMod::addActivePacks(
    ResourcePackStack&           output,
    PlanSnapshot const&          plan,
    ::IResourcePackRepository&   repo,
    std::set<std::string> const& globalUuids
) {
    std::size_t added = 0;
    ::Bedrock::NonOwnerPointer<::IResourcePackRepository const> nnp(repo);
    ::Bedrock::NotNullNonOwnerPtr<::IResourcePackRepository const> nn(nnp);
    for (auto const& ap : plan.resolved.active) {
        if (globalUuids.count(ap.uuid)) continue;
        try {
            auto exp = ::mce::UUID::tryFromString(ap.uuid);
            if (!exp.has_value()) {
                if (!missingWarned(ap.uuid)) {
                    noteMissingWarned(ap.uuid);
                    mSelf->getLogger().warn("bad pack uuid in plan: {}", ap.uuid);
                }
                continue;
            }
            auto found = repo.getResourcePacksByUUID(exp.value());
            ::ResourcePack*       chosen         = nullptr;
            ::PackManifest const* chosenManifest = nullptr;
            ::ResourcePack*       fallback       = nullptr;
            ::PackManifest const* fallbackMan    = nullptr;
            for (auto* rp : found) {
                if (!rp) continue;
                auto const* impl = rp->mImpl.get().get();
                if (!impl) continue;
                auto const* pack = impl->mPack.get().get();
                if (!pack) continue;
                auto const* mp = pack->mManifest.get();
                if (!mp) continue;
                if (!fallback) {
                    fallback    = rp;
                    fallbackMan = mp;
                }
                if (mp->mPackType == ::PackType::Resources) {
                    chosen         = rp;
                    chosenManifest = mp;
                    break;
                }
            }
            if (!chosen) {
                chosen         = fallback;
                chosenManifest = fallbackMan;
            }
            if (!chosen || !chosenManifest) {
                if (!missingWarned(ap.uuid)) {
                    noteMissingWarned(ap.uuid);
                    mSelf->getLogger().warn(
                        "managed pack not in repository (not loaded?): {} ({})", ap.uuid, ap.source
                    );
                }
                continue;
            }
            auto const* manifest = chosenManifest;
            auto sp = repo.getResourcePackForPackId(raw(manifest->mIdentity));
            if (!sp) {
                if (!missingWarned(ap.uuid)) {
                    noteMissingWarned(ap.uuid);
                    mSelf->getLogger().warn("getResourcePackForPackId failed: {}", ap.uuid);
                }
                continue;
            }
            ::PackSettings* settings =
                repo.getPackSettingsFactory().getPackSettings(*manifest, std::nullopt);
            output.add(::PackInstance(sp, -1, false, settings), nn, false);
            ++added;
        } catch (std::exception const& e) {
            try {
                mSelf->getLogger().warn("override of {} failed: {}", ap.uuid, e.what());
            } catch (...) {
            }
        } catch (...) {
            // keep going with remaining packs
        }
    }
    return added;
}

ComposeEntryInfo PackPriorityMod::beforeCompose(
    ResourcePackManager const* mgr,
    ResourcePackStack&         output,
    ResourcePackStack const&   globalStack
) {
    ComposeEntryInfo entry;
    try {
        auto plan = snapshot();
        if (!plan || !plan->cfg.enabled) return entry;
        // NOTE: a failed session (a rebuild lost entries before) still allows
        // the prepend attempt here; afterCompose closes the rebuild path.

        // Only touch the client's own manager. This check runs BEFORE origin
        // (cheap; same calls as the old post-origin check).
        ::ClientInstance* client = nullptr;
        try {
            auto ref = ll::service::getClientInstance();
            if (!ref.has_value()) return entry;
            client = &ref.value();
        } catch (...) {
            return entry;
        }
        if (!client) return entry;
        ResourcePackManager* clientMgr = nullptr;
        ::IResourcePackRepository* repo = nullptr;
        try {
            clientMgr = &client->getResourcePackManager();
            repo      = &client->getResourcePackRepository();
        } catch (...) {
            return entry;
        }
        if (!clientMgr || !repo || clientMgr != mgr) return entry;

        try {
            entry.sizeAtEntry = raw(output.mStack).size();
        } catch (...) {
            return entry;
        }
        entry.applies = true;
        for (auto const& pack : raw(globalStack.mStack)) {
            std::string uuid, name;
            if (!entryIdentity(pack, uuid, name)) entry.globalIdentitiesKnown = false;
            else entry.globalUuids.insert(uuid);
        }

        // Non-destructive prepend: only when the entry stack is empty (known
        // semantics) and the strategy allows it. Vanilla/server entries are
        // never destroyed or rebuilt on this path.
        if (entry.globalIdentitiesKnown && entry.sizeAtEntry == 0 && !plan->resolved.active.empty()
            && plan->cfg.composeStrategy != ComposeStrategy::Rebuild) {
            std::size_t n  = addActivePacks(output, *plan, *repo, entry.globalUuids);
            entry.preAdded = true;
            if (plan->cfg.verboseLog) {
                try {
                    mSelf->getLogger().info("compose: pre-added {} active packs before origin", n);
                } catch (...) {
                }
            }
        }
    } catch (...) {
        entry = ComposeEntryInfo{};
    }
    return entry;
}

void PackPriorityMod::afterCompose(
    ResourcePackManager const* mgr,
    ResourcePackStack&         output,
    ComposeEntryInfo const&    entry
) {
    (void)mgr; // the client-manager check already ran in beforeCompose
    try {
        if (!entry.applies) return;
        mComposeCount.fetch_add(1, std::memory_order_relaxed);
        auto originalPlan = snapshot();
        if (!originalPlan || !originalPlan->cfg.enabled) return;
        auto filteredPlan = *originalPlan;
        auto& active = filteredPlan.resolved.active;
        active.erase(std::remove_if(active.begin(), active.end(), [&](auto const& pack) {
            return entry.globalUuids.count(pack.uuid) != 0;
        }), active.end());
        auto const* plan = &filteredPlan;
        bool verbose = plan->cfg.verboseLog;

        // The composed stack, as left by origin.
        std::vector<std::string> postUuids, postNames;
        try {
            auto& v = raw(output.mStack);
            postUuids.reserve(v.size());
            postNames.reserve(v.size());
            for (PackInstance const& pi : v) {
                std::string uuid, name;
                if (entryIdentity(pi, uuid, name)) {
                    postUuids.push_back(uuid);
                    postNames.push_back(name);
                } else {
                    postUuids.emplace_back("?");
                    postNames.emplace_back("?");
                }
            }
        } catch (std::exception const& e) {
            markFailed(std::string("compose: post-origin scan failed: ") + e.what());
            return;
        }

        std::set<std::string> activeSet;
        for (auto const& a : plan->resolved.active) activeSet.insert(a.uuid);
        bool prePinned = true;
        if (postUuids.size() < plan->resolved.active.size()) prePinned = false;
        else {
            for (size_t i = 0; i < plan->resolved.active.size(); ++i) {
                if (postUuids[i] != plan->resolved.active[i].uuid) {
                    prePinned = false;
                    break;
                }
            }
        }
        bool hasManagedInactive = false;
        for (auto const& u : postUuids) {
            if (u != "?" && removeManagedForRebuild(u, plan->resolved.managedUuids, entry.globalUuids) && activeSet.count(u) == 0) {
                hasManagedInactive = true;
                break;
            }
        }
        long long dupLower = 0;
        for (size_t i = plan->resolved.active.size(); i < postUuids.size(); ++i) {
            if (postUuids[i] != "?" && activeSet.count(postUuids[i]) != 0) ++dupLower;
        }

        ComposeStrategy effective =
            decideEffectiveStrategy(plan->cfg.composeStrategy, prePinned, hasManagedInactive);
        // A session latched as failed (a rebuild lost entries before) never
        // rebuilds again: prepend-only from here on.
        if (plan->failed || !entry.globalIdentitiesKnown) effective = ComposeStrategy::Prepend;

        if (effective == ComposeStrategy::Prepend) {
            if (verbose) {
                try {
                    if (dupLower > 0) {
                        mSelf->getLogger().info(
                            "compose: {} lower duplicate(s) of active managed packs left in place (harmless: lower never wins)",
                            dupLower
                        );
                    }
                    mSelf->getLogger().info(
                        "compose: strategy=prepend entrySize={} pinned={} dupLower={}",
                        entry.sizeAtEntry,
                        prePinned,
                        dupLower
                    );
                } catch (...) {
                }
            }
            std::optional<PendingStatusWrite> pending;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                pending = prepareStatusWithStackLocked(
                    postUuids, postNames, prePinned, "prepend", (long long)entry.sizeAtEntry, dupLower
                );
            }
            flushStatusWrite(pending);
            // Live-gate observation: only a compose that pins our packs can be
            // our request's compose (see noteComposeObserved — heuristic).
            noteComposeObserved(prePinned);
            return;
        }

        // ---- rebuild fallback (destructive clear() + re-add path) ----
        if (verbose) {
            try {
                mSelf->getLogger().info(
                    "compose: strategy=rebuild (pinned={} managedInactive={})",
                    prePinned,
                    hasManagedInactive
                );
            } catch (...) {
            }
        }
        ::IResourcePackRepository* repo = nullptr;
        try {
            auto ref = ll::service::getClientInstance();
            if (ref.has_value()) repo = &ref.value().getResourcePackRepository();
        } catch (...) {
            repo = nullptr;
        }
        if (!repo) {
            try {
                mSelf->getLogger().warn("compose: rebuild unavailable (no repository); leaving stack as-is");
            } catch (...) {
            }
            std::optional<PendingStatusWrite> pending;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                pending = prepareStatusWithStackLocked(
                    postUuids, postNames, prePinned, "prepend", (long long)entry.sizeAtEntry, dupLower
                );
            }
            flushStatusWrite(pending);
            noteComposeObserved(prePinned);
            return;
        }

        // NOTE: PackInstance must never be copied/moved in this binary:
        // PackReport's copy ops are MCNAPI and absent from the prelink symbol
        // data, so vector::erase/std::rotate on PackInstance won't link.
        // Instead: snapshot the underlying shared_ptrs (cheap, no game
        // symbols), clear() the vector (destroy only), then re-add fresh
        // PackInstances through the game-implemented ResourcePackStack::add.
        struct KeptEntry {
            std::shared_ptr<::ResourcePack> pack;
            int                             subpackIndex = -1;
            ::PackSettings*                 settings     = nullptr;
            std::string                     uuid;        // known identity, for loss verification
            bool                            hasUuid      = false;
        };
        std::vector<KeptEntry> kept;
        std::size_t            keptCount = 0;
        {
            auto& vec = raw(output.mStack);
            kept.reserve(vec.size());
            for (PackInstance const& pi : vec) {
                std::string uuid, name;
                bool        known = entryIdentity(pi, uuid, name);
                if (known && removeManagedForRebuild(uuid, plan->resolved.managedUuids, entry.globalUuids)) {
                    continue; // drop our managed copies + inactive per-server packs
                }
                KeptEntry k;
                k.pack         = pi.mPack.get();
                k.subpackIndex = pi.mSubpackIndex;
                k.settings     = pi.mPackSettings;
                if (known) {
                    k.uuid    = uuid;
                    k.hasUuid = true;
                }
                kept.push_back(std::move(k));
            }
            keptCount = kept.size();
            vec.clear();
        }

        // 2) Re-add: active packs first (index 0 = highest priority),
        //    then the kept unmanaged entries in their original relative order.
        addActivePacks(output, *plan, *repo, entry.globalUuids);
        ::Bedrock::NonOwnerPointer<::IResourcePackRepository const> nnp(*repo);
        ::Bedrock::NotNullNonOwnerPtr<::IResourcePackRepository const> nn(nnp);
        for (auto& k : kept) {
            try {
                if (!k.pack) continue;
                output.add(::PackInstance(k.pack, k.subpackIndex, false, k.settings), nn, false);
            } catch (...) {
                // never break the stack on a single bad entry
            }
        }

        // 3) Verify the rebuild: every kept entry must be present again
        //    (matched by uuid when known, else by pack pointer). A re-add
        //    that silently drops a vanilla/server pack must latch the session.
        std::size_t keptBack  = 0;
        long long   dupLower2 = 0;
        {
            auto& v = raw(output.mStack);
            std::vector<char> used(v.size(), 0);
            for (auto const& k : kept) {
                for (size_t i = 0; i < v.size(); ++i) {
                    if (used[i]) continue;
                    bool match = false;
                    if (k.hasUuid) {
                        std::string uuid, name;
                        if (entryIdentity(v[i], uuid, name) && uuid == k.uuid) match = true;
                    } else if (v[i].mPack.get().get() == k.pack.get()) {
                        match = true;
                    }
                    if (match) {
                        used[i] = 1;
                        ++keptBack;
                        break;
                    }
                }
            }
            for (size_t i = plan->resolved.active.size(); i < v.size(); ++i) {
                std::string uuid, name;
                if (entryIdentity(v[i], uuid, name) && activeSet.count(uuid) != 0) {
                    ++dupLower2;
                }
            }
        }
        bool rebuildLost = (keptBack < keptCount);
        if (rebuildLost) {
            long long   lost = (long long)(keptCount - keptBack);
            std::string msg  = "rebuild lost " + std::to_string(lost) + " entries (kept "
                             + std::to_string(keptCount) + ", restored " + std::to_string(keptBack)
                             + ")";
            try {
                mSelf->getLogger().error("compose: {}", msg);
            } catch (...) {
            }
            // Latch the session as failed WITHOUT unhooking: future composes
            // run prepend-only (or nothing), never another rebuild.
            {
                std::lock_guard<std::mutex> lock(mMutex);
                if (mPlan) {
                    mPlan->failed           = true;
                    mPlan->lastError        = msg;
                    mPlan->rebuildLostTotal += lost;
                }
            }
        }

        // 4) Verbose dump + status.
        std::vector<std::string> order, names;
        {
            auto& v3 = raw(output.mStack);
            for (size_t i = 0; i < v3.size() && i < 512; ++i) {
                std::string uuid, name;
                if (entryIdentity(v3[i], uuid, name)) {
                    order.push_back(uuid);
                    names.push_back(name);
                } else {
                    order.emplace_back("?");
                    names.emplace_back("?");
                }
            }
        }
        bool pinned = true;
        {
            auto& v4 = raw(output.mStack);
            if (v4.size() < plan->resolved.active.size()) pinned = false;
            else {
                for (size_t i = 0; i < plan->resolved.active.size(); ++i) {
                    std::string uuid, name;
                    if (!entryIdentity(v4[i], uuid, name) || uuid != plan->resolved.active[i].uuid) {
                        pinned = false;
                        break;
                    }
                }
            }
        }
        if (verbose) {
            try {
                if (dupLower2 > 0) {
                    mSelf->getLogger().info(
                        "compose: {} lower duplicate(s) of active managed packs remained after rebuild",
                        dupLower2
                    );
                }
                mSelf->getLogger().info("compose: final stack size hint, first {}:", order.size());
                for (size_t i = 0; i < order.size(); ++i) {
                    bool managed = plan->resolved.managedUuids.count(order[i]) != 0;
                    mSelf->getLogger().info(
                        "  [{}] {} ({}){}", i, names[i], order[i], managed ? " [managed]" : ""
                    );
                }
                mSelf->getLogger().info("compose: pinnedSuccess={} strategy=rebuild", pinned);
            } catch (...) {
            }
        }
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            pending = prepareStatusWithStackLocked(
                order, names, pinned, "rebuild", (long long)entry.sizeAtEntry, dupLower2
            );
        }
        flushStatusWrite(pending);
        // Live-gate observation: only a compose that pins our packs can be
        // our request's compose (see noteComposeObserved — heuristic).
        noteComposeObserved(pinned);
    } catch (std::exception const& e) {
        markFailed(std::string("compose: ") + e.what());
    } catch (...) {
        markFailed("compose: unknown error");
    }
}

std::optional<PackPriorityMod::PendingStatusWrite> PackPriorityMod::prepareStatusLocked() const {
    return prepareStatusWithStackLocked({}, {}, false, "none", 0, 0);
}

std::optional<PackPriorityMod::PendingStatusWrite> PackPriorityMod::prepareStatusWithStackLocked(
    std::vector<std::string> const& stackOrder,
    std::vector<std::string> const& stackNames,
    bool                            pinned,
    std::string const&              strategyUsed,
    long long                       outputSizeAtEntry,
    long long                       duplicateManagedLower
) const {
    try {
        if (!mSelf || !mPlan) return std::nullopt;
        if (strategyUsed != "none") { mPlan->lastStackUuids = stackOrder; mPlan->lastStackNames = stackNames; }
        // Remember the last compose outcome for /ppo status (written under
        // mMutex; read back under mMutex in describeStatus()).
        mPlan->lastPinned       = pinned;
        mPlan->lastStrategyUsed = strategyUsed;
        json j;
        j["enabled"]        = mPlan->cfg.enabled;
        j["safeMode"]       = mPlan->cfg.safeMode;
        j["serverUiPriority"] = mPlan->cfg.serverUiPriority;
        j["serverUiDeferredLookups"] = serverui::deferredCount();
        j["hookInstalled"]  = mHooksInstalled;
        j["failed"]         = mPlan->failed;
        j["currentServer"]  = mPlan->serverLabel;
        j["activeProfile"]  = mPlan->resolved.profile;
        j["localWorld"]     = mPlan->localWorld;
        j["verboseLog"]     = mPlan->cfg.verboseLog;
        json cfg = json::array();
        for (auto const& p : mPlan->cfg.packs) cfg.push_back({{"source", p.source}, {"enabled", p.enabled}});
        j["configuredPacks"] = cfg;
        json staged = json::array();
        for (auto const& s : mPlan->staged) {
            staged.push_back(
                {{"source", s.source},
                 {"uuid", s.uuid},
                 {"version", s.version},
                 {"name", s.name},
                 {"warnings", s.warnings}}
            );
        }
        j["stagedPacks"] = staged;
        json sp = json::array();
        for (auto const& s : mPlan->serverPacks)
            sp.push_back({{"uuid", s.uuid}, {"version", s.version}});
        j["serverPacks"]         = sp;
        j["serverPacksRequired"] = mPlan->serverPacksRequired;
        json order = json::array();
        for (size_t i = 0; i < stackOrder.size(); ++i) {
            order.push_back(
                {{"index", i},
                 {"name", i < stackNames.size() ? stackNames[i] : "?"},
                 {"uuid", stackOrder[i]}}
            );
        }
        j["finalStackOrder"]       = order;
        j["pinnedSuccess"]         = pinned;
        j["strategyUsed"]          = strategyUsed; // "prepend" | "rebuild" | "none"
        j["outputSizeAtEntry"]     = outputSizeAtEntry;
        j["duplicateManagedLower"] = duplicateManagedLower;
        j["rebuildLost"]           = mPlan->rebuildLostTotal;
        j["lastError"]             = mPlan->lastError;
        j["importErrors"]          = mPlan->importErrors;
        j["importWarnings"]        = mPlan->importWarnings;
        json hr;
        hr["enabled"]                = mHot.enabled;
        hr["method"]                 = hotReloadMethodName(mHot.method);
        hr["mode"]                   = hotReloadModeName(mHot.mode);
        hr["watchConfig"]            = mHot.watchConfig;
        hr["minIntervalMs"]          = mHot.minIntervalMs;
        hr["rebuildChunks"]          = mHot.rebuildChunks;
        hr["allowRescan"]            = mHot.allowRescan;
        hr["atlasTimeoutMs"]         = mHot.atlasTimeoutMs;
        hr["settleMs"]               = mHot.settleMs;
        hr["diagComposeTrace"]       = mDiagTrace.load(std::memory_order_relaxed);
        json steps = json::array();
        for (auto const& s : mHot.repairSteps) steps.push_back(s);
        hr["repairSteps"]            = std::move(steps);
        hr["count"]                  = mHot.count;
        hr["lastReason"]             = mHot.lastReason;
        hr["lastMethodUsed"]         = mHot.lastMethodUsed;
        hr["composeRan"]             = mHot.composeRan;
        hr["listenerFiredByCompose"] = mHot.listenerFiredByCompose;
        hr["lastNotifyMs"]           = mHot.lastNotifyMs;
        hr["atlasReloadedAt"]        = mHot.atlasReloadedAt;
        hr["finishReloadingAt"]      = mHot.finishReloadingAt;
        hr["composeObservedAt"]      = mHot.composeObservedAt;
        hr["chunkRebuildAt"]         = mHot.chunkRebuildAt;
        hr["stepsDoneAt"]            = mHot.stepsDoneAt;
        json sres = json::array();
        for (auto const& r : mHot.stepResults) {
            sres.push_back(
                {{"name", r.name}, {"ok", r.ok}, {"ms", r.ms}, {"error", r.error}}
            );
        }
        hr["stepResults"]            = std::move(sres);
        hr["inProgress"]             = mHot.inProgress;
        hr["pendingApply"]           = mHot.pendingApply;
        hr["lastDurationMs"]         = mHot.lastDurationMs;
        hr["lastError"]              = mHot.lastError;
        hr["failed"]                 = mHot.failed;
        j["hotReload"]               = std::move(hr);
        j["timestamp"]               = nowIsoUtc();

        PendingStatusWrite out;
        out.dataDir = myDataDir();
        out.path    = statusPath();
        out.body    = j.dump(2);
        return out;
    } catch (...) {
        // Status must never break the game.
        return std::nullopt;
    }
}

void PackPriorityMod::flushStatusWrite(std::optional<PendingStatusWrite> const& pending) const {
    if (!pending.has_value()) return;
    try {
        // Crash-safe + atomic write serialized outside mMutex so disk sync
        // (MOVEFILE_WRITE_THROUGH) never stalls hook or UI readers.
        std::lock_guard<std::mutex> ioLock(mStatusIoMutex);
        std::error_code ec;
        std::filesystem::create_directories(pending->dataDir, ec);
        writeFileAtomicSimple(pending->path, pending->body);
    } catch (...) {
        // Status must never break the game.
    }
}

void PackPriorityMod::flushPendingStatus() {
    std::optional<PendingStatusWrite> pending;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        pending.swap(mPendingStatus);
    }
    flushStatusWrite(pending);
}

// forward: implemented in PpoCommands.cpp (kept separate from plan/hook code).
void registerPpoCommands(std::weak_ptr<ll::mod::Mod> weak);

void PackPriorityMod::onClientCommandRegister() {
    try {
        registerPpoCommands(mSelfWeak);
    } catch (std::exception const& e) {
        try {
            mSelf->getLogger().warn("command register failed: {}", e.what());
        } catch (...) {
        }
    } catch (...) {
        try {
            mSelf->getLogger().warn("command register failed: unknown error");
        } catch (...) {
        }
    }
}

void PackPriorityMod::setHotFailedLocked(std::string const& msg) {
    mHot.failed     = true;
    mHot.lastError  = msg;
    mHot.inProgress = false;
    try {
        mSelf->getLogger().error("hot reload disabled for this session: {}", msg);
    } catch (...) {
    }
    mPendingStatus = prepareStatusLocked();
}

bool PackPriorityMod::requestHotReload(std::string const& reason, std::string& note) {
    return requestHotReloadEx(reason, note, false);
}

bool PackPriorityMod::forceLiveReload(std::string const& reason, std::string& note) {
    return requestHotReloadEx(reason, note, true);
}

bool PackPriorityMod::requestHotReloadEx(
    std::string const& reason,
    std::string&       note,
    bool               forceLive
) {
    try {
        HotReloadMode mode;
        bool          hooks   = false;
        bool          inWorld = false;
        bool          trialActive = false;
        bool          reloadRequestActive = false;
        bool          live;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) {
                note = "mod is not loaded";
                return false;
            }
            mode    = mHot.mode;
            hooks   = mHooksInstalled;
            inWorld = mInWorld;
            trialActive = mTrialInProgress;
            reloadRequestActive = mReloadRequestInProgress || mFullRestackInProgress;
            live    = forceLive || mode == HotReloadMode::Live;
            if (!live) {
                // Deferred: the client-thread post does save+plan+pendingApply.
                if (!mHot.enabled) {
                    note = "hot reload is disabled (hotReload.enabled=false)";
                    return false;
                }
                if (mHot.failed) {
                    note = "hot reload failed this session and is disabled until restart: "
                         + mHot.lastError;
                    return false;
                }
            } else {
                if (!hooks) {
                    note = "pack override is not active (mod disabled, safe mode, or hooks failed to install)";
                    return false;
                }
                if (!mHot.enabled) {
                    note = "hot reload is disabled (hotReload.enabled=false); restart the game to apply config changes";
                    return false;
                }
                if (mHot.failed) {
                    note = "hot reload failed this session and is disabled until restart: "
                         + mHot.lastError;
                    return false;
                }
                if (!inWorld) {
                    note = "join a world or server first";
                    return false;
                }
                if (trialActive) {
                    // Vice versa of the trial gate: a live reload never runs
                    // while the one-shot trial owns the world. Deferred saves
                    // are unaffected (no game interaction, mutex-serialized).
                    note = "an experimental trial is in progress, please wait";
                    return false;
                }
                if (reloadRequestActive) {
                    // Sibling trial slot: same mutual exclusion (one live
                    // experiment at a time; deferred saves unaffected).
                    note = "an experimental reload-request trial is in progress, please wait";
                    return false;
                }
                if (mHot.inProgress) {
                    note = "a reload is already in progress (waiting for our compose), please wait";
                    return false;
                }
            }
        }
        try {
            ll::thread::ClientThreadExecutor::getDefault().execute([this, reason, live] {
                try {
                    if (live) doHotReload(reason);
                    else
                        doDeferredApply(reason);
                } catch (std::exception const& e) {
                    try {
                        {
                            std::lock_guard<std::mutex> lock(mMutex);
                            setHotFailedLocked(std::string("unexpected: ") + e.what());
                        }
                        flushPendingStatus();
                    } catch (...) {
                    }
                } catch (...) {
                    try {
                        {
                            std::lock_guard<std::mutex> lock(mMutex);
                            setHotFailedLocked("unexpected unknown error");
                        }
                        flushPendingStatus();
                    } catch (...) {
                    }
                }
            });
        } catch (std::exception const& e) {
            note = std::string("cannot schedule reload: ") + e.what();
            return false;
        } catch (...) {
            note = "cannot schedule reload (client thread unavailable)";
            return false;
        }
        if (live) {
            note = std::string(forceLive ? "live reload scheduled (EXPERIMENTAL): " : "hot reload scheduled (")
               + reason + (forceLive ? "" : ")");
        } else {
            // Deferred: the file is already saved by the caller; the client
            // thread now rebuilds the plan from disk. Nothing changes in-world
            // until the next join/rejoin.
            note = "saved (deferred); plan rebuilds from disk, applies on next join/rejoin (pendingApply)";
        }
        return true;
    } catch (...) {
        note = "cannot schedule reload (internal error)";
        return false;
    }
}

// Deferred path (client thread): refresh the plan from disk and mark it
// pending — the proven join-time path applies it on next join/rejoin.
void PackPriorityMod::doDeferredApply(std::string reason) {
    try {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) return;
            std::string err;
            if (!refreshPlanFromDiskLocked(err)) {
                mHot.lastError = err;
                mPendingStatus = prepareStatusLocked();
                try {
                    mSelf->getLogger().error("hotreload: keeping old plan: {}", err);
                } catch (...) {
                }
            } else {
                mHot.pendingApply = true;
                mHot.lastReason   = reason;
                mPendingStatus    = prepareStatusLocked();
                try {
                    mSelf->getLogger().info(
                        "hotreload: deferred ({}) — plan rebuilt from disk, applies on next join/rejoin",
                        reason
                    );
                } catch (...) {
                }
            }
        }
        flushPendingStatus();
    } catch (...) {
    }
}

void PackPriorityMod::doHotReload(std::string reason) {
    using clock = std::chrono::steady_clock;
    auto const t0 = clock::now();
    auto msSince = [](auto a, auto b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };
    auto logInfo = [this](std::string const& s) {
        try {
            mSelf->getLogger().info("hotreload: {}", s);
        } catch (...) {
        }
    };

    // --- preconditions (brief lock, no game calls) ---
    HotReloadMethod method = HotReloadMethod::Auto;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        if (!mHooksInstalled) {
            logInfo("refused (" + reason + "): hooks not installed");
            return;
        }
        if (!mHot.enabled) {
            logInfo("refused (" + reason + "): hotReload.enabled=false");
            return;
        }
        if (mHot.failed) {
            logInfo("refused (" + reason + "): failed this session: " + mHot.lastError);
            return;
        }
        if (mHot.inProgress) {
            logInfo("refused (" + reason + "): already in progress");
            return;
        }
        if (mTrialInProgress) {
            // Vice versa of the trial gate (a trial queued between our
            // request and this execution claimed the world): fail closed.
            logInfo("refused (" + reason + "): an experimental trial is in progress");
            return;
        }
        if (mReloadRequestInProgress || mFullRestackInProgress) {
            // Sibling trial slot claimed the world between request and
            // execution: fail closed (one live experiment at a time).
            logInfo("refused (" + reason + "): an experimental trial is in progress");
            return;
        }
        if (!mInWorld) {
            logInfo("refused (" + reason + "): not in a world");
            return;
        }
        long long elapsed = msSince(mHot.lastRun, t0);
        if (elapsed < mHot.minIntervalMs) {
            long long wait = mHot.minIntervalMs - elapsed;
            if (!mHot.pendingCoalesce) {
                mHot.pendingCoalesce = true;
                logInfo(
                    "cooldown (" + reason + "): last run " + std::to_string(elapsed)
                    + "ms ago, retrying in " + std::to_string(wait) + "ms"
                );
                try {
                    ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                        [this, reason] {
                            try {
                                std::lock_guard<std::mutex> lock(mMutex);
                                if (mPlan) mHot.pendingCoalesce = false;
                            } catch (...) {
                            }
                            doHotReload(reason + " (coalesced)");
                        },
                        std::chrono::milliseconds(wait)
                    );
                } catch (...) {
                    try {
                        std::lock_guard<std::mutex> lock(mMutex);
                        mHot.pendingCoalesce = false;
                    } catch (...) {
                    }
                }
            } else {
                logInfo("cooldown (" + reason + "): a retry is already scheduled");
            }
            return;
        }
        mHot.inProgress = true;
        mHot.lastRun    = t0;
        mHot.requestAt  = t0;
        mHot.seq++;
        mHot.atlasReloadedAt   = -1;
        mHot.finishReloadingAt = -1;
        mHot.composeObservedAt = -1;
        mHot.stepsDoneAt       = -1;
        mHot.chunkRebuildAt    = -1;
        mHot.lastNotifyMs      = -1;
        mHot.useFlagTrue       = false;
        mHot.composeReadySeq   = -1;
        mHot.stepsScheduled    = false; // stale gate state must not leak into the new request
        mHot.secondComposePending = false;
        mHot.stepQueue.clear();
        mHot.stepResults.clear();
        method                 = mHot.method;
    }

    // --- client objects (no lock held) ---
    ::ClientInstance*      client = nullptr;
    ::ResourcePackManager* mgr    = nullptr;
    ::MinecraftGame*       game   = nullptr;
    {
        std::string preError;
        try {
            auto ref = ll::service::getClientInstance();
            if (!ref.has_value()) throw std::runtime_error("no client instance");
            client = &ref.value();
            if (!client->getLocalPlayer()) throw std::runtime_error("no local player (join not finished?)");
            mgr  = &client->getResourcePackManager();
            game = &static_cast<::MinecraftGame&>(client->getMinecraftGame());
        } catch (std::exception const& e) {
            preError = e.what();
        } catch (...) {
            preError = "unknown error";
        }
        if (!client || !mgr || !game) {
            std::optional<PendingStatusWrite> pending;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mHot.lastError  = "precondition: " + preError;
                mHot.inProgress = false;
                pending         = prepareStatusLocked();
            }
            flushStatusWrite(pending);
            logInfo("refused (" + reason + "): " + preError);
            return;
        }
    }

    // --- (a) rebuild plan: re-read config, re-resolve for current server ---
    std::shared_ptr<PlanSnapshot const> plan;
    bool                                refreshOk = false;
    std::string                         refreshErr;
    {
        auto                        tA = clock::now();
        std::lock_guard<std::mutex> lock(mMutex);
        if (!refreshPlanFromDiskLocked(refreshErr)) {
            mHot.lastError  = refreshErr;
            mHot.inProgress = false;
            mPendingStatus  = prepareStatusLocked();
        } else {
            refreshOk = true;
            plan      = mPlan;
            if (plan && plan->cfg.verboseLog)
                logInfo("plan rebuilt in " + std::to_string(msSince(tA, clock::now())) + "ms");
        }
    }
    flushPendingStatus();
    if (!refreshOk) {
        try {
            mSelf->getLogger().error("hotreload: keeping old plan: {}", refreshErr);
        } catch (...) {
        }
        return;
    }

    // --- (b) record observer counters ---
    long long notifyBefore  = mNotifyCount.load(std::memory_order_relaxed);
    long long composeBefore = mComposeCount.load(std::memory_order_relaxed);

    // --- (c) restack ---
    // "compose" (experimental): _composeFullStack() only. In-world this is
    // vanilla-guarded and normally a no-op (the hook does not run); kept for
    // experimentation. Completes synchronously: no atlas wait on this path.
    if (method == HotReloadMethod::Compose) {
        auto tC = clock::now();
        try {
            mgr->_composeFullStack();
        } catch (std::exception const& e) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                setHotFailedLocked(std::string("_composeFullStack threw: ") + e.what());
            }
            flushPendingStatus();
            return;
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                setHotFailedLocked("_composeFullStack threw an unknown error");
            }
            flushPendingStatus();
            return;
        }
        bool composeRan = mComposeCount.load(std::memory_order_relaxed) > composeBefore;
        bool fired      = mNotifyCount.load(std::memory_order_relaxed) > notifyBefore;
        logInfo(
            "compose done in " + std::to_string(msSince(tC, clock::now())) + "ms (hookRan="
            + (composeRan ? "yes" : "no") + " listenerFired=" + (fired ? "yes" : "no") + ")"
        );
        auto                              t1     = clock::now();
        std::size_t                       active = 0;
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (mPlan) active = mPlan->resolved.active.size();
            mHot.count++;
            mHot.lastReason             = reason;
            mHot.lastMethodUsed         = "compose";
            mHot.composeRan             = composeRan;
            mHot.listenerFiredByCompose = fired;
            mHot.lastDurationMs         = msSince(t0, t1);
            mHot.lastError              = "";
            mHot.inProgress             = false;
            pending                     = prepareStatusLocked();
        }
        flushStatusWrite(pending);
        logInfo(
            "done in " + std::to_string(msSince(t0, t1)) + "ms (" + reason + ", method=compose"
            + ", active=" + std::to_string(active) + ")"
        );
        return;
    }

    // --- (d) live: notify directly + repair steps. _composeFullStack() is NOT
    // called here: in-world it is vanilla-guarded and does nothing. The async
    // pipeline recomposes internally ~1s later (our compose hook pins as usual
    // and observes OUR compose via noteComposeObserved); post-steps run at
    // compose+settleMs. inProgress stays true until post-steps/timeout.
    {
        auto tN = clock::now();
        // Pre-notify steps from the recipe (fixed order, regardless of where
        // they are listed): beginFirst runs right before the notify.
        bool beginFirst = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            for (auto const& s : mHot.repairSteps) {
                if (s == "beginFirst") beginFirst = true;
                if (s == "flagTrue") mHot.useFlagTrue = true;
            }
        }
        if (beginFirst) {
            try {
                game->_beginReloadingResources();
                logInfo("_beginReloadingResources called");
            } catch (std::exception const& e) {
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    setHotFailedLocked(std::string("_beginReloadingResources threw: ") + e.what());
                }
                flushPendingStatus();
                return;
            } catch (...) {
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    setHotFailedLocked("_beginReloadingResources threw an unknown error");
                }
                flushPendingStatus();
                return;
            }
        }
        bool notifyCalled = false;
        try {
            bool flag = false;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                flag = mHot.useFlagTrue;
            }
            game->_onActiveResourcePacksChanged(*mgr, flag);
            notifyCalled = true;
        } catch (std::exception const& e) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                setHotFailedLocked(std::string("_onActiveResourcePacksChanged threw: ") + e.what());
            }
            flushPendingStatus();
            return;
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                setHotFailedLocked("_onActiveResourcePacksChanged threw an unknown error");
            }
            flushPendingStatus();
            return;
        }
        (void)notifyCalled;
        long long                         notifyMs = msSince(tN, clock::now());
        bool                              fired    = mNotifyCount.load(std::memory_order_relaxed) > notifyBefore;
        long long                         seq;
        long long                         timeoutMs;
        long long                         settleMs;
        std::size_t                       active = 0;
        std::string                       stepsDbg;
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (mPlan) active = mPlan->resolved.active.size();
            mHot.lastReason             = reason;
            mHot.lastMethodUsed         = "live";
            mHot.composeRan             = false; // our compose lands later, observed by the hook
            mHot.listenerFiredByCompose = fired;
            mHot.composeBase            = composeBefore;
            mHot.lastNotifyMs           = notifyMs;
            mHot.composeObservedAt      = -1;
            mHot.stepsDoneAt            = -1;
            mHot.chunkRebuildAt         = -1;
            mHot.atlasReloadedAt        = -1; // set if the finish observer fires
            mHot.stepResults.clear();
            mHot.stepsScheduled       = false;
            mHot.secondComposePending = false;
            mHot.firstNotifyAt        = tN;
            // Post-steps: the recipe minus the pre-notify steps, in order.
            mHot.stepQueue.clear();
            for (auto const& s : mHot.repairSteps) {
                if (s == "flagTrue" || s == "beginFirst") continue;
                mHot.stepQueue.push_back(s);
                if (!stepsDbg.empty()) stepsDbg += ",";
                stepsDbg += s;
            }
            mHot.lastError = "";
            seq            = mHot.seq;
            timeoutMs      = mHot.atlasTimeoutMs;
            settleMs       = mHot.settleMs;
            pending        = prepareStatusLocked();
        }
        flushStatusWrite(pending);
        logInfo(
            "_onActiveResourcePacksChanged called directly in " + std::to_string(notifyMs)
            + "ms (hookRan=no listenerFired=" + (fired ? "yes" : "no") + ")"
        );
        logInfo(
            "notify sent (" + reason + ", method=live, active=" + std::to_string(active)
            + ", steps=[" + stepsDbg + "], settle=" + std::to_string(settleMs)
            + "ms); waiting for our compose (timeout " + std::to_string(timeoutMs) + "ms = "
            + std::to_string(hotReloadDelayTicks(timeoutMs))
            + " ticks; tick-driven, stalls while paused)"
        );
        // Arm the compose-observation timeout: no compose observed in time
        // means no post-steps run.
        try {
            ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                [this, seq] {
                    try {
                        hotReloadTimeout(seq);
                    } catch (...) {
                    }
                },
                std::chrono::milliseconds(timeoutMs)
            );
        } catch (...) {
            logInfo("warning: could not schedule compose timeout");
        }
    }
}

// Diagnostic only (v0.2.2): the finish callback fires synchronously inside
// the notify call while our recompose lands ~1s later, so it cannot gate
// anything. Still logged + counted for the timeline.
// Opt-in diagnostics (any thread, never throws, strictly read-only):
// whether mgr is the client instance's manager. Only pointer comparison
// plus the client's own virtual getter; no game state is touched.
bool PackPriorityMod::isClientManager(::ResourcePackManager const* mgr) {
    try {
        if (!mgr) return false;
        auto ref = ll::service::getClientInstance();
        if (!ref.has_value()) return false;
        return &ref.value().getResourcePackManager() == mgr;
    } catch (...) {
        return false;
    }
}

// One diagnostic compose/notify observation line. Only manager identity
// (pointer + client comparison) is observed to avoid unsynchronized reads of
// internal non-atomic fields on ResourcePackManager.
void PackPriorityMod::traceComposeEvent(
    char const*                  kind,
    char const*                  phase,
    ::ResourcePackManager const* mgr,
    long long                    elapsedUs,
    int                          depth
) {
    try {
        if (!mSelf) return;
        unsigned long long tid = 0;
        try {
            tid = (unsigned long long)std::hash<std::thread::id>{}(std::this_thread::get_id());
        } catch (...) {
        }
        long long nowUs = diagNowUs();
        mSelf->getLogger().info(
            "hotreload: diag compose kind={} phase={} mgr={} client={} depth={} tid={} atUs={} elapsedUs={}",
            kind,
            phase,
            (void const*)mgr,
            isClientManager(mgr),
            depth,
            tid,
            nowUs,
            elapsedUs
        );
    } catch (...) {
    }
}

void PackPriorityMod::traceSetStackEvent(
    int                          typeValue,
    char const*                  phase,
    ::ResourcePackManager const* mgr,
    long long                    elapsedUs,
    int                          depth,
    bool                         hasResult,
    bool                         result,
    std::string const&           payload
) {
    try {
        if (!mSelf) return;
        // NOTE: intentionally no reads of mgr->mPendingRestack/mInitializing
        // here (possible unsynchronized access); only the manager identity
        // (pointer + client comparison) is observed.
        unsigned long long tid = 0;
        try {
            tid = (unsigned long long)std::hash<std::thread::id>{}(std::this_thread::get_id());
        } catch (...) {
        }
        long long     nowUs  = diagNowUs();
        std::string   type   = setStackTypeLabel(typeValue);
        std::string   resStr = hasResult ? (result ? "true" : "false") : "n/a";
        mSelf->getLogger().info(
            "hotreload: diag setstack phase={} type={} payload={} mgr={} client={} depth={} tid={} atUs={} elapsedUs={} result={}",
            phase,
            type,
            payload,
            (void const*)mgr,
            isClientManager(mgr),
            depth,
            tid,
            nowUs,
            elapsedUs,
            resStr
        );
    } catch (...) {
    }
}

void PackPriorityMod::traceNotifyEvent(::ResourcePackManager const* mgr, bool flag) {
    try {
        if (!mSelf) return;
        unsigned long long tid = 0;
        try {
            tid = (unsigned long long)std::hash<std::thread::id>{}(std::this_thread::get_id());
        } catch (...) {
        }
        mSelf->getLogger().info(
            "hotreload: diag notify mgr={} client={} flag={} tid={} atUs={}",
            (void const*)mgr,
            isClientManager(mgr),
            flag,
            tid,
            diagNowUs()
        );
    } catch (...) {
    }
}

// Research-only runtime address diagnostics. Candidate mangled names are
// taken verbatim as unverified lookup strings (no fallback guesses): a null
// resolve is a miss. Resolved addresses are NEVER called, hooked, patched,
// read, dereferenced, or logged absolutely — only module+RVA after
// GetModuleHandleEx(FROM_ADDRESS|UNCHANGED_REFCOUNT) + VirtualQuery
// validation (call success, MEM_COMMIT, executable protect, AllocationBase
// == module handle, address >= base). mMutex must be held. Never throws.
namespace {

struct AddrDiagCandidate {
    char const* label;
    char const* symbol;
};

// Exact candidate strings for this research task (unverified; the resolver
// decides hit vs miss at runtime).
constexpr AddrDiagCandidate kAddrDiagCandidates[] = {
    {"onActiveResourcePacksChanged(virtual,1-arg)",
     "?onActiveResourcePacksChanged@MinecraftGame@@UEAAXAEAVResourcePackManager@@@Z"},
    {"_onActiveResourcePacksChanged(2-arg)",
     "?_onActiveResourcePacksChanged@MinecraftGame@@QEAAXAEAVResourcePackManager@@_N@Z"},
    {"handleReloadUIDefinitions",
     "?handleReloadUIDefinitions@MinecraftGame@@UEAAXXZ"},
    {"reloadAnimationAndGeometryData",
     "?reloadAnimationAndGeometryData@MinecraftGame@@UEAAX_N@Z"},
    {"ResourcePackManager::_composeFullStack",
     "?_composeFullStack@ResourcePackManager@@QEAAXXZ"},
    {"MinecraftGame::_finishReloadingResources",
     "?_finishReloadingResources@MinecraftGame@@QEAAXAEAVResourcePackManager@@_N@Z"},
};

} // namespace

void PackPriorityMod::logRuntimeAddressDiagnosticsLocked() {
    try {
        if (!mSelf) return;
        if (!mDiagTrace.load(std::memory_order_relaxed)) return;
        try {
            mSelf->getLogger().info(
                "hotreload: diag runtime addresses (opt-in, read-only, no calls): candidates=6"
            );
        } catch (...) {
        }
        for (auto const& c : kAddrDiagCandidates) {
            try {
                void* addr = nullptr;
                try {
                    addr = ::ll::memory::SymbolView{std::string_view{c.symbol}}.resolve(true);
                } catch (...) {
                    addr = nullptr;
                }
                // Raw integer snapshot for range checks only; never dereferenced.
                const auto addrInt = reinterpret_cast<std::uintptr_t>(addr);
                // VirtualQuery state shared with the module step (set by the
                // query lambda; the pipeline always runs query before module).
                MEMORY_BASIC_INFORMATION mbi{};
                bool                     haveMbi = false;
                ::ppo::AddrDiagCandidateReport report{};
                try {
                    report = ::ppo::addrDiagRunCandidate(
                        c.label,
                        addr != nullptr,
                        [&]() -> ::ppo::AddrDiagQueryResult {
                            ::ppo::AddrDiagQueryResult q{};
                            MEMORY_BASIC_INFORMATION   local{};
                            SIZE_T                     n = 0;
                            try {
                                n = ::VirtualQuery(addr, &local, sizeof(local));
                            } catch (...) {
                                n = 0;
                            }
                            if (n == 0) return q; // queried=false
                            q.queried = true;
                            q.state   = static_cast<std::uint32_t>(local.State);
                            q.type    = static_cast<std::uint32_t>(local.Type);
                            q.protect = static_cast<std::uint32_t>(local.Protect);
                            mbi      = local;
                            haveMbi  = true;
                            return q;
                        },
                        [&]() -> ::ppo::AddrDiagModuleResult {
                            ::ppo::AddrDiagModuleResult m{};
                            HMODULE hMod   = nullptr;
                            BOOL    gotMod = FALSE;
                            try {
                                gotMod = ::GetModuleHandleExA(
                                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
                                        | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<LPCSTR>(addr),
                                    &hMod
                                );
                            } catch (...) {
                                gotMod = FALSE;
                                hMod   = nullptr;
                            }
                            if (!gotMod || !hMod) {
                                m.missReason = "module-unknown";
                                return m;
                            }
                            if (!haveMbi
                                || mbi.AllocationBase != reinterpret_cast<void*>(hMod)) {
                                m.missReason = "base-mismatch";
                                return m;
                            }
                            auto const baseInt = reinterpret_cast<std::uintptr_t>(hMod);
                            if (addrInt < baseInt) {
                                m.missReason = "base-mismatch";
                                return m;
                            }
                            char  modPath[MAX_PATH]{};
                            DWORD modLen = 0;
                            try {
                                modLen = ::GetModuleFileNameA(
                                    hMod, modPath, static_cast<DWORD>(sizeof(modPath))
                                );
                            } catch (...) {
                                modLen = 0;
                            }
                            if (modLen == 0) {
                                m.missReason = "module-unknown";
                                return m;
                            }
                            std::string base;
                            try {
                                base = ::ppo::addrDiagBaseName(std::string_view{modPath, modLen});
                            } catch (...) {
                                base.clear();
                            }
                            if (base.empty()) {
                                m.missReason = "module-unknown";
                                return m;
                            }
                            m.known  = true;
                            m.module = std::move(base);
                            m.rva    = static_cast<std::uint64_t>(addrInt - baseInt);
                            return m;
                        }
                    );
                } catch (...) {
                    continue;
                }
                // Region line ALWAYS comes before any module outcome: the
                // pipeline emits it for every queried address, so a
                // module-unknown address still yields its region evidence.
                if (!report.regionLine.empty()) {
                    try {
                        mSelf->getLogger().info("hotreload: diag {}", report.regionLine);
                    } catch (...) {
                    }
                }
                if (!report.finalLine.empty()) {
                    try {
                        mSelf->getLogger().info("hotreload: diag {}", report.finalLine);
                    } catch (...) {
                    }
                }
            } catch (...) {
                // Per-candidate failure is a miss; continue with the rest.
                continue;
            }
        }
        // Installed LL hook targets: equivalent metadata is NOT logged
        // because it is not safely exposed. The LL hook registrars generated
        // by LL_TYPE_INSTANCE_HOOK keep _HookTarget/_OriginalFunc in private
        // statics with no public accessor (verified against the installed LL
        // 26.60.7 Hook.h: private: at macro line ~153, public: exposes only
        // thisFor/origin/detour/hook/unhook); reading them would require
        // guessing macro internals, and re-resolving their symbols would
        // duplicate the candidate lookups above. No hook targets are
        // inspected, invoked, or guessed.
        try {
            mSelf->getLogger().info(
                "hotreload: diag hook-targets status=unavailable "
                "reason=private-hook-statics-no-public-accessor"
            );
        } catch (...) {
        }
    } catch (...) {
    }
}

void PackPriorityMod::onFinishReloading() {
    using clock = std::chrono::steady_clock;
    mFinishReloadCount.fetch_add(1, std::memory_order_relaxed);
    try {
        mSelf->getLogger().info("hotreload: finished reloading resources");
    } catch (...) {
    }
    try {
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (mPlan && mHot.inProgress && mHot.finishReloadingAt < 0) {
                mHot.finishReloadingAt = std::chrono::duration_cast<std::chrono::milliseconds>(
                                             clock::now() - mHot.requestAt
                )
                                             .count();
                pending = prepareStatusLocked();
            }
        }
        flushStatusWrite(pending);
    } catch (...) {
    }
}

// Live completion gate (any thread, never throws, never runs game work):
// a client-manager compose that pins our packs after our notify is PROBABLY
// our request's compose (the async pipeline recomposes ~1s later) — but this
// is correlation, not proof: server-triggered, join-time, or other-mod
// restacks also land here. A compose that does NOT pin our packs is logged
// as a possibly unrelated restack and does NOT schedule post-steps. Only a
// verified (pinned) compose schedules work, and even that is not proof the
// reload fully completed.
// Handoff, not scheduling: this runs on an arbitrary hook thread, so it only
// arms composeReadySeq/At under lock. The client-thread watch tick consumes
// the flag and runs the post-steps after the settle delay. No executor work
// is ever posted from a foreign thread (a lost post-step task was observed
// twice with the direct-post design; the flag cannot be silently lost).
void PackPriorityMod::noteComposeObserved(bool pinned) {
    using clock = std::chrono::steady_clock;
    try {
        long long                         fin = -1; // finalize (without scheduling) after the lock
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan || !mHot.inProgress) return;
            if (mComposeCount.load(std::memory_order_relaxed) <= mHot.composeBase) return;
            auto now = clock::now();
            auto atMs = [&] {
                return std::chrono::duration_cast<std::chrono::milliseconds>(now - mHot.requestAt)
                    .count();
            };
            if (mHot.secondComposePending) {
                mHot.secondComposePending = false;
                if (!pinned) {
                    try {
                        mSelf->getLogger().warn(
                            "hotreload: second compose observed (+{}ms) but our packs not pinned "
                            "(possibly unrelated restack); dropping remaining steps",
                            atMs()
                        );
                    } catch (...) {
                    }
                    fin = mHot.seq;
                } else {
                    mHot.composeReadySeq = mHot.seq;
                    mHot.composeReadyAt  = now;
                    try {
                        mSelf->getLogger().info(
                            "hotreload: second compose observed +{}ms, post-steps armed (settle {}ms, runs on client tick)",
                            atMs(),
                            mHot.settleMs
                        );
                    } catch (...) {
                    }
                }
            } else {
                if (mHot.stepsScheduled || mHot.composeObservedAt >= 0) return; // already handled
                if (!pinned) {
                    try {
                        mSelf->getLogger().warn(
                            "hotreload: compose observed (+{}ms) but our packs not pinned "
                            "(possibly unrelated restack); still waiting for our compose",
                            atMs()
                        );
                    } catch (...) {
                    }
                    return;
                }
                mHot.composeObservedAt = atMs();
                mHot.composeRan        = true;
                mHot.stepsScheduled    = true;
                mHot.composeReadySeq   = mHot.seq;
                mHot.composeReadyAt    = now;
                pending                = prepareStatusLocked();
                try {
                    mSelf->getLogger().info(
                        "hotreload: compose observed +{}ms, post-steps armed (settle {}ms = {} ticks, runs on client tick)",
                        mHot.composeObservedAt,
                        mHot.settleMs,
                        hotReloadDelayTicks(mHot.settleMs)
                    );
                } catch (...) {
                }
            }
        }
        if (fin >= 0) {
            finalizeHotReload(fin);
            return;
        }
        flushStatusWrite(pending);
        // Handoff complete (or nothing to do): the client-thread watch tick
        // picks up composeReadySeq and runs the post-steps after settle.
        // No executor work is posted from this (possibly foreign) thread.
    } catch (...) {
    }
}

// Compose/post-step observation timeout (client thread). Delays on
// ClientThreadExecutor are tick-denominated (see hotReloadDelayTicks) and are
// pumped only by ClientLevelTickEvent, so this covers two stalls: compose
// never observed, and compose observed but post-steps never finished.
void PackPriorityMod::hotReloadTimeout(long long seq) {
    using clock = std::chrono::steady_clock;
    try {
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) return;
            if (!mHot.inProgress || mHot.seq != seq) return; // finalized or superseded
            if (mHot.composeObservedAt < 0) {
                auto now              = clock::now();
                mHot.lastError        = "compose not observed";
                mHot.lastDurationMs   = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            now - mHot.requestAt
                )
                                            .count();
                mHot.inProgress           = false;
                mHot.stepsScheduled       = false;
                mHot.secondComposePending = false;
                mHot.composeReadySeq      = -1;
                mHot.stepQueue.clear();
                try {
                    mSelf->getLogger().warn(
                        "hotreload: compose not observed within {}ms; no post-steps run",
                        mHot.atlasTimeoutMs
                    );
                    logSummaryLocked();
                } catch (...) {
                }
                pending = prepareStatusLocked();
            } else if (mHot.stepsDoneAt < 0) {
                // Composed but the post-steps never finished within the window (their
                // task is tick-driven too and may never have run, e.g. paused world).
                // Give up instead of holding inProgress forever.
                auto now            = clock::now();
                mHot.lastError      = "post-steps not completed";
                mHot.lastDurationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          now - mHot.requestAt
                )
                                          .count();
                mHot.inProgress           = false;
                mHot.stepsScheduled       = false;
                mHot.secondComposePending = false;
                mHot.composeReadySeq      = -1;
                mHot.stepQueue.clear();
                try {
                    mSelf->getLogger().warn(
                        "hotreload: post-steps not completed within {}ms of notify; giving up "
                        "(compose was observed but post-steps never ran/finished)",
                        mHot.atlasTimeoutMs
                    );
                    logSummaryLocked();
                } catch (...) {
                }
                pending = prepareStatusLocked();
            }
        }
        flushStatusWrite(pending);
    } catch (...) {
    }
}

// Second-compose watchdog (client thread): the second notify should trigger
// another compose; if it never arrives, run the remaining (rebuild-only)
// steps anyway instead of hanging inProgress forever.
void PackPriorityMod::secondComposeWatchdog(long long seq) {
    try {
        bool run = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan || !mHot.inProgress || mHot.seq != seq) return;
            if (mHot.secondComposePending) {
                mHot.secondComposePending = false;
                run                        = true;
                try {
                    mSelf->getLogger().warn(
                        "hotreload: second compose not observed; running remaining steps anyway"
                    );
                } catch (...) {
                }
            }
        }
        if (run) runPostSteps(seq);
    } catch (...) {
    }
}

// One summary line per run (client thread, mMutex held). Never throws.
void PackPriorityMod::logSummaryLocked() {
    try {
        std::string steps;
        for (size_t i = 0; i < mHot.stepResults.size(); ++i) {
            if (i) steps += ",";
            steps += mHot.stepResults[i].name;
        }
        mSelf->getLogger().info(
            "hotreload: summary seq={} flag={} steps=[{}] notifyMs={} finishAt={} composeAt={} stepsDoneAt={}",
            mHot.seq,
            mHot.useFlagTrue,
            steps,
            mHot.lastNotifyMs,
            mHot.finishReloadingAt,
            mHot.composeObservedAt,
            mHot.stepsDoneAt
        );
    } catch (...) {
    }
}

// Finalize a live request (client thread): stats, summary line, status.
void PackPriorityMod::finalizeHotReload(long long seq) {
    using clock = std::chrono::steady_clock;
    try {
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) return;
            if (!mHot.inProgress || mHot.seq != seq) return; // timeout won, or superseded
            auto        now    = clock::now();
            std::size_t active = mPlan->resolved.active.size();
            mHot.count++;
            mHot.lastDurationMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      now - mHot.requestAt
            )
                                      .count();
            mHot.stepsDoneAt          = mHot.lastDurationMs;
            mHot.lastError            = "";
            mHot.inProgress           = false;
            mHot.composeReadySeq      = -1;
            mHot.stepsScheduled       = false;
            mHot.secondComposePending = false;
            mHot.stepQueue.clear();
            logSummaryLocked();
            pending = prepareStatusLocked();
            (void)active;
        }
        flushStatusWrite(pending);
    } catch (...) {
    }
}

// Post-compose repair steps (client thread). Never throws; each step is
// null-checked and exception-proof; a failing step logs and continues.
void PackPriorityMod::runPostSteps(long long seq) {
    using clock = std::chrono::steady_clock;
    for (;;) {
        std::string step;
        bool        finishNow = false;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan || !mHot.inProgress || mHot.seq != seq) return;
            if (mHot.stepQueue.empty()) {
                finishNow = true;
            } else {
                step = mHot.stepQueue.front();
                mHot.stepQueue.erase(mHot.stepQueue.begin());
            }
        }
        if (finishNow) {
            finalizeHotReload(seq);
            return;
        }
        if (step == "secondNotify") {
            // One more notify with the same flag, only >= 10 s after the
            // first; afterwards only rebuildChunksLate may still run. After
            // the second notify we wait for its compose + settle again.
            long long elapsed = 0;
            bool      tooSoon = false;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                              clock::now() - mHot.firstNotifyAt
                )
                              .count();
                if (elapsed < 10000) {
                    tooSoon = true;
                    mHot.stepQueue.insert(mHot.stepQueue.begin(), step);
                }
            }
            if (tooSoon) {
                long long wait = 10000 - elapsed;
                try {
                    mSelf->getLogger().info(
                        "hotreload: second notify in {}ms (10s spacing)", wait
                    );
                } catch (...) {
                }
                try {
                    ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                        [this, seq] {
                            try {
                                runPostSteps(seq);
                            } catch (...) {
                            }
                        },
                        std::chrono::milliseconds(wait)
                    );
                } catch (...) {
                    // Could not wait: drop the second notify (log it) and continue.
                    try {
                        mSelf->getLogger().warn(
                            "hotreload: could not schedule 10s second-notify wait; dropping secondNotify"
                        );
                    } catch (...) {
                    }
                    try {
                        std::lock_guard<std::mutex> lock(mMutex);
                        if (mPlan && mHot.inProgress && mHot.seq == seq && !mHot.stepQueue.empty()
                            && mHot.stepQueue.front() == "secondNotify") {
                            mHot.stepQueue.erase(mHot.stepQueue.begin());
                        }
                    } catch (...) {
                    }
                    continue;
                }
                return;
            }
            // Fire the second notify now (client thread, game calls allowed).
            auto              tS = clock::now();
            bool              ok = false;
            std::string       err;
            long long         timeoutMs = 15000;
            try {
                auto ref = ll::service::getClientInstance();
                if (!ref.has_value()) throw std::runtime_error("no client instance");
                if (!ref.value().getLocalPlayer()) throw std::runtime_error("no local player");
                ::MinecraftGame& game =
                    static_cast<::MinecraftGame&>(ref.value().getMinecraftGame());
                ::ResourcePackManager& mgr = ref.value().getResourcePackManager();
                bool                   flag = false;
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    flag = mHot.useFlagTrue;
                }
                game._onActiveResourcePacksChanged(mgr, flag);
                ok = true;
            } catch (std::exception const& e) {
                err = e.what();
            } catch (...) {
                err = "unknown error";
            }
            std::optional<PendingStatusWrite> pending;
            {
                std::lock_guard<std::mutex> lock(mMutex);
                HotStepResult r;
                r.name = step;
                r.ok   = ok;
                r.ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - tS)
                        .count();
                r.error = err;
                mHot.stepResults.push_back(std::move(r));
                timeoutMs = mHot.atlasTimeoutMs;
                if (ok) {
                    // After the second notify, only a late chunk rebuild may
                    // still run; wait for its compose + settle again.
                    mHot.secondComposePending = true;
                    std::vector<std::string> rest;
                    std::string              dropped;
                    for (auto const& s : mHot.stepQueue) {
                        if (s == "rebuildChunksLate") rest.push_back(s);
                        else {
                            if (!dropped.empty()) dropped += ",";
                            dropped += s;
                        }
                    }
                    mHot.stepQueue = std::move(rest);
                    if (!dropped.empty()) {
                        try {
                            mSelf->getLogger().warn(
                                "hotreload: steps after second notify limited to rebuildChunksLate; dropping [{}]",
                                dropped
                            );
                        } catch (...) {
                        }
                    }
                }
                pending = prepareStatusLocked();
            }
            flushStatusWrite(pending);
            try {
                if (ok) {
                    mSelf->getLogger().info(
                        "hotreload: step secondNotify done; waiting for its compose"
                    );
                } else {
                    mSelf->getLogger().warn("hotreload: step secondNotify failed: {}", err);
                }
            } catch (...) {
            }
            if (ok) {
                // Watchdog: never hang inProgress if the compose never comes.
                try {
                    ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                        [this, seq] {
                            try {
                                secondComposeWatchdog(seq);
                            } catch (...) {
                            }
                        },
                        std::chrono::milliseconds(timeoutMs)
                    );
                } catch (...) {
                }
                return; // noteComposeObserved() resumes the queue
            }
            continue;
        }
        // Regular step: resolve objects fresh, run, record.
        auto        tS = clock::now();
        bool        ok = false;
        std::string err;
        try {
            if (step == "rebuildChunksLate") {
                auto ref = ll::service::getClientInstance();
                if (!ref.has_value()) throw std::runtime_error("no client instance");
                ::LevelRenderer* lr = ref.value().getLevelRenderer();
                if (!lr) throw std::runtime_error("no level renderer");
                lr->rebuildAllRenderChunkGeometry();
                ok = true;
                {
                    std::lock_guard<std::mutex> lock(mMutex);
                    if (mPlan && mHot.inProgress && mHot.seq == seq) {
                        mHot.chunkRebuildAt =
                            std::chrono::duration_cast<std::chrono::milliseconds>(
                                clock::now() - mHot.requestAt
                            )
                                .count();
                    }
                }
            } else if (step == "cleanMaterials") {
                auto ref = ll::service::getClientInstance();
                if (!ref.has_value()) throw std::runtime_error("no client instance");
                ::MinecraftGame& game =
                    static_cast<::MinecraftGame&>(ref.value().getMinecraftGame());
                game.cleanReloadMaterials();
                ok = true;
            } else if (step == "deviceLost") {
                auto ref = ll::service::getClientInstance();
                if (!ref.has_value()) throw std::runtime_error("no client instance");
                ::LevelRenderer* lr = ref.value().getLevelRenderer();
                if (!lr) throw std::runtime_error("no level renderer");
                lr->onDeviceLost(); // virtual: re-creates device-bound resources
                ok = true;
            } else if (step == "deviceLostPlayer") {
                auto ref = ll::service::getClientInstance();
                if (!ref.has_value()) throw std::runtime_error("no client instance");
                ::LevelRenderer* lr = ref.value().getLevelRenderer();
                if (!lr) throw std::runtime_error("no level renderer");
                auto holder = lr->mLevelRendererPlayer; // copy: keeps it alive
                if (!holder) throw std::runtime_error("no LevelRendererPlayer");
                // Virtual through the LevelRendererCamera base: no import needed.
                static_cast<::LevelRendererCamera*>(holder.get())->onDeviceLost();
                ok = true;
            } else {
                // Disabled at parse time (gameDeviceLost / reloadBlockTextures /
                // resumeReloadActors); reaching here means a stale queue.
                err = "disabled step (ignored)";
            }
        } catch (std::exception const& e) {
            err = e.what();
        } catch (...) {
            err = "unknown error";
        }
        long long ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - tS).count();
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            HotStepResult r;
            r.name  = step;
            r.ok    = ok;
            r.ms    = ms;
            r.error = err;
            mHot.stepResults.push_back(std::move(r));
            pending = prepareStatusLocked();
        }
        flushStatusWrite(pending);
        try {
            if (ok) {
                mSelf->getLogger().info("hotreload: step {} done in {}ms", step, ms);
            } else {
                mSelf->getLogger().warn("hotreload: step {} failed in {}ms: {}", step, ms, err);
            }
        } catch (...) {
        }
    }
}

void PackPriorityMod::scheduleWatchTickLocked() {
    if (mWatchScheduled) return;
    mWatchScheduled = true;
    try {
        ll::thread::ClientThreadExecutor::getDefault().executeAfter(
            [this] { watchTick(); }, std::chrono::milliseconds(1000)
        );
    } catch (...) {
        mWatchScheduled = false;
    }
}

void PackPriorityMod::watchTick() {
    using clock = std::chrono::steady_clock;
    bool fire   = false;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mInWorld) {
            mWatchScheduled = false;
            return;
        }
        if (mPlan && mHot.enabled && mHot.watchConfig) {
            std::error_code ec;
            auto ft = std::filesystem::last_write_time(configPath(), ec);
            if (!ec) {
                if (!mHaveLastMtime) {
                    mLastConfigMtime = ft;
                    mHaveLastMtime   = true;
                } else if (ft != mLastConfigMtime) {
                    auto now = clock::now();
                    if (now < mSuppressWatchUntil) {
                        // Change came from our own /ppo save: swallow it.
                        mLastConfigMtime = ft;
                        mWatchArmed      = false;
                    } else if (!mWatchArmed) {
                        mWatchArmed   = true;
                        mWatchArmedAt = now;
                    } else if (now - mWatchArmedAt >= std::chrono::milliseconds(500)) {
                        mWatchArmed      = false;
                        mLastConfigMtime = ft;
                        fire               = true;
                    }
                } else {
                    mWatchArmed = false;
                }
            }
        }
    }
    // Live post-step pickup (client thread): the compose hook only arms
    // composeReadySeq (never posts executor work off-thread); run due
    // post-steps here after the settle delay. Wall-clock settle, so this
    // also recovers once ticks flow again after a stall.
    bool      runSteps = false;
    long long runSeq   = -1;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (mPlan && mInWorld) {
            long long elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - mHot.composeReadyAt)
                    .count();
            if (hotReloadShouldRunPostSteps(
                    mHot.inProgress, mHot.composeReadySeq, mHot.seq, elapsed, mHot.settleMs
                )) {
                mHot.composeReadySeq = -1;
                runSteps             = true;
                runSeq               = mHot.seq;
            }
        }
    }
    if (runSteps) {
        try {
            runPostSteps(runSeq);
        } catch (...) {
        }
    }
    if (fire) {
        try {
            if (mSelf) mSelf->getLogger().info("hotreload: config.json changed on disk");
        } catch (...) {
        }
        std::string note;
        requestHotReload("config changed", note);
        try {
            if (mSelf) mSelf->getLogger().info("hotreload: {}", note);
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mInWorld) {
            mWatchScheduled = false;
            return;
        }
    }
    try {
        ll::thread::ClientThreadExecutor::getDefault().executeAfter(
            [this] { watchTick(); }, std::chrono::milliseconds(1000)
        );
    } catch (...) {
        try {
            std::lock_guard<std::mutex> lock(mMutex);
            mWatchScheduled = false;
        } catch (...) {
        }
    }
}

void PackPriorityMod::noteConfigSavedLocked() {
    std::error_code ec;
    auto ft = std::filesystem::last_write_time(configPath(), ec);
    if (!ec) {
        mLastConfigMtime = ft;
        mHaveLastMtime   = true;
    }
    mWatchArmed          = false;
    mSuppressWatchUntil  = std::chrono::steady_clock::now() + std::chrono::seconds(2);
}

std::string PackPriorityMod::findStagedSource(PlanSnapshot const& plan, std::string const& input) const {
    std::string key = toLower(input);
    for (auto const& s : plan.staged) {
        if (toLower(s.source) == key || toLower(s.uuid) == key) return s.source;
        for (auto const& a : s.aliases) {
            if (toLower(a) == key) return s.source;
        }
    }
    return {};
}

std::string PackPriorityMod::describeList() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mPlan) return "mod is not loaded";
    PlanSnapshot const& plan = *mPlan;
    EditTarget          target = resolveEditTarget(plan.cfg, plan.serverKeys);
    std::set<std::string> activeSet;
    std::map<std::string, size_t> activeRank;
    for (size_t i = 0; i < plan.resolved.active.size(); ++i) {
        activeSet.insert(plan.resolved.active[i].uuid);
        activeRank[plan.resolved.active[i].uuid] = i;
    }
    std::string out = "server profile: '" + plan.resolved.profile + "' on '" + plan.serverLabel + "' (";
    out += target.perServer ? ("editing profile '" + target.profile + "'") : "editing global list";
    out += ", " + std::to_string(plan.staged.size()) + " staged)\n";
    for (size_t i = 0; i < plan.staged.size(); ++i) {
        auto const& s = plan.staged[i];
        std::string uuid = toLower(s.uuid);
        std::string state;
        auto        it = activeRank.find(uuid);
        if (it != activeRank.end()) state = "active #" + std::to_string(it->second);
        else
            state = "inactive";
        std::string en = "enabled=?";
        if (target.perServer) {
            // Listed in the profile = enabled for this server.
            bool listed = false;
            for (auto const& se : plan.cfg.servers) {
                if (se.match == target.profile && se.packs.has_value()) {
                    for (auto const& e : *se.packs) {
                        if (toLower(e) == toLower(s.source) || toLower(e) == uuid) listed = true;
                    }
                }
            }
            en = listed ? "in-profile" : "not-in-profile";
        } else {
            bool found = false;
            for (auto const& p : plan.cfg.packs) {
                if (toLower(p.source) == toLower(s.source) || toLower(p.source) == uuid) {
                    en    = p.enabled ? "enabled" : "disabled";
                    found = true;
                    break;
                }
            }
            if (!found) en = "not-configured";
        }
        out += "[" + std::to_string(i) + "] " + s.source + " (" + s.name + " "
             + (s.uuid.size() > 8 ? s.uuid.substr(0, 8) : s.uuid) + ") " + en + " " + state + "\n";
    }
    return out;
}

std::string PackPriorityMod::describeStatus() {
    std::lock_guard<std::mutex> lock(mMutex);
    if (!mPlan) return "mod is not loaded";
    PlanSnapshot const& plan = *mPlan;
    std::string out = "PackPriorityOverride: hooks=";
    out += mHooksInstalled ? "yes" : "no";
    out += " strategy=";
    out += composeStrategyName(plan.cfg.composeStrategy);
    out += " last=";
    out += plan.lastStrategyUsed;
    out += " pinned=";
    out += plan.lastPinned ? "yes" : "no";
    out += " failed=";
    out += plan.failed ? ("yes (" + plan.lastError + ")") : "no";
    out += "\nhotReload: enabled=";
    out += mHot.enabled ? "yes" : "no";
    out += " method=";
    out += hotReloadMethodName(mHot.method);
    out += " mode=";
    out += hotReloadModeName(mHot.mode);
    if (mHot.pendingApply) out += " (pendingApply: applies on next join/rejoin)";
    out += " count=" + std::to_string(mHot.count);
    if (mHot.inProgress) out += " (in progress: waiting for our compose)";
    if (!mHot.lastReason.empty()) {
        out += " last='" + mHot.lastReason + "' (" + mHot.lastMethodUsed + ", "
             + std::to_string(mHot.lastDurationMs) + "ms)";
    }
    if (mHot.atlasReloadedAt >= 0) {
        out += " atlas=+" + std::to_string(mHot.atlasReloadedAt) + "ms";
    }
    if (mHot.chunkRebuildAt >= 0) {
        out += " chunks=+" + std::to_string(mHot.chunkRebuildAt) + "ms";
    }
    if (mHot.failed) out += " FAILED: " + mHot.lastError;
    else if (!mHot.lastError.empty())
        out += " lastError: " + mHot.lastError;
    out += "\nserver packs: " + std::to_string(plan.serverPacks.size());
    out += plan.serverPacksRequired ? " (required)" : " (optional)";
    out += " active: " + std::to_string(plan.resolved.active.size()) + " (profile '" + plan.resolved.profile + "')";
    return out;
}

namespace {
// Read a whole file as text. Returns false on any IO error.
bool readFileTextSimple(std::filesystem::path const& p, std::string& out) {
    out.clear();
    std::error_code ec;
    if (!std::filesystem::exists(p, ec)) return false;
    FILE* f = nullptr;
#ifdef _WIN32
    _wfopen_s(&f, p.c_str(), L"rb");
#else
    f = std::fopen(p.string().c_str(), "rb");
#endif
    if (!f) return false;
    char   buf[8192];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    if (out.size() >= 3 && static_cast<unsigned char>(out[0]) == 0xEF
        && static_cast<unsigned char>(out[1]) == 0xBB
        && static_cast<unsigned char>(out[2]) == 0xBF) {
        out.erase(0, 3);
    }
    return true;
}

// tmp + atomic replace so a crash mid-write never leaves a truncated file.
// The destination is NEVER removed first: on Windows the replace uses
// MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH), on POSIX
// std::filesystem::rename (atomic replace). tmp is a sibling of p (same
// volume) so the replace is atomic. Returns false on any failure (tmp
// cleaned up, destination untouched).
bool writeFileAtomicSimple(std::filesystem::path const& p, std::string const& text) {
    std::filesystem::path tmp = p;
    tmp += ".ppo-tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << text;
        f.flush();
        if (!f) return false;
        // f closes here (before the replace below).
    }
#ifdef _WIN32
    // Atomic existing-destination replacement without delete-first.
    if (::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
        return true;
    }
    // Fallback for exotic filesystems: std::filesystem::rename.
    {
        std::error_code ec;
        std::filesystem::rename(tmp, p, ec);
        if (!ec) return true;
        std::filesystem::remove(tmp, ec);
        return false;
    }
#else
    std::error_code ec;
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
#endif
}
} // namespace

bool PackPriorityMod::commandSetEnabled(std::string const& source, bool enabled, std::string& msg) {
    // Serialize with the other in-process writers (panel uiEdit, commandMove):
    // the full read -> parse -> edit -> atomic-write runs under
    // mConfigWriteMutex (outer; mMutex nests inside). See header audit note.
    std::lock_guard<std::mutex> cw(mConfigWriteMutex);
    std::shared_ptr<PlanSnapshot const> plan = snapshot();
    if (!plan) {
        msg = "mod is not loaded";
        return false;
    }
    std::string canonical = findStagedSource(*plan, source);
    if (canonical.empty()) {
        msg = "unknown pack '" + source + "' (use /ppo list to see staged packs)";
        return false;
    }
    EditTarget target = resolveEditTarget(plan->cfg, plan->serverKeys);
    // The list may reference the pack by UUID instead of source name; edit
    // whichever form is actually listed to avoid duplicates.
    std::string key = canonical;
    {
        std::string uuid;
        for (auto const& s : plan->staged) {
            if (toLower(s.source) == toLower(canonical)) {
                uuid = s.uuid;
                break;
            }
        }
        if (!uuid.empty() && !editTargetContains(plan->cfg, target, canonical)
            && editTargetContains(plan->cfg, target, uuid)) {
            key = uuid;
        }
    }
    std::string text;
    if (!readFileTextSimple(configPath(), text)) {
        msg = "cannot read config.json";
        return false;
    }
    JsonEditResult er = editConfigJsonToggle(text, target, key, enabled, true);
    if (!er.changed) {
        msg = er.error.empty()
                ? ("pack '" + canonical + "' is already " + std::string(enabled ? "enabled" : "disabled"))
                : er.error;
        return er.error.empty();
    }
    {
        if (!writeFileAtomicSimple(configPath(), er.text)) {
            msg = "cannot write config.json";
            return false;
        }
    }
    std::string note;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        noteConfigSavedLocked(); // suppress our own config-watch trigger
    }
    requestHotReload(enabled ? ("enabled " + canonical) : ("disabled " + canonical), note);
    std::string where =
        target.perServer ? ("server profile '" + target.profile + "'") : "global list";
    msg = (enabled ? "enabled " : "disabled ") + canonical + " in " + where + "; " + note;
    return true;
}

bool PackPriorityMod::commandMove(std::string const& source, PackMove mv, std::string& msg) {
    // Same writer serialization as commandSetEnabled (see above/header).
    std::lock_guard<std::mutex> cw(mConfigWriteMutex);
    const char* what = mv == PackMove::Top ? "top" : (mv == PackMove::Up ? "up" : "down");
    std::shared_ptr<PlanSnapshot const> plan = snapshot();
    if (!plan) {
        msg = "mod is not loaded";
        return false;
    }
    std::string canonical = findStagedSource(*plan, source);
    if (canonical.empty()) {
        msg = "unknown pack '" + source + "' (use /ppo list to see staged packs)";
        return false;
    }
    EditTarget target = resolveEditTarget(plan->cfg, plan->serverKeys);
    std::string key = canonical;
    {
        std::string uuid;
        for (auto const& s : plan->staged) {
            if (toLower(s.source) == toLower(canonical)) {
                uuid = s.uuid;
                break;
            }
        }
        if (!uuid.empty() && !editTargetContains(plan->cfg, target, canonical)
            && editTargetContains(plan->cfg, target, uuid)) {
            key = uuid;
        }
    }
    std::string text;
    if (!readFileTextSimple(configPath(), text)) {
        msg = "cannot read config.json";
        return false;
    }
    JsonEditResult er = editConfigJsonMove(text, target, key, mv);
    if (!er.changed) {
        msg = er.error.empty() ? ("cannot move '" + canonical + "'") : er.error;
        return false;
    }
    {
        if (!writeFileAtomicSimple(configPath(), er.text)) {
            msg = "cannot write config.json";
            return false;
        }
    }
    std::string note;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        noteConfigSavedLocked(); // suppress our own config-watch trigger
    }
    requestHotReload(std::string("moved ") + canonical + " " + what, note);
    std::string where =
        target.perServer ? ("server profile '" + target.profile + "'") : "global list";
    msg = "moved " + canonical + " " + what + " in " + where + "; " + note;
    return true;
}

bool PackPriorityMod::commandReload(std::string& msg) { return requestHotReload("manual reload", msg); }

bool PackPriorityMod::commandApply(std::string& msg) {
    std::string note;
    bool        ok = forceLiveReload("manual apply", note);
    msg            = std::string(ok ? "(EXPERIMENTAL) live reload: " : "(EXPERIMENTAL) live reload refused: ")
                   + note;
    return ok;
}

// One-shot local-only live trial (EXPERIMENTAL, v0.3.x):
//  * Exact test: call ONLY the compiler-dispatched virtual
//    MinecraftGame::onActiveResourcePacksChanged(ResourcePackManager&)
//    (1-arg; LL 26.60.7 header virtual at line 1193) exactly once, on the
//    established client thread, in a world whose join started as local
//    singleplayer (join-time locality only; NOT proof of no later LAN
//    guests), after re-reading + re-validating config so pending
//    enabled-pack edits are in the resolved plan. Whether the virtual triggers any internal
//    recomposition at all is UNKNOWN — establishing that is the point of
//    the trial. IF the game recomposes as a result, the existing compose
//    hook observes/pins as usual; we never call _composeFullStack, the
//    2-arg non-virtual notify, repair steps, a second notify,
//    device-lost/atlas calls, patches, packets or graphics hooks.
//    (The 2-arg notify may run *inside* the virtual; we never invoke it.)
//  * Risks (user accepted: visual corruption/crash possible): purple/
//    invisible textures like the /ppo apply runs (rejoin restores via the
//    proven join-time path), or a crash inside the virtual. IF an async
//    recomposition follows, it is tick-driven and stalls while paused.
//    _finishReloadingResources firing is NOT completion (it runs
//    synchronously inside notify paths). A bounded read-only observation
//    ~15s later reports whether any compose was observed (correlation,
//    not causation); pinned-compose status and actual visuals are reported
//    separately, and visuals are NEVER claimed fixed.
//  * This only schedules; doExperimentTrial (client thread) re-proves the
//    gate, refreshes config (aborts on parse error), and validates
//    client/game/manager lifetime with no lock held during the call.
bool PackPriorityMod::commandTrialVirtualNotify(std::string& msg) {
    static constexpr const char* kTag = "(EXPERIMENTAL, LOCAL-WORLD ONLY)";
    // DISABLED (fail-closed): binary disassembly proved LL 26.60.7 headers
    // place ResourcePackListener at MinecraftGame+0xB0 instead of the real
    // +0xB8, so calling game->onActiveResourcePacksChanged(*mgr) invokes
    // LevelListener vtable slot 1 (0ms no-op + stack-corruption / /GS risk).
    if (!kExperimentTrialCommandEnabled) {
        msg = std::string(kTag)
            + " trial disabled due to proven 8-byte LL 26.60.7 MinecraftGame vtable ABI mismatch "
              "(+0xB0 LevelListener vs real +0xB8 ResourcePackListener); use /ppo tryfullrestack instead";
        return false;
    }
    try {
        TrialGateState st;
        long long      minInterval = 5000;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) {
                msg = std::string(kTag) + " trial refused: mod is not loaded";
                return false;
            }
            st.modLoaded       = mLoaded;
            st.modEnabled      = mPlan->cfg.enabled;
            st.safeMode        = mPlan->cfg.safeMode;
            st.hooksInstalled  = mHooksInstalled && mNotifyHookInstalled;
            st.hotFailed       = mHot.failed || mPlan->failed;
            st.hotInProgress   = mHot.inProgress;
            st.trialInProgress = mTrialInProgress;
            st.inWorld         = mInWorld;
            st.localWorld      = mPlan->localWorld;
            st.hasActivePacks  = !mPlan->resolved.active.empty();
            minInterval        = mHot.minIntervalMs;
            if (mTrialEverRan) {
                long long elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - mTrialLastRun
                    )
                        .count();
                st.cooldownActive = experimentTrialCooldownActive(elapsed, minInterval);
            }
            // Sibling exclusion: the reload-request trial owns the world.
            // Its slot mirrors the trial gate's "one at a time" rule; refuse
            // here with the same fail-closed wording.
            if (mReloadRequestInProgress) {
                try {
                    mSelf->getLogger().warn(
                        "hotreload: trial {} invoked: refused (an experimental reload-request trial is in progress)",
                        kExperimentTrialCommand
                    );
                } catch (...) {
                }
                msg = std::string(kTag)
                    + " trial refused: an experimental reload-request trial is in progress (one at a time)";
                return false;
            }
            std::string why;
            if (!experimentTrialScheduleAllowed(st, why)) {
                try {
                    mSelf->getLogger().warn("hotreload: trial {} invoked: refused ({})", kExperimentTrialCommand, why);
                } catch (...) {
                }
                msg = std::string(kTag) + " trial refused: " + why;
                return false;
            }
            // Claim the single trial slot HERE (schedule time, still under
            // lock) so a regular hot reload requested after this point sees
            // us and refuses, and vice versa. Cleared on every exit path.
            mTrialInProgress = true;
            mTrialLastRun    = std::chrono::steady_clock::now();
            mTrialEverRan    = true;
            mTrialSeq++; // observation token for this accepted trial
        }
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} invoked: scheduling on client thread (local singleplayer only)",
                kExperimentTrialCommand
            );
        } catch (...) {
        }
        try {
            ll::thread::ClientThreadExecutor::getDefault().execute([this] {
                try {
                    doExperimentTrial("manual trial");
                } catch (...) {
                }
            });
        } catch (std::exception const& e) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mTrialInProgress = false; // schedule failed: release the slot
            }
            msg = std::string(kTag) + " trial refused: cannot schedule (client thread unavailable: "
                + e.what() + ")";
            return false;
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mTrialInProgress = false; // schedule failed: release the slot
            }
            msg = std::string(kTag) + " trial refused: cannot schedule (client thread unavailable)";
            return false;
        }
        msg = std::string(kTag)
            + " trial scheduled: re-reads config, then calls virtual "
              "onActiveResourcePacksChanged(mgr) once in your local world. "
              "A read-only observation follows in ~15s (compose observed or not; "
              "never visual proof). Watch the log + status.json pinned state and "
              "report actual textures (visuals are NOT claimed fixed; rejoin restores).";
        return true;
    } catch (...) {
        msg = std::string(kTag) + " trial refused: internal error";
        return false;
    }
}

void PackPriorityMod::doExperimentTrial(std::string reason) {
    using clock = std::chrono::steady_clock;
    static constexpr const char* kTag = "(EXPERIMENTAL, LOCAL-WORLD ONLY)";
    auto msSince = [](auto a, auto b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };

    // --- (1) re-prove schedule gate; our slot was claimed at schedule time ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        if (!mTrialInProgress) {
            // Slot lost (exit-level abandon or schedule failure): fail closed.
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): refused (trial slot not held)", kExperimentTrialCommand, reason
                );
            } catch (...) {
            }
            return;
        }
        TrialGateState st;
        st.modLoaded      = mLoaded;
        st.modEnabled     = mPlan->cfg.enabled;
        st.safeMode       = mPlan->cfg.safeMode;
        st.hooksInstalled = mHooksInstalled && mNotifyHookInstalled;
        st.hotFailed      = mHot.failed || mPlan->failed;
        st.hotInProgress  = mHot.inProgress;
        // Slot is held by us (verified above): must not self-reject, and the
        // schedule-time cooldown claim stands (no re-check here).
        st.trialInProgress = false;
        st.cooldownActive  = false;
        st.inWorld         = mInWorld;
        st.localWorld      = mPlan->localWorld;
        st.hasActivePacks  = !mPlan->resolved.active.empty();
        // Sibling exclusion (a reload-request trial queued between our
        // schedule and this execution claimed the world): fail closed.
        if (mReloadRequestInProgress) {
            mTrialInProgress = false; // release the slot
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): refused (an experimental reload-request trial is in progress)",
                    kExperimentTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
        std::string why;
        if (!experimentTrialScheduleAllowed(st, why)) {
            mTrialInProgress = false; // release the slot
            try {
                mSelf->getLogger().warn("hotreload: trial {} ({}): refused ({})", kExperimentTrialCommand, reason, why);
            } catch (...) {
            }
            return;
        }
        // Slot stays held (mTrialLastRun/mTrialEverRan already set at schedule).
    }

    // --- (2) resolve live client objects (NO lock held) ---
    ::ClientInstance*      client = nullptr;
    ::ResourcePackManager* mgr    = nullptr;
    ::MinecraftGame*       game   = nullptr;
    bool                   hasPlayer = false;
    {
        try {
            auto ref = ll::service::getClientInstance();
            if (!ref.has_value()) throw std::runtime_error("no client instance");
            client = &ref.value();
            hasPlayer = (client->getLocalPlayer() != nullptr);
            mgr       = &client->getResourcePackManager();
            game      = &static_cast<::MinecraftGame&>(client->getMinecraftGame());
        } catch (std::exception const& e) {
            std::lock_guard<std::mutex> lock(mMutex);
            mTrialInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client objects unavailable ({})",
                    kExperimentTrialCommand,
                    reason,
                    e.what()
                );
            } catch (...) {
            }
            return;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mMutex);
            mTrialInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client objects unavailable (unknown error)",
                    kExperimentTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
        if (!client || !mgr || !game) {
            std::lock_guard<std::mutex> lock(mMutex);
            mTrialInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client/game/manager lifetime not established (fail closed)",
                    kExperimentTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
    }
    bool managerIsClient = isClientManager(mgr); // no lock held (read-only check)

    // --- (3) refresh + validate config, re-prove local world (brief lock) ---
    long long notifyBefore  = 0;
    long long composeBefore = 0;
    std::size_t active      = 0;
    std::string label;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        auto abortLocked = [this, &reason](std::string const& why) {
            mTrialInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted ({})", kExperimentTrialCommand, reason, why
                );
            } catch (...) {
            }
        };
        std::string err;
        bool parseOk = refreshPlanFromDiskLocked(err); // keeps old plan on failure
        if (!parseOk) {
            abortLocked(std::string("config invalid, keeping old plan: ") + err);
            return;
        }
        TrialGateState full;
        full.modLoaded       = mLoaded;
        full.modEnabled      = mPlan->cfg.enabled;
        full.safeMode        = mPlan->cfg.safeMode;
        full.hooksInstalled  = mHooksInstalled && mNotifyHookInstalled;
        full.hotFailed       = mHot.failed || mPlan->failed;
        full.hotInProgress   = mHot.inProgress;
        full.trialInProgress = false; // we hold the slot; must not self-reject
        full.cooldownActive  = false; // claimed at schedule; must not self-reject
        full.inWorld         = mInWorld;
        full.localWorld      = mPlan->localWorld;
        full.hasActivePacks  = !mPlan->resolved.active.empty();
        full.configParseOk   = true;
        full.hasLocalPlayer  = hasPlayer;
        full.managerIsClient = managerIsClient;
        std::string why;
        if (!experimentTrialAllowed(full, why)) {
            abortLocked(why);
            return;
        }
        notifyBefore  = mNotifyCount.load(std::memory_order_relaxed);
        composeBefore = mComposeCount.load(std::memory_order_relaxed);
        active        = mPlan->resolved.active.size();
        label         = mPlan->serverLabel;
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} ({}): plan refreshed from disk, active={} on '{}'; "
                "invoking virtual onActiveResourcePacksChanged(mgr) (1-arg, compiler-dispatched; "
                "whether it triggers anything internally is unknown)",
                kExperimentTrialCommand,
                reason,
                active,
                label
            );
        } catch (...) {
        }
    }

    // --- (4) the single virtual call (NO lock held, no other live methods) ---
    auto      tN = clock::now();
    bool      threw = false;
    std::string throwWhat;
    try {
        game->onActiveResourcePacksChanged(*mgr);
    } catch (std::exception const& e) {
        threw     = true;
        throwWhat = e.what();
    } catch (...) {
        threw     = true;
        throwWhat = "unknown error";
    }
    long long callMs      = msSince(tN, clock::now());
    long long notifyDelta = mNotifyCount.load(std::memory_order_relaxed) - notifyBefore;
    // NOTE: no synchronous compose delta is reported here: a same-instant
    // counter cannot establish later async behavior (oracle review). The
    // ~15s read-only observation is the only compose evidence collected.

    // --- (5) outcome: diagnostic only, never a visual-success claim (brief lock) ---
    // NOTE (oracle review): the counters below are same-instant values taken
    // the moment the virtual returns. A zero compose delta here establishes
    // NOTHING about later async behavior — the delayed read-only observation
    // (~15s) is the only compose evidence this trial collects, and even that
    // is correlation, not causation. No post-steps, no retries.
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mTrialInProgress = false;
        if (threw) {
            try {
                mSelf->getLogger().error(
                    "hotreload: trial {} ({}) {} virtual call THREW in {}ms: {} "
                    "(notifyDelta={} same-instant only); rejoin to restore via the join-time path",
                    kExperimentTrialCommand,
                    reason,
                    kTag,
                    callMs,
                    throwWhat,
                    notifyDelta
                );
            } catch (...) {
            }
            return;
        }
        long long const seq = mTrialSeq; // token for the delayed observation
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} ({}) {} virtual call returned in {}ms "
                "(notifyDelta={} same-instant only, active={}); DIAGNOSTIC ONLY, visuals NOT verified: "
                "whether the virtual triggers any async recomposition is unknown; "
                "a read-only observation follows in ~15s (compose observed or not, never visual proof); "
                "_finishReloadingResources firing is NOT completion proof; check status.json "
                "pinned state + report actual textures, rejoin to restore if purple/invisible",
                kExperimentTrialCommand,
                reason,
                kTag,
                callMs,
                notifyDelta,
                active
            );
        } catch (...) {
        }
        // Bounded read-only delayed observation on the client executor.
        // Pure reads (compose counter + pinned status under lock); no game
        // calls, no mHot touches, no retries. Tick-driven: fires late if
        // ticks stall (e.g. paused singleplayer); the observation itself
        // reports the wall-clock delay so a stall is visible, not silent.
        auto const callEnd = clock::now();
        try {
            ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                [this, seq, composeBefore, callEnd] {
                    try {
                        observeExperimentTrial(seq, composeBefore, callEnd);
                    } catch (...) {
                    }
                },
                std::chrono::milliseconds(15000)
            );
        } catch (...) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): could not schedule the 15s read-only observation "
                    "(diagnostic only; the trial itself already ran)",
                    kExperimentTrialCommand,
                    reason
                );
            } catch (...) {
            }
        }
    }
}

// Bounded read-only delayed observation for one trial (client thread).
// Compares the compose counter against the baseline recorded before the
// virtual call and reads the current pinned status. Never throws, never
// touches mHot or game objects, never schedules anything further.
void PackPriorityMod::observeExperimentTrial(
    long long                             seq,
    long long                             composeBefore,
    std::chrono::steady_clock::time_point callEnd
) {
    using clock = std::chrono::steady_clock;
    try {
        std::lock_guard<std::mutex> lock(mMutex);
        long long elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - callEnd).count();
        if (!mPlan) return;
        if (mTrialSeq != seq) {
            // A newer trial was accepted since: this observation no longer
            // belongs to the latest experiment. Say so, do nothing.
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: superseded by a newer trial; ignoring",
                    kExperimentTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        if (!mInWorld) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: skipped (world exited)",
                    kExperimentTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        long long   delta  = mComposeCount.load(std::memory_order_relaxed) - composeBefore;
        bool        pinned = mPlan->lastPinned;
        std::string strat  = mPlan->lastStrategyUsed;
        std::size_t active = mPlan->resolved.active.size();
        std::string label  = mPlan->serverLabel;
        if (delta > 0) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: compose OBSERVED after the virtual call "
                    "(composeDelta={} pinned={} strategy={} active={} on '{}'); correlation only — "
                    "NOT necessarily caused by the trial (server/join/other-mod restacks land here too) "
                    "and NOT visual proof; report actual textures",
                    kExperimentTrialCommand,
                    elapsedMs,
                    delta,
                    pinned,
                    strat,
                    active,
                    label
                );
            } catch (...) {
            }
        } else {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: NO compose observed after the virtual call "
                    "(composeDelta=0 pinned={} strategy={} active={} on '{}'; ticks may have stalled "
                    "while paused, delaying both the pipeline and this observation); the virtual may "
                    "not trigger recomposition — unknown; NOT visual proof either way",
                    kExperimentTrialCommand,
                    elapsedMs,
                    pinned,
                    strat,
                    active,
                    label
                );
            } catch (...) {
            }
        }
    } catch (...) {
    }
}

// Bounded one-shot local-only reload-request trial (EXPERIMENTAL):
//  * Exact test: call ONLY the compiler-dispatched virtual
//    ClientInstance::onRequestResourceReload() (0-arg; header-declared in
//    the LL 26.60.7 SDK header src-client/mc/client/game/ClientInstance.h at
//    line 1155 — a header declaration, NOT an independent verification of
//    the binary vtable ABI) exactly once, on the established client thread,
//    in a world whose join STARTED as local singleplayer, with a fresh
//    client + local player + client manager. "Local" proves join-time
//    locality only (isJoiningLocalServer snapshot); it does NOT prove no LAN
//    guests joined later. Whether the virtual triggers any internal reload
//    at all is UNKNOWN — establishing that (versus the tryvirtualnotify
//    control) is the point.
//    IF the game recomposes as a result, the existing compose hook
//    observes/pins as usual; we never call _composeFullStack, any notify,
//    repair steps, a second call, device-lost/atlas calls, patches, packets
//    or graphics hooks, and we never read/write config.json or touch packs
//    (the plan is compared as-is).
//  * Risks (user accepted: visual corruption/crash possible): purple/
//    invisible textures like the /ppo apply runs (rejoin restores via the
//    proven join-time path), or a crash inside the virtual. The surrounding
//    C++ try/catch catches C++ exceptions ONLY: a fail-fast crash
//    (stack-cookie /GS, access violation) CANNOT be caught and terminates
//    the process with no log line. A prior stack-cookie crash seen while
//    experimenting with this area has an UNCONFIRMED cause and NO proven
//    fix. IF an async recomposition follows,
//    it is tick-driven and stalls while paused. _finishReloadingResources
//    firing is NOT completion proof. A bounded read-only observation ~15s
//    later reports whether any compose was observed (correlation, not
//    causation); pinned-compose status and actual visuals are reported
//    separately, and visuals are NEVER claimed fixed. Default deferred
//    behavior is unchanged (this trial never arms mHot machinery).
//  * This only schedules; doReloadRequestTrial (client thread) re-proves the
//    gate and validates fresh client/player/manager lifetime with no PPO
//    mutex held across the virtual call.
bool PackPriorityMod::commandTrialReloadRequest(std::string& msg) {
    static constexpr const char* kTag = "(EXPERIMENTAL, LOCAL-WORLD ONLY)";
    // DISABLED pending ABI/lifecycle verification (oracle follow-up: binary
    // vtable unverified, executor lifecycle TOCTOU open). Guaranteed refusal
    // BEFORE any scheduling or game-object access, so the body below is
    // unreachable even if a call site were re-added without removing this.
    if (!kReloadRequestTrialCommandEnabled) {
        msg = std::string(kTag)
            + " trial disabled pending ABI/lifecycle verification (not runnable; "
              "see README — do not re-register until the binary vtable ABI and "
              "the gate-to-call lifecycle are independently verified)";
        return false;
    }
    try {
        ReloadRequestGateState st;
        long long              minInterval = 5000;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) {
                msg = std::string(kTag) + " trial refused: mod is not loaded";
                return false;
            }
            st.modLoaded        = mLoaded;
            st.modEnabled       = mPlan->cfg.enabled;
            st.safeMode         = mPlan->cfg.safeMode;
            st.hooksInstalled   = mHooksInstalled && mNotifyHookInstalled;
            st.hotFailed        = mHot.failed || mPlan->failed;
            st.hotInProgress    = mHot.inProgress;
            st.trialInProgress  = mTrialInProgress;
            st.reloadInProgress = mReloadRequestInProgress;
            st.cooldownActive   = false; // set below when applicable
            st.probeActive      = mProbeInProgress;
            st.inWorld          = mInWorld;
            st.localWorld       = mPlan->localWorld;
            st.hasActivePacks   = !mPlan->resolved.active.empty();
            minInterval         = mHot.minIntervalMs;
            if (mReloadRequestEverRan) {
                long long elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - mReloadRequestLastRun
                    )
                        .count();
                st.cooldownActive = reloadRequestCooldownActive(elapsed, minInterval);
            }
            std::string why;
            if (!reloadRequestScheduleAllowed(st, why)) {
                try {
                    mSelf->getLogger().warn(
                        "hotreload: trial {} invoked: refused ({})", kReloadRequestTrialCommand, why
                    );
                } catch (...) {
                }
                msg = std::string(kTag) + " trial refused: " + why;
                return false;
            }
            // Claim the single reload-request slot HERE (schedule time, still
            // under lock) so a live reload or the sibling trial requested
            // after this point sees us and refuses, and vice versa. Cleared
            // on every exit path.
            mReloadRequestInProgress = true;
            mReloadRequestLastRun    = std::chrono::steady_clock::now();
            mReloadRequestEverRan    = true;
            mReloadRequestSeq++; // observation token for this accepted trial
        }
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} invoked: scheduling on client thread (local singleplayer only)",
                kReloadRequestTrialCommand
            );
        } catch (...) {
        }
        try {
            ll::thread::ClientThreadExecutor::getDefault().execute([this] {
                try {
                    doReloadRequestTrial("manual trial");
                } catch (...) {
                }
            });
        } catch (std::exception const& e) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mReloadRequestInProgress = false; // schedule failed: release the slot
            }
            msg = std::string(kTag) + " trial refused: cannot schedule (client thread unavailable: "
                + e.what() + ")";
            return false;
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mReloadRequestInProgress = false; // schedule failed: release the slot
            }
            msg = std::string(kTag) + " trial refused: cannot schedule (client thread unavailable)";
            return false;
        }
        msg = std::string(kTag)
            + " trial scheduled: calls virtual onRequestResourceReload() once on your local "
              "client (no config/pack changes). "
              "A read-only observation follows in ~15s (compose observed or not; "
              "never visual proof). Watch the log + status.json pinned state and "
              "report actual textures (visuals are NOT claimed fixed; rejoin restores).";
        return true;
    } catch (...) {
        msg = std::string(kTag) + " trial refused: internal error";
        return false;
    }
}

void PackPriorityMod::doReloadRequestTrial(std::string reason) {
    using clock = std::chrono::steady_clock;
    static constexpr const char* kTag = "(EXPERIMENTAL, LOCAL-WORLD ONLY)";
    auto msSince = [](auto a, auto b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };

    // --- (1) re-prove schedule gate; our slot was claimed at schedule time ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        if (!mReloadRequestInProgress) {
            // Slot lost (exit-level abandon or schedule failure): fail closed.
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): refused (trial slot not held)", kReloadRequestTrialCommand, reason
                );
            } catch (...) {
            }
            return;
        }
        ReloadRequestGateState st;
        st.modLoaded        = mLoaded;
        st.modEnabled       = mPlan->cfg.enabled;
        st.safeMode         = mPlan->cfg.safeMode;
        st.hooksInstalled   = mHooksInstalled && mNotifyHookInstalled;
        st.hotFailed        = mHot.failed || mPlan->failed;
        st.hotInProgress    = mHot.inProgress;
        st.trialInProgress  = mTrialInProgress;
        // Slot is held by us (verified above): must not self-reject, and the
        // schedule-time cooldown claim stands (no re-check here).
        st.reloadInProgress = false;
        st.cooldownActive   = false;
        st.probeActive      = mProbeInProgress; // a probe queued after our schedule still refuses us
        st.inWorld          = mInWorld;
        st.localWorld       = mPlan->localWorld;
        st.hasActivePacks   = !mPlan->resolved.active.empty();
        std::string why;
        if (!reloadRequestScheduleAllowed(st, why)) {
            mReloadRequestInProgress = false; // release the slot
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): refused ({})", kReloadRequestTrialCommand, reason, why
                );
            } catch (...) {
            }
            return;
        }
        // Slot stays held (mReloadRequestLastRun/mReloadRequestEverRan already set at schedule).
    }

    // --- (2) resolve live client objects (NO lock held, no config I/O) ---
    ::ClientInstance* client    = nullptr;
    bool              hasPlayer = false;
    {
        try {
            auto ref = ll::service::getClientInstance();
            if (!ref.has_value()) throw std::runtime_error("no client instance");
            client    = &ref.value();
            hasPlayer = (client->getLocalPlayer() != nullptr);
        } catch (std::exception const& e) {
            std::lock_guard<std::mutex> lock(mMutex);
            mReloadRequestInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client unavailable ({})",
                    kReloadRequestTrialCommand,
                    reason,
                    e.what()
                );
            } catch (...) {
            }
            return;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mMutex);
            mReloadRequestInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client unavailable (unknown error)",
                    kReloadRequestTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
        if (!client) {
            std::lock_guard<std::mutex> lock(mMutex);
            mReloadRequestInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client lifetime not established (fail closed)",
                    kReloadRequestTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
    }
    // Fresh client-manager check (no lock held, read-only). A null or
    // non-client manager fails closed in step (3).
    ::ResourcePackManager const* mgrSnapshot = nullptr;
    try {
        mgrSnapshot = &client->getResourcePackManager();
    } catch (...) {
        mgrSnapshot = nullptr;
    }
    bool managerIsClient = isClientManager(mgrSnapshot); // no lock held (read-only check)

    // --- (3) re-prove full gate (brief lock; no config re-read by design) ---
    long long notifyBefore  = 0;
    long long composeBefore = 0;
    std::size_t active      = 0;
    std::string label;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        auto abortLocked = [this, &reason](std::string const& why) {
            mReloadRequestInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted ({})", kReloadRequestTrialCommand, reason, why
                );
            } catch (...) {
            }
        };
        ReloadRequestGateState full;
        full.modLoaded        = mLoaded;
        full.modEnabled       = mPlan->cfg.enabled;
        full.safeMode         = mPlan->cfg.safeMode;
        full.hooksInstalled   = mHooksInstalled && mNotifyHookInstalled;
        full.hotFailed        = mHot.failed || mPlan->failed;
        full.hotInProgress    = mHot.inProgress;
        full.trialInProgress  = mTrialInProgress;
        full.reloadInProgress = false; // we hold the slot; must not self-reject
        full.cooldownActive   = false; // claimed at schedule; must not self-reject
        full.probeActive      = mProbeInProgress;
        full.inWorld          = mInWorld;
        full.localWorld       = mPlan->localWorld;
        full.hasActivePacks   = !mPlan->resolved.active.empty();
        full.hasLocalPlayer   = hasPlayer;
        full.managerIsClient  = managerIsClient;
        std::string why;
        if (!reloadRequestAllowed(full, why)) {
            abortLocked(why);
            return;
        }
        notifyBefore  = mNotifyCount.load(std::memory_order_relaxed);
        composeBefore = mComposeCount.load(std::memory_order_relaxed);
        active        = mPlan->resolved.active.size();
        label         = mPlan->serverLabel;
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} ({}): plan used as-is (no config/pack changes), active={} on '{}'; "
                "invoking virtual onRequestResourceReload() (0-arg, compiler-dispatched; "
                "whether it triggers anything internally is unknown)",
                kReloadRequestTrialCommand,
                reason,
                active,
                label
            );
        } catch (...) {
        }
    }

    // --- (4) the single virtual call (NO lock held, no other live calls) ---
    // Honesty note: the try/catch below catches ONLY C++ exceptions. Fail-fast
    // terminations — stack-cookie (/GS) failures, access violations, and any
    // other non-C++-exception crash — CANNOT be caught; the process terminates
    // and no log line is produced. The prior stack-cookie crash in this area
    // is exactly in that uncatchable class (cause unconfirmed, no proven fix).
    auto      tN = clock::now();
    bool      threw = false;
    std::string throwWhat;
    try {
        client->onRequestResourceReload();
    } catch (std::exception const& e) {
        threw     = true;
        throwWhat = e.what();
    } catch (...) {
        threw     = true;
        throwWhat = "unknown error";
    }
    long long callMs      = msSince(tN, clock::now());
    long long notifyDelta = mNotifyCount.load(std::memory_order_relaxed) - notifyBefore;
    // NOTE: no synchronous compose delta is reported here: a same-instant
    // counter cannot establish later async behavior. The ~15s read-only
    // observation is the only compose evidence collected.

    // --- (5) outcome: diagnostic only, never a visual-success claim (brief lock) ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mReloadRequestInProgress = false;
        if (threw) {
            try {
                mSelf->getLogger().error(
                    "hotreload: trial {} ({}) {} virtual call THREW in {}ms: {} "
                    "(notifyDelta={} same-instant only); rejoin to restore via the join-time path",
                    kReloadRequestTrialCommand,
                    reason,
                    kTag,
                    callMs,
                    throwWhat,
                    notifyDelta
                );
            } catch (...) {
            }
            return;
        }
        long long const seq = mReloadRequestSeq; // token for the delayed observation
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} ({}) {} virtual call returned in {}ms "
                "(notifyDelta={} same-instant only, active={}); DIAGNOSTIC ONLY, visuals NOT verified: "
                "whether the virtual triggers any async recomposition is unknown; "
                "a read-only observation follows in ~15s (compose observed or not, never visual proof); "
                "_finishReloadingResources firing is NOT completion proof; check status.json "
                "pinned state + report actual textures, rejoin to restore if purple/invisible",
                kReloadRequestTrialCommand,
                reason,
                kTag,
                callMs,
                notifyDelta,
                active
            );
        } catch (...) {
        }
        // Bounded read-only delayed observation on the client executor.
        // Pure reads (compose counter + pinned status under lock); no game
        // calls, no mHot touches, no retries. Tick-driven: fires late if
        // ticks stall (e.g. paused singleplayer); the observation itself
        // reports the wall-clock delay so a stall is visible, not silent.
        // The returned handle is retained so disable()/exit can cancel a
        // still-queued observation (invalidation beyond the seq token).
        auto const callEnd = clock::now();
        try {
            mReloadRequestObsHandle =
                ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                    [this, seq, composeBefore, callEnd] {
                        try {
                            observeReloadRequestTrial(seq, composeBefore, callEnd);
                        } catch (...) {
                        }
                    },
                    std::chrono::milliseconds(15000)
                );
        } catch (...) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): could not schedule the 15s read-only observation "
                    "(diagnostic only; the trial itself already ran)",
                    kReloadRequestTrialCommand,
                    reason
                );
            } catch (...) {
            }
        }
    }
}

// Bounded read-only delayed observation for one reload-request trial
// (client thread). Compares the compose counter against the baseline
// recorded before the virtual call and reads the current pinned status.
// Never throws, never touches mHot or game objects, never schedules
// anything further.
void PackPriorityMod::observeReloadRequestTrial(
    long long                             seq,
    long long                             composeBefore,
    std::chrono::steady_clock::time_point callEnd
) {
    using clock = std::chrono::steady_clock;
    try {
        std::lock_guard<std::mutex> lock(mMutex);
        // This observation is firing: drop our cancel handle (the queue's own
        // reference drove this call; nothing left to cancel).
        mReloadRequestObsHandle.reset();
        long long elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - callEnd).count();
        if (!mPlan) return;
        if (mReloadRequestSeq != seq) {
            // A newer trial was accepted since: this observation no longer
            // belongs to the latest experiment. Say so, do nothing.
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: superseded by a newer trial; ignoring",
                    kReloadRequestTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        if (!mInWorld) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: skipped (world exited)",
                    kReloadRequestTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        long long   delta  = mComposeCount.load(std::memory_order_relaxed) - composeBefore;
        bool        pinned = mPlan->lastPinned;
        std::string strat  = mPlan->lastStrategyUsed;
        std::size_t active = mPlan->resolved.active.size();
        std::string label  = mPlan->serverLabel;
        if (delta > 0) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: compose OBSERVED after the virtual call "
                    "(composeDelta={} pinned={} strategy={} active={} on '{}'); correlation only — "
                    "NOT necessarily caused by the trial (server/join/other-mod restacks land here too) "
                    "and NOT visual proof; report actual textures",
                    kReloadRequestTrialCommand,
                    elapsedMs,
                    delta,
                    pinned,
                    strat,
                    active,
                    label
                );
            } catch (...) {
            }
        } else {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: NO compose observed after the virtual call "
                    "(composeDelta=0 pinned={} strategy={} active={} on '{}'; ticks may have stalled "
                    "while paused, delaying both the pipeline and this observation); the virtual may "
                    "not trigger recomposition — unknown; NOT visual proof either way",
                    kReloadRequestTrialCommand,
                    elapsedMs,
                    pinned,
                    strat,
                    active,
                    label
                );
            } catch (...) {
            }
        }
    } catch (...) {
    }
}

bool PackPriorityMod::commandRescan(std::string& msg) {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) {
            msg = "mod is not loaded";
            return false;
        }
        if (!mHot.allowRescan) {
            msg = "rescan is disabled (hotReload.allowRescan=false)";
            return false;
        }
        if (!mPlan->cfg.enabled) {
            msg = "mod is disabled (enabled=false); not rescanning";
            return false;
        }
        if (!mInWorld) {
            msg = "join a world or server first";
            return false;
        }
        // From here on, every import in this session keeps staged dirs:
        // removed packs stay on disk until the next startup.
        mDeferDeletions = true;
    }
    {
        std::lock_guard<std::mutex> lock(mMutex);
        std::string err;
        if (!refreshPlanFromDiskLocked(err)) {
            msg = "rescan: keeping old plan: " + err;
            return false;
        }
    }
    flushPendingStatus();
    try {
        auto ref = ll::service::getClientInstance();
        if (!ref.has_value()) throw std::runtime_error("no client instance");
        ref.value().getResourcePackRepository().refreshPacks();
        try {
            mSelf->getLogger().info("hotreload: resource pack repository refreshed");
        } catch (...) {
        }
    } catch (std::exception const& e) {
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mHot.lastError = std::string("refreshPacks failed: ") + e.what();
            pending        = prepareStatusLocked();
        }
        flushStatusWrite(pending);
        msg = "rescan: staged packs updated but refreshPacks failed; run /ppo reload manually";
        return false;
    } catch (...) {
        msg = "rescan: staged packs updated but refreshPacks failed; run /ppo reload manually";
        return false;
    }
    std::string note;
    requestHotReload("rescan", note);
    msg = "rescan done (new/changed packs staged; removed packs stay on disk until restart); " + note;
    return true;
}

// One-shot local-only full-restack trial (EXPERIMENTAL, core/FullRestackTrial.h):
//  * Re-reads config on the client thread, then invokes
//    ResourcePackManager::_composeFullStack() ONCE with a thread-local scoped
//    bypass of MinecraftGame::$isInGame() strictly inside
//    MinecraftGame::$onFullPackStackInvalid().
//  * Preserves vanilla's mSupportsCancel == 1 guard, pending task-group
//    cancellation, mFullStack update under mFullStackAccess (our compose hook
//    pins the refreshed plan), and vanilla's real +0xB8 listener notification
//    -> _onActiveResourcePacksChanged(mgr, true) with isInGame() restored.
//  * No repair steps, no post-steps, no patches, no changes to deferred mode.
bool PackPriorityMod::commandTrialFullRestack(std::string& msg, bool allowRemote, bool external) {
    const char* const kTag =
        allowRemote ? "(EXPERIMENTAL, REMOTE OPT-IN)" : "(EXPERIMENTAL, LOCAL-WORLD ONLY)";
    try {
        FullRestackGateState st;
        long long            minInterval = 5000;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) {
                msg = std::string(kTag) + " trial refused: mod is not loaded";
                return false;
            }
            if (external && (!mPlan->cfg.hotReload.allowExternalRestack || allowRemote)) {
                msg = "external restack is disabled or remote was requested";
                return false;
            }
            st.modLoaded            = mLoaded;
            st.modEnabled           = mPlan->cfg.enabled;
            st.safeMode             = mPlan->cfg.safeMode;
            st.hooksInstalled       = mHooksInstalled && mNotifyHookInstalled && mRestackBypassHooksInstalled;
            st.hotFailed            = mHot.failed || mPlan->failed;
            st.hotInProgress        = mHot.inProgress;
            st.otherTrialInProgress = mTrialInProgress || mReloadRequestInProgress;
            st.restackInProgress    = mFullRestackInProgress;
            st.probeActive          = mProbeInProgress;
            st.inWorld              = mInWorld;
            st.localWorld           = mPlan->localWorld;
            st.allowRemote          = allowRemote;
            minInterval             = mHot.minIntervalMs;
            if (mFullRestackEverRan) {
                long long elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - mFullRestackLastRun
                    )
                        .count();
                st.cooldownActive = fullRestackCooldownActive(elapsed, minInterval);
            }
            std::string why;
            if (!fullRestackScheduleAllowed(st, why)) {
                try {
                    mSelf->getLogger().warn(
                        "hotreload: trial {} invoked: refused ({})", kFullRestackTrialCommand, why
                    );
                } catch (...) {
                }
                msg = std::string(kTag) + " trial refused: " + why;
                return false;
            }
            mFullRestackInProgress = true;
            mFullRestackLastRun    = std::chrono::steady_clock::now();
            mFullRestackEverRan    = true;
            mFullRestackSeq++;
        }
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} invoked: scheduling on client thread ({})",
                kFullRestackTrialCommand,
                allowRemote ? "remote opt-in" : "local singleplayer only"
            );
        } catch (...) {
        }
        try {
            ll::thread::ClientThreadExecutor::getDefault().execute([this, allowRemote, external] {
                try {
                    doFullRestackTrial(
                        allowRemote ? "manual trial (remote)" : "manual trial",
                        allowRemote, external
                    );
                } catch (...) {
                }
            });
        } catch (std::exception const& e) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mFullRestackInProgress = false;
            }
            msg = std::string(kTag) + " trial refused: cannot schedule (client thread unavailable: "
                + e.what() + ")";
            return false;
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mMutex);
                mFullRestackInProgress = false;
            }
            msg = std::string(kTag) + " trial refused: cannot schedule (client thread unavailable)";
            return false;
        }
        msg = std::string(kTag)
            + " trial scheduled: refreshes config, then runs ResourcePackManager::_composeFullStack() once "
              "with a scoped isInGame() bypass inside onFullPackStackInvalid() (no extra post-steps). "
              "Watch the log, run /ppo probeassets to verify loader state, and report actual visuals "
              "(rejoin restores if corrupted).";
        return true;
    } catch (...) {
        msg = std::string(kTag) + " trial refused: internal error";
        return false;
    }
}

void PackPriorityMod::doFullRestackTrial(std::string reason, bool allowRemote, bool external) {
    using clock = std::chrono::steady_clock;
    const char* const kTag =
        allowRemote ? "(EXPERIMENTAL, REMOTE OPT-IN)" : "(EXPERIMENTAL, LOCAL-WORLD ONLY)";
    auto msSince = [](auto a, auto b) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(b - a).count();
    };

    // --- (1) re-prove schedule gate; slot was claimed at schedule time ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        if (!mFullRestackInProgress) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): refused (trial slot not held)", kFullRestackTrialCommand, reason
                );
            } catch (...) {
            }
            return;
        }
        FullRestackGateState st;
        st.modLoaded            = mLoaded;
        st.modEnabled           = mPlan->cfg.enabled;
        st.safeMode             = mPlan->cfg.safeMode;
        st.hooksInstalled       = mHooksInstalled && mNotifyHookInstalled && mRestackBypassHooksInstalled;
        st.hotFailed            = mHot.failed || mPlan->failed;
        st.hotInProgress        = mHot.inProgress;
        st.otherTrialInProgress = mTrialInProgress || mReloadRequestInProgress;
        st.restackInProgress    = false; // we hold the slot
        st.cooldownActive       = false; // claimed at schedule
        st.probeActive          = mProbeInProgress;
        st.inWorld              = mInWorld;
        st.localWorld           = mPlan->localWorld;
        st.allowRemote          = allowRemote;
        std::string why;
        if (!fullRestackScheduleAllowed(st, why)) {
            mFullRestackInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): refused ({})", kFullRestackTrialCommand, reason, why
                );
            } catch (...) {
            }
            return;
        }
    }

    // --- (2) resolve live client objects (NO lock held) ---
    ::ClientInstance*      client    = nullptr;
    ::ResourcePackManager* mgr       = nullptr;
    ::MinecraftGame*       game      = nullptr;
    bool                   hasPlayer = false;
    {
        try {
            auto ref = ll::service::getClientInstance();
            if (!ref.has_value()) throw std::runtime_error("no client instance");
            client    = &ref.value();
            hasPlayer = (client->getLocalPlayer() != nullptr);
            mgr       = &client->getResourcePackManager();
            game      = &static_cast<::MinecraftGame&>(client->getMinecraftGame());
        } catch (std::exception const& e) {
            std::lock_guard<std::mutex> lock(mMutex);
            mFullRestackInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client objects unavailable ({})",
                    kFullRestackTrialCommand,
                    reason,
                    e.what()
                );
            } catch (...) {
            }
            return;
        } catch (...) {
            std::lock_guard<std::mutex> lock(mMutex);
            mFullRestackInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client objects unavailable (unknown error)",
                    kFullRestackTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
        if (!client || !mgr || !game) {
            std::lock_guard<std::mutex> lock(mMutex);
            mFullRestackInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted, client/game/manager lifetime not established",
                    kFullRestackTrialCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
    }
    bool managerIsClient = isClientManager(mgr);

    // --- (3) refresh + validate config, re-prove full gate (brief lock) ---
    long long   composeBefore = 0;
    long long   notifyBefore  = 0;
    long long   finishBefore  = 0;
    std::size_t active        = 0;
    std::string label;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        auto abortLocked = [this, &reason](std::string const& why) {
            mFullRestackInProgress = false;
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): aborted ({})", kFullRestackTrialCommand, reason, why
                );
            } catch (...) {
            }
        };
        std::string err;
        bool        parseOk = refreshPlanFromDiskLocked(err);
        if (!parseOk) {
            abortLocked(std::string("config invalid, keeping old plan: ") + err);
            return;
        }
        if (external && !mPlan->cfg.hotReload.allowExternalRestack) {
            abortLocked("external restack is disabled");
            return;
        }
        FullRestackGateState full;
        full.modLoaded            = mLoaded;
        full.modEnabled           = mPlan->cfg.enabled;
        full.safeMode             = mPlan->cfg.safeMode;
        full.hooksInstalled       = mHooksInstalled && mNotifyHookInstalled && mRestackBypassHooksInstalled;
        full.hotFailed            = mHot.failed || mPlan->failed;
        full.hotInProgress        = mHot.inProgress;
        full.otherTrialInProgress = mTrialInProgress || mReloadRequestInProgress;
        full.restackInProgress    = false;
        full.cooldownActive       = false;
        full.probeActive          = mProbeInProgress;
        full.inWorld              = mInWorld;
        full.localWorld           = mPlan->localWorld;
        full.allowRemote          = allowRemote;
        full.configParseOk        = true;
        full.hasLocalPlayer       = hasPlayer;
        full.managerIsClient      = managerIsClient;
        std::string why;
        if (!fullRestackAllowed(full, why)) {
            abortLocked(why);
            return;
        }
        composeBefore = mComposeCount.load(std::memory_order_relaxed);
        notifyBefore  = mNotifyCount.load(std::memory_order_relaxed);
        finishBefore  = mFinishReloadCount.load(std::memory_order_relaxed);
        active        = mPlan->resolved.active.size();
        label         = mPlan->serverLabel;
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} ({}): plan refreshed from disk, active={} on '{}'; "
                "invoking ResourcePackManager::_composeFullStack() with scoped $isInGame bypass "
                "inside $onFullPackStackInvalid",
                kFullRestackTrialCommand,
                reason,
                active,
                label
            );
        } catch (...) {
        }
    }
    flushPendingStatus();

    // --- (4) the single _composeFullStack() call (NO lock held, RAII TLS guard) ---
    auto        tN    = clock::now();
    bool        threw = false;
    std::string throwWhat;
    FullRestackTlsState snap{};
    {
        struct FullRestackScopeGuard {
            FullRestackTlsState prev{};
            explicit FullRestackScopeGuard(::MinecraftGame const* g) : prev(gFullRestackTls) {
                gFullRestackTls                = FullRestackTlsState{};
                gFullRestackTls.targetGameAddr = reinterpret_cast<std::uintptr_t>(g);
            }
            ~FullRestackScopeGuard() { gFullRestackTls = prev; }
        } scope(game);
        try {
            mgr->_composeFullStack();
        } catch (std::exception const& e) {
            threw     = true;
            throwWhat = e.what();
        } catch (...) {
            threw     = true;
            throwWhat = "unknown error";
        }
        snap = gFullRestackTls;
    }
    long long const callMs       = msSince(tN, clock::now());
    long long const composeDelta = mComposeCount.load(std::memory_order_relaxed) - composeBefore;
    long long const notifyDelta  = mNotifyCount.load(std::memory_order_relaxed) - notifyBefore;
    long long const finishDelta  = mFinishReloadCount.load(std::memory_order_relaxed) - finishBefore;

    // --- (5) outcome + delayed read-only observation (brief lock) ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mFullRestackInProgress = false;
        bool const        pinned = mPlan ? mPlan->lastPinned : false;
        std::string const strat  = mPlan ? mPlan->lastStrategyUsed : std::string("none");
        if (threw) {
            try {
                mSelf->getLogger().error(
                    "hotreload: trial {} ({}) {} _composeFullStack THREW in {}ms: {} "
                    "(invalidCalls={} invalidRes={} thisDelta=0x{:X} isInGameBypass={} "
                    "composeDelta={} notifyDelta={} finishDelta={}); rejoin to restore",
                    kFullRestackTrialCommand,
                    reason,
                    kTag,
                    callMs,
                    throwWhat,
                    snap.invalidCalls,
                    snap.lastInvalidResult,
                    snap.lastInvalidThisDelta >= 0 ? static_cast<unsigned long long>(snap.lastInvalidThisDelta) : 0ULL,
                    snap.isInGameBypasses,
                    composeDelta,
                    notifyDelta,
                    finishDelta
                );
            } catch (...) {
            }
            return;
        }
        long long const seq = mFullRestackSeq;
        if (mFullRestackObsHandle) {
            try {
                mFullRestackObsHandle->cancel();
            } catch (...) {
            }
            mFullRestackObsHandle.reset();
        }
        if (mFullRestackSkinHandle) {
            try {
                mFullRestackSkinHandle->cancel();
            } catch (...) {
            }
            mFullRestackSkinHandle.reset();
        }
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} ({}) {} _composeFullStack returned in {}ms "
                "(invalidCalls={} invalidRes={} thisDelta=0x{:X} isInGameBypass={} "
                "composeDelta={} notifyDelta={} finishDelta={} pinned={} strategy={} active={}); "
                "run /ppo probeassets to check loader state and report actual visuals; "
                "read-only observation follows in ~15s",
                kFullRestackTrialCommand,
                reason,
                kTag,
                callMs,
                snap.invalidCalls,
                snap.lastInvalidResult,
                snap.lastInvalidThisDelta >= 0 ? static_cast<unsigned long long>(snap.lastInvalidThisDelta) : 0ULL,
                snap.isInGameBypasses,
                composeDelta,
                notifyDelta,
                finishDelta,
                pinned,
                strat,
                active
            );
        } catch (...) {
        }
        auto const      callEnd          = clock::now();
        long long const composeAfterSync = mComposeCount.load(std::memory_order_relaxed);
        if (snap.lastInvalidResult) {
            try {
                mFullRestackSkinHandle = ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                    [this, seq, callEnd, composeAfterSync, allowRemote] {
                        try {
                            pollFullRestackPostReload(
                                seq, callEnd, composeAfterSync, allowRemote, false
                            );
                        } catch (...) {
                        }
                    },
                    std::chrono::milliseconds(100)
                );
            } catch (...) {
                try {
                    mSelf->getLogger().warn(
                        "hotreload: trial {} ({}): could not schedule post-reload poller",
                        kFullRestackTrialCommand,
                        reason
                    );
                } catch (...) {
                }
            }
        }
        try {
            mFullRestackObsHandle = ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                [this, seq, composeBefore, notifyBefore, finishBefore, callEnd] {
                    try {
                        observeFullRestackTrial(seq, composeBefore, notifyBefore, finishBefore, callEnd);
                    } catch (...) {
                    }
                },
                std::chrono::milliseconds(15000)
            );
        } catch (...) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} ({}): could not schedule 15s read-only observation",
                    kFullRestackTrialCommand,
                    reason
                );
            } catch (...) {
            }
        }
    }
}

void PackPriorityMod::pollFullRestackPostReload(
    long long                             seq,
    std::chrono::steady_clock::time_point callEnd,
    long long                             composeAfterSync,
    bool                                  allowRemote,
    bool                                  sawAsyncCompose
) {
    using clock = std::chrono::steady_clock;
    static constexpr long long kPollIntervalMs  = 100;
    static constexpr long long kSettleAfterMs   = 100;
    static constexpr long long kFallbackLimitMs = 6000;

    long long const elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - callEnd).count();
    bool const asyncObserved =
        sawAsyncCompose || (mComposeCount.load(std::memory_order_relaxed) > composeAfterSync);

    char const* triggerReason = nullptr;
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        if (mFullRestackSeq != seq) return;
        mFullRestackSkinHandle.reset();
        if (!mInWorld || (!allowRemote && !mPlan->localWorld) || mHot.failed || mPlan->failed) {
            return;
        }
        if (sawAsyncCompose) {
            triggerReason = "async-compose";
        } else if (asyncObserved) {
            // Async compose3 just landed; wait one short settle tick before
            // re-resolving block UVs, rebuilding chunks, and reloading skin.
            try {
                mFullRestackSkinHandle = ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                    [this, seq, callEnd, composeAfterSync, allowRemote] {
                        try {
                            pollFullRestackPostReload(
                                seq, callEnd, composeAfterSync, allowRemote, true
                            );
                        } catch (...) {
                        }
                    },
                    std::chrono::milliseconds(kSettleAfterMs)
                );
            } catch (...) {
                triggerReason = "async-compose-immediate";
            }
            if (!triggerReason) return;
        } else if (elapsedMs >= kFallbackLimitMs) {
            triggerReason = "fallback-6000ms";
        } else {
            try {
                mFullRestackSkinHandle = ll::thread::ClientThreadExecutor::getDefault().executeAfter(
                    [this, seq, callEnd, composeAfterSync, allowRemote] {
                        try {
                            pollFullRestackPostReload(
                                seq, callEnd, composeAfterSync, allowRemote, false
                            );
                        } catch (...) {
                        }
                    },
                    std::chrono::milliseconds(kPollIntervalMs)
                );
            } catch (...) {
                triggerReason = "poll-reschedule-failed";
            }
            if (!triggerReason) return;
        }
    }
    runFullRestackSkinReload(seq, callEnd, allowRemote, triggerReason);
}

void PackPriorityMod::runFullRestackSkinReload(
    long long                             seq,
    std::chrono::steady_clock::time_point callEnd,
    bool                                  allowRemote,
    char const*                           triggerReason
) {
    using clock = std::chrono::steady_clock;
    long long const elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - callEnd).count();
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        if (mFullRestackSeq != seq) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} skinReload +{}ms: superseded; ignoring",
                    kFullRestackTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        mFullRestackSkinHandle.reset();
        if (!mInWorld || (!allowRemote && !mPlan->localWorld) || mHot.failed || mPlan->failed) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} skinReload +{}ms: skipped (inWorld={} local={} allowRemote={})",
                    kFullRestackTrialCommand,
                    elapsedMs,
                    mInWorld,
                    mPlan->localWorld,
                    allowRemote
                );
            } catch (...) {
            }
            return;
        }
    }

    // Resolve fresh client + local player on client thread with NO PPO mutex held.
    ::ClientInstance* client = nullptr;
    try {
        auto ref = ll::service::getClientInstance();
        if (!ref.has_value() || !ref.value().getLocalPlayer()) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: trial {} skinReload +{}ms: aborted (no client/local player)",
                    kFullRestackTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        client = &ref.value();
    } catch (...) {
        return;
    }

    // Step 1: Re-resolve BlockGraphics UV table against the rebuilt terrain
    // atlas, then mark all render chunks dirty so terrain meshes pick up the
    // updated UVs when switching between packs with different atlas layouts
    // (e.g. fatcat <-> prism-16x-121).
    {
        auto const  tBlock = clock::now();
        bool        blockOk = false;
        std::string blockNote;
        try {
            ::ClientLevel* lvl = client->getLevel();
            if (!lvl) {
                blockNote = "no client level";
            } else {
                ::LevelData const&         levelData  = lvl->getLevelData();
                ::ExperimentStorage const& expStorage = raw(levelData.mExperiments);
                std::size_t const          expCount   = raw(expStorage.mExperimentData).size();
                if (expCount > 512) {
                    blockNote = "unexpected mExperimentData size=" + std::to_string(expCount);
                } else {
                    static_assert(sizeof(::Experiments) == sizeof(::ExperimentStorage));
                    auto const& experiments = static_cast<::Experiments const&>(expStorage);
                    ::BlockGraphics::reloadBlockTextures(client->getResourcePackManager(), experiments);
                    blockOk   = true;
                    blockNote = "expCount=" + std::to_string(expCount);
                }
            }
        } catch (std::exception const& e) {
            blockNote = std::string("THREW: ") + e.what();
        } catch (...) {
            blockNote = "THREW: unknown error";
        }
        long long const blockMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - tBlock).count();

        auto const  tChunk = clock::now();
        bool        chunkOk = false;
        std::string chunkNote;
        try {
            if (::LevelRenderer* lr = client->getLevelRenderer()) {
                lr->rebuildAllRenderChunkGeometry();
                chunkOk   = true;
                chunkNote = "ok";
            } else {
                chunkNote = "no level renderer";
            }
        } catch (std::exception const& e) {
            chunkNote = std::string("THREW: ") + e.what();
        } catch (...) {
            chunkNote = "THREW: unknown error";
        }
        long long const chunkMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - tChunk).count();
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} postReload +{}ms (trigger={}): reloadBlockTextures={} ({}ms, {}) "
                "rebuildChunks={} ({}ms, {})",
                kFullRestackTrialCommand,
                elapsedMs,
                triggerReason ? triggerReason : "unknown",
                blockOk,
                blockMs,
                blockNote,
                chunkOk,
                chunkMs,
                chunkNote
            );
        } catch (...) {
        }
    }

    auto const beforeSnap = ppo::renderdiag::snapshot();
    auto const t0         = clock::now();
    bool       threw      = false;
    std::string throwWhat;
    try {
        ::ClientSkinSystem::reload(*client);
    } catch (std::exception const& e) {
        threw     = true;
        throwWhat = e.what();
    } catch (...) {
        threw     = true;
        throwWhat = "unknown error";
    }
    long long const callMs    = std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - t0).count();
    auto const      afterSnap = ppo::renderdiag::snapshot();
    try {
        if (threw) {
            mSelf->getLogger().error(
                "hotreload: trial {} skinReload +{}ms: ClientSkinSystem::reload THREW in {}ms: {} "
                "(skinReloadCalls {} -> {})",
                kFullRestackTrialCommand,
                elapsedMs,
                callMs,
                throwWhat,
                beforeSnap.skinReloadCalls,
                afterSnap.skinReloadCalls
            );
        } else {
            mSelf->getLogger().info(
                "hotreload: trial {} skinReload +{}ms: ClientSkinSystem::reload returned in {}ms "
                "(skinReloadCalls {} -> {})",
                kFullRestackTrialCommand,
                elapsedMs,
                callMs,
                beforeSnap.skinReloadCalls,
                afterSnap.skinReloadCalls
            );
        }
    } catch (...) {
    }
}

void PackPriorityMod::observeFullRestackTrial(
    long long                             seq,
    long long                             composeBefore,
    long long                             notifyBefore,
    long long                             finishBefore,
    std::chrono::steady_clock::time_point callEnd
) {
    using clock = std::chrono::steady_clock;
    try {
        std::lock_guard<std::mutex> lock(mMutex);
        long long const elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(clock::now() - callEnd).count();
        if (!mPlan) return;
        if (mFullRestackSeq != seq) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: superseded; ignoring",
                    kFullRestackTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        mFullRestackObsHandle.reset();
        if (!mInWorld) {
            try {
                mSelf->getLogger().info(
                    "hotreload: trial {} observation +{}ms: skipped (world exited)",
                    kFullRestackTrialCommand,
                    elapsedMs
                );
            } catch (...) {
            }
            return;
        }
        long long const   composeDelta = mComposeCount.load(std::memory_order_relaxed) - composeBefore;
        long long const   notifyDelta  = mNotifyCount.load(std::memory_order_relaxed) - notifyBefore;
        long long const   finishDelta  = mFinishReloadCount.load(std::memory_order_relaxed) - finishBefore;
        bool const        pinned       = mPlan->lastPinned;
        std::string const strat        = mPlan->lastStrategyUsed;
        std::size_t const active       = mPlan->resolved.active.size();
        std::string const label        = mPlan->serverLabel;
        try {
            mSelf->getLogger().info(
                "hotreload: trial {} observation +{}ms: composeDelta={} notifyDelta={} finishDelta={} "
                "pinned={} strategy={} active={} on '{}' (diagnostic only; run /ppo probeassets and "
                "report actual block textures)",
                kFullRestackTrialCommand,
                elapsedMs,
                composeDelta,
                notifyDelta,
                finishDelta,
                pinned,
                strat,
                active,
                label
            );
        } catch (...) {
        }
    } catch (...) {
    }
}

// Opt-in read-only asset probe (EXPERIMENTAL, v0.3.x):
//  * Exact test: for each fixed candidate key (see assetProbeKeys(): the
//    known test texture in bare + ".png" forms, because loader extension
//    semantics are unverified), call ONLY const resource-loader entry points
//    on the established client thread in a verifiably local singleplayer
//    world: the virtual ResourcePackLoader::getPackStackIndexOfResource
//    (loader-reported winning stack index, if feasible) and the virtual
//    ResourcePackLoader::load (winning-asset bytes, read-only). Whether the
//    virtuals resolve anything at all is UNKNOWN — every miss/error is a
//    diagnostic result, never success.
//  * What it is NOT: not the renderer (loader bytes vs displayed pixels can
//    differ — that difference is the point), not a reload, not a config
//    change, not a hook/patch/packet/graphics call. No PPO mutex is held
//    while calling; all game objects are re-validated fresh on the client
//    thread (fail closed). Nothing is written anywhere; logs carry only the
//    logical key, byte size, a stable NON-CRYPTOGRAPHIC FNV-1a hash, and the
//    loader-reported index — never content, never filesystem paths.
//  * This only schedules; doAssetProbe (client thread) re-proves the gate
//    and performs the reads.
bool PackPriorityMod::commandProbeAssets(std::string& msg) {
    static constexpr const char* kTag = "(EXPERIMENTAL, READ-ONLY)";
    try {
        AssetProbeGateState st;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (!mPlan) {
                msg = std::string(kTag) + " probe refused: mod is not loaded";
                return false;
            }
            st.modLoaded     = mLoaded;
            st.inWorld       = mInWorld;
            st.localWorld    = mPlan->localWorld;
            st.hotInProgress = mHot.inProgress;
            st.trialActive   = mTrialInProgress || mReloadRequestInProgress || mFullRestackInProgress;
            std::string why;
            if (!assetProbeScheduleAllowed(st, why)) {
                try {
                    mSelf->getLogger().warn("hotreload: probe {} invoked: refused ({})", kAssetProbeCommand, why);
                } catch (...) {
                }
                msg = std::string(kTag) + " probe refused: " + why;
                return false;
            }
        }
        try {
            mSelf->getLogger().info(
                "hotreload: probe {} invoked: scheduling read-only loader check on client thread "
                "(local singleplayer only)",
                kAssetProbeCommand
            );
        } catch (...) {
        }
        try {
            ll::thread::ClientThreadExecutor::getDefault().execute([this] {
                try {
                    doAssetProbe("manual probe");
                } catch (...) {
                }
            });
        } catch (std::exception const& e) {
            msg = std::string(kTag) + " probe refused: cannot schedule (client thread unavailable: "
                + e.what() + ")";
            return false;
        } catch (...) {
            msg = std::string(kTag) + " probe refused: cannot schedule (client thread unavailable)";
            return false;
        }
        msg = std::string(kTag)
            + " probe scheduled: reads loader-resolved bytes for "
            + std::to_string(assetProbeKeys().size())
            + " candidate keys (read-only; loader view only, NOT renderer proof). "
              "Watch the log for size + FNV-1a (non-cryptographic) + stack index.";
        return true;
    } catch (...) {
        msg = std::string(kTag) + " probe refused: internal error";
        return false;
    }
}

void PackPriorityMod::doAssetProbe(std::string reason) {
    // --- (1) re-prove schedule gate (brief lock, no game calls) ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        AssetProbeGateState st;
        st.modLoaded     = mLoaded;
        st.inWorld       = mInWorld;
        st.localWorld    = mPlan->localWorld;
        st.hotInProgress = mHot.inProgress;
        st.trialActive   = mTrialInProgress || mReloadRequestInProgress || mFullRestackInProgress;
        std::string why;
        if (!assetProbeScheduleAllowed(st, why)) {
            try {
                mSelf->getLogger().warn("hotreload: probe {} ({}): refused ({})", kAssetProbeCommand, reason, why);
            } catch (...) {
            }
            return;
        }
    }

    // --- (2) resolve live client objects (NO lock held) ---
    ::ClientInstance*      client    = nullptr;
    ::ResourcePackManager* mgr       = nullptr;
    bool                   hasPlayer = false;
    {
        try {
            auto ref = ll::service::getClientInstance();
            if (!ref.has_value()) throw std::runtime_error("no client instance");
            client    = &ref.value();
            hasPlayer = (client->getLocalPlayer() != nullptr);
            mgr       = &client->getResourcePackManager();
        } catch (...) {
            // Fail closed below (null manager).
        }
        if (!client || !mgr) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: probe {} ({}): refused, client/manager not established (fail closed)",
                    kAssetProbeCommand,
                    reason
                );
            } catch (...) {
            }
            return;
        }
    }
    bool managerValid = isClientManager(mgr); // no lock held (read-only check)

    // --- (3) full gate incl. fresh player/manager (brief lock) ---
    {
        std::lock_guard<std::mutex> lock(mMutex);
        if (!mPlan) return;
        AssetProbeGateState full;
        full.modLoaded     = mLoaded;
        full.inWorld       = mInWorld;
        full.localWorld    = mPlan->localWorld;
        full.hotInProgress = mHot.inProgress;
        full.trialActive   = mTrialInProgress || mReloadRequestInProgress || mFullRestackInProgress;
        full.hasLocalPlayer = hasPlayer;
        full.managerValid   = managerValid;
        std::string why;
        if (!assetProbeAllowed(full, why)) {
            try {
                mSelf->getLogger().warn("hotreload: probe {} ({}): refused ({})", kAssetProbeCommand, reason, why);
            } catch (...) {
            }
            return;
        }
        // Claim the probe flag so the reload-request trial (which runs the
        // same client thread later) refuses while this synchronous body is in
        // flight. Cleared by the guard below on every exit path.
        mProbeInProgress = true;
    }
    // RAII: clears mProbeInProgress under lock when this body exits (return,
    // exception, or fall-through). Never throws. Note the flag only covers
    // this synchronous body: a probe that is merely QUEUED (scheduled but not
    // yet running) is invisible to the trial gate — a residual window
    // documented in the README (both run on the same client thread, so they
    // cannot overlap in execution; the window only affects admission order).
    struct ProbeFlagGuard {
        PackPriorityMod* mod = nullptr;
        ~ProbeFlagGuard() {
            try {
                if (mod) {
                    std::lock_guard<std::mutex> lock(mod->mMutex);
                    mod->mProbeInProgress = false;
                }
            } catch (...) {
            }
        }
    } probeGuard{this};

    {
        auto const s = renderdiag::snapshot();
        try {
            mSelf->getLogger().info(
                "render diag: snapshot handHook={} handCalls={} skinHook={} skinReloadCalls={} "
                "(cumulative; calls do not prove visible pixels)",
                s.handHook, s.handCalls, s.skinHook, s.skinReloadCalls
            );
        } catch (...) {}
    }

    // --- (4) read-only loader probe per candidate key (NO lock held) ---
    // Only const loader entry points; virtual dispatch needs no imports.
    // ResourceLocation is built from the logical key (MCAPI ctor/dtor);
    // nothing is written; only size + FNV-1a (non-cryptographic) + the
    // loader-reported index are logged — never content, never fs paths.
    for (auto const& key : assetProbeKeys()) {
        try {
            ::ResourceLocation loc{::Core::PathView{key}};
            int  stackIndex = -1;
            bool indexOk    = false;
            try {
                auto found = mgr->getPackStackIndexOfResource(loc, {});
                stackIndex = found.first; // ordering semantics unverified; .second never logged
                indexOk    = true;
            } catch (...) {
                indexOk = false; // diagnostic miss, not success
            }
            std::string bytes;
            bool        loaded = false;
            try {
                loaded = mgr->load(loc, bytes);
            } catch (...) {
                loaded = false; // diagnostic miss, not success
            }
            if (loaded) {
                std::uint64_t const hash = fnv1a64(bytes);
                try {
                    // fmt-style hex via logger: fixed-width uppercase, labeled non-cryptographic.
                    char hex[19];
                    std::snprintf(
                        hex, sizeof(hex), "0x%016llX", (unsigned long long)hash
                    );
                    mSelf->getLogger().info(
                        "hotreload: probe {} ({}): key='{}' loaded=yes size={} fnv1a64={} "
                        "(non-cryptographic content fingerprint) stackIndex={} "
                        "(loader-reported, ordering unverified); loader view only, NOT renderer proof",
                        kAssetProbeCommand,
                        reason,
                        key,
                        (unsigned long long)bytes.size(),
                        hex,
                        indexOk ? std::to_string(stackIndex) : std::string("n/a")
                    );
                } catch (...) {
                }
            } else {
                try {
                    mSelf->getLogger().info(
                        "hotreload: probe {} ({}): key='{}' loaded=no stackIndex={} "
                        "(diagnostic: ResourceLocation/extension semantics may differ; not success)",
                        kAssetProbeCommand,
                        reason,
                        key,
                        indexOk ? std::to_string(stackIndex) : std::string("n/a")
                    );
                } catch (...) {
                }
            }
            // `bytes` (possibly image content) is destroyed here, never logged or written.
        } catch (std::exception const& e) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: probe {} ({}): key='{}' error: {} (diagnostic; not success)",
                    kAssetProbeCommand,
                    reason,
                    key,
                    e.what()
                );
            } catch (...) {
            }
        } catch (...) {
            try {
                mSelf->getLogger().warn(
                    "hotreload: probe {} ({}): key='{}' unknown error (diagnostic; not success)",
                    kAssetProbeCommand,
                    reason,
                    key
                );
            } catch (...) {
            }
        }
    }
}

// ---- pause-screen panel (v0.3) ----
// NOTE: writeFileAtomicSimple is defined once near the top of this file
// (tmp + MoveFileExW REPLACE_EXISTING on Windows / rename on POSIX).

void PackPriorityMod::writeUiPackLocked() {
    try {
        std::filesystem::path dir = stagedDir() / ui::kUiPackDir;
        for (auto const& f : ui::uiPackFiles()) {
            std::filesystem::path p = dir / std::filesystem::path(f.path);
            std::string           cur;
            if (readFileTextSimple(p, cur) && cur == f.content) continue;
            std::error_code ec;
            std::filesystem::create_directories(p.parent_path(), ec);
            if (!writeFileAtomicSimple(p, f.content)) {
                mSelf->getLogger().warn("ui pack: cannot write {}", p.string());
            }
        }
        // v0.3.0 legacy file: no longer in _ui_defs.json (inert), but remove
        // it so the pack holds only one pause definition. Only a regular,
        // non-symlink file that still parses as our generated output is
        // deleted; anything else is left alone and logged.
        std::filesystem::path legacy = dir / std::filesystem::path(ui::kUiLegacyPauseScreenPath);
        std::error_code       ec;
        auto                  st = std::filesystem::symlink_status(legacy, ec);
        if (!ec && std::filesystem::exists(st)) {
            std::string cur;
            if (std::filesystem::is_regular_file(st) && readFileTextSimple(legacy, cur)
                && ui::isGeneratedLegacyPauseFile(cur)) {
                if (std::filesystem::remove(legacy, ec) && !ec) {
                    mSelf->getLogger().info("ui pack: removed legacy {}", legacy.string());
                } else {
                    mSelf->getLogger().warn("ui pack: cannot remove legacy {} (inert: not in _ui_defs)", legacy.string());
                }
            } else {
                mSelf->getLogger().warn("ui pack: kept unrecognized {} (inert: not in _ui_defs)", legacy.string());
            }
        }
    } catch (std::exception const& e) {
        try {
            mSelf->getLogger().warn("ui pack: {}", e.what());
        } catch (...) {
        }
    } catch (...) {
    }
}

void PackPriorityMod::uiDiagLog(std::string const& msg) {
    try {
        if (mSelf) mSelf->getLogger().info("ui diag: {}", msg);
    } catch (...) {
    }
}

bool PackPriorityMod::uiLoadView(UiView& out) {
    try {
        auto uiStats = serverui::stats();
        if (mSelf) mSelf->getLogger().info("server UI priority: local={} server={} deferred={} hud={}", uiStats.localCount, uiStats.serverCount, uiStats.deferred, uiStats.hudDeferred);
        std::shared_ptr<PlanSnapshot const> plan = snapshot();
        if (!plan) return false;
        out.staged      = plan->staged;
        out.serverLabel = plan->serverLabel;
        out.configError.clear();
        std::string      text;
        ConfigLoadResult disk;
        bool             ok = readFileTextSimple(configPath(), text);
        if (ok) disk = parseConfig(text);
        if (ok && !disk.parseFailed) {
            out.cfg = std::move(disk.config);
        } else {
            out.cfg         = plan->cfg;
            out.configError = "config.json を読み込めません（書式エラー）。表示は最後に読み込めた設定です。";
        }
        out.target = resolveEditTarget(out.cfg, plan->serverKeys);
        std::lock_guard<std::mutex> lock(mMutex);
        out.serverPacks.clear();
        out.stackUuids = mPlan && mInWorld ? mPlan->lastStackUuids : std::vector<std::string>{};
        if (mPlan && mInWorld) for (auto const& pack : mPlan->serverPacks) {
            ui::ServerDisplayInfo row;
            row.uuid = pack.uuid; row.version = pack.version; row.required = mPlan->serverPacksRequired;
            // A shared UUID cannot distinguish the server copy from another pack.
            ui::matchServerStack(row, mPlan->lastStackUuids, mPlan->lastStackNames,
                mPlan->resolved.managedUuids.count(toLower(pack.uuid)) != 0);
            out.serverPacks.push_back(std::move(row));
        }
        out.inWorld      = mInWorld;
        out.localWorld   = mPlan && mPlan->localWorld;
        out.pendingApply = mHot.pendingApply;
        return true;
    } catch (...) {
        return false;
    }
}

bool PackPriorityMod::uiSetEnabled(std::string const& source, bool enabled, std::string& msg) {
    return uiEdit(source, false, enabled, PackMove::Up, msg);
}

bool PackPriorityMod::uiMove(std::string const& source, PackMove mv, std::string& msg) {
    return uiEdit(source, true, false, mv, msg);
}

bool PackPriorityMod::uiMoveTo(std::string const& source, std::string const& destination, std::string& msg) {
    return uiEdit(source, true, false, PackMove::Up, msg, destination);
}

bool PackPriorityMod::uiEdit(
    std::string const& source,
    bool               isMove,
    bool               enabled,
    PackMove           mv,
    std::string&       msg,
    std::string const& destination
) {
    try {
        // Same writer serialization as commandSetEnabled: full
        // read -> parse -> edit -> atomic-write under mConfigWriteMutex
        // (outer; mMutex nests inside). The client-thread refresh post
        // below runs after this scope releases the lock.
        std::lock_guard<std::mutex> cw(mConfigWriteMutex);
        std::shared_ptr<PlanSnapshot const> plan = snapshot();
        if (!plan) {
            msg = "MOD が読み込まれていません。";
            return false;
        }
        std::string canonical = findStagedSource(*plan, source);
        if (canonical.empty()) {
            msg = "パックが見つかりません: " + source;
            return false;
        }
        std::string text;
        if (!readFileTextSimple(configPath(), text)) {
            msg = "config.json を読み込めませんでした。";
            return false;
        }
        ConfigLoadResult disk = parseConfig(text);
        if (disk.parseFailed) {
            msg = "config.json の書式が壊れているため保存できません。ファイルを直してから開き直してください。";
            return false;
        }
        // Same target the panel shows (resolved from the on-disk config).
        EditTarget  target = resolveEditTarget(disk.config, plan->serverKeys);
        std::string key    = canonical;
        std::string name   = canonical;
        for (auto const& s : plan->staged) {
            if (toLower(s.source) != toLower(canonical)) continue;
            if (!s.name.empty()) name = s.name;
            if (!editTargetContains(disk.config, target, canonical) && editTargetContains(disk.config, target, s.uuid)) {
                key = s.uuid; // listed by UUID: edit that entry, never add a duplicate
            }
            break;
        }
        std::string destinationKey;
        if (!destination.empty()) {
            auto panelRows = ui::buildPanelRows(disk.config, plan->staged, target);
            bool sourceValid = false;
            for (auto const& row : panelRows) {
                if (toLower(row.source) == toLower(canonical) && row.listed && !row.ambiguous) { key = row.listKey; sourceValid = true; }
                if (toLower(row.source) == toLower(destination) && row.listed && !row.ambiguous) destinationKey = row.listKey;
            }
            if (!sourceValid || destinationKey.empty()) { msg = "一覧が変更されたため並べ替えを中止しました。"; return false; }
        }
        JsonEditResult er = !destination.empty() ? editConfigJsonMoveTo(text, target, key, destinationKey)
                                   : isMove ? editConfigJsonMove(text, target, key, mv)
                                   : editConfigJsonToggle(text, target, key, enabled, true);
        if (!er.changed) {
            msg = er.error.empty() ? "変更はありません。" : ("保存できませんでした: " + er.error);
            return er.error.empty();
        }
        if (!writeFileAtomicSimple(configPath(), er.text)) {
            msg = "config.json に書き込めませんでした。";
            return false;
        }
        std::string what;
        if (!destination.empty()) what = "の順序を変更しました";
        else if (isMove) what = mv == PackMove::Down ? "の優先度を下げました" : "の優先度を上げました";
        else if (enabled)
            what = "を有効にしました";
        else
            what = target.perServer ? "をこのサーバーのリストから外しました" : "を無効にしました";
        std::string reason = std::string("panel: ") + (isMove ? (mv == PackMove::Down ? "down " : "up ") : (enabled ? "enable " : "disable ")) + canonical;
        bool                              queue = false;
        std::optional<PendingStatusWrite> pending;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            noteConfigSavedLocked(); // suppress our own config-watch trigger
            // Deferred only: the next join/rejoin re-reads config.json.
            mHot.pendingApply = true;
            mHot.lastReason   = reason;
            pending           = prepareStatusLocked();
            if (!mUiRefreshQueued) mUiRefreshQueued = queue = true;
        }
        flushStatusWrite(pending);
        try {
            mSelf->getLogger().info("{} (saved, deferred: applies on next join/rejoin)", reason);
        } catch (...) {
        }
        // Keep the plan (/ppo list, status.json) in sync on the client
        // thread. Coalesced: at most one refresh is queued at a time. This
        // only rebuilds the plan; nothing is reloaded in-world.
        if (queue) {
            try {
                ll::thread::ClientThreadExecutor::getDefault().execute([this, reason] {
                    {
                        std::lock_guard<std::mutex> lock(mMutex);
                        mUiRefreshQueued = false;
                    }
                    doDeferredApply(reason);
                });
            } catch (...) {
                std::lock_guard<std::mutex> lock(mMutex);
                mUiRefreshQueued = false; // the next join re-reads config anyway
            }
        }
        msg = name + " " + what + "。入り直すと反映されます。";
        return true;
    } catch (...) {
        msg = "内部エラーのため保存できませんでした。";
        return false;
    }
}

} // namespace ppo
