// Pause-screen settings panel: row model, paging and the JSON UI pack.
// See UiPanel.h. No LeviLamina includes (unit-tested standalone).

#include "UiPanel.h"

#include <algorithm>
#include <set>

#include <nlohmann/json.hpp>

namespace ppo::ui {

using nlohmann::ordered_json;

namespace {

// Same matching rule as /ppo: source file/folder name, alias or UUID,
// case-insensitive. Returns the staged index or -1.
int findStaged(std::vector<StagedPack> const& staged, std::string const& key) {
    std::string k = toLower(key);
    for (size_t i = 0; i < staged.size(); ++i) {
        auto const& s = staged[i];
        if (toLower(s.source) == k || toLower(s.uuid) == k) return static_cast<int>(i);
        for (auto const& a : s.aliases) {
            if (toLower(a) == k) return static_cast<int>(i);
        }
    }
    return -1;
}

std::string displayName(StagedPack const& s) { return s.name.empty() ? s.source : s.name; }

} // namespace

std::vector<PanelRow> buildPanelRows(
    AppConfig const&               cfg,
    std::vector<StagedPack> const& staged,
    EditTarget const&              target
) {
    // The edited list as (key, enabled) pairs.
    std::vector<std::pair<std::string, bool>> list;
    if (target.perServer) {
        for (auto const& se : cfg.servers) {
            if (se.match == target.profile && se.packs.has_value()) {
                for (auto const& e : *se.packs) list.emplace_back(e, true); // listed = enabled
                break;
            }
        }
    } else {
        for (auto const& p : cfg.packs) list.emplace_back(p.source, p.enabled);
    }

    std::vector<PanelRow> rows;
    std::set<int>         used;
    int const             listSize = static_cast<int>(list.size());
    // Duplicate detection: two listed rows are ambiguous when they share the
    // same list key (case-insensitive, e.g. "A.mcpack" twice) or resolve to
    // the same staged pack (alias/UUID duplicate, e.g. winner source + loser
    // alias of one UUID). The first occurrence wins; later ones are marked
    // ambiguous (display-only, actions disabled) so a press can never target
    // the wrong entry. Missing-file rows (si < 0) only dedupe by key.
    std::set<std::string> seenKeys;
    std::set<int>         seenStaged;
    for (int i = 0; i < listSize && static_cast<int>(rows.size()) < kMaxRows; ++i) {
        PanelRow r;
        r.listKey   = list[i].first;
        r.listed    = true;
        r.enabled   = list[i].second;
        r.listIndex = i;
        r.listSize  = listSize;
        int si      = findStaged(staged, r.listKey);
        std::string nkey = toLower(r.listKey);
        bool dupKey = !seenKeys.insert(nkey).second;
        bool dupStaged = (si >= 0 && !seenStaged.insert(si).second);
        if (dupKey || dupStaged) r.ambiguous = true;
        if (si >= 0) {
            r.staged = true;
            r.source = staged[static_cast<size_t>(si)].source;
            r.name   = displayName(staged[static_cast<size_t>(si)]);
            used.insert(si);
        } else {
            r.name = r.listKey;
        }
        rows.push_back(std::move(r));
    }
    for (size_t i = 0; i < staged.size() && static_cast<int>(rows.size()) < kMaxRows; ++i) {
        if (used.count(static_cast<int>(i))) continue;
        PanelRow r;
        r.source   = staged[i].source;
        r.name     = displayName(staged[i]);
        r.staged   = true;
        r.listSize = listSize;
        rows.push_back(std::move(r));
    }
    return rows;
}

void appendServerRows(std::vector<PanelRow>& rows, std::vector<ServerDisplayInfo> serverPacks) {
    std::stable_sort(serverPacks.begin(), serverPacks.end(), [](auto const& a, auto const& b) {
        if (a.appliedIndex < 0) return false;
        if (b.appliedIndex < 0) return true;
        return a.appliedIndex < b.appliedIndex;
    });
    for (auto const& pack : serverPacks) {
        if (static_cast<int>(rows.size()) >= kMaxRows) break;
        PanelRow row;
        row.name = pack.name.empty() || pack.name == "?" ? pack.uuid : pack.name;
        row.listKey = pack.uuid;
        row.serverPack = true;
        row.serverRequired = pack.required;
        row.appliedIndex = pack.appliedIndex;
        rows.push_back(std::move(row));
    }
}

void matchServerStack(ServerDisplayInfo& pack, std::vector<std::string> const& uuids, std::vector<std::string> const& names, bool managedUuid) {
    int matches = 0;
    pack.appliedIndex = -1;
    pack.name.clear();
    for (size_t i = 0; i < uuids.size(); ++i) {
        if (toLower(uuids[i]) != toLower(pack.uuid)) continue;
        ++matches;
        pack.appliedIndex = static_cast<int>(i);
        if (i < names.size()) pack.name = names[i];
    }
    if (matches != 1 || managedUuid) { pack.appliedIndex = -1; pack.name.clear(); }
}

void orderRowsByApplied(std::vector<PanelRow>& rows, std::vector<StagedPack> const& staged, std::vector<std::string> const& stackUuids, bool showSettings) {
    for (auto& row : rows) {
        if (row.serverPack || !row.staged || row.ambiguous) continue;
        auto it = std::find_if(staged.begin(), staged.end(), [&](auto const& pack) { return toLower(pack.source) == toLower(row.source); });
        if (it == staged.end()) continue;
        int found = -1, count = 0;
        for (size_t i = 0; i < stackUuids.size(); ++i) if (toLower(stackUuids[i]) == toLower(it->uuid)) { found = static_cast<int>(i); ++count; }
        row.appliedIndex = count == 1 ? found : -1;
    }
    if (showSettings) {
        // Configured local rows remain in configuration order, including disabled entries.
        // Server rows are separately labelled and never take part in local editing.
        std::stable_sort(rows.begin(), rows.end(), [](auto const& a, auto const& b) {
            auto group = [](auto const& r) { return r.serverPack ? 1 : r.listed ? 0 : 2; };
            return group(a) < group(b);
        });
    } else {
        // Confirmed applied positions first; inactive and unknown rows remain stable after them.
        std::stable_sort(rows.begin(), rows.end(), [](auto const& a, auto const& b) {
            if (a.appliedIndex < 0) return false;
            if (b.appliedIndex < 0) return true;
            return a.appliedIndex < b.appliedIndex;
        });
    }
}

int overlaySection(PanelRow const& r) { return r.serverPack ? 1 : r.listed ? 0 : 2; }

std::vector<PanelRow> buildOverlayRows(
    AppConfig const&                      cfg,
    std::vector<StagedPack> const&        staged,
    EditTarget const&                     target,
    std::vector<ServerDisplayInfo> const& serverPacks,
    std::vector<std::string> const&       stackUuids
) {
    auto rows = buildPanelRows(cfg, staged, target);
    appendServerRows(rows, serverPacks);
    orderRowsByApplied(rows, staged, stackUuids, true); // listed, server, unlisted
    std::stable_sort(rows.begin(), rows.end(), [](auto const& a, auto const& b) { return overlaySection(a) < overlaySection(b); });
    return rows;
}

RowStatus overlayRowStatus(PanelRow const& r, bool haveStack) {
    if (r.serverPack) {
        if (r.appliedIndex >= 0) return {"適用中 " + std::to_string(r.appliedIndex + 1) + "位", RowTone::Active};
        return {"位置不明", RowTone::Off};
    }
    if (r.ambiguous) return {"重複・操作不可", RowTone::Warn};
    if (!r.staged) return {"ファイルなし", RowTone::Warn};
    if (!r.listed) return {"未使用", RowTone::Off};
    if (!haveStack) return {r.enabled ? "有効" : "無効", r.enabled ? RowTone::Active : RowTone::Off};
    if (r.enabled) return r.appliedIndex >= 0 ? RowStatus{"適用中", RowTone::Active} : RowStatus{"再参加で適用", RowTone::Pending};
    return r.appliedIndex >= 0 ? RowStatus{"再参加で解除", RowTone::Pending} : RowStatus{"無効", RowTone::Off};
}

int pageCount(int rows) {
    if (rows <= 0) return 1;
    return (rows + kRowsPerPage - 1) / kRowsPerPage;
}

int clampPage(int page, int rows) {
    int n = pageCount(rows);
    if (page < 0) return 0;
    if (page >= n) return n - 1;
    return page;
}

std::string truncateUtf8(std::string const& s, int maxChars) {
    if (maxChars <= 0) return {};
    int    count = 0;
    size_t i     = 0;
    while (i < s.size()) {
        unsigned char c   = static_cast<unsigned char>(s[i]);
        size_t        len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
        if (count == maxChars) return s.substr(0, i) + "\xE2\x80\xA6"; // "…"
        i += len;
        ++count;
    }
    return s;
}

namespace {

// Decode one UTF-8 codepoint at s[i]. Returns its byte length (>= 1);
// cp = -1 for an invalid/truncated/overlong sequence (length 1).
size_t decodeUtf8(std::string const& s, size_t i, long& cp) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t        len;
    long          v;
    if (c < 0x80) {
        cp = c;
        return 1;
    } else if ((c >> 5) == 0x6) {
        len = 2;
        v   = c & 0x1F;
    } else if ((c >> 4) == 0xE) {
        len = 3;
        v   = c & 0x0F;
    } else if ((c >> 3) == 0x1E) {
        len = 4;
        v   = c & 0x07;
    } else {
        cp = -1;
        return 1;
    }
    if (i + len > s.size()) {
        cp = -1;
        return 1;
    }
    for (size_t k = 1; k < len; ++k) {
        unsigned char cc = static_cast<unsigned char>(s[i + k]);
        if ((cc >> 6) != 0x2) {
            cp = -1;
            return 1;
        }
        v = (v << 6) | (cc & 0x3F);
    }
    static long const kMin[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (v < kMin[len] || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
        cp = -1;
        return 1;
    }
    cp = v;
    return len;
}

bool isWide(long cp) {
    return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3)
        || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60)
        || (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) || (cp >= 0x20000 && cp <= 0x3FFFD);
}

