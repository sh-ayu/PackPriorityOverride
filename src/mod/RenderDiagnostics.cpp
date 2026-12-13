#include "RenderDiagnostics.h"

#include <atomic>
#include <chrono>
#include <thread>

#include <ll/api/memory/Hook.h>
#include <ll/api/memory/Symbol.h>
#include <mc/client/components/ClientSkinSystem.h>
#include <mc/client/renderer/game/ItemInHandRenderer.h>

namespace ppo::renderdiag {
namespace {

std::atomic<bool> active{false};
std::atomic<unsigned> inFlight{0};
std::atomic<std::uint64_t> handCalls{0};
std::atomic<std::uint64_t> skinReloadCalls{0};
std::atomic<bool> handInstalled{false};
std::atomic<bool> skinInstalled{false};

struct InFlight {
    InFlight() noexcept { inFlight.fetch_add(1, std::memory_order_acq_rel); }
    ~InFlight() { inFlight.fetch_sub(1, std::memory_order_acq_rel); }
};

// Count calls only: never read renderer members, modify arguments, or perform
// filesystem/logging work on the render thread. A call is not proof of pixels.
LL_TYPE_INSTANCE_HOOK(
    HandRenderObserver, ::ll::memory::HookPriority::Low, ::ItemInHandRenderer,
    &::ItemInHandRenderer::renderFirstPerson, void,
    ::BaseActorRenderContext& context, ::Matrix const& projection, ::ItemContextFlags flags
) {
    InFlight guard;
    if (active.load(std::memory_order_relaxed)) handCalls.fetch_add(1, std::memory_order_relaxed);
    origin(context, projection, flags);
}

LL_TYPE_STATIC_HOOK(
    SkinReloadObserver, ::ll::memory::HookPriority::Low, ::ClientSkinSystem,
    &::ClientSkinSystem::reload, void, ::IClientInstance& client
) {
    InFlight guard;
    if (active.load(std::memory_order_relaxed)) skinReloadCalls.fetch_add(1, std::memory_order_relaxed);
    origin(client);
}

} // namespace

void install() noexcept {
    if (handInstalled.load() || skinInstalled.load()) return;
    handCalls.store(0);
    skinReloadCalls.store(0);
    // Verify availability before touching the delay-imported function. Names
    // are taken from this target's linked imports, not guessed addresses.
    try {
        if (::ll::memory::SymbolView{"?renderFirstPerson@ItemInHandRenderer@@QEAAXAEAVBaseActorRenderContext@@AEBVMatrix@@W4ItemContextFlags@@@Z"}.resolve(true))
            handInstalled.store(HandRenderObserver::hook() == 0);
    } catch (...) {}
    try {
        if (::ll::memory::SymbolView{"?reload@ClientSkinSystem@@SAXAEAVIClientInstance@@@Z"}.resolve(true))
            skinInstalled.store(SkinReloadObserver::hook() == 0);
    } catch (...) {}
    active.store(true, std::memory_order_release);
}

bool uninstall() noexcept {
    active.store(false, std::memory_order_release);
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (inFlight.load(std::memory_order_acquire) != 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    bool ok = true;
    if (skinInstalled.load()) {
        try { if (SkinReloadObserver::unhook()) skinInstalled.store(false); else ok = false; } catch (...) { ok = false; }
    }
    if (handInstalled.load()) {
        try { if (HandRenderObserver::unhook()) handInstalled.store(false); else ok = false; } catch (...) { ok = false; }
    }
    return ok;
}

Snapshot snapshot() noexcept {
    return {handInstalled.load(), skinInstalled.load(), handCalls.load(), skinReloadCalls.load()};
}

} // namespace ppo::renderdiag
