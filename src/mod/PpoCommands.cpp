// /ppo client command (v0.2+): list/status/enable/disable/top/up/down/reload/apply/rescan/tryvirtualnotify/probeassets
// plus the explicit one-shot local-only experiment tryvirtualnotify and
// the read-only loader probe probeassets (v0.3.x, see
// core/ExperimentTrial.h and core/AssetProbe.h). The GUI panel never triggers the trial or the probe.
// NOTE: tryreloadrequest (core/ReloadRequestTrial.h) is DISABLED pending
// ABI/lifecycle verification and is not registered (fail-closed).
//
// Registration happens on ClientCommandRegisterEvent (fired from
// CommandRegistry::loadRemoteCommands on every join), using
// CommandRegistrar::getClientInstance(). We never call registrar.clear()
// (LeviLamina's own listener does that at Normal priority; ours runs at Low
// so it happens afterwards). Re-registering identical overloads is safe:
// CommandHandle::registerOverload replaces the factory when the params match
// instead of duplicating the overload.
//
// API verification notes (checked against %TEMP%\ll-research\LeviLamina):
//  * ClientCommandRegisterEvent hook: CommandRegistry::loadRemoteCommands
//    (src-client/ll/api/event/command/ClientCommandRegisterEvent.cpp).
//  * Builtin client commands (cliversion/clill) register the same way with
//    isClientSide=true (src-client/ll/core/command/BuiltinCommands.cpp).
//  * Overload shape (.text("...").required("...").execute(...)) and
//    SoftEnum<...> params mirror ll::command::ModManage.cpp.
//  * Soft enums accept out-of-list strings client-side (suggestions only),
//    so a uuid/alias works even though we seed the enum with staged sources.

#include <string>
#include <vector>

#include <ll/api/command/CommandHandle.h>
#include <ll/api/command/CommandRegistrar.h>
#include <ll/api/command/EnumName.h>
#include <ll/api/command/SoftEnum.h>

#include <mc/server/commands/CommandOrigin.h>
#include <mc/server/commands/CommandOutput.h>
#include <mc/server/commands/CommandPermissionLevel.h>

#include "core/AssetProbe.h"
#include "core/ExperimentTrial.h"
#include "core/FullRestackTrial.h"

#include "PackPriorityMod.h"
#include "PpoOverlay.h"