int cpWidth(long cp) { return isWide(cp) ? 2 : 1; }

constexpr int  kEllipsisUnits = 2;
char const*    kEllipsis      = "\xE2\x80\xA6"; // "…"

} // namespace

std::string sanitizeDisplayText(std::string const& s) {
    std::string out;
    out.reserve(s.size());
    bool pendingSpace = false;
    auto emit         = [&](std::string const& piece) {
        if (pendingSpace && !out.empty()) out.push_back(' ');
        pendingSpace = false;
        out += piece;
    };
    size_t i = 0;
    while (i < s.size()) {
        long   cp  = 0;
        size_t len = decodeUtf8(s, i, cp);
        if (cp == 0xA7) { // § formatting code: drop it and the next codepoint
            i += len;
            if (i < s.size()) {
                long skip = 0;
                i += decodeUtf8(s, i, skip);
            }
            continue;
        }
        bool space = cp == ' ' || cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F) || cp == 0x2028
                  || cp == 0x2029 || cp == 0xA0 || cp == 0x3000;
        if (cp == -1) {
            emit("?");
        } else if (space) {
            pendingSpace = true; // collapse runs; leading/trailing dropped
        } else {
            emit(s.substr(i, len));
        }
        i += len;
    }
    return out;
}

int displayWidth(std::string const& s) {
    int    w = 0;
    size_t i = 0;
    while (i < s.size()) {
        long cp = 0;
        i += decodeUtf8(s, i, cp);
        w += cp < 0 ? 1 : cpWidth(cp);
    }
    return w;
}

