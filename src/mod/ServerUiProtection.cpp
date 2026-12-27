#include "ServerUiProtection.h"
#include "core/Config.h"
#include "core/ServerUiPolicy.h"
#include "mod/LLCompat.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>
#include <ll/api/memory/Hook.h>
#include <mc/deps/core/file/PathView.h>
#include <mc/deps/core/resource/PackIdVersion.h>
#include <mc/resources/ResourcePack.h>
#include <mc/resources/ResourcePackStack.h>
#include <mc/resources/PackInstance.h>
#include <mc/resources/Pack.h>
#include <mc/scripting/modules/PackManifest.h>
#include <mc/platform/UUID.h>

using llcompat::raw;

namespace ppo::serverui {
namespace {
struct Entry { std::shared_ptr<ResourcePack> pack; int subpack; };
struct Snapshot { std::vector<Entry> local, server; };
std::atomic<std::shared_ptr<Snapshot const>> current;
std::atomic<bool> active{false};
std::atomic<unsigned> inFlight{0};
std::atomic<std::uint64_t> deferred{0};
std::atomic<std::uint64_t> hudDeferred{0};
bool hasHook = false, readHook = false;
thread_local bool probing = false;
struct Guard { Guard() { inFlight.fetch_add(1); } ~Guard() { inFlight.fetch_sub(1); } };
struct ProbeGuard { ProbeGuard() { probing = true; } ~ProbeGuard() { probing = false; } };

bool shouldDefer(ResourcePack const* pack, Core::PathView const& path) noexcept {
    if (!active.load(std::memory_order_acquire) || probing) return false;
    try {
        auto snap = current.load(std::memory_order_acquire);
        if (!snap) return false;
        bool local = false;
        for (auto const& e : snap->local) if (e.pack.get() == pack) { local = true; break; }
        if (!local || !isServerUiAsset(path.getUtf8StringView())) return false;
        ProbeGuard guard;
        for (auto const& e : snap->server) {
            if (!e.pack || !e.pack->hasResource(path, e.subpack)) continue;
            std::string verified;
            if (e.pack->getResource(path, verified, e.subpack)) {
                deferred.fetch_add(1, std::memory_order_relaxed);
                if (toLower(path.getUtf8StringView()).find("hud_screen.json") != std::string::npos)
                    hudDeferred.fetch_add(1, std::memory_order_relaxed);
                return true;
            }
        }
    } catch (...) {}
    return false;
}

LL_TYPE_INSTANCE_HOOK(ServerUiHasHook, ll::memory::HookPriority::Normal, ResourcePack, &ResourcePack::hasResource, bool, Core::PathView const& path, int subpack) {
    Guard guard;
    if (shouldDefer(this, path)) return false;
    return origin(path, subpack);
}
LL_TYPE_INSTANCE_HOOK(ServerUiReadHook, ll::memory::HookPriority::Normal, ResourcePack, &ResourcePack::getResource, bool, Core::PathView const& path, std::string& out, int subpack) {
    Guard guard;
    if (shouldDefer(this, path)) return false;
    return origin(path, out, subpack);
}
}
bool install() noexcept {
    try {
        if (ServerUiHasHook::hook() != 0) return false;
        hasHook = true;
        if (ServerUiReadHook::hook() != 0) { ServerUiHasHook::unhook(); hasHook = false; return false; }
        readHook = true; active.store(true, std::memory_order_release); return true;
    } catch (...) { uninstall(); return false; }
}
void clear() noexcept { current.store({}, std::memory_order_release); }
std::uint64_t deferredCount() noexcept { return deferred.load(std::memory_order_relaxed); }
Stats stats() noexcept {
    Stats s; auto snap = current.load(std::memory_order_acquire);
    if (snap) { s.localCount = snap->local.size(); s.serverCount = snap->server.size(); }
    s.deferred = deferred.load(std::memory_order_relaxed);
    s.hudDeferred = hudDeferred.load(std::memory_order_relaxed);
    return s;
}
bool uninstall() noexcept {
    active.store(false, std::memory_order_release); clear();
    auto deadline = std::chrono::steady_clock::now()+std::chrono::seconds(2);
    while (inFlight.load(std::memory_order_acquire) != 0) { if (std::chrono::steady_clock::now() >= deadline) return false; std::this_thread::yield(); }
    try {
        if (readHook) { if (!ServerUiReadHook::unhook()) return false; readHook = false; }
        if (hasHook) { if (!ServerUiHasHook::unhook()) return false; hasHook = false; }
        return true;
    } catch (...) { return false; }
}
void update(ResourcePackStack const& stack, std::set<std::string> const& managed, std::vector<std::string> const& server, bool enabled) noexcept {
    if (!enabled || server.empty()) { clear(); return; }
    try {
        auto next = std::make_shared<Snapshot>();
        for (auto const& item : raw(stack.mStack)) {
            auto pack = item.mPack.get();
            if (!pack || !pack->mImpl.get() || !pack->mImpl.get()->mPack.get()) continue;
            auto const* manifest = pack->mImpl.get()->mPack.get()->mManifest.get();
            if (!manifest) continue;
            auto uuid = toLower(raw(raw(manifest->mIdentity).mId).asString());
            bool isServer = std::find(server.begin(), server.end(), uuid) != server.end();
            bool isLocal = managed.count(uuid) != 0;
            // A shared UUID cannot be attributed safely.
            if (isServer && isLocal) continue;
            if (isServer) next->server.push_back({pack, item.mSubpackIndex});
            else if (isLocal) next->local.push_back({pack, item.mSubpackIndex});
        }
        if (next->local.empty() || next->server.empty()) { clear(); return; }
        current.store(std::move(next), std::memory_order_release);
    } catch (...) { clear(); }
}
}
