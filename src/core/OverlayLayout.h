#pragma once
// Pure layout + hit testing for the /ppo menu overlay (no LL includes, unit-tested).
//
// The overlay shows ONE list in priority order (top = highest priority):
//   section 0  local packs listed in config (config order, disabled included)
//   section 1  server packs (read-only; always applied below enabled local packs)
//   section 2  staged packs that are not listed yet
// Each non-empty section gets a header item. Painting and input share this
// layout so a click can never hit something different from what is drawn.
// Coordinates are Minecraft GUI units relative to the clipping rectangle.
#include <algorithm>
#include <vector>

namespace ppo::ui {

inline constexpr float kOverlayRowHeight    = 22.0f;
inline constexpr float kOverlayHeaderHeight = 16.0f;
inline constexpr float kOverlayTopHeight    = 42.0f; // title + subtitle
inline constexpr float kOverlayFooterHeight = 40.0f; // message + hints
inline constexpr float kOverlayPad          = 10.0f;
inline constexpr float kOverlayToggleWidth  = 22.0f;
inline constexpr float kOverlayGripWidth    = 12.0f;

struct OverlayItem {
    int   row;     // index into rows, -1 for a section header
    int   section; // 0 local, 1 server, 2 unlisted
    float top;     // content offset (0 = first item)
    float height;
};

struct OverlayLayout {
    float x = 0, y = 0, width = 0, height = 0;
    float listTop = 0, listBottom = 0; // viewport, absolute
    float footerTop = 0;
    int   firstItem = 0;               // first visible item (scroll position)
    int   maxFirstItem = 0;
    std::vector<OverlayItem> items;
    float itemY(int i) const { return listTop + items[static_cast<size_t>(i)].top - items[static_cast<size_t>(firstItem)].top; }
    bool  itemVisible(int i) const {
        if (i < firstItem || i >= static_cast<int>(items.size())) return false;
        return itemY(i) + items[static_cast<size_t>(i)].height <= listBottom + 0.01f;
    }
    float toggleLeft() const { return x + width - kOverlayPad - 4.0f - kOverlayToggleWidth; }
};

// sections[i] = section of rows[i]; rows must already be grouped 0,1,2 in order.
inline OverlayLayout overlayLayout(float screenWidth, float screenHeight, std::vector<int> const& sections, int firstItem) {
    OverlayLayout l;
    l.width  = std::max(0.0f, std::min(460.0f, screenWidth - 16.0f));
    l.height = std::max(0.0f, std::min(330.0f, screenHeight - 16.0f));
    l.x = (screenWidth - l.width) * 0.5f;
    l.y = (screenHeight - l.height) * 0.5f;
    l.listTop    = l.y + kOverlayTopHeight + 4.0f;
    l.footerTop  = l.y + l.height - kOverlayFooterHeight;
    l.listBottom = l.footerTop - 4.0f;
    float top = 0;
    int   last = -1;
    for (size_t r = 0; r < sections.size(); ++r) {
        if (sections[r] != last) {
            l.items.push_back({-1, sections[r], top, kOverlayHeaderHeight});
            top += kOverlayHeaderHeight;
            last = sections[r];
        }
        l.items.push_back({static_cast<int>(r), sections[r], top, kOverlayRowHeight});
        top += kOverlayRowHeight;
    }
    float viewport = std::max(0.0f, l.listBottom - l.listTop);
    int   n = static_cast<int>(l.items.size());
    l.maxFirstItem = 0;
    for (int i = 0; i < n; ++i) {
        if (top - l.items[static_cast<size_t>(i)].top <= viewport + 0.01f) { l.maxFirstItem = i; break; }
        l.maxFirstItem = i;
    }
    l.firstItem = n == 0 ? 0 : std::clamp(firstItem, 0, l.maxFirstItem);
    return l;
}

inline int overlayItemOfRow(OverlayLayout const& l, int row) {
    for (size_t i = 0; i < l.items.size(); ++i) if (l.items[i].row == row) return static_cast<int>(i);
    return -1;
}

// Scroll position that keeps `row` visible (and its section header when it is
// the first row of a section).
inline int overlayScrollToRow(OverlayLayout const& l, int row) {
    int item = overlayItemOfRow(l, row);
    if (item < 0) return l.firstItem;
    int want = item > 0 && l.items[static_cast<size_t>(item) - 1].row < 0 ? item - 1 : item;
    if (want < l.firstItem) return want;
    if (l.itemVisible(item)) return l.firstItem;
    float viewport = l.listBottom - l.listTop;
    float bottom = l.items[static_cast<size_t>(item)].top + l.items[static_cast<size_t>(item)].height;
    int first = l.firstItem;
    while (first < item && bottom - l.items[static_cast<size_t>(first)].top > viewport + 0.01f) ++first;
    return std::min(first, l.maxFirstItem);
}

enum class OverlayZone { None, Outside, Close, Reload, RowBody, RowToggle };
struct OverlayHit {
    OverlayZone zone = OverlayZone::None;
    int         row  = -1;
};

// Close and reload button rectangles (shared by paint and hit test).
struct OverlayRect { float x0, y0, x1, y1; bool contains(float px, float py) const { return px >= x0 && px < x1 && py >= y0 && py < y1; } };
inline OverlayRect overlayCloseRect(OverlayLayout const& l) { return {l.x + l.width - 52.0f, l.y + 6.0f, l.x + l.width - 6.0f, l.y + 22.0f}; }
inline OverlayRect overlayReloadRect(OverlayLayout const& l) { return {l.x + l.width - kOverlayPad - 126.0f, l.footerTop + 21.0f, l.x + l.width - kOverlayPad, l.footerTop + 36.0f}; }

inline OverlayHit overlayHitTest(OverlayLayout const& l, float px, float py) {
    OverlayHit hit;
    if (px < l.x || px >= l.x + l.width || py < l.y || py >= l.y + l.height) { hit.zone = OverlayZone::Outside; return hit; }
    if (overlayCloseRect(l).contains(px, py)) { hit.zone = OverlayZone::Close; return hit; }
    if (l.width >= 300.0f && overlayReloadRect(l).contains(px, py)) { hit.zone = OverlayZone::Reload; return hit; }
    if (py < l.listTop || py >= l.listBottom || px < l.x + kOverlayPad || px >= l.x + l.width - kOverlayPad) return hit;
    for (int i = l.firstItem; i < static_cast<int>(l.items.size()) && l.itemVisible(i); ++i) {
        float top = l.itemY(i);
        if (py < top || py >= top + l.items[static_cast<size_t>(i)].height) continue;
        if (l.items[static_cast<size_t>(i)].row < 0) return hit;
        hit.row  = l.items[static_cast<size_t>(i)].row;
        hit.zone = px >= l.toggleLeft() - 4.0f ? OverlayZone::RowToggle : OverlayZone::RowBody;
        return hit;
    }
    return hit;
}

// Insertion gap among section-0 rows for a drag at py: 0 = before the first
// local row, n = after the last one. Returns -1 when there are no local rows.
inline int overlayDropGap(OverlayLayout const& l, float py) {
    int n = 0, gap = -1;
    for (size_t i = 0; i < l.items.size(); ++i) {
        auto const& it = l.items[i];
        if (it.row < 0 || it.section != 0) continue;
        if (gap < 0) {
            float mid = l.listTop + it.top - l.items[static_cast<size_t>(l.firstItem)].top + it.height * 0.5f;
            if (py < mid) gap = n;
        }
        ++n;
    }
    if (n == 0) return -1;
    return gap < 0 ? n : gap;
}

// Final list index after dropping list entry `from` into gap `gap`.
inline int overlayDropIndex(int from, int gap) { return gap > from ? gap - 1 : gap; }

} // namespace ppo::ui