namespace ppo {

// Completion seed for the <source> parameter. Must be an enum type for
// SoftEnum<T>; the values are set explicitly per join (staged sources,
// aliases and UUIDs). Namespace scope (not anonymous): PFR reflection used
// by the command overload machinery needs a type with linkage.
enum class PpoPackSource : int {};

struct PpoSourceParam {
    ll::command::SoftEnum<PpoPackSource> source;
};

namespace {

std::vector<std::string> stagedCompletionValues() {
    std::vector<std::string> vals;
    auto plan = PackPriorityMod::getInstance().snapshot();
    if (!plan) return vals;
    for (auto const& s : plan->staged) {
        vals.push_back(s.source);
        for (auto const& a : s.aliases) vals.push_back(a);
        vals.push_back(s.uuid);
    }
    return vals;
}

void report(bool ok, CommandOutput& output, std::string const& msg) {
    if (ok) output.success(msg);
    else
        output.error(msg);
}

} // namespace

void registerPpoCommands(std::weak_ptr<ll::mod::Mod> weak) {
    auto& registrar = ll::command::CommandRegistrar::getClientInstance();

    // Refresh name completion for staged pack sources.
    std::string const enumName = ll::command::enum_name_v<PpoPackSource>;
    auto            vals     = stagedCompletionValues();
    if (registrar.hasSoftEnum(enumName)) registrar.setSoftEnumValues(enumName, vals);
    else
        registrar.tryRegisterSoftEnum(enumName, vals);

    auto& cmd = registrar.getOrCreateCommand(
        "ppo",
        "PackPriorityOverride: client pack priority controls",
        CommandPermissionLevel::Any,
        CommandFlagValue::NotCheat,
        weak
    );
    cmd.overload(weak).text("menu").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            report(overlay::open(msg), output, msg);
        }
    );
    cmd.overload(weak).text("list").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            output.success("{}", PackPriorityMod::getInstance().describeList());
        }
    );
    cmd.overload(weak).text("status").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            output.success("{}", PackPriorityMod::getInstance().describeStatus());
        }
    );
    cmd.overload<PpoSourceParam>(weak).text("enable").required("source").execute(
        [](CommandOrigin const&, CommandOutput& output, PpoSourceParam const& p) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandSetEnabled(std::string(p.source), true, msg);
            report(ok, output, msg);
        }
    );
    cmd.overload<PpoSourceParam>(weak).text("disable").required("source").execute(
        [](CommandOrigin const&, CommandOutput& output, PpoSourceParam const& p) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandSetEnabled(std::string(p.source), false, msg);
            report(ok, output, msg);
        }
    );
    cmd.overload<PpoSourceParam>(weak).text("top").required("source").execute(
        [](CommandOrigin const&, CommandOutput& output, PpoSourceParam const& p) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandMove(std::string(p.source), PackMove::Top, msg);
            report(ok, output, msg);
        }
    );
    cmd.overload<PpoSourceParam>(weak).text("up").required("source").execute(
        [](CommandOrigin const&, CommandOutput& output, PpoSourceParam const& p) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandMove(std::string(p.source), PackMove::Up, msg);
            report(ok, output, msg);
        }
    );
    cmd.overload<PpoSourceParam>(weak).text("down").required("source").execute(
        [](CommandOrigin const&, CommandOutput& output, PpoSourceParam const& p) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandMove(std::string(p.source), PackMove::Down, msg);
            report(ok, output, msg);
        }
    );
    cmd.overload(weak).text("reload").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandReload(msg);
            report(ok, output, msg);
        }
    );
    cmd.overload(weak).text("apply").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandApply(msg);
            report(ok, output, msg);
        }
    );
    // NOTE: tryvirtualnotify (core/ExperimentTrial.h) is DISABLED (fail-closed)
    // due to a proven 8-byte LL 26.60.7 MinecraftGame multiple-inheritance ABI
    // mismatch (+0xB0 LevelListener vs real +0xB8 ResourcePackListener).
    // NOTE: tryreloadrequest (core/ReloadRequestTrial.h) is DISABLED (fail-closed):
    // ClientInstance::onRequestResourceReload() is a 1-byte `ret` no-op in 1.26.60.05.
    // Neither command is registered here, and both back-ends refuse unconditionally.
    //
    // One-shot local-only full-restack trial: tryfullrestack (core/FullRestackTrial.h).
    // Invokes ResourcePackManager::_composeFullStack() once on the client thread
    // with a scoped 1-shot MinecraftGame::$isInGame() bypass strictly inside
    // MinecraftGame::$onFullPackStackInvalid(). GUI panel never triggers it.
    cmd.overload(weak).text(kFullRestackTrialCommand).execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandTrialFullRestack(msg, false);
            report(ok, output, msg);
        }
    );
    cmd.overload(weak).text(kFullRestackTrialCommand).text("remote").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandTrialFullRestack(msg, true);
            report(ok, output, msg);
        }
    );
    // Read-only loader probe: probeassets. Fixed candidate keys, no arguments;
    // nothing else triggers it.
    cmd.overload(weak).text(kAssetProbeCommand).execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandProbeAssets(msg);
            report(ok, output, msg);
        }
    );
    cmd.overload(weak).text("rescan").execute(
        [](CommandOrigin const&, CommandOutput& output) {
            std::string msg;
            bool ok = PackPriorityMod::getInstance().commandRescan(msg);
            report(ok, output, msg);
        }
    );
}

} // namespace ppo