std::string truncateDisplay(std::string const& s, int maxUnits) {
    if (maxUnits <= 0) return {};
    if (displayWidth(s) <= maxUnits) return s;
    int    budget = maxUnits - kEllipsisUnits;
    int    w      = 0;
    size_t i      = 0;
    while (i < s.size()) {
        long   cp  = 0;
        size_t len = decodeUtf8(s, i, cp);
        int    cw  = cp < 0 ? 1 : cpWidth(cp);
        if (w + cw > budget) break;
        w += cw;
        i += len;
    }
    std::string head = s.substr(0, i);
    while (!head.empty() && head.back() == ' ') head.pop_back();
    if (maxUnits < kEllipsisUnits) return head;
    return head + kEllipsis;
}

std::string formatRowName(PanelRow const& r) {
    std::string pos  = r.listed ? std::to_string(r.listIndex + 1) + ". " : "\xEF\xBC\x8D "; // "－ "
    std::string name = sanitizeDisplayText(r.name);
    if (name.empty()) name = "(名前なし)"; // e.g. a name made only of newlines
    return truncateDisplay(pos + name, kNameWidthUnits);
}

std::string formatRowState(PanelRow const& r, bool perServer) {
    char const* t;
    if (r.ambiguous) t = "重複：config.json を確認";
    else if (!r.staged) t = "ファイルなし：packs を確認";
    else if (r.listed) t = r.enabled ? "有効" : "無効";
    else t = perServer ? "このサーバーでは使わない" : "未登録（無効）";
    return truncateDisplay(t, kStateWidthUnits);
}

