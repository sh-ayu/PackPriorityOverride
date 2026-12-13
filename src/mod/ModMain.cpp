// Mod entry point: LL_REGISTER_MOD wiring (load/enable/disable).

#include <ll/api/mod/RegisterHelper.h>

#include "PackPriorityMod.h"

namespace ppo {

struct ModEntry {
    ll::mod::NativeMod* self_ = nullptr;
    bool load() {
        auto self = ll::mod::NativeMod::current();
        self_     = self.get();
        PackPriorityMod::getInstance().setSelf(self_);
        PackPriorityMod::getInstance().setSelfWeak(self);
        return PackPriorityMod::getInstance().load();
    }
    bool enable() { return PackPriorityMod::getInstance().enable(); }
    bool disable() { return PackPriorityMod::getInstance().disable(); }
};

ModEntry entry;

} // namespace ppo

LL_REGISTER_MOD(ppo::ModEntry, ppo::entry);
