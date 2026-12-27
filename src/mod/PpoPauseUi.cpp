// Pause-screen settings panel (v0.3): native JSON UI + controller bindings.
//
// The UI pack (core/UiPanel.cpp, written to <modDir>/resource_packs/
// PackPriorityOverride_UI on load) adds one button to the pause menu and a
// modal panel over the pause screen. Everything dynamic comes from global
// bindings registered here on the PauseScreenController, right after its
// constructor (the same pattern as LeviLamina's own src-test/client/
// jsonUITest.cpp on StartMenuScreenController).
//
// Safety design (intent — game behavior unverified, panel is game-untested):
//  * Every control that depends on this file is DESIGNED to stay hidden
//    unless #ppo_ui_available is bound (visible=false + global binding), so a
//    failed hook should leave no dead buttons. Whether an unbound control is
//    actually hidden in-game is NOT verified (v0.3 panel: build + unit tests
//    only, never run in-game); do not assume it.
//  * Edits go through PackPriorityMod::uiSetEnabled/uiMove: saved to
//    config.json and applied on the next join/rejoin (deferred). The live
//    (experimental) reload path is never used from here.
//  * Bounded: fixed number of rows (paging), one config write per press,
//    presses closer than kMinActionGap are ignored, at most one plan refresh
//    queued at a time.
//  * No rendering/RenderDragon hooks, no packets.
//
// API verification (LeviLamina v26.60.7 SDK, file evidence — link-time only,
// no runtime-safety claim):
//  * PauseScreenController::$ctor(shared_ptr<PauseScreenModel>, bool) is MCAPI
//    returning void* (src-client/mc/client/gui/screens/controllers/
//    PauseScreenController.h L85 + L116: `MCAPI PauseScreenController(...)`
//    and `MCAPI void* $ctor(...)`). Its onOpen/onInit/tick thunks are MCNAPI
//    (same file L87-L101: all `_is...`/`_on...` helpers are MCNAPI; the
//    $onOpen/$onInit/$tick thunks in ScreenController.h are MCNAPI/MCFOLD),
//    so they are not used as hook targets.
//  * ScreenController::bindBool / bindString / registerButtonEventHandler are
//    MCAPI (src-client/mc/client/gui/screens/ScreenController.h L495, L608,
//    L636); registerButtonPressedHandler and _getNameId are LL inline helpers
//    in the same header (L366-L385).
//  * StringHash is FNV-1a over the binding name (mc/deps/core/string/StringHash.h),
//    matching the names used in the JSON.
//
// UNLOAD LIFETIME — KNOWN BLOCKER (not mitigated by weak_ptr):
//  * EventBus normal publish() calls every listener unconditionally
//    (src/ll/api/event/EventBus.cpp CallbackStream::publish: no expired()
//    check; only the mod-scoped publish(modName,...) overload skips expired
//    listeners). A weak_ptr guard inside the callback body cannot help:
//    evaluating the guard itself executes unloaded code. Safety comes only
//    from EventBus::clearMod/removeModListeners running BEFORE the DLL is
//    unloaded (registered in EventBus ctor via ModManagerRegistry
//    executeOnModUnload/executeOnModDisable) plus our explicit
//    removeListener() in disable() — which now runs WITHOUT holding the mod
//    mutex (lock-order audit: EventBus removeListener takes the EventBus
//    impl->infoMutex; in-flight listener callbacks take the mod mutex but
//    never the EventBus lock, so the two are never nested).
//  * Memory hooks have no automatic unload: detours point at our code until
//    unhook(). disable() unhooks everything; an unload that bypasses
//    disable() is unsafe (in-flight detour on another thread == crash).
//  * ScreenController bindings are the hard blocker: bindBool/bindString/
//    registerButtonEventHandler store move_only_function callbacks inside the
//    game-owned ScreenController, which outlives the mod. There is no
//    unregister path used here, and uninstallPauseUiHook() only stops NEW
//    controllers from getting callbacks — already-created pause controllers
//    still hold pointers to unloaded code. THEREFORE: this mod must NOT be
//    unloaded at runtime while any PauseScreenController exists (i.e. game
//    restart required to unload). disable() deliberately leaves existing
//    controllers alone (touching them post-unload would itself be unsafe)
//    and only prevents future attachments.
//  * CONFIRMED unload path (LeviLamina v26.60.7 source, link-time evidence
//    only — no runtime-unload claim; runtime unloading is NOT safe for this
//    mod and is NOT attempted):
//    - Mod::onUnload() (src/ll/api/mod/Mod.cpp L116) calls onDisable() FIRST
//      (which runs our disable(): unhooks + EventBus removeListener), then
//      onModUnload() (EventBus::clearMod via ModManagerRegistry).
//    - NativeModManager::unload() (src/ll/core/mod/NativeModManager.cpp L113)
//      REFUSES mods without an ll_mod_unload export ("does not register an
//      unload function") and only calls FreeLibrary AFTER onUnload succeeds
//      (L119-L122). This mod (LL_REGISTER_MOD with load/enable/disable only,
//      see src/mod/ModMain.cpp) exports no ll_mod_unload, so a runtime
//      `/mod unload` is refused by LL itself — update/unload REQUIRES a game
//      restart. Even so, game-owned ScreenController callbacks would outlive
//      any DLL unload, hence the restart requirement is structural, not just
//      a missing export.

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>