std::string rowBinding(int row, char const* field) {
    return "#ppo_row_" + std::to_string(row) + "_" + field;
}

std::string rowButton(int row, char const* action) {
    return "button.ppo_row_" + std::to_string(row) + "_" + action;
}

std::vector<std::string> allBoolBindings() {
    std::vector<std::string> v{kBindAvailable, kBindPanelVisible, kBindPrevEnabled, kBindNextEnabled, kBindEmptyVisible};
    for (int r = 0; r < kRowsPerPage; ++r) {
        for (char const* f : {kRowVisible, kRowCanToggle, kRowCanUp, kRowCanDown}) v.push_back(rowBinding(r, f));
    }
    return v;
}

std::vector<std::string> allStringBindings() {
    std::vector<std::string> v{kBindTarget, kBindState, kBindMessage, kBindPage};
    for (int r = 0; r < kRowsPerPage; ++r) {
        for (char const* f : {kRowName, kRowState, kRowToggleText}) v.push_back(rowBinding(r, f));
    }
    return v;
}

std::vector<std::string> allButtons() {
    std::vector<std::string> v{kBtnOpen, kBtnClose, kBtnPrev, kBtnNext};
    for (int r = 0; r < kRowsPerPage; ++r) {
        for (char const* a : {kRowToggle, kRowUp, kRowDown}) v.push_back(rowButton(r, a));
    }
    return v;
}

// ---- JSON UI generation ----

