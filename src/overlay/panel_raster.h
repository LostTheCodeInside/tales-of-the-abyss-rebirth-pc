// CPU-drawn "Port settings" panel (in-game overlay). Pure software raster: rounded shapes with analytic anti-aliasing
// plus Roboto Regular text through stb_truetype. Output is straight-alpha RGBA8 in sRGB space (R in byte 0); pixels
// outside the panel's rounded rect have alpha 0. Deterministic: the same model and area size give the same bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace toa::overlay {

struct PanelRow {
    std::string label, hint;          // hint = small second line, may be empty
    std::vector<std::string> options; // segmented choices; empty when toggle
    bool toggle = false;              // switch row: value 0/1
    int value = 0;                    // selected option index or switch state
    bool nextStart = false;           // shows the "NEXT START" tag after the label
    bool disabled = false;            // greyed; note says why
    std::string note;                 // e.g. "Native renderer only" (shown in place of hint when set)
    // A side-quest list row (sq-markers-070): "[ ]" / "[x]" on the left, label = the quest, hint = the town under it,
    // status on the right in statusColor (0xRRGGBB); stripe = the list's alternate row shade.
    bool quest = false, done = false, stripe = false;
    std::string status;
    uint32_t statusColor = 0;
    // The look of the Audio / Game / Side quests tabs (sq-markers-070 mockups): M3 = the Settings rows above;
    // Chips = bold label, hint, the options as outlined chips on the right; Show = "label" then the chips inline;
    // Slider = bold label, hint, a 0..100 slider (value) with the number at the right.
    enum class Look : uint8_t { M3, Chips, Show, Slider, BindHead, Bind } look = Look::M3;
    // Bind (the Controls tab): label, then two cells (options[0] = gamepad, options[1] = keyboard); value = the cell with the
    // focus. BindHead: the options as chips (value = the one with the focus, -1 none), the cells' names above the cells.
    bool waiting = false;       // the focused cell waits for a press
    bool dim = false;           // another row's cell waits
    int unset = 0;              // bit per cell: nothing is set (amber)
    std::string extra; // Chips: a small amber third line ("applies on next start")
};

// The panel's look: Plain, or that of the launcher's theme of the same name ([Launcher] Theme = abyss / score).
enum class PanelLook : uint8_t { Plain, Abyss, Score };

struct PanelModel {
    PanelLook look = PanelLook::Plain;
    std::string kicker = "F1  \xC2\xB7  or hold SELECT + START";
    std::string title = "Port settings";
    std::string subtitle = "The game is paused while this is open.";
    std::vector<PanelRow> rows;
    int dividerBefore = -1; // draw the divider line before this row index (-1 none)
    int selected = 0;
    std::string status; // right side of the footer, e.g. "saved to toa.ini" or "Pausing\xE2\x80\xA6"
    // Tab strip under the subtitle (empty: none). selected == -1: the strip has the focus (left / right change the tab).
    std::vector<std::string> tabs;
    int tab = 0;
    float minRowsBottom = 0; // 1080p units: the footer starts no higher (panelRowsBottom of the other tab)
    float rowsTopGap = 0;    // 1080p units between the tab strip and the first row (the Audio mockup: 7)
    bool noKeys = false; // the footer without its keys (a press is awaited)
    bool alert = false;  // the info line in the note colour, larger
    std::string info;        // a small line at the bottom of the rows area, above the footer line (empty: none)
    // A scrolled list: rows from listFirst on are a window of `total` entries starting at entry `offset` (a thin bar on
    // the right shows where). listFirst -1: no list.
    struct List {
        int listFirst = -1, offset = 0, total = 0;
    } list;
};

struct PanelImage {
    uint32_t x = 0, y = 0, width = 0, height = 0;
    std::shared_ptr<const std::vector<uint8_t>> rgba;
};

// Optional straight RGBA portrait. An empty or incomplete picture leaves the full width for text.
PanelImage renderVictoryStrip(const std::string &text, const PanelImage &portrait, uint32_t areaWidth, uint32_t areaHeight, float aspect = 0);