#include <ll/api/memory/Hook.h>

#include <mc/client/gui/ViewRequest.h>
#include <mc/client/gui/screens/ScreenController.h>
#include <mc/client/gui/screens/controllers/PauseScreenController.h>
#include <mc/deps/core/string/StringHash.h>

#include "PackPriorityMod.h"
#include "core/UiPanel.h"
#include "LLCompat.h"

namespace ppo {
namespace {

constexpr auto kMinActionGap = std::chrono::milliseconds(150);

// One-time diagnostics (v0.3 in-game debugging: the entry button never
// appeared). Each stage logs once per game session, so the log separates:
//   hook installed (PackPriorityMod::enable)  -> ctor invoked -> bindings
//   registered -> JSON control queried #ppo_ui_available -> open pressed.
// "registered" without "queried" means the controller has our bindings but
// no loaded JSON control asked for them (UI definitions not merged).
std::atomic<bool> gDiagCtor{false};
std::atomic<bool> gDiagAttached{false};
std::atomic<bool> gDiagAttachFailed{false};
std::atomic<bool> gDiagQueried{false};
std::atomic<bool> gDiagOpenPressed{false};

void diagOnce(std::atomic<bool>& flag, std::string const& msg) {
    if (!flag.exchange(true, std::memory_order_relaxed)) PackPriorityMod::getInstance().uiDiagLog(msg);
}

struct PanelState {
    std::mutex                            m;
    bool                                  open = false;
    int                                   page = 0;
    std::string                           message;
    bool                                  haveView = false;
    UiView                                view;
    std::vector<ui::PanelRow>             rows;
    std::chrono::steady_clock::time_point lastAction{};
    // Generation bumped on every accepted action/open while the panel lock is
    // held. An action that did its config I/O without the lock only commits
    // when its generation is still current; otherwise it still refreshes the
    // rows but keeps the newer message/page (no stale-action overwrite).
    unsigned long long                    gen = 0;
};

PanelState& panel() {
    static PanelState s;
    return s;
}

// Load a fresh view + rows WITHOUT holding the panel mutex (file I/O +
// plan snapshot only). The caller commits the result under the panel lock.
// This keeps the panel mutex (a UI-thread lock also taken by every binding)
// off the config filesystem path.
struct FreshView {
    bool                  have = false;
    UiView                view;
    std::vector<ui::PanelRow> rows;
};

FreshView loadFreshView() {
    FreshView f;
    if (PackPriorityMod::getInstance().uiLoadView(f.view)) {
        f.have = true;
        f.rows = ui::buildPanelRows(f.view.cfg, f.view.staged, f.view.target);
    }
    return f;
}

// Commit a freshly loaded view under the panel lock (lock held by caller).
void commitFreshLocked(PanelState& s, FreshView& f) {
    s.view     = std::move(f.view);
    s.haveView = f.have;
    s.rows     = std::move(f.rows);
    s.page     = ui::clampPage(s.page, static_cast<int>(s.rows.size()));
}

ui::PanelRow const* rowAt(PanelState const& s, int r) {
    if (!s.open) return nullptr;
    size_t i = static_cast<size_t>(s.page) * ui::kRowsPerPage + static_cast<size_t>(r);
    return i < s.rows.size() ? &s.rows[i] : nullptr;
}

std::string targetText(PanelState const& s) {
    if (!s.haveView) return "設定を読み込めませんでした。";
    // Server names/profiles are external text: same sanitizing as row names
    // (this label may wrap inside its stack, but never on embedded newlines).
    std::string where = ui::sanitizeDisplayText(s.view.serverLabel);
    if (where.empty()) where = "(不明)";
    if (s.view.target.perServer) {
        return "編集中: サーバー別のリスト「" + ui::sanitizeDisplayText(s.view.target.profile) + "」（接続先: " + where
             + "）";
    }
    return "編集中: 全体のリスト（接続先: " + where + "）";
}

std::string stateText(PanelState const& s) {
    if (!s.haveView) return {};
    if (!s.view.configError.empty()) return s.view.configError;
    // A matching profile with its own packs list is still the edit target
    // when its `enabled` is false — but the override is then disabled, so
    // edits save yet never apply. Say so truthfully instead of showing the
    // normal "applies on rejoin" line. (Text only; layout/bindings unchanged.)
    if (ppo::isEditTargetDisabled(s.view.cfg, s.view.target)) {
        return "このサーバーの設定は無効（enabled: false）のため、上書きは適用されません。編集は保存されますが効果がありません。";
    }
    if (s.view.pendingApply) return "保存済み・未反映: ワールド/サーバーに入り直すと反映されます。";
    return "変更はすぐ保存され、次に入り直したときに反映されます。";
}

// Row text is sanitized + width-truncated in core (UiPanel.cpp) so a pack
// name with newlines/control characters can never wrap into the next row.
std::string rowName(ui::PanelRow const& r) { return ui::formatRowName(r); }

std::string rowState(PanelState const& s, ui::PanelRow const& r) {
    return ui::formatRowState(r, s.view.target.perServer);
}

::ui::ViewRequest const kRefresh = ::ui::ViewRequest::Refresh;
::ui::ViewRequest const kNone    = ::ui::ViewRequest::None;

// Debounce. Caller holds the lock.
bool acceptAction(PanelState& s) {
    auto now = std::chrono::steady_clock::now();
    if (now - s.lastAction < kMinActionGap) return false;
    s.lastAction = now;
    return true;
}

// After a move, keep the moved pack on screen.
void followRow(PanelState& s, std::string const& source) {
    for (size_t i = 0; i < s.rows.size(); ++i) {
        if (s.rows[i].source == source) {
            s.page = ui::clampPage(static_cast<int>(i) / ui::kRowsPerPage, static_cast<int>(s.rows.size()));
            return;
        }
    }
}

::ui::ViewRequest onRowAction(int r, char const* action) {
    if (!PackPriorityMod::getInstance().uiHookInstalled()) return kNone;
    // Phase 1 (panel lock, no I/O): resolve the row + debounce.
    ui::PanelRow copy;
    unsigned long long myGen = 0;
    {
        PanelState&                 s = panel();
        std::lock_guard<std::mutex> lock(s.m);
        ui::PanelRow const*         row = rowAt(s, r);
        if (!row) return kNone;
        if (!acceptAction(s)) return kNone;
        // Ambiguous duplicates and missing files are display-only; the
        // can*() guards below must stay in sync with the binding enablers.
        if (std::string(action) == ui::kRowToggle) {
            if (!row->canToggle()) return kNone;
        } else if (std::string(action) == ui::kRowUp) {
            if (!row->canUp()) return kNone;
        } else {
            if (!row->canDown()) return kNone;
        }
        copy  = *row; // rows are rebuilt below; actions key off this copy
        myGen = ++s.gen;
    }
    // Phase 2 (no locks): config file I/O + plan snapshot inside uiEdit.
    // The panel mutex is NOT held here so binding reads never block on disk.
    std::string msg;
    auto&       mod = PackPriorityMod::getInstance();
    if (std::string(action) == ui::kRowToggle) {
        mod.uiSetEnabled(copy.source, !(copy.listed && copy.enabled), msg);
    } else if (std::string(action) == ui::kRowUp) {
        mod.uiMove(copy.source, PackMove::Up, msg);
    } else {
        mod.uiMove(copy.source, PackMove::Down, msg);
    }
    // Phase 3 (no panel lock): reload the view from disk.
    FreshView fresh = loadFreshView();
    // Phase 4 (panel lock, no I/O): commit. If a newer action/open happened
    // while we were in phases 2-3, keep its message/page: only refresh rows.
    try {
        PanelState&                 s = panel();
        std::lock_guard<std::mutex> lock(s.m);
        if (myGen == s.gen) {
            s.message = msg;
            commitFreshLocked(s, fresh);
            followRow(s, copy.source);
        } else {
            // Stale winner: rows are still fresh from disk, so take them,
            // but do not clobber the newer message or yank the page.
            int keepPage    = s.page;
            std::string keepMsg = s.message;
            commitFreshLocked(s, fresh);
            s.page    = ui::clampPage(keepPage, static_cast<int>(s.rows.size()));
            s.message = std::move(keepMsg);
        }
        return kRefresh;
    } catch (...) {
        return kNone;
    }
}

template <class F>
void bindB(ScreenController& c, std::string const& name, F fn) {
    c.bindBool(StringHash(name), [fn]() -> bool {
        try {
            return fn();
        } catch (...) {
            return false;
        }
    }, []() -> bool { return true; });
}

template <class F>
void bindS(ScreenController& c, std::string const& name, F fn) {
    c.bindString(StringHash(name), [fn]() -> std::string {
        try {
            return fn();
        } catch (...) {
            return {};
        }
    }, []() -> bool { return true; });
}

template <class F>
void onPress(ScreenController& c, std::string const& id, F fn) {
    c.registerButtonPressedHandler(c._getNameId(id), [fn](UIPropertyBag*) -> ::ui::ViewRequest {
        try {
            return fn();
        } catch (...) {
            return kNone;
        }
    });
}

// Locked read of panel state for a binding.
template <class F>
auto withPanel(F fn) {
    PanelState&                 s = panel();
    std::lock_guard<std::mutex> lock(s.m);
    return fn(s);
}

void attachPanel(ScreenController& c) {
    {
        // A new pause controller starts with the panel closed.
        PanelState&                 s = panel();
        std::lock_guard<std::mutex> lock(s.m);
        s.open = false;
        s.page = 0;
        s.message.clear();
    }

    bindB(c, ui::kBindAvailable, [] {
        bool v = PackPriorityMod::getInstance().uiHookInstalled();
        // Called per frame while a control uses it: cheap load first.
        if (!gDiagQueried.load(std::memory_order_relaxed)) {
            diagOnce(gDiagQueried, std::string("JSON control queried #ppo_ui_available -> ") + (v ? "true" : "false"));
        }
        return v;
    });
    bindB(c, ui::kBindPanelVisible, [] {
        if (!PackPriorityMod::getInstance().uiHookInstalled()) return false;
        return withPanel([](PanelState& s) { return s.open; });
    });
    bindB(c, ui::kBindPrevEnabled, [] { return withPanel([](PanelState& s) { return s.open && s.page > 0; }); });
    bindB(c, ui::kBindNextEnabled, [] {
        return withPanel([](PanelState& s) {
            return s.open && s.page + 1 < ui::pageCount(static_cast<int>(s.rows.size()));
        });
    });
    bindB(c, ui::kBindEmptyVisible, [] {
        return withPanel([](PanelState& s) { return s.open && s.haveView && s.rows.empty(); });
    });
    bindS(c, ui::kBindTarget, [] { return withPanel([](PanelState& s) { return targetText(s); }); });
    bindS(c, ui::kBindState, [] { return withPanel([](PanelState& s) { return stateText(s); }); });
    bindS(c, ui::kBindMessage, [] {
        return withPanel([](PanelState& s) { return ui::sanitizeDisplayText(s.message); });
    });
    bindS(c, ui::kBindPage, [] {
        return withPanel([](PanelState& s) {
            int n = static_cast<int>(s.rows.size());
            return std::to_string(s.page + 1) + " / " + std::to_string(ui::pageCount(n)) + " ページ（全 "
                 + std::to_string(n) + " 件）";
        });
    });

    for (int r = 0; r < ui::kRowsPerPage; ++r) {
        bindB(c, ui::rowBinding(r, ui::kRowVisible), [r] {
            return withPanel([r](PanelState& s) { return rowAt(s, r) != nullptr; });
        });
        bindB(c, ui::rowBinding(r, ui::kRowCanToggle), [r] {
            return withPanel([r](PanelState& s) {
                auto const* row = rowAt(s, r);
                return row && row->canToggle();
            });
        });
        bindB(c, ui::rowBinding(r, ui::kRowCanUp), [r] {
            return withPanel([r](PanelState& s) {
                auto const* row = rowAt(s, r);
                return row && row->canUp();
            });
        });
        bindB(c, ui::rowBinding(r, ui::kRowCanDown), [r] {
            return withPanel([r](PanelState& s) {
                auto const* row = rowAt(s, r);
                return row && row->canDown();
            });
        });
        bindS(c, ui::rowBinding(r, ui::kRowName), [r] {
            return withPanel([r](PanelState& s) {
                auto const* row = rowAt(s, r);
                return row ? rowName(*row) : std::string();
            });
        });
        bindS(c, ui::rowBinding(r, ui::kRowState), [r] {
            return withPanel([r](PanelState& s) {
                auto const* row = rowAt(s, r);
                return row ? rowState(s, *row) : std::string();
            });
        });
        bindS(c, ui::rowBinding(r, ui::kRowToggleText), [r] {
            return withPanel([r](PanelState& s) {
                auto const* row = rowAt(s, r);
                if (!row || !row->canToggle()) return std::string("－");
                return std::string(row->listed && row->enabled ? "無効にする" : "有効にする");
            });
        });
        onPress(c, ui::rowButton(r, ui::kRowToggle), [r] { return onRowAction(r, ui::kRowToggle); });
        onPress(c, ui::rowButton(r, ui::kRowUp), [r] { return onRowAction(r, ui::kRowUp); });
        onPress(c, ui::rowButton(r, ui::kRowDown), [r] { return onRowAction(r, ui::kRowDown); });
    }

    onPress(c, ui::kBtnOpen, [] {
        if (!PackPriorityMod::getInstance().uiHookInstalled()) return kNone;
        diagOnce(gDiagOpenPressed, "button.ppo_open pressed");
        // Fresh from disk each time the panel opens. File I/O runs WITHOUT
        // the panel lock; only the commit takes it (see loadFreshView).
        FreshView fresh = loadFreshView();
        return withPanel([&fresh](PanelState& s) {
            s.open = true;
            s.message.clear();
            ++s.gen; // invalidate in-flight row actions (they keep rows fresh but not the message)
            commitFreshLocked(s, fresh);
            s.page = 0;
            return kRefresh;
        });
    });
    onPress(c, ui::kBtnClose, [] {
        return withPanel([](PanelState& s) {
            s.open = false;
            ++s.gen; // invalidate in-flight row actions (they keep rows fresh but not the message)
            return kRefresh;
        });
    });
    onPress(c, ui::kBtnPrev, [] {
        return withPanel([](PanelState& s) {
            if (!s.open || s.page <= 0) return kNone;
            --s.page;
            return kRefresh;
        });
    });
    onPress(c, ui::kBtnNext, [] {
        return withPanel([](PanelState& s) {
            if (!s.open) return kNone;
            int next = ui::clampPage(s.page + 1, static_cast<int>(s.rows.size()));
            if (next == s.page) return kNone;
            s.page = next;
            return kRefresh;
        });
    });
}

LL_TYPE_INSTANCE_HOOK(
    PpoPauseCtorHook,
    ::ll::memory::HookPriority::Normal,
    PauseScreenController,
    llcompat::constructorThunk<PauseScreenController>(),
    void*,
    ::std::shared_ptr<::PauseScreenModel> model,
    bool                                  overlaySocialDrawerOnce
) {
    void* result = origin(std::move(model), overlaySocialDrawerOnce);
    diagOnce(gDiagCtor, "PauseScreenController ctor hook invoked");
    try {
        attachPanel(*this);
        diagOnce(
            gDiagAttached,
            "pause bindings registered (" + std::to_string(ui::allBoolBindings().size()) + " bool, "
                + std::to_string(ui::allStringBindings().size()) + " string, "
                + std::to_string(ui::allButtons().size()) + " buttons)"
        );
    } catch (std::exception const& e) {
        diagOnce(gDiagAttachFailed, std::string("pause bindings FAILED: ") + e.what());
    } catch (...) {
        // Bindings missing => the entry button stays hidden (never dead).
        diagOnce(gDiagAttachFailed, "pause bindings FAILED: unknown exception");
    }
    return result;
}

} // namespace

bool installPauseUiHook() {
    try {
        return PpoPauseCtorHook::hook() == 0;
    } catch (...) {
        return false;
    }
}

void uninstallPauseUiHook() {
    try {
        PpoPauseCtorHook::unhook();
    } catch (...) {
    }
}

} // namespace ppo