namespace {

ordered_json globalBinding(std::string const& name, char const* override_ = nullptr) {
    ordered_json b = ordered_json::object();
    b["binding_name"] = name;
    if (override_) b["binding_name_override"] = override_;
    b["binding_type"] = "global";
    return b;
}

ordered_json one(std::string const& key, ordered_json body) {
    ordered_json o = ordered_json::object();
    o[key]         = std::move(body);
    return o;
}

// Plain label bound to a global string binding (text = binding name).
ordered_json boundLabel(std::string const& binding, ordered_json color, double scale = 1.0) {
    ordered_json l    = ordered_json::object();
    l["type"]         = "label";
    l["size"]         = ordered_json::array({"100%", "default"});
    l["text"]         = binding;
    l["color"]        = std::move(color);
    l["shadow"]       = false;
    if (scale != 1.0) l["font_scale_factor"] = scale;
    l["bindings"]     = ordered_json::array({globalBinding(binding)});
    return l;
}

ordered_json staticLabel(std::string const& text, ordered_json color, char const* align = "left") {
    ordered_json l      = ordered_json::object();
    l["type"]           = "label";
    l["size"]           = ordered_json::array({"100%", "default"});
    l["text"]           = text;
    l["color"]          = std::move(color);
    l["text_alignment"] = align;
    l["shadow"]         = false;
    return l;
}

ordered_json padding(int h) {
    ordered_json p = ordered_json::object();
    p["type"]      = "panel";
    p["size"]      = ordered_json::array({"100%", h});
    return p;
}

// A light text button. text may be a static string or a "#binding" (then
// textBinding=true). enabledBinding (optional) drives #enabled (locked look,
// presses ignored while false).
ordered_json button(
    char const*        pressed,
    std::string const& text,
    bool               textBinding,
    std::string const& ttsName,
    ordered_json       size,
    std::string const& enabledBinding = {}
) {
    ordered_json b                = ordered_json::object();
    b["$pressed_button_name"]     = pressed;
    b["$button_text"]             = text;
    if (textBinding) b["$button_text_binding_type"] = "global";
    b["$button_tts_name"]         = ttsName;
    b["$focus_id"]                = pressed;
    b["size"]                     = std::move(size);
    if (!enabledBinding.empty()) {
        b["$button_bindings"] = ordered_json::array({globalBinding(enabledBinding, "#enabled")});
    }
    return b;
}

ordered_json const kWhite = ordered_json::array({1.0, 1.0, 1.0});
ordered_json const kGrey  = ordered_json::array({0.90, 0.90, 0.90});
ordered_json const kGold  = ordered_json::array({1.0, 0.86, 0.45});

// One-line label slot: a fixed-height panel that clips its child, so even a
// label that still wraps (width estimate miss, unexpected glyph widths)
// can only draw inside its own line and never over the next row.
ordered_json clippedLine(std::string const& binding, ordered_json color, double scale, int height) {
    ordered_json l    = boundLabel(binding, std::move(color), scale);
    l["anchor_from"]  = "top_left";
    l["anchor_to"]    = "top_left";
    ordered_json p    = ordered_json::object();
    p["type"]         = "panel";
    p["size"]         = ordered_json::array({"100%", height});
    p["clips_children"] = true;
    p["controls"]     = ordered_json::array({one("ppo_label", std::move(l))});
    return p;
}

// Row geometry (fixed, independent of text): 24 px row = 10 px name line +
// 9 px state line (font scale 0.85) + spacing; the text column clips too.
constexpr int kRowHeight       = 24;
constexpr int kNameLineHeight  = 10;
constexpr int kStateLineHeight = 9;

ordered_json packRow(int r) {
    ordered_json lines         = ordered_json::object();
    lines["type"]              = "stack_panel";
    lines["orientation"]       = "vertical";
    lines["size"]              = ordered_json::array({"100%", kNameLineHeight + kStateLineHeight});
    lines["anchor_from"]       = "left_middle";
    lines["anchor_to"]         = "left_middle";
    lines["controls"]          = ordered_json::array({
        one("ppo_name", clippedLine(rowBinding(r, kRowName), kWhite, 1.0, kNameLineHeight)),
        one("ppo_state", clippedLine(rowBinding(r, kRowState), kGrey, 0.85, kStateLineHeight)),
    });
    ordered_json text          = ordered_json::object();
    text["type"]               = "panel";
    text["size"]               = ordered_json::array({"fill", "100%"});
    text["clips_children"]     = true;
    text["controls"]           = ordered_json::array({one("ppo_lines", std::move(lines))});

    ordered_json row           = ordered_json::object();
    row["type"]                = "stack_panel";
    row["orientation"]         = "horizontal";
    row["size"]                = ordered_json::array({"100%", kRowHeight});
    row["visible"]             = false;
    row["bindings"]            = ordered_json::array({globalBinding(rowBinding(r, kRowVisible), "#visible")});
    std::string const toggle   = rowButton(r, kRowToggle);
    std::string const up       = rowButton(r, kRowUp);
    std::string const down     = rowButton(r, kRowDown);
    row["controls"]            = ordered_json::array({
        one("ppo_text", std::move(text)),
        one("ppo_gap_0", ordered_json{{"type", "panel"}, {"size", ordered_json::array({4, "100%"})}}),
        one("ppo_toggle@common_buttons.light_text_button",
            button(toggle.c_str(), rowBinding(r, kRowToggleText), true, "有効/無効の切り替え",
                   ordered_json::array({72, 22}), rowBinding(r, kRowCanToggle))),
        one("ppo_gap_1", ordered_json{{"type", "panel"}, {"size", ordered_json::array({2, "100%"})}}),
        one("ppo_up@common_buttons.light_text_button",
            button(up.c_str(), "上へ", false, "優先度を上げる", ordered_json::array({38, 22}),
                   rowBinding(r, kRowCanUp))),
        one("ppo_gap_2", ordered_json{{"type", "panel"}, {"size", ordered_json::array({2, "100%"})}}),
        one("ppo_down@common_buttons.light_text_button",
            button(down.c_str(), "下へ", false, "優先度を下げる", ordered_json::array({38, 22}),
                   rowBinding(r, kRowCanDown))),
    });
    return row;
}

std::string pauseScreenJson() {
    ordered_json doc  = ordered_json::object();
    doc["namespace"]  = "pause";

    // Entry button in the main pause column. Hidden unless the controller
    // binds #ppo_ui_available (so it can never be a dead button when the
    // C++ side is missing or failed to hook).
    ordered_json open = ordered_json::object();
    open["$pressed_button_name"] = kBtnOpen;
    open["$button_text"]         = "リソースパックの優先順位";
    open["$button_tts_name"]     = "リソースパックの優先順位";
    open["visible"]              = false;
    open["$button_bindings"]     = ordered_json::array({globalBinding(kBindAvailable, "#visible")});
    doc["ppo_open_button@pause.pause_button_template"] = std::move(open);

    ordered_json openPad = ordered_json::object();
    openPad["size"]      = ordered_json::array({0, 3});
    openPad["visible"]   = false;
    openPad["bindings"]  = ordered_json::array({globalBinding(kBindAvailable, "#visible")});
    doc["ppo_open_padding@pause.vertical_padding"] = std::move(openPad);

    // Dialog content.
    ordered_json pager           = ordered_json::object();
    pager["type"]                = "stack_panel";
    pager["orientation"]         = "horizontal";
    pager["size"]                = ordered_json::array({"100%", 22});
    ordered_json pageLabel       = boundLabel(kBindPage, kGrey);
    pageLabel["size"]            = ordered_json::array({"100%", "default"});
    pageLabel["text_alignment"]  = "center";
    pageLabel["anchor_from"]     = "center";
    pageLabel["anchor_to"]       = "center";
    ordered_json pageLabelPanel  = ordered_json::object();
    pageLabelPanel["type"]       = "panel";
    pageLabelPanel["size"]       = ordered_json::array({"fill", "100%"});
    pageLabelPanel["controls"]   = ordered_json::array({one("ppo_page_label", std::move(pageLabel))});
    pager["controls"]            = ordered_json::array({
        one("ppo_prev@common_buttons.light_text_button",
            button(kBtnPrev, "前へ", false, "前のページ", ordered_json::array({56, 22}), kBindPrevEnabled)),
        one("ppo_page", std::move(pageLabelPanel)),
        one("ppo_next@common_buttons.light_text_button",
            button(kBtnNext, "次へ", false, "次のページ", ordered_json::array({56, 22}), kBindNextEnabled)),
    });

    ordered_json empty = staticLabel(
        "パックがありません。packs フォルダに追加し、ゲームを再起動してください。",
        kGrey
    );
    empty["visible"]  = false;
    empty["bindings"] = ordered_json::array({globalBinding(kBindEmptyVisible, "#visible")});

    ordered_json list = ordered_json::array();
    list.push_back(one("ppo_pad_top", padding(4)));
    list.push_back(one("ppo_title", staticLabel("リソースパックの優先順位", kWhite, "center")));
    list.push_back(one("ppo_pad_title", padding(3)));
    list.push_back(one("ppo_target", boundLabel(kBindTarget, kGrey)));
    list.push_back(one("ppo_state", boundLabel(kBindState, kGold)));
    list.push_back(one("ppo_hint", staticLabel("上にあるパックほど優先されます。", kGrey)));
    list.push_back(one("ppo_pad_list", padding(4)));
    list.push_back(one("ppo_empty", std::move(empty)));
    for (int r = 0; r < kRowsPerPage; ++r) list.push_back(one("ppo_row_" + std::to_string(r), packRow(r)));
    list.push_back(one("ppo_pad_pager", padding(3)));
    list.push_back(one("ppo_pager", std::move(pager)));
    list.push_back(one("ppo_pad_msg", padding(2)));
    list.push_back(one("ppo_message", boundLabel(kBindMessage, kWhite)));
    list.push_back(one("ppo_pad_close", padding(3)));
    list.push_back(one(
        "ppo_close@common_buttons.light_text_button",
        button(kBtnClose, "閉じる", false, "閉じる", ordered_json::array({"100%", 24}))
    ));
    list.push_back(one("ppo_pad_bottom", padding(4)));

    ordered_json stack           = ordered_json::object();
    stack["type"]                = "stack_panel";
    stack["orientation"]         = "vertical";
    stack["size"]                = ordered_json::array({"100% - 12px", "100%c"});
    stack["anchor_from"]         = "top_middle";
    stack["anchor_to"]           = "top_middle";
    stack["layer"]               = 1;
    stack["controls"]            = std::move(list);

    // Cover the pause menu behind the text with an opaque, neutral surface.
    ordered_json background = ordered_json::object();
    background["type"]      = "image";
    background["texture"]   = "textures/ui/White";
    background["color"]     = ordered_json::array({0.16, 0.16, 0.16});
    background["alpha"]     = 1.0;
    background["size"]      = ordered_json::array({"100%", "100%"});
    background["layer"]     = 0;

    ordered_json dialog                    = ordered_json::object();
    // 380 wide: leaves ~212 px for row text (see kNameWidthUnits). max_size
    // still shrinks it on narrow screens; the row clips then cut the text.
    dialog["size"]                         = ordered_json::array({380, "100%c"});
    dialog["max_size"]                     = ordered_json::array({"100% - 8px", "100% - 8px"});
    dialog["anchor_from"]                  = "center";
    dialog["anchor_to"]                    = "center";
    dialog["alpha"]                        = 1.0;
    dialog["layer"]                        = 2;
    dialog["focus_container"]              = true;
    dialog["focus_navigation_mode_up"]     = "contained";
    dialog["focus_navigation_mode_down"]   = "contained";
    dialog["focus_navigation_mode_left"]   = "contained";
    dialog["focus_navigation_mode_right"]  = "contained";
    dialog["controls"]                     = ordered_json::array({
        one("ppo_stack", std::move(stack)), one("ppo_background", std::move(background))
    });
    doc["ppo_dialog@pause.transparent_background"] = std::move(dialog);

    // Full-screen modal layer over the pause screen (blocks clicks to the
    // pause buttons underneath while open).
    ordered_json dim  = ordered_json::object();
    dim["type"]       = "image";
    dim["texture"]    = "textures/ui/White";
    dim["color"]      = ordered_json::array({0.0, 0.0, 0.0});
    dim["alpha"]      = 0.55;
    dim["size"]       = ordered_json::array({"100%", "100%"});
    dim["layer"]      = 0;

    ordered_json overlay   = ordered_json::object();
    overlay["type"]        = "input_panel";
    overlay["size"]        = ordered_json::array({"100%", "100%"});
    overlay["layer"]       = 60;
    overlay["modal"]       = true;
    overlay["visible"]     = false;
    overlay["bindings"]    = ordered_json::array({globalBinding(kBindPanelVisible, "#visible")});
    overlay["controls"]    = ordered_json::array({
        one("ppo_dim", std::move(dim)),
        one("ppo_dialog@pause.ppo_dialog", ordered_json::object()),
    });
    doc["ppo_overlay"] = std::move(overlay);

    // Modifications (merge into vanilla; never replace vanilla controls).
    ordered_json insEntry          = ordered_json::object();
    insEntry["array_name"]         = "controls";
    insEntry["operation"]          = "insert_before";
    insEntry["control_name"]       = "quit_button";
    insEntry["value"]              = ordered_json::array({
        one("ppo_open_button@pause.ppo_open_button", ordered_json::object()),
        one("ppo_open_padding@pause.ppo_open_padding", ordered_json::object()),
    });
    doc["menu_background/button_panel"] = ordered_json{{"modifications", ordered_json::array({insEntry})}};

    ordered_json insOverlay        = ordered_json::object();
    insOverlay["array_name"]       = "controls";
    insOverlay["operation"]        = "insert_back";
    insOverlay["value"]            = ordered_json::array({one("ppo_overlay@pause.ppo_overlay", ordered_json::object())});
    doc["pause_screen_content"]    = ordered_json{{"modifications", ordered_json::array({insOverlay})}};

    return doc.dump(2) + "\n";
}

} // namespace

