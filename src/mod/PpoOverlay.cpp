#include "PpoOverlay.h"
#include "PackPriorityMod.h"
#include "core/UiPanel.h"
#include "core/OverlayLayout.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <chrono>
#include <thread>
#include <vector>
#include <ll/api/event/EventBus.h>
#include <ll/api/event/input/KeyInputEvent.h>
#include <ll/api/event/input/MouseInputEvent.h>
#include <ll/api/event/render/UIRenderEvent.h>
#include <ll/api/event/world/ClientLevelTickEvent.h>
#include <ll/api/memory/Hook.h>
#include <ll/api/service/TargetedBedrock.h>
#include <mc/client/game/ClientInstance.h>
#include <mc/client/gui/Font.h>
#include <mc/client/gui/FontHandle.h>
#include <mc/client/gui/TextMeasureData.h>
#include <mc/client/gui/CaretMeasureData.h>
#include <mc/deps/input/RectangleArea.h>
#include <mc/deps/core/math/Color.h>
#include <mc/deps/input/MouseAction.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace ppo::overlay {
namespace {
using namespace ll::event;
std::atomic<bool> running{false};
std::atomic<bool> hud{false};
std::atomic<bool> blockGrab{false};
std::atomic<unsigned> grabInFlight{0}, blockedGrabs{0};
bool grabHookInstalled = false;
std::mutex mutex;
bool pendingOpen = false, visible = false, refresh = false;
bool mouseOwned = false;
bool swallowEscapeUp = false;
bool actionKeyHeld[256] = {};
bool mouseHeld[7] = {}, mouseConsumed[7] = {};
float guiWidth = 0, guiHeight = 0, guiOriginX = 0, guiOriginY = 0;
// Actions handed from input to the client tick: 1 toggle, 2 up, 3 down, 4 forced reload, 5 move to.
int selected = 0, pendingAction = 0, firstItem = 0;
bool scrollToSelected = false;
bool confirmRestack = false, confirmRestackRemote = false, pendingRestackRemote = false;
// Drag state: a listed local row is dragged to an insertion gap among local rows.
bool dragging = false, dragMoved = false;
int dragRow = -1, dragGap = -1;
float dragStartX = 0, dragStartY = 0;
std::chrono::steady_clock::time_point lastAutoScroll{};
std::string dragFrom, dragTo;
std::string followKey;
UiView view;
std::vector<ui::PanelRow> rows;
std::string message;
ListenerPtr renderListener, keyListener, mouseListener, tickListener;
struct GrabGuard {
    GrabGuard() { grabInFlight.fetch_add(1, std::memory_order_acq_rel); }
    ~GrabGuard() { grabInFlight.fetch_sub(1, std::memory_order_acq_rel); }
};

LL_TYPE_INSTANCE_HOOK(PpoGrabMouseHook, ll::memory::HookPriority::Normal, ClientInstance, &ClientInstance::$grabMouse, void) {
    GrabGuard guard;
    if (blockGrab.load(std::memory_order_acquire)) {
        blockedGrabs.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    origin();
}

std::string rowKey(ui::PanelRow const& r) {
    return r.serverPack ? "s:" + toLower(r.listKey) : "l:" + toLower(r.source) + "|" + toLower(r.listKey);
}

bool draggable(ui::PanelRow const& r) { return r.listed && r.staged && !r.ambiguous && !r.serverPack; }

// Caller holds mutex.
std::vector<int> sectionsLocked() {
    std::vector<int> out; out.reserve(rows.size());
    for (auto const& r : rows) out.push_back(ui::overlaySection(r));
    return out;
}
ui::OverlayLayout layoutLocked() { return ui::overlayLayout(guiWidth, guiHeight, sectionsLocked(), firstItem); }

// Cursor in GUI units relative to the clipping rectangle. Caller holds mutex.
bool cursorLocked(float& px, float& py) {
    HWND window = GetForegroundWindow(); DWORD pid = 0;
    if (!window || !GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId()) return false;
    POINT point{}; RECT client{};
    if (!GetCursorPos(&point) || !ScreenToClient(window, &point) || !GetClientRect(window, &client)) return false;
    float cw = static_cast<float>(client.right - client.left), ch = static_cast<float>(client.bottom - client.top);
    if (cw <= 0 || ch <= 0 || guiWidth <= 0 || guiHeight <= 0) return false;
    px = point.x * guiWidth / cw - guiOriginX; py = point.y * guiHeight / ch - guiOriginY;
    return true;
}

void closeLocked() {
    visible = false; pendingAction = 0; dragging = false; confirmRestack = false;
    blockGrab.store(false, std::memory_order_release);
}

void tick() {
    if (!running.load()) return;
    bool active = false;
    try {
        auto client = ll::service::getClientInstance();
        if (client && client->getLocalPlayer()) active = client->getTopScreenName() == "hud_screen";
    } catch (...) {}
    hud.store(active);
    int action = 0;
    bool actionRemote = false;
    ui::PanelRow row;
    bool closed = false, restoreMouse = false;
    {
        std::lock_guard lock(mutex);
        if (pendingOpen && active) {
            pendingOpen = false; visible = true; refresh = true; selected = 0; firstItem = 0; dragging = false;
            confirmRestack = false; message.clear(); followKey.clear(); blockedGrabs.store(0);
            blockGrab.store(true, std::memory_order_release);
        }
        if (!active && visible) closeLocked();
        if (!visible) {
            closed = true; restoreMouse = mouseOwned; mouseOwned = false;
        } else {
            action = pendingAction; pendingAction = 0;
            if (action == 4) actionRemote = pendingRestackRemote;
            if (action && selected >= 0 && selected < static_cast<int>(rows.size())) row = rows[selected];
        }
    }
    if (closed) {
        if (restoreMouse) PackPriorityMod::getInstance().uiDiagLog("panel closed; blocked mouse grabs=" + std::to_string(blockedGrabs.load()));
        try { auto c = ll::service::getClientInstance(); if (restoreMouse && active && c && !c->getMouseGrabbed()) c->grabMouse(); } catch (...) {}
        return;
    }
    try {
        auto c = ll::service::getClientInstance();
        if (c && c->getMouseGrabbed()) {
            c->releaseMouse();
            std::lock_guard lock(mutex); mouseOwned = true;
        }
    } catch (...) {}
    auto& mod = PackPriorityMod::getInstance();
    if (action == 4) {
        std::string result;
        bool ok = mod.commandTrialFullRestack(result, actionRemote);
        std::lock_guard lock(mutex);
        message = ok ? "再読み込みを開始しました。表示が崩れたら入り直してください。" : "実行できません: " + result;
    } else if (action == 5) {
        std::string from, to;
        { std::lock_guard lock(mutex); from = std::move(dragFrom); to = std::move(dragTo); }
        std::string result;
        mod.uiMoveTo(from, to, result);
        std::lock_guard lock(mutex); message = result; refresh = true;
    } else if (action && !row.source.empty()) {
        std::string result;
        if (action == 1 && row.canToggle()) mod.uiSetEnabled(row.source, !row.enabled, result);
        if (action == 2 && row.canUp()) mod.uiMove(row.source, PackMove::Up, result);
        if (action == 3 && row.canDown()) mod.uiMove(row.source, PackMove::Down, result);
        std::lock_guard lock(mutex);
        if (!result.empty()) message = result;
        refresh = true;
    }
    bool load = false;
    { std::lock_guard lock(mutex); load = refresh; refresh = false; }
    if (load) {
        UiView fresh;
        bool ok = mod.uiLoadView(fresh);
        auto newRows = ok ? ui::buildOverlayRows(fresh.cfg, fresh.staged, fresh.target, fresh.serverPacks, fresh.stackUuids)
                          : std::vector<ui::PanelRow>{};
        std::lock_guard lock(mutex);
        // Keep the cursor on the same pack across reloads (its section may change).
        std::string keep = !followKey.empty() ? followKey
            : selected >= 0 && selected < static_cast<int>(rows.size()) ? rowKey(rows[selected]) : std::string{};
        view = std::move(fresh); rows = std::move(newRows);
        if (!keep.empty()) {
            for (size_t i = 0; i < rows.size(); ++i) if (rowKey(rows[i]) == keep) { selected = static_cast<int>(i); scrollToSelected = true; break; }
        }
        followKey.clear();
        selected = std::clamp(selected, 0, std::max(0, static_cast<int>(rows.size()) - 1));
        if (!ok) message = "設定を読み込めませんでした。";
    }
}

void requestReloadLocked() {
    bool remote = !view.localWorld;
    if (confirmRestack && confirmRestackRemote == remote) { pendingRestackRemote = remote; pendingAction = 4; confirmRestack = false; }
    else {
        confirmRestack = true; confirmRestackRemote = remote;
        message = remote ? "実験機能：サーバーでは UI が崩れることがあります。もう一度押すと実行します。"
                         : "実験機能：表示が崩れたら入り直してください。もう一度押すと実行します。";
    }
}

void finishDragLocked() {
    if (dragging && dragMoved && dragRow >= 0 && dragRow < static_cast<int>(rows.size()) && dragGap >= 0 && !pendingAction) {
        auto const& source = rows[dragRow];
        int to = ui::overlayDropIndex(source.listIndex, dragGap);
        if (to != source.listIndex && source.source == dragFrom) {
            for (auto const& r : rows) {
                if (!draggable(r) || r.listIndex != to) continue;
                dragTo = r.source; followKey = rowKey(source); pendingAction = 5;
                break;
            }
        }
    }
    dragging = false; dragMoved = false; dragRow = dragGap = -1;
}

void mouse(input::MouseInputEvent& ev) {
    if (!running.load()) return;
    int action = static_cast<unsigned char>(ev.actionButtonId());
    bool button = action >= MouseAction::ActionLeft && action <= MouseAction::ActionX2 && action != MouseAction::ActionWheel;
    bool down = ev.buttonData() > 0;
    std::lock_guard lock(mutex);
    if (button && !down && mouseConsumed[action]) {
        mouseConsumed[action] = false; mouseHeld[action] = false; ev.cancel();
        if (action == MouseAction::ActionLeft && dragging) {
            if (visible && hud.load()) finishDragLocked();
            else { dragging = false; dragRow = dragGap = -1; }
        }
        return;
    }
    if (!visible || !hud.load()) {
        if (button) mouseHeld[action] = down;
        return;
    }
    // Only while Minecraft is the foreground window (same rule as before).
    HWND window = GetForegroundWindow(); DWORD pid = 0;
    if (!window || !GetWindowThreadProcessId(window, &pid) || pid != GetCurrentProcessId()) return;
    float px = 0, py = 0;
    bool haveCursor = cursorLocked(px, py);
    if (button) {
        bool freshPress = down && !mouseHeld[action] && !mouseConsumed[action];
        if (freshPress) mouseConsumed[action] = true;
        if (!down && mouseHeld[action]) { mouseHeld[action] = false; return; }
        ev.cancel();
        if (action != MouseAction::ActionLeft || !freshPress || pendingAction || !haveCursor) return;
        auto l = layoutLocked();
        auto hit = ui::overlayHitTest(l, px, py);
        if (hit.zone != ui::OverlayZone::Reload) confirmRestack = false;
        switch (hit.zone) {
        case ui::OverlayZone::Close: closeLocked(); break;
        case ui::OverlayZone::Reload: requestReloadLocked(); break;
        case ui::OverlayZone::RowToggle:
            selected = hit.row;
            if (rows[hit.row].canToggle()) pendingAction = 1;
            break;
        case ui::OverlayZone::RowBody:
            selected = hit.row;
            if (draggable(rows[hit.row])) {
                dragging = true; dragMoved = false; dragRow = hit.row; dragGap = -1;
                dragStartX = px; dragStartY = py; dragFrom = rows[hit.row].source;
            }
            break;
        default: break;
        }
        return;
    }
    ev.cancel();
    if (action == MouseAction::ActionWheel) {
        firstItem = std::max(0, firstItem + (ev.buttonData() > 0 ? -2 : 2));
        firstItem = std::min(firstItem, layoutLocked().maxFirstItem);
        return;
    }
    if (dragging && haveCursor && (action == MouseAction::ActionMove || action == MouseAction::ActionMoveRelative)) {
        if (std::abs(px - dragStartX) >= 3 || std::abs(py - dragStartY) >= 3) dragMoved = true;
        auto l = layoutLocked();
        auto now = std::chrono::steady_clock::now();
        if (dragMoved && now - lastAutoScroll > std::chrono::milliseconds(110)) {
            if (py < l.listTop + 8 && firstItem > 0) { --firstItem; lastAutoScroll = now; l = layoutLocked(); }
            else if (py > l.listBottom - 8 && firstItem < l.maxFirstItem) { ++firstItem; lastAutoScroll = now; l = layoutLocked(); }
        }
        dragGap = ui::overlayDropGap(l, py);
    }
}

void key(input::KeyInputEvent& ev) {
    if (!running.load()) return;
    int code = ev.keyCode();
    // Esc, Enter, Space, PageUp/PageDown, Home/End, arrows.
    if (code != 27 && code != 13 && code != 32 && !(code >= 33 && code <= 40)) return;
    std::lock_guard lock(mutex);
    if (code == 27 && !ev.isDown() && swallowEscapeUp) { swallowEscapeUp = false; ev.cancel(); return; }
    bool actionKey = code == 13 || code == 32;
    if (actionKey && !ev.isDown() && actionKeyHeld[code]) { actionKeyHeld[code] = false; ev.cancel(); return; }
    if (!hud.load() || !visible) return;
    ev.cancel();
    if (!ev.isDown()) return;
    if (actionKey && actionKeyHeld[code]) return;
    if (actionKey) actionKeyHeld[code] = true;
    if (code == 27) { closeLocked(); swallowEscapeUp = true; return; }
    if (dragging || pendingAction) return;
    int n = static_cast<int>(rows.size());
    if (n == 0) return;
    bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
    confirmRestack = false;
    if (actionKey) { if (rows[selected].canToggle()) pendingAction = 1; return; }
    if (shift && (code == 38 || code == 40)) {
        auto const& r = rows[selected];
        if (code == 38 && r.canUp()) { pendingAction = 2; followKey = rowKey(r); }
        if (code == 40 && r.canDown()) { pendingAction = 3; followKey = rowKey(r); }
        return;
    }
    int page = 6;
    if (code == 38) selected = std::max(0, selected - 1);
    else if (code == 40) selected = std::min(n - 1, selected + 1);
    else if (code == 33) selected = std::max(0, selected - page);
    else if (code == 34) selected = std::min(n - 1, selected + page);
    else if (code == 36) selected = 0;
    else if (code == 35) selected = n - 1;
    else return;
    scrollToSelected = true;
}

// ---- painting ----
struct Palette {
    mce::Color panel{0.055f, 0.06f, 0.065f, 1.0f};
    mce::Color line{0.20f, 0.215f, 0.225f, 1.0f};
    mce::Color text{0.96f, 0.965f, 0.96f, 1.0f};
    mce::Color muted{0.62f, 0.64f, 0.65f, 1.0f};
    mce::Color dim{0.42f, 0.44f, 0.45f, 1.0f};
    mce::Color accent{0.40f, 0.86f, 0.52f, 1.0f};
    mce::Color pending{1.0f, 0.76f, 0.32f, 1.0f};
    mce::Color warn{1.0f, 0.48f, 0.42f, 1.0f};
    mce::Color hover{0.105f, 0.115f, 0.12f, 1.0f};
    mce::Color select{0.15f, 0.165f, 0.175f, 1.0f};
    mce::Color trackOff{0.25f, 0.265f, 0.275f, 1.0f};
    mce::Color knob{0.97f, 0.97f, 0.97f, 1.0f};
    mce::Color button{0.14f, 0.15f, 0.16f, 1.0f};
};

void render(render::AfterUIRenderEvent& ev) {
    if (!running.load() || !hud.load() || ev.screenView().getScreenName() != "hud_screen") return;
    UiView current; std::vector<ui::PanelRow> copy; std::string note;
    int cursor = 0, gap = -1, draggedRow = -1; bool dragActive = false, confirming = false;
    float mx = -1, my = -1;
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto& ctx = ev.uiRenderContext();
    auto rect = ctx.getFullClippingRectangle();
    float width = rect._x1 - rect._x0, height = rect._y1 - rect._y0;
    ui::OverlayLayout l;
    {
        std::lock_guard lock(mutex);
        if (!visible) return;
        guiWidth = width; guiHeight = height; guiOriginX = rect._x0; guiOriginY = rect._y0;
        l = layoutLocked();
        if (scrollToSelected) { firstItem = ui::overlayScrollToRow(l, selected); scrollToSelected = false; l = layoutLocked(); }
        firstItem = l.firstItem;
        current = view; copy = rows; note = message; cursor = selected; confirming = confirmRestack;
        dragActive = dragging && dragMoved; gap = dragGap; draggedRow = dragRow;
        if (!cursorLocked(mx, my)) mx = my = -1;
    }
    if (l.width < 260 || l.height < 170) return;
    auto handle = client->getUnicodeFontHandle();
    Font* font = handle.mDefaultFont.get();
    if (!font) font = client->getFontHandle().mDefaultFont.get();
    if (!font) return;
    struct RestoreAlpha {
        MinecraftUIRenderContext& ctx;
        float value;
        ~RestoreAlpha() { try { ctx.setTextAlpha(value); } catch (...) {} }
    } restore{ctx, ctx.getTextAlpha()};
    ctx.setTextAlpha(1.0f);
    Palette c;
    float ox = rect._x0, oy = rect._y0;
    auto box = [&](float x0, float y0, float x1, float y1, mce::Color const& color, float alpha = 1.0f) {
        RectangleArea a; a._x0 = ox + x0; a._y0 = oy + y0; a._x1 = ox + x1; a._y1 = oy + y1; ctx.fillRectangle(a, color, alpha);
    };
    auto text = [&](float px, float py, float right, std::string value, mce::Color const& color, float scale = 1.0f,
                    ::ui::TextAlignment align = ::ui::TextAlignment::Left) {
        RectangleArea a; a._x0 = ox + px; a._y0 = oy + py; a._x1 = ox + right; a._y1 = oy + py + 12 * scale;
        TextMeasureData measure{scale, 0.0f, false, false, false, align};
        CaretMeasureData caret{0, false};
        ctx.drawText(*font, a, std::move(value), color, 1.0f, align, measure, caret);
    };
    // Width budget in display units (1 unit ~ 6 px at scale 1).
    auto fit = [](std::string const& s, float px, float scale) {
        return ui::truncateDisplay(ui::sanitizeDisplayText(s), std::max(3, static_cast<int>(px / (6.0f * scale))));
    };
    float x = l.x, y = l.y, w = l.width, h = l.height, pad = ui::kOverlayPad;

    // Frame: panel with a 1px outline.
    box(x - 1, y - 1, x + w + 1, y + h + 1, c.line);
    box(x, y, x + w, y + h, c.panel, 0.97f);

    // Header.
    text(x + pad, y + 8, x + w - 60, "リソースパックの優先度", c.text, 1.1f);
    auto closeR = ui::overlayCloseRect(l);
    bool closeHover = closeR.contains(mx, my);
    if (closeHover) box(closeR.x0, closeR.y0, closeR.x1, closeR.y1, c.button);
    text(closeR.x0, closeR.y0 + 4, closeR.x1, "Esc 閉じる", closeHover ? c.text : c.muted, 0.8f, ::ui::TextAlignment::Center);
    std::string scope = current.target.perServer ? "サーバー別設定「" + current.target.profile + "」" : "全体設定";
    std::string badge;
    mce::Color badgeColor = c.pending;
    if (!current.configError.empty()) { badge = "設定ファイルを読み込めません"; badgeColor = c.warn; }
    else if (!current.cfg.enabled) { badge = "MOD が無効です（enabled=false）"; badgeColor = c.warn; }
    else if (isEditTargetDisabled(current.cfg, current.target)) { badge = "このサーバーでは無効"; badgeColor = c.warn; }
    else if (current.pendingApply) badge = "● 未反映の変更あり — 入り直すと反映";
    float badgeWidth = badge.empty() ? 0.0f : std::min(w * 0.55f, static_cast<float>(ui::displayWidth(badge)) * 6.0f * 0.8f + 4.0f);
    text(x + pad, y + 25, x + w - pad - badgeWidth - 8, fit(scope + " ・ 上にあるほど優先", w - 2 * pad - badgeWidth - 8, 0.8f), c.muted, 0.8f);
    if (!badge.empty()) text(x + w - pad - badgeWidth, y + 25, x + w - pad, fit(badge, badgeWidth, 0.8f), badgeColor, 0.8f, ::ui::TextAlignment::Right);
    box(x, y + ui::kOverlayTopHeight, x + w, y + ui::kOverlayTopHeight + 1, c.line);

    // List.
    float left = x + pad, right = x + w - pad;
    float toggleX = l.toggleLeft();
    float statusRight = toggleX - 8;
    float statusWidth = 74;
    float nameLeft = left + ui::kOverlayGripWidth + 4;
    float nameRight = statusRight - statusWidth - 6;
    int localCount = 0;
    for (auto const& r : copy) if (ui::overlaySection(r) == 0) ++localCount;
    char const* headers[] = {"ローカル", "サーバー提供（変更不可）", "未使用のパック"};
    int visibleCount = 0;
    for (int i = l.firstItem; i < static_cast<int>(l.items.size()) && l.itemVisible(i); ++i, ++visibleCount) {
        auto const& item = l.items[static_cast<size_t>(i)];
        float top = l.itemY(i);
        if (item.row < 0) {
            std::string label = headers[std::clamp(item.section, 0, 2)];
            if (item.section == 0) label += "  " + std::to_string(localCount);
            text(left + 2, top + 5, right, label, c.dim, 0.75f);
            continue;
        }
        auto const& r = copy[static_cast<size_t>(item.row)];
        bool isCursor = item.row == cursor;
        bool isHover = !dragActive && mx >= left && mx < right && my >= top && my < top + item.height;
        bool isDragged = dragActive && item.row == draggedRow;
        if (isCursor) box(left, top, right, top + item.height - 1, c.select);
        else if (isHover) box(left, top, right, top + item.height - 1, c.hover);
        if (isCursor) box(left, top, left + 2, top + item.height - 1, c.accent);
        // Grip (local listed rows only): three short bars.
        if (draggable(r)) {
            mce::Color grip = isHover || isCursor || isDragged ? c.muted : c.dim;
            for (int b = 0; b < 3; ++b) box(left + 5, top + 7 + b * 3, left + 11, top + 8 + b * 3, grip);
        }
        auto status = ui::overlayRowStatus(r, !current.stackUuids.empty());
        bool off = status.tone == ui::RowTone::Off;
        std::string name = ui::sanitizeDisplayText(r.name);
        if (name.empty()) name = "(名前なし)";
        std::string prefix = r.listed && !r.serverPack ? std::to_string(r.listIndex + 1) + "  " : "";
        if (r.serverPack && r.serverRequired) prefix = "必須  ";
        float nameScale = 0.95f;
        text(nameLeft, top + 6, nameRight, fit(prefix + name, nameRight - nameLeft, nameScale),
             isDragged ? c.dim : off ? c.muted : c.text, nameScale);
        mce::Color statusColor = status.tone == ui::RowTone::Active ? c.accent
            : status.tone == ui::RowTone::Pending ? c.pending : status.tone == ui::RowTone::Warn ? c.warn : c.dim;
        text(statusRight - statusWidth, top + 7, statusRight, fit(status.text, statusWidth, 0.8f), statusColor, 0.8f, ::ui::TextAlignment::Right);
        // Switch.
        if (!r.serverPack) {
            float ty = top + 6, tw = ui::kOverlayToggleWidth;
            bool on = r.listed && r.enabled;
            bool usable = r.canToggle();
            bool toggleHover = isHover && mx >= toggleX - 4;
            mce::Color track = on ? c.accent : c.trackOff;
            box(toggleX, ty, toggleX + tw, ty + 10, track, usable ? (toggleHover ? 1.0f : 0.9f) : 0.35f);
            float kx = on ? toggleX + tw - 9 : toggleX + 1;
            box(kx, ty + 1, kx + 8, ty + 9, c.knob, usable ? 1.0f : 0.4f);
        }
    }
    // Drop indicator.
    if (dragActive && gap >= 0) {
        int seen = 0; float lineY = -1;
        for (int i = 0; i < static_cast<int>(l.items.size()); ++i) {
            auto const& item = l.items[static_cast<size_t>(i)];
            if (item.row < 0 || item.section != 0) continue;
            if (seen == gap) { lineY = l.itemY(i) - 1; break; }
            ++seen;
            if (seen == gap) lineY = l.itemY(i) + item.height - 1;
        }
        if (lineY >= l.listTop - 2 && lineY <= l.listBottom + 1) {
            box(left, lineY - 1, right, lineY + 1, c.accent);
            box(left, lineY - 3, left + 2, lineY + 3, c.accent);
        }
    }
    if (copy.empty()) text(left, l.listTop + 8, right, "packs フォルダーにパックがありません。", c.muted, 0.9f);
    // Scroll indicator.
    if (l.maxFirstItem > 0 && !l.items.empty()) {
        float trackH = l.listBottom - l.listTop;
        float frac = static_cast<float>(visibleCount) / static_cast<float>(l.items.size());
        float thumbH = std::max(12.0f, trackH * frac);
        float pos = static_cast<float>(l.firstItem) / static_cast<float>(l.maxFirstItem);
        float ty = l.listTop + (trackH - thumbH) * pos;
        box(x + w - 4, ty, x + w - 2, ty + thumbH, c.line);
    }

    // Footer.
    float fy = l.footerTop;
    box(x, fy, x + w, fy + 1, c.line);
    bool haveRow = cursor >= 0 && cursor < static_cast<int>(copy.size());
    std::string hint;
    mce::Color hintColor = c.muted;
    if (!note.empty()) { hint = note; hintColor = c.text; }
    else if (haveRow) {
        auto const& r = copy[static_cast<size_t>(cursor)];
        if (r.serverPack) hint = current.cfg.serverUiPriority
            ? "サーバーのパックです。ローカルの有効パックが上に適用されますが、UI はサーバー側を優先します。"
            : "サーバーのパックです。ローカルの有効パックが上に適用されます。";
        else if (r.ambiguous) hint = "同じパックが重複して登録されています。config.json を確認してください。";
        else if (!r.staged) hint = "packs フォルダーにファイルがありません。";
        else if (!r.listed) hint = "スイッチをオンにすると、ローカル一覧の最後に追加されます。";
        else hint = "ドラッグまたは Shift+↑↓ で順序を変更。無効でも順序は保持されます。";
    }
    text(left, fy + 7, right, fit(hint, right - left, 0.8f), confirming ? c.pending : hintColor, 0.8f);
    bool showReload = w >= 300;
    auto reloadR = ui::overlayReloadRect(l);
    float keysRight = showReload ? reloadR.x0 - 8 : right;
    text(left, fy + 24, keysRight, fit("↑↓ 選択   Space 切替   Shift+↑↓ 移動   ドラッグで並べ替え", keysRight - left, 0.75f), c.dim, 0.75f);
    if (showReload) {
        bool reloadHover = reloadR.contains(mx, my);
        box(reloadR.x0, reloadR.y0, reloadR.x1, reloadR.y1, confirming ? mce::Color{0.30f, 0.22f, 0.10f, 1.0f} : reloadHover ? c.select : c.button);
        text(reloadR.x0, reloadR.y0 + 4, reloadR.x1, confirming ? "もう一度押して実行" : "今すぐ再読み込み（実験）",
             confirming ? c.pending : reloadHover ? c.text : c.muted, 0.75f, ::ui::TextAlignment::Center);
    }
    ctx.flushText(0.016f, std::nullopt);
}
}

bool install(std::weak_ptr<ll::mod::Mod> owner) {
    try {
        if (PpoGrabMouseHook::hook() != 0) return false;
        grabHookInstalled = true;
        auto& bus = EventBus::getInstance(); running.store(true);
        tickListener = bus.emplaceListener<world::ClientLevelTickEvent>([](auto&) { try { tick(); } catch (...) {} }, EventPriority::Normal, owner);
        keyListener = bus.emplaceListener<input::KeyInputEvent>([](auto& e) { try { key(e); } catch (...) {} }, EventPriority::Highest, owner);
        mouseListener = bus.emplaceListener<input::MouseInputEvent>([](auto& e) { try { mouse(e); } catch (...) {} }, EventPriority::Highest, owner);
        renderListener = bus.emplaceListener<render::AfterUIRenderEvent>([](auto& e) { try { render(e); } catch (...) {} }, EventPriority::Normal, owner);
        return true;
    } catch (...) { uninstall(); return false; }
}
bool uninstall() {
    running.store(false); hud.store(false); blockGrab.store(false, std::memory_order_release);
    auto& bus = EventBus::getInstance();
    for (auto* p : {&tickListener, &keyListener, &mouseListener, &renderListener}) if (*p) { bus.removeListener(*p); p->reset(); }
    bool restoreMouse = false;
    { std::lock_guard lock(mutex); restoreMouse=mouseOwned; mouseOwned=false; visible=false; pendingOpen=false; pendingAction=0; dragging=false; confirmRestack=false; swallowEscapeUp=false; std::fill(std::begin(actionKeyHeld),std::end(actionKeyHeld),false); }
    try { auto c=ll::service::getClientInstance(); if (restoreMouse && c && c->getTopScreenName()=="hud_screen" && !c->getMouseGrabbed()) c->grabMouse(); } catch (...) {}
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (grabInFlight.load(std::memory_order_acquire) != 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::yield();
    }
    if (grabHookInstalled) {
        if (!PpoGrabMouseHook::unhook()) return false;
        grabHookInstalled = false;
    }
    return true;
}
bool open(std::string& result) {
    if (!running.load()) { result="パネルを利用できません。"; return false; }
    std::lock_guard lock(mutex); pendingOpen=true; result="チャットを閉じるとパネルを開きます。"; return true;
}
}
