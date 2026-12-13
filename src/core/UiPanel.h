#pragma once
// PackPriorityOverride core: pause-screen settings panel (v0.3).
//
// Pure, LL-free pieces of the in-game panel so they can be unit-tested:
//  * the row model (which packs are shown, in which order, which buttons are
//    usable) built from config + staged packs + the edit target,
//  * paging math,
//  * the JSON UI resource pack (generated from the same name tables the
//    controller binds, so a control can never reference a binding or button
//    id that the C++ side does not register).
//
// The panel never applies anything live: every edit is saved to config.json
// and applies on the next join/rejoin (deferred), same as /ppo in the
// default "deferred" mode. It never calls the experimental live path.

#include <string>
#include <vector>

#include "Config.h"
#include "PackImporter.h"

namespace ppo::ui {

// Fixed number of pack rows per page. The panel is fully static (no
// collections): rows are pre-declared in JSON and filled through bindings.
inline constexpr int kRowsPerPage = 5;
// Hard cap on listed rows (bounded work per refresh, bounded page count).
inline constexpr int kMaxRows = 200;

struct PanelRow {
    std::string source;   // canonical staged source ("" when the pack file is missing)
    std::string listKey;  // the string written in the edited list ("" when unlisted)
    std::string name;     // display name (manifest name, or the list key when missing)
    bool        staged    = false; // a pack in packs/ backs this row (actions allowed)
    bool        listed    = false; // present in the edited list
    bool        enabled   = false; // effective: listed and (global) enabled=true
    int         listIndex = -1;    // index in the edited list, -1 when unlisted
    int         listSize  = 0;     // size of the edited list
    // True when this row duplicates another row's list key (case-insensitive)
    // or resolves to the same staged pack (alias/UUID duplicate). Ambiguous
    // rows are display-only: actions are disabled so a press can never edit
    // the wrong list entry. The first occurrence wins; later ones are marked.
    bool        ambiguous = false;
    bool        serverPack = false;
    bool        serverRequired = false;
    int         appliedIndex = -1;
    bool canToggle() const { return staged && !ambiguous; }
    bool canUp() const { return staged && !ambiguous && listed && listIndex > 0; }
    bool canDown() const { return staged && !ambiguous && listed && listIndex >= 0 && listIndex + 1 < listSize; }
};

struct ServerDisplayInfo {
    std::string uuid;
    std::string version;
    std::string name;
    int appliedIndex = -1;
    bool required = false;
};

// Server-provided packs are read-only. Positions are from the composed stack;
// -1 means the actual position cannot be attributed reliably.
void appendServerRows(std::vector<PanelRow>& rows, std::vector<ServerDisplayInfo> serverPacks);
void matchServerStack(ServerDisplayInfo& pack, std::vector<std::string> const& uuids, std::vector<std::string> const& names, bool managedUuid);
// Order uniquely identified applied packs by the stack; keep unconfirmed rows stable.
void orderRowsByApplied(std::vector<PanelRow>& rows, std::vector<StagedPack> const& staged, std::vector<std::string> const& stackUuids, bool showSettings);

// ---- /ppo menu overlay (single priority list) ----
// Section of a row in the overlay: 0 local listed, 1 server, 2 unlisted staged.
int overlaySection(PanelRow const& r);
// Rows for the overlay, grouped by section: listed local rows in config order
// (disabled ones keep their place), server rows in applied order, then
// unlisted staged packs. Local rows get appliedIndex from the current stack.
std::vector<PanelRow> buildOverlayRows(
    AppConfig const&                      cfg,
    std::vector<StagedPack> const&        staged,
    EditTarget const&                     target,
    std::vector<ServerDisplayInfo> const& serverPacks,
    std::vector<std::string> const&       stackUuids
);
enum class RowTone { Active, Pending, Off, Warn };
struct RowStatus {
    std::string text;
    RowTone     tone = RowTone::Off;
};
// haveStack: the current applied stack is known (in a world).
RowStatus overlayRowStatus(PanelRow const& r, bool haveStack);

// Rows in display order: the edited list order first (index 0 = highest
// priority), then staged packs that are not in the list. Capped at kMaxRows.
std::vector<PanelRow> buildPanelRows(
    AppConfig const&               cfg,
    std::vector<StagedPack> const& staged,
    EditTarget const&              target
);

int  pageCount(int rows);                // >= 1
int  clampPage(int page, int rows);      // 0 .. pageCount-1
// Truncate to at most maxChars UTF-8 codepoints (appends "…" when cut).
std::string truncateUtf8(std::string const& s, int maxChars);

// ---- row text (display only; never used as a config key) ----
// Pack names come from third-party manifests and can contain real newlines
// (e.g. "very round \nby looshy"), tabs, other control characters or §
// formatting codes. A JSON UI label wraps on those, and a wrapped name
// pushed the state line into the next row. Display text is therefore:
//   * sanitized: C0/C1 controls, DEL, U+2028/U+2029 -> one space; § codes
//     (§ + next codepoint) removed; invalid UTF-8 bytes -> '?'; whitespace
//     runs collapsed to one space; trimmed,
//   * truncated by an estimated display width so it stays on one line.
// Width units: 1 = a narrow (Latin) glyph, about 6 px at font scale 1.
// East Asian wide/full-width glyphs count 2 (conservative). The "…" added
// on truncation is budgeted at 2 units.
std::string sanitizeDisplayText(std::string const& s);
int         displayWidth(std::string const& s);
// Cut to at most maxUnits (including the "…" when cut). Never splits a
// UTF-8 sequence. Input is expected to be sanitized already.
std::string truncateDisplay(std::string const& s, int maxUnits);

// One-line budgets for the row labels. The text column is about 212 px
// wide (dialog 380 - 12 padding - 156 for buttons/gaps): name at scale 1.0
// -> 35 units, state at 0.85 -> 41 units; a little margin is kept. Labels
// are also clipped in JSON, so an estimate miss never overlaps rows.
inline constexpr int kNameWidthUnits  = 34;
inline constexpr int kStateWidthUnits = 40;

// "<n>. <name>" (listed) or "－ <name>" (unlisted), sanitized + truncated.
std::string formatRowName(PanelRow const& r);
// User-facing state line for a row (Japanese), truncated to the budget.
// perServer: the edit target is a server profile list.
std::string formatRowState(PanelRow const& r, bool perServer);

// ---- binding / button names (shared by JSON generation and controller) ----
// Global bool/string bindings ("#..."). All are bound by the controller.
std::string rowBinding(int row, char const* field); // "#ppo_row_<row>_<field>"
std::string rowButton(int row, char const* action); // "button.ppo_row_<row>_<action>"

inline constexpr char const* kBindAvailable   = "#ppo_ui_available";
inline constexpr char const* kBindPanelVisible = "#ppo_panel_visible";
inline constexpr char const* kBindTarget      = "#ppo_target_text";
inline constexpr char const* kBindState       = "#ppo_state_text";
inline constexpr char const* kBindMessage     = "#ppo_message_text";
inline constexpr char const* kBindPage        = "#ppo_page_text";
inline constexpr char const* kBindPrevEnabled = "#ppo_prev_enabled";
inline constexpr char const* kBindNextEnabled = "#ppo_next_enabled";
inline constexpr char const* kBindEmptyVisible = "#ppo_empty_visible";

// Row fields: bool = visible/can_toggle/can_up/can_down, string = the rest.
inline constexpr char const* kRowVisible    = "visible";
inline constexpr char const* kRowName       = "name";
inline constexpr char const* kRowState      = "state";
inline constexpr char const* kRowToggleText = "toggle_text";
inline constexpr char const* kRowCanToggle  = "can_toggle";
inline constexpr char const* kRowCanUp      = "can_up";
inline constexpr char const* kRowCanDown    = "can_down";

inline constexpr char const* kBtnOpen  = "button.ppo_open";
inline constexpr char const* kBtnClose = "button.ppo_close";
inline constexpr char const* kBtnPrev  = "button.ppo_prev";
inline constexpr char const* kBtnNext  = "button.ppo_next";
inline constexpr char const* kRowToggle = "toggle";
inline constexpr char const* kRowUp     = "up";
inline constexpr char const* kRowDown   = "down";

// Every binding / button id the controller registers (for tests).
std::vector<std::string> allBoolBindings();
std::vector<std::string> allStringBindings();
std::vector<std::string> allButtons();

// ---- UI resource pack ----
// Directory name under <modDir>/resource_packs/. Not managed by the importer
// (not listed in .ppo_managed.json), so stale cleanup never removes it.
inline constexpr char const* kUiPackDir = "PackPriorityOverride_UI";

struct UiPackFile {
    std::string path;    // relative, forward slashes
    std::string content; // UTF-8 text
};

// The pause-screen definitions use the VANILLA file path so the game merges
// them into vanilla's ui/pause_screen.json (namespace "pause"), the same way
// working mod UI packs extend vanilla screens (e.g. Playback's
// ui/start_screen.json with namespace "start" + "parent/child"
// modifications). Vanilla never splits one namespace over two files.
inline constexpr char const* kUiPauseScreenPath = "ui/pause_screen.json";
// v0.3.0 wrote the definitions to this separate file (never shown in-game).
// It is no longer listed in _ui_defs.json; writeUiPackLocked removes it only
// when it still looks like our own generated file.
inline constexpr char const* kUiLegacyPauseScreenPath = "ui/ppo_pause_screen.json";

// manifest.json, ui/_ui_defs.json, ui/pause_screen.json.
std::vector<UiPackFile> uiPackFiles();

// True when text looks like the v0.3.0 generated pause file (namespace
// "pause" + our entry button definition). Used before deleting the legacy
// file so a user-placed file with that name is never removed.
bool isGeneratedLegacyPauseFile(std::string const& text);

} // namespace ppo::ui