std::vector<UiPackFile> uiPackFiles() {
    ordered_json manifest = ordered_json::parse(R"({
  "format_version": 2,
  "header": {
    "name": "PackPriorityOverride UI",
    "description": "Pause-screen entry for PackPriorityOverride (generated by the mod).",
    "uuid": "8d3f6a52-3c1e-4b7a-9e44-5a1c2f7b9d10",
    "version": [0, 3, 0],
    "min_engine_version": [1, 21, 0]
  },
  "modules": [
    {
      "type": "resources",
      "uuid": "b2e95c47-71d8-4f0a-a3c6-0e9d4b1f6a83",
      "version": [0, 3, 0]
    }
  ]
})");
    ordered_json defs = ordered_json{{"ui_defs", ordered_json::array({kUiPauseScreenPath})}};
    return {
        {"manifest.json", manifest.dump(2) + "\n"},
        {"ui/_ui_defs.json", defs.dump(2) + "\n"},
        {kUiPauseScreenPath, pauseScreenJson()},
    };
}

bool isGeneratedLegacyPauseFile(std::string const& text) {
    try {
        ordered_json j = ordered_json::parse(text);
        return j.is_object() && j.value("namespace", std::string()) == "pause"
            && j.contains("ppo_open_button@pause.pause_button_template");
    } catch (...) {
        return false;
    }
}

} // namespace ppo::ui