// The panel at the present area's pixel size: layout in 1080p units scaled by areaHeight/1080 (clamped so the panel
// fits the area; width capped to the area; on ultra-wide the panel stays at its 1080p-relative size on the left like
// the mockup). x,y = where it goes in the area. Empty image (width 0) when the area is too small (< 320x240) or on
// failure; never throws.
PanelImage renderPanel(const PanelModel &model, uint32_t areaWidth, uint32_t areaHeight);

struct NoticeGlyph {
    enum Kind { Cross, XboxA, Key } kind = Cross;
    uint32_t keyLabel = 0;
    bool operator==(const NoticeGlyph &) const = default;
};
struct NoticeModel {
    std::string title;
    std::string body;
    std::string button = "Close";
    bool icon = true;
    NoticeGlyph glyph{};
};
struct NoticeIcon { // its centre on the card and its size, pixels; size 0: none
    int cx = 0, cy = 0;
    float size = 0;
};
// Pass the window size and the centred picture's aspect (zero fills the window).
PanelImage renderNotice(const NoticeModel &model, uint32_t areaWidth, uint32_t areaHeight, NoticeIcon &icon, float aspect = 0);

// The card while a save loads (load_tips.h): heading, title tab and a ruled box, in the notice's cream, on nothing behind it.
// icon: the place of the save icon left of the heading; the caller draws it (noticeIconTile, no keyline), so that it turns.
PanelImage renderTip(const std::string &title, const std::string &body, uint32_t areaWidth, uint32_t areaHeight, NoticeIcon &icon, float aspect = 0);

// Native overlays draw the small transparent tile over a versioned, immutable card.
PanelImage noticeIconTile(const PanelImage &card, const NoticeIcon &icon, double seconds, bool keyline = true);
// Single-image backends can reuse the last frame after PanelShow returns.
struct NoticeFrame {
    std::shared_ptr<const std::vector<uint8_t>> paper;
    std::shared_ptr<std::vector<uint8_t>> pixels;
};
PanelImage drawNoticeIcon(const PanelImage &card, const NoticeIcon &icon, double seconds, NoticeFrame *frame = nullptr);

struct ChoiceModel {
    std::string title;
    std::vector<std::string> entries; // one to four
    int selected = 0; // zero-based
};
PanelImage renderChoice(const ChoiceModel &model, uint32_t areaWidth, uint32_t areaHeight);

// Top-left notifications and centred town notes. Long lines shrink, then end in an ellipsis.
// As with the notice, aspect excludes the window's black bars.
enum class QuestCard : uint8_t { Available, LastChance, Note, Achievement };
PanelImage renderQuestCard(QuestCard kind, const std::string &title, const std::string &body, uint32_t areaWidth, uint32_t areaHeight, float aspect = 0);

// How many side-quest list rows fit between the end of `head`'s rows (its info line included; its divider too when
// dividerBefore == rows.size(), i.e. before the list) and `bottom` (1080p units).
int panelListRowsFit(const PanelModel &head, float bottom);

// Where the rows of a model end (1080p units, before the footer): for minRowsBottom.
float panelRowsBottom(const PanelModel &model);

// true: every character of the UTF-8 text has a glyph in the panel's font and in the card's (both hold Latin-1; toa_jp:
// also the characters of the Japanese side-quest names).
bool panelCovers(const std::string &utf8);

// Bottom-right cutscene prompt. The progress ring surrounds the bound button.
// keyLabel packs up to 3 characters little endian, 1-4 = arrows, 0 = Triangle.
struct SkipGlyph {
    enum Kind : uint8_t { Triangle, XboxY, Key } kind = Triangle;
    uint32_t keyLabel = 0;
};
PanelImage renderSkipRing(float progress, bool skipping, uint32_t areaWidth, uint32_t areaHeight, SkipGlyph glyph = {}, float aspect = 0);

} // namespace toa::overlay
