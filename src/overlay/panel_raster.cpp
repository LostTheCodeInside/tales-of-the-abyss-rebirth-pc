// CPU-drawn "Port settings" panel, see panel_raster.h. Layout follows the overlay mockup (1280x720 CSS frame, here in
// 1080p units = CSS px x 1.5) with Roboto Regular; the boot notice is a parchment card in Noto Serif. Shapes are analytic signed-distance coverage; text is
// stb_truetype (static copy, no clash with ImGui's). All blending is done in sRGB space like a browser composites CSS,
// text coverage gets a fixed gamma lift so the light-on-dark Regular weight does not look thin.
#include "panel_raster.h"

#include "ps2_save_icon.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>
#include <unordered_map>

#include "look_fonts.h"
#include "noto_serif_ttf.h"
#include "roboto_ttf.h"
#if defined(TOA_REGION_JP) && TOA_REGION_JP
#include "noto_jp.h"
#endif

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#elif defined(_MSC_VER)
#pragma warning(push, 0)
#endif
#include "imstb_truetype.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#elif defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace toa::overlay {
namespace {

// ---- colours (M3 dark scheme of the mockup) ----
struct Rgb {
    uint8_t r, g, b;
};
constexpr Rgb hex(uint32_t v) { return {uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)}; }
constexpr Rgb kPrimary = hex(0x82d5cc), kOnPrimary = hex(0x003733), kPrimaryC = hex(0x00504b), kOnPrimaryC = hex(0x9ef2e8);
constexpr Rgb kOn = hex(0xe7e0f0), kOnVar = hex(0xcbc3d6), kContainer = hex(0x201e2d), kContainerHighest = hex(0x363343);
constexpr Rgb kOutline = hex(0x958ea0), kOutlineVar = hex(0x4a4556), kTertiary = hex(0xd6aa54), kTagBg = hex(0x5b4300);
constexpr Rgb kTagText = hex(0xffdea3), kCircle = hex(0xffb598);
constexpr Rgb kSelHint = hex(0xbfe9e3), kSelPill = hex(0x0f3b37), kSelPillOnText = hex(0x00201e);

Rgb mix(Rgb a, Rgb b, float t) {
    auto m = [t](uint8_t x, uint8_t y) { return uint8_t(std::lround(x + (y - x) * t)); };
    return {m(a.r, b.r), m(a.g, b.g), m(a.b, b.b)};
}

// ---- layout in 1080p units ----
constexpr float kPanelX = 60, kMarginY = 54, kPanelW = 900, kRadius = 36, kPadX = 42, kPadTop = 42, kPadBottom = 30;
constexpr float kInset = 3; // the mockup's inset top line (box-shadow 0 2px 0 inset)
constexpr float kKickerSize = 19.5f, kKickerH = 36, kKickerPadX = 12, kKickerRadius = 9;
constexpr float kTitleSize = 52, kTitleBase = 154, kSubSize = 21, kSubBase = 194, kRowsTop = 226;
constexpr float kRowOut = 21, kRowRadius = 21, kLabelSize = 24, kHintSize = 18.75f;
constexpr float kRowTwoLine = 99, kRowSeg = 82, kRowSwitch = 75, kLabelBase2 = 40, kHintBase2 = 73;
constexpr float kPillH = 48, kPillSize = 20.25f, kPillPad = 16.5f, kPillGap = 4.5f;
constexpr float kTagSize = 16.5f, kTagH = 31, kTagPad = 10.5f, kTagRadius = 9, kTagGap = 15, kTagTrack = 0.5f;
constexpr float kSwW = 69, kSwH = 42, kSwKnob = 15, kSwBorder = 3;
constexpr float kDivGap = 9, kLine = 1.5f;
// The tab strip (sq-markers-070 mockups, 760 px panel = 900 units: geometry x 1.184, DejaVu sizes x ~1.2 in Roboto):
// labels 47 apart, the open one bold on a filled pill.
constexpr float kTabH = 58.5f, kTabGap = 0, kTabSize = 20.5f, kTabPillTop = 6, kTabPillH = 35.5f, kTabPillPad = 12, kTabSpace = 47;
constexpr float kTabPillR = 9.5f, kTabX = -14; // the first label 6 px (mockup) right of the rows' stripe
constexpr float kFootGap = 24, kFootPadTop = 18, kFootItem = 36, kFootSize = 20.25f, kFootItemGap = 27, kStatusSize = 18;

// The side-quest list (sq-markers-070), from the approved mockup: rows 66 high (a 60 high shade on every other row), the
// "[ ]" box, the quest in bold with its town under it, the status in its colour from 43 % of the row; the info line.
constexpr float kQuestRowH = 66, kQuestStripeH = 60, kQuestBoxX = 12, kQuestNameX = 66, kQuestStatusAt = 0.43f;
constexpr float kQuestName = 22.5f, kQuestTown = 17.25f, kQuestStatus = 19.5f, kQuestNameBase = 28, kQuestTownBase = 53;
constexpr float kInfoH = 42, kInfoSize = 16.5f, kInfoBase = 30, kScrollW = 4.5f, kScrollGap = 6;
constexpr Rgb kQuestText = hex(0xf0f0f0), kQuestBox = hex(0xdcdcdc), kQuestTownC = hex(0xaaaaaa), kInfoC = hex(0x969696);

// The mockups' chips, sliders and rows (Audio / Game / the Side quests' Show line).
constexpr Rgb kMockTab = hex(0xebebeb), kMockPill = hex(0x465a78), kMockChipOn = hex(0x5a6e8c), kMockChipEdge = hex(0x969696);
constexpr Rgb kMockChipText = hex(0xf0f0f0), kMockShowC = hex(0xbebebe), kMockNote = hex(0xd6aa54), kMockFocus = hex(0xc8d2e1);
constexpr Rgb kMockTrack = hex(0x50525a), kMockKnob = hex(0xc8d2e1), kMockValue = hex(0xebebeb);
constexpr float kChipH = 31, kChipR = 14, kChipPad = 9.5f, kChipGap = 23.5f, kChipSize = 19.5f, kChipRight = 59, kChipEdge = 1.2f;
constexpr float kMockName = 22.5f, kMockHint = 17.25f, kMockExtra = 16, kMockNameBase = 24, kMockHintBase = 49, kMockExtraBase = 71;
constexpr float kMockRowChips = 68, kMockRowChipsX = 90, kMockStripeChips = 64, kMockStripeChipsX = 85, kMockChipsCy = 34;
constexpr float kMockRowSlider = 78, kMockStripeSlider = 68, kMockSliderCy = 33, kMockHintBaseS = 51;
constexpr float kSliderFrom = 0.526f, kSliderEnd = 106.5f, kSliderH = 7, kSliderKnob = 10.7f, kSliderValueRight = 35.5f;
constexpr float kMockRowShow = 46, kMockShowCy = 11.5f, kMockShowChipsAt = 71, kMockTextX = 12;

constexpr float kBindH = 44.5f, kBindBand = 41, kBindHeadH = 54, kBindPadAt = 0.385f, kBindKeyAt = 0.695f, kBindCellW = 0.292f, kBindSize = 20.5f;
float rowHeight(const PanelRow &r) {
    if (r.quest)
        return kQuestRowH;
    switch (r.look) {
    case PanelRow::Look::Chips:
        return r.extra.empty() ? kMockRowChips : kMockRowChipsX;
    case PanelRow::Look::Show:
        return kMockRowShow;
    case PanelRow::Look::Slider:
        return kMockRowSlider;
    case PanelRow::Look::BindHead:
        return kBindHeadH;
    case PanelRow::Look::Bind:
        return kBindH;
    case PanelRow::Look::M3:
        break;
    }
    bool twoLine = !r.hint.empty() || !r.note.empty();
    if (twoLine)
        return kRowTwoLine;
    return r.toggle ? kRowSwitch : kRowSeg;
}

// ---- font ----
struct Font {
    stbtt_fontinfo info{};
    bool ok = false;
    float capUnits = 1456; // height of 'H' in font units
    int unitsPerEm = 2048;
    uint8_t lut[256]{};    // text coverage lift
};

Font makeFont(const unsigned char *data, double lift) {
    Font r;
    for (int i = 0; i < 256; ++i)
        r.lut[i] = uint8_t(std::lround(255.0 * std::pow(i / 255.0, lift)));
    if (!stbtt_InitFont(&r.info, data, 0))
        return r;
    int x0, y0, x1, y1;
    if (stbtt_GetCodepointBox(&r.info, 'H', &x0, &y0, &x1, &y1))
        r.capUnits = float(y1);
    r.unitsPerEm = ttUSHORT(r.info.data + r.info.head + 18);
    r.ok = r.unitsPerEm > 0 && stbtt_FindGlyphIndex(&r.info, 'A') != 0;
    return r;
}

const Font &font() {
    static const Font f = makeFont(kRobotoTtf, 0.8);
    return f;
}

// The notice's dark ink on parchment needs no coverage lift.
const Font &serif() {
    static const Font f = makeFont(kNotoSerifTtf, 1.0);
    return f;
}

const Font &serifBold() {
    static const Font f = makeFont(kNotoSerifBoldTtf, 1.0);
    return f;
}

#if defined(TOA_REGION_JP) && TOA_REGION_JP
// The Japanese names' characters for the panel (sans) and the messages (serif): no Latin, so no cap height.
Font makeJpFont(const unsigned char *data, double lift) {
    Font r;
    for (int i = 0; i < 256; ++i)
        r.lut[i] = uint8_t(std::lround(255.0 * std::pow(i / 255.0, lift)));
    if (!stbtt_InitFont(&r.info, data, 0))
        return r;
    r.unitsPerEm = ttUSHORT(r.info.data + r.info.head + 18);
    r.ok = r.unitsPerEm > 0;
    return r;
}

const Font &sansJp() {
    static const Font f = makeJpFont(kNotoSansJp, 0.8);
    return f;
}

const Font &serifJp() {
    static const Font f = makeJpFont(kNotoSerifJp, 1.0);
    return f;
}
#endif

// UTF-8 to code points; malformed bytes become '?'.
std::vector<uint32_t> decode(const std::string &s) {
    std::vector<uint32_t> out;
    out.reserve(s.size());
    size_t i = 0, n = s.size();
    while (i < n) {
        uint8_t c = uint8_t(s[i]);
        uint32_t cp = '?';
        size_t len = 1;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        if (len > 1) {
            if (i + len > n) {
                len = 1;
            } else {
                uint32_t v = c & (0x7F >> len);
                bool good = true;
                for (size_t k = 1; k < len; ++k) {
                    uint8_t cc = uint8_t(s[i + k]);
                    if ((cc & 0xC0) != 0x80) {
                        good = false;
                        break;
                    }
                    v = (v << 6) | (cc & 0x3F);
                }
                if (good)
                    cp = v;
                else
                    len = 1;
            }
        }
        out.push_back(cp);
        i += len;
    }
    return out;
}

// ---- canvas ----
struct Glyph {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    std::vector<uint8_t> bmp;
};

struct Canvas {
    int w = 0, h = 0;
    std::vector<uint8_t> px; // RGBA
    std::unordered_map<uint64_t, Glyph> glyphs;

    void blend(int x, int y, Rgb c, int a) {
        uint8_t *p = &px[(size_t(y) * size_t(w) + size_t(x)) * 4];
        if (a >= 255) {
            p[0] = c.r, p[1] = c.g, p[2] = c.b;
            return;
        }
        int ia = 255 - a;
        p[0] = uint8_t((p[0] * ia + c.r * a + 127) / 255);
        p[1] = uint8_t((p[1] * ia + c.g * a + 127) / 255);
        p[2] = uint8_t((p[2] * ia + c.b * a + 127) / 255);
    }
};

int toA(float cov) { return cov <= 0 ? 0 : cov >= 1 ? 255 : int(cov * 255.0f + 0.5f); }
float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

// Signed distance to a rounded box (centre cx,cy, half size hw,hh, corner r).
float sdRoundBox(float px, float py, float cx, float cy, float hw, float hh, float r) {
    float qx = std::fabs(px - cx) - (hw - r), qy = std::fabs(py - cy) - (hh - r);
    float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - r;
}

struct Box {
    float x0, y0, x1, y1;
};

// Fill a rounded rect; rows of the straight middle band only evaluate their edge pixels.
void fillRRect(Canvas &cv, Box b, float r, Rgb c, float opacity = 1) {
    float hw = (b.x1 - b.x0) * 0.5f, hh = (b.y1 - b.y0) * 0.5f;
    if (hw <= 0 || hh <= 0)
        return;
    r = std::clamp(r, 0.5f, std::min(hw, hh));
    float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
    int ix0 = std::max(0, int(std::floor(b.x0))), ix1 = std::min(cv.w, int(std::ceil(b.x1)));
    int iy0 = std::max(0, int(std::floor(b.y0))), iy1 = std::min(cv.h, int(std::ceil(b.y1)));
    int full = toA(opacity);
    for (int y = iy0; y < iy1; ++y) {
        float py = y + 0.5f;
        if (std::fabs(py - cy) <= hh - r) {
            // Middle band: coverage depends on x only, full inside |px - cx| <= hw - 0.5.
            for (int x = ix0; x < ix1; ++x) {
                float dx = std::fabs(x + 0.5f - cx);
                if (dx <= hw - 0.5f) {
                    int xe = std::min(ix1, int(std::floor(cx + hw - 0.5f - 0.5f)) + 1);
                    for (; x < xe; ++x)
                        cv.blend(x, y, c, full);
                    --x;
                    continue;
                }
                int a = toA(clamp01(0.5f + hw - dx) * opacity);
                if (a)
                    cv.blend(x, y, c, a);
            }
        } else {
            for (int x = ix0; x < ix1; ++x) {
                int a = toA(clamp01(0.5f - sdRoundBox(x + 0.5f, py, cx, cy, hw, hh, r)) * opacity);
                if (a)
                    cv.blend(x, y, c, a);
            }
        }
    }
}

// Stroke inside the rounded rect's edge, width sw.
void strokeRRect(Canvas &cv, Box b, float r, float sw, Rgb c) {
    float hw = (b.x1 - b.x0) * 0.5f, hh = (b.y1 - b.y0) * 0.5f;
    if (hw <= 0 || hh <= 0)
        return;
    r = std::clamp(r, 0.5f, std::min(hw, hh));
    float cx = (b.x0 + b.x1) * 0.5f, cy = (b.y0 + b.y1) * 0.5f;
    float ihw = std::max(hw - sw, 0.0f), ihh = std::max(hh - sw, 0.0f), ir = std::max(r - sw, 0.0f);
    int ix0 = std::max(0, int(std::floor(b.x0))), ix1 = std::min(cv.w, int(std::ceil(b.x1)));
    int iy0 = std::max(0, int(std::floor(b.y0))), iy1 = std::min(cv.h, int(std::ceil(b.y1)));
    for (int y = iy0; y < iy1; ++y)
        for (int x = ix0; x < ix1; ++x) {
            float px = x + 0.5f, py = y + 0.5f;
            float outer = clamp01(0.5f - sdRoundBox(px, py, cx, cy, hw, hh, r));
            float inner = (ihw > 0 && ihh > 0) ? clamp01(0.5f - sdRoundBox(px, py, cx, cy, ihw, ihh, std::max(ir, 0.01f))) : 0;
            int a = toA(outer - inner);
            if (a)
                cv.blend(x, y, c, a);
        }
}

void fillCircle(Canvas &cv, float cx, float cy, float rad, Rgb c) { fillRRect(cv, {cx - rad, cy - rad, cx + rad, cy + rad}, rad, c); }

void strokeCircle(Canvas &cv, float cx, float cy, float rad, float sw, Rgb c) {
    int ix0 = std::max(0, int(std::floor(cx - rad - 1))), ix1 = std::min(cv.w, int(std::ceil(cx + rad + 1)));
    int iy0 = std::max(0, int(std::floor(cy - rad - 1))), iy1 = std::min(cv.h, int(std::ceil(cy + rad + 1)));
    float mid = rad - sw * 0.5f;
    for (int y = iy0; y < iy1; ++y)
        for (int x = ix0; x < ix1; ++x) {
            float d = std::fabs(std::hypot(x + 0.5f - cx, y + 0.5f - cy) - mid) - sw * 0.5f;
            int a = toA(clamp01(0.5f - d));
            if (a)
                cv.blend(x, y, c, a);
        }
}

// Thick line with round caps.
void capsule(Canvas &cv, float ax, float ay, float bx, float by, float hw, Rgb c) {
    int ix0 = std::max(0, int(std::floor(std::min(ax, bx) - hw - 1))), ix1 = std::min(cv.w, int(std::ceil(std::max(ax, bx) + hw + 1)));
    int iy0 = std::max(0, int(std::floor(std::min(ay, by) - hw - 1))), iy1 = std::min(cv.h, int(std::ceil(std::max(ay, by) + hw + 1)));
    float dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
    for (int y = iy0; y < iy1; ++y)
        for (int x = ix0; x < ix1; ++x) {
            float px = x + 0.5f - ax, py = y + 0.5f - ay;
            float t = len2 > 0 ? std::clamp((px * dx + py * dy) / len2, 0.0f, 1.0f) : 0;
            float d = std::hypot(px - t * dx, py - t * dy) - hw;
            int a = toA(clamp01(0.5f - d));
            if (a)
                cv.blend(x, y, c, a);
        }
}

// Filled convex triangle (counter-clockwise or clockwise), edge-distance coverage.
void triangle(Canvas &cv, const float (&p)[6], Rgb c) {
    float area = (p[2] - p[0]) * (p[5] - p[1]) - (p[3] - p[1]) * (p[4] - p[0]);
    float sgn = area > 0 ? 1.0f : -1.0f;
    float minx = std::min({p[0], p[2], p[4]}), maxx = std::max({p[0], p[2], p[4]});
    float miny = std::min({p[1], p[3], p[5]}), maxy = std::max({p[1], p[3], p[5]});
    int ix0 = std::max(0, int(std::floor(minx - 1))), ix1 = std::min(cv.w, int(std::ceil(maxx + 1)));
    int iy0 = std::max(0, int(std::floor(miny - 1))), iy1 = std::min(cv.h, int(std::ceil(maxy + 1)));
    for (int y = iy0; y < iy1; ++y)
        for (int x = ix0; x < ix1; ++x) {
            float px = x + 0.5f, py = y + 0.5f, d = -1e9f;
            for (int e = 0; e < 3; ++e) {
                float ax = p[e * 2], ay = p[e * 2 + 1], bx = p[(e * 2 + 2) % 6], by = p[(e * 2 + 3) % 6];
                float ex = bx - ax, ey = by - ay, len = std::hypot(ex, ey);
                if (len <= 0)
                    continue;
                // outward distance: positive outside this edge
                float dist = -sgn * (ex * (py - ay) - ey * (px - ax)) / len;
                d = std::max(d, dist);
            }
            int a = toA(clamp01(0.5f - d));
            if (a)
                cv.blend(x, y, c, a);
        }
}

// ---- text ----
struct TextStyle {
    float size;               // CSS font-size in px (em size)
    float tracking = 0;       // extra advance per glyph, px
    const Font *face = nullptr; // nullptr: Roboto
    int faceId = 0;             // glyph cache key part, 0 for Roboto
};

const Font &faceOf(const TextStyle &st) { return st.face ? *st.face : font(); }

#if defined(TOA_REGION_JP) && TOA_REGION_JP
constexpr int kJpFaceId = 4; // added to the Latin face's id
struct TextRun {
    std::vector<uint32_t> cps;
    TextStyle st;
};
// Text with characters only the Japanese font has, cut into runs of one font each (same size, same baseline); empty for
// all other text.
std::vector<TextRun> fontRuns(const std::vector<uint32_t> &cps, const TextStyle &st) {
    const Font &latin = faceOf(st), &jp = st.faceId == 0 || st.faceId == 8 ? sansJp() : serifJp(); // 8: The Abyss' narrow sans (panel_looks.inl)
    const auto needsJp = [&](uint32_t cp) {
        return !stbtt_FindGlyphIndex(&latin.info, int(cp)) && stbtt_FindGlyphIndex(&jp.info, int(cp));
    };
    std::vector<TextRun> runs;
    if ((st.faceId & kJpFaceId) != 0 || !jp.ok || std::none_of(cps.begin(), cps.end(), needsJp))
        return runs;
    for (const uint32_t cp : cps) {
        TextStyle face = st;
        if (needsJp(cp))
            face.face = &jp, face.faceId += kJpFaceId;
        if (runs.empty() || runs.back().st.faceId != face.faceId)
            runs.push_back({{}, face});
        runs.back().cps.push_back(cp);
    }
    return runs;
}
#endif

float textWidth(const std::vector<uint32_t> &cps, TextStyle st) {
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    if (const std::vector<TextRun> runs = fontRuns(cps, st); !runs.empty()) {
        float width = st.tracking * float(runs.size() - 1);
        for (const TextRun &run : runs)
            width += textWidth(run.cps, run.st);
        return width;
    }
#endif
    const Font &f = faceOf(st);
    float scale = st.size / float(f.unitsPerEm), pen = 0;
    int prev = 0;
    for (size_t i = 0; i < cps.size(); ++i) {
        int g = stbtt_FindGlyphIndex(&f.info, int(cps[i]));
        if (!g)
            g = stbtt_FindGlyphIndex(&f.info, '?');
        if (prev)
            pen += float(stbtt_GetGlyphKernAdvance(&f.info, prev, g)) * scale;
        int adv, lsb;
        stbtt_GetGlyphHMetrics(&f.info, g, &adv, &lsb);
        pen += float(adv) * scale + (i + 1 < cps.size() ? st.tracking : 0);
        prev = g;
    }
    return pen;
}

float capHeight(float size) { return font().capUnits * size / float(font().unitsPerEm); }
float capHeight(const Font &f, float size) { return f.capUnits * size / float(f.unitsPerEm); }

const Glyph &glyph(Canvas &cv, const Font &f, int faceId, int g, float size, int sub) {
    uint32_t sizeBits;
    std::memcpy(&sizeBits, &size, 4);
    uint64_t key = (uint64_t(sizeBits) << 32) | (uint64_t(uint32_t(faceId)) << 28) | (uint64_t(uint32_t(g)) << 4) | uint64_t(sub);
    auto it = cv.glyphs.find(key);
    if (it != cv.glyphs.end())
        return it->second;
    float scale = size / float(f.unitsPerEm), shift = float(sub) * 0.25f;
    Glyph gl;
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBoxSubpixel(&f.info, g, scale, scale, shift, 0, &x0, &y0, &x1, &y1);
    gl.x0 = x0, gl.y0 = y0, gl.w = std::max(0, x1 - x0), gl.h = std::max(0, y1 - y0);
    if (gl.w > 0 && gl.h > 0) {
        gl.bmp.assign(size_t(gl.w) * size_t(gl.h), 0);
        stbtt_MakeGlyphBitmapSubpixel(&f.info, gl.bmp.data(), gl.w, gl.h, gl.w, scale, scale, shift, 0, g);
    }
    return cv.glyphs.emplace(key, std::move(gl)).first->second;
}

// Draws at pen x, baseline y (rounded to whole pixels); returns the end x.
float drawText(Canvas &cv, float x, float baseline, const std::vector<uint32_t> &cps, TextStyle st, Rgb c) {
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    if (const std::vector<TextRun> runs = fontRuns(cps, st); !runs.empty()) {
        for (const TextRun &run : runs)
            x = drawText(cv, x, baseline, run.cps, run.st, c);
        return x;
    }
#endif
    const Font &f = faceOf(st);
    float scale = st.size / float(f.unitsPerEm), pen = x;
    int by = int(std::lround(baseline)), prev = 0;
    for (size_t i = 0; i < cps.size(); ++i) {
        int g = stbtt_FindGlyphIndex(&f.info, int(cps[i]));
        if (!g)
            g = stbtt_FindGlyphIndex(&f.info, '?');
        if (prev)
            pen += float(stbtt_GetGlyphKernAdvance(&f.info, prev, g)) * scale;
        float fl = std::floor(pen);
        int sub = int((pen - fl) * 4.0f + 0.5f), ix = int(fl);
        if (sub == 4)
            sub = 0, ++ix;
        const Glyph &gl = glyph(cv, f, st.faceId, g, st.size, sub);
        for (int yy = 0; yy < gl.h; ++yy) {
            int py = by + gl.y0 + yy;
            if (py < 0 || py >= cv.h)
                continue;
            const uint8_t *row = &gl.bmp[size_t(yy) * size_t(gl.w)];
            for (int xx = 0; xx < gl.w; ++xx) {
                int px = ix + gl.x0 + xx;
                if (row[xx] && px >= 0 && px < cv.w)
                    cv.blend(px, py, c, f.lut[row[xx]]);
            }
        }
        int adv, lsb;
        stbtt_GetGlyphHMetrics(&f.info, g, &adv, &lsb);
        pen += float(adv) * scale + st.tracking;
        prev = g;
    }
    return pen;
}

// Bold for the Roboto lines of the side-quest cards / list (the panel carries Roboto Regular only): the text twice, the
// second a few hundredths of an em to the right.
float drawBold(Canvas &cv, float x, float baseline, const std::vector<uint32_t> &cps, TextStyle st, Rgb c) {
    const float off = std::max(0.5f, st.size * 0.03f);
    drawText(cv, x, baseline, cps, st, c);
    return drawText(cv, x + off, baseline, cps, st, c);
}
float boldWidth(const std::vector<uint32_t> &cps, TextStyle st) { return textWidth(cps, st) + std::max(0.5f, st.size * 0.03f); }

// Fit text into maxW: shrink the size down to minFactor, then cut with an ellipsis. Returns code points + style used.
std::vector<uint32_t> fitText(const std::string &s, TextStyle &st, float maxW, float minFactor = 0.8f) {
    std::vector<uint32_t> cps = decode(s);
    float w = textWidth(cps, st);
    if (w <= maxW || cps.empty())
        return cps;
    float factor = std::max(minFactor, maxW / w);
    st.size *= factor;
    st.tracking *= factor;
    if (textWidth(cps, st) <= maxW + 0.5f) // shrunk to just maxW: rounding must not cut it
        return cps;
    while (!cps.empty()) {
        cps.pop_back();
        while (!cps.empty() && cps.back() == ' ')
            cps.pop_back();
        std::vector<uint32_t> t = cps;
        t.push_back(0x2026);
        if (textWidth(t, st) <= maxW)
            return t;
    }
    return {};
}

// ---- panel ----
float tabsHeight(const PanelModel &m) { return m.tabs.empty() ? 0.0f : kTabH + kTabGap + m.rowsTopGap; }

float rowsBottom(const PanelModel &m) {
    float y = kRowsTop + tabsHeight(m);
    for (size_t i = 0; i < m.rows.size(); ++i) {
        if (int(i) == m.dividerBefore && i > 0)
            y += kDivGap * 2 + kLine;
        y += rowHeight(m.rows[i]);
    }
    if (!m.info.empty())
        y += kInfoH;
    return std::max(y, m.minRowsBottom);
}

float panelHeight(const PanelModel &m) { return rowsBottom(m) + kFootGap + kLine + kFootPadTop + kFootItem + kPadBottom; }

void drawArrow(Canvas &cv, float cx, float cy, float s, bool vertical, Rgb c) {
    float half = 8.5f * s, head = 5.5f * s, hwid = 4.5f * s, stroke = 1.0f * s;
    auto pt = [&](float along, float across, float &x, float &y) {
        x = vertical ? cx + across : cx + along;
        y = vertical ? cy + along : cy + across;
    };
    float ax, ay, bx, by;
    pt(-half + head * 0.6f, 0, ax, ay);
    pt(half - head * 0.6f, 0, bx, by);
    capsule(cv, ax, ay, bx, by, stroke, c);
    for (int end = -1; end <= 1; end += 2) {
        float t[6];
        pt(end * half, 0, t[0], t[1]);
        pt(end * (half - head), -hwid, t[2], t[3]);
        pt(end * (half - head), hwid, t[4], t[5]);
        triangle(cv, t, c);
    }
}

void drawSwitch(Canvas &cv, float right, float cy, float s, bool on, bool disabled, Rgb rowBg) {
    Box b{right - kSwW * s, cy - kSwH * 0.5f * s, right, cy + kSwH * 0.5f * s};
    float rad = kSwH * 0.5f * s;
    if (on) {
        Rgb track = disabled ? mix(rowBg, kOn, 0.22f) : kPrimary, knob = disabled ? mix(rowBg, kContainer, 0.6f) : kOnPrimary;
        fillRRect(cv, b, rad, track);
        fillCircle(cv, b.x1 - 21 * s, cy, kSwKnob * s, knob);
    } else {
        Rgb track = disabled ? mix(rowBg, kOn, 0.06f) : kContainerHighest;
        Rgb edge = disabled ? mix(rowBg, kOn, 0.22f) : kOutline;
        fillRRect(cv, b, rad, track);
        strokeRRect(cv, b, rad, kSwBorder * s, edge);
        fillCircle(cv, b.x0 + 24 * s, cy, kSwKnob * s, disabled ? mix(rowBg, kOn, 0.30f) : kOutline);
    }
}

// scrolls: the list has a scroll bar on the right (the row ends before it).
void drawQuestRow(Canvas &cv, const PanelRow &row, bool sel, float top, float s, float panelW, bool scrolls) {
    const float x0 = (kPadX - kRowOut) * s, x1 = panelW - (kPadX - kRowOut) * s - (scrolls ? (kScrollW + kScrollGap) * s : 0.0f);
    const float w = panelW - 2 * (kPadX - kRowOut) * s, right = x1 - kRowOut * s;
    if (sel)
        fillRRect(cv, {x0, top, x1, top + kQuestStripeH * s}, kRowRadius * s * 0.5f, kPrimaryC);
    else if (row.stripe)
        fillRRect(cv, {x0, top, x1, top + kQuestStripeH * s}, 1.5f * s, mix(kContainer, kOn, 0.045f));
    TextStyle box{kQuestName * 0.93f * s}, name{kQuestName * s}, town{kQuestTown * s}, status{kQuestStatus * s};
    // "[ ]" as wide as "[x]" (the font's space is narrow: drawn as one string it read as "[]")
    const float boxX = x0 + kQuestBoxX * s, boxBase = top + kQuestNameBase * s;
    if (row.done)
        drawText(cv, boxX, boxBase, decode("[x]"), box, kQuestBox);
    else {
        drawText(cv, boxX, boxBase, decode("["), box, kQuestBox);
        drawText(cv, boxX + textWidth(decode("[x"), box), boxBase, decode("]"), box, kQuestBox);
    }
    const float nameX = x0 + kQuestNameX * s, statusX = x0 + w * kQuestStatusAt, nameW = std::max(0.0f, statusX - nameX - 12 * s);
    drawBold(cv, nameX, top + kQuestNameBase * s, fitText(row.label, name, nameW), name, kQuestText);
    drawText(cv, nameX, top + kQuestTownBase * s, fitText(row.hint, town, nameW), town, kQuestTownC);
    const Rgb sc = hex(row.statusColor);
    drawText(cv, statusX, top + (kQuestStripeH * 0.5f) * s + capHeight(status.size) * 0.5f,
             fitText(row.status, status, std::max(0.0f, right - statusX)), status, sc);
}

// The mockups' outlined chips from x (left edge of the first chip's text box) at cy; returns the right edge.
float drawChips(Canvas &cv, const PanelRow &row, float x, float cy, float s, bool measureOnly = false) {
    const float h = kChipH * s;
    for (size_t i = 0; i < row.options.size(); ++i) {
        TextStyle st{kChipSize * s};
        const std::vector<uint32_t> t = decode(row.options[i]);
        const float w = textWidth(t, st) + 2 * kChipPad * s;
        if (!measureOnly) {
            const Box b{x, cy - h * 0.5f, x + w, cy + h * 0.5f};
            if (int(i) == row.value)
                fillRRect(cv, b, kChipR * s, kMockChipOn);
            strokeRRect(cv, b, kChipR * s, kChipEdge * s, kMockChipEdge);
            drawText(cv, x + kChipPad * s, cy + capHeight(st.size) * 0.5f, t, st, kMockChipText);
        }
        x += w + (i + 1 < row.options.size() ? kChipGap * s : 0.0f);
    }
    return x;
}

// Text with the pad's shapes and arrows, which the panel's letters do not have: drawn as strokes.
bool isShape(uint32_t c) { return (c >= 0x2190 && c <= 0x2193) || c == 0x2715 || c == 0x25CB || c == 0x25A1 || c == 0x25B3; }
float shapeText(Canvas &cv, float x, float cy, const std::string &text, const TextStyle &st, Rgb c, bool measure = false) {
    std::vector<uint32_t> run;
    const float cap = capHeight(faceOf(st), st.size), r = cap * 0.5f, t = std::max(0.6f, st.size * 0.05f), adv = cap * 1.15f;
    const auto flush = [&] {
        if (!run.empty()) {
            if (!measure) drawText(cv, x, cy + r, run, st, c);
            x += textWidth(run, st);
        }
        run.clear();
    };
    for (const uint32_t u : decode(text)) {
        if (!isShape(u)) { run.push_back(u); continue; }
        flush();
        const bool side = u == 0x2190 || u == 0x2192;
        if (side) x += cap * 0.22f;
        const float mx = x + adv * 0.5f;
        if (!measure) {
            if (u == 0x2715) { capsule(cv, mx - r * 0.85f, cy - r * 0.85f, mx + r * 0.85f, cy + r * 0.85f, t, c); capsule(cv, mx - r * 0.85f, cy + r * 0.85f, mx + r * 0.85f, cy - r * 0.85f, t, c); }
            else if (u == 0x25CB) strokeCircle(cv, mx, cy, r * 1.08f, 2 * t, c);
            else if (u == 0x25A1) strokeRRect(cv, {mx - r, cy - r, mx + r, cy + r}, 0.5f, 2 * t, c);
            else if (u == 0x25B3) { const float g = r * 1.18f, y = cy + g * 0.2f, ax = mx, ay = y - g, bx = mx + g * 0.9f, by = y + g * 0.55f, qx = mx - g * 0.9f; capsule(cv, ax, ay, bx, by, t, c); capsule(cv, bx, by, qx, by, t, c); capsule(cv, qx, by, ax, ay, t, c); }
            else {
                const float dx[4] = {-1, 0, 1, 0}, dy[4] = {0, -1, 0, 1}, ux = dx[u - 0x2190], uy = dy[u - 0x2190], L = r * 1.05f, q = L * 0.75f;
                const float ex = mx + ux * L, ey = cy + uy * L;
                capsule(cv, mx - ux * L, cy - uy * L, ex, ey, t, c);
                capsule(cv, ex, ey, ex - (ux + uy) * q * 0.7071f, ey - (uy - ux) * q * 0.7071f, t, c);
                capsule(cv, ex, ey, ex - (ux - uy) * q * 0.7071f, ey - (uy + ux) * q * 0.7071f, t, c);
            }
        }
        x += adv;
    }
    flush();
    return x;
}

// The Controls tab: its rows start with the head line.
bool bindTab(const PanelModel &m) { return !m.rows.empty() && m.rows[0].look == PanelRow::Look::BindHead; }

// The info line of an alert, its shapes and arrows included; smaller (down to 0.8) when it is too long.
void drawAlert(Canvas &cv, float x, float base, const std::string &text, float maxW, float s, Rgb c) {
    TextStyle st{20.0f * s};
    const float w = shapeText(cv, 0, 0, text, st, c, true);
    if (w > maxW)
        st.size *= std::max(0.8f, maxW / w);
    shapeText(cv, x, base - capHeight(faceOf(st), st.size) * 0.5f, text, st, c);
}

struct BindInk { // the colours of the Controls rows in one look
    Rgb ground, row, stripe, label, labelSel, text, soft, cell, cellEdge, wait, onWait, note;
    float radius = 9;
};
void drawBind(Canvas &cv, const BindInk &k, const PanelRow &row, bool sel, float top, float s, float W, bool scrolls, const TextStyle &nameStyle, bool ownBand) {
    const float x0 = (kPadX - kRowOut) * s, w = W - 2 * x0, x1 = W - x0 - (scrolls ? (kScrollW + kScrollGap) * s : 0.0f);
    const float cell[2] = {x0 + w * kBindPadAt, x0 + w * kBindKeyAt}, cw = w * kBindCellW;
    if (row.look == PanelRow::Look::BindHead) {
        const float cy = top + 20 * s;
        float x = x0 + kMockTextX * s;
        for (size_t i = 0; i < row.options.size(); ++i) {
            TextStyle st{kChipSize * 0.95f * s};
            const float cwid = shapeText(cv, 0, 0, row.options[i], st, k.text, true) + 2 * 11 * s;
            const Box b{x, cy - 15.5f * s, x + cwid, cy + 15.5f * s};
            const bool on = sel && int(i) == row.value;
            if (on)
                fillRRect(cv, b, k.radius * s, k.cell);
            strokeRRect(cv, b, k.radius * s, (on ? 2.2f : 1.2f) * s, on ? k.cellEdge : mix(k.ground, k.soft, 0.6f));
            const bool off = row.unset >> i & 1; // nothing to do
            shapeText(cv, x + 11 * s, cy, row.options[i], st, off ? mix(on ? k.cell : k.ground, k.soft, 0.45f) : on ? k.text : k.soft);
            x += cwid + 12 * s;
        }
        TextStyle st{kInfoSize * 1.06f * s};
        shapeText(cv, cell[0] + 12 * s, cy, "Gamepad", st, k.soft);
        shapeText(cv, cell[1] + 12 * s, cy, "Keyboard", st, k.soft);
        return;
    }
    const float cy = top + kBindBand * 0.5f * s, dim = row.dim ? 0.42f : 1.0f;
    const Rgb under = sel ? k.row : row.stripe ? k.stripe : k.ground;
    if (!ownBand && (sel || row.stripe))
        fillRRect(cv, {x0, top, x1, top + kBindBand * s}, (sel ? kRowRadius * 0.5f : 1.5f) * s, under);
    shapeText(cv, x0 + kMockTextX * s, cy, row.label, nameStyle, mix(under, sel ? k.labelSel : k.label, dim));
    for (int i = 0; i < 2; ++i) {
        const bool here = sel && row.value == i, wait = here && row.waiting;
        const Box b{cell[i], cy - 16.5f * s, cell[i] + cw - 6 * s, cy + 16.5f * s};
        if (here) {
            fillRRect(cv, b, k.radius * s, wait ? k.wait : k.cell);
            strokeRRect(cv, b, k.radius * s, 2.2f * s, wait ? k.wait : k.cellEdge);
        }
        TextStyle st{kBindSize * s};
        const Rgb c = wait ? k.onWait : (row.unset >> i & 1) ? k.note : (row.unset >> (i + 4) & 1) ? k.soft : k.text;
        std::string text = row.options[size_t(i)]; // a chord can be longer than the cell
        const float room = b.x1 - b.x0 - 20 * s;
        if (shapeText(cv, 0, 0, text, st, c, true) > room) {
            while (!text.empty() && shapeText(cv, 0, 0, text + "\xE2\x80\xA6", st, c, true) > room) {
                while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0u) == 0x80u)
                    text.pop_back();
                if (!text.empty())
                    text.pop_back();
            }
            text += "\xE2\x80\xA6";
        }
        shapeText(cv, b.x0 + 12 * s, cy, text, st, mix(under, c, wait ? 1.0f : dim));
    }
}

// A row of the mockups' look (Chips / Show / Slider): the stripe or the focus, then its parts.
void drawMockRow(Canvas &cv, const PanelRow &row, bool sel, float top, float s, float panelW) {
    const float x0 = (kPadX - kRowOut) * s, x1 = panelW - (kPadX - kRowOut) * s, tx = x0 + kMockTextX * s;
    const float stripe = row.look == PanelRow::Look::Slider ? kMockStripeSlider
                         : row.extra.empty()                ? kMockStripeChips
                                                            : kMockStripeChipsX;
    // the Show line's band sits around its chips (the row's top is the strip's gap)
    const float bandTop = row.look == PanelRow::Look::Show ? top + (kMockShowCy - kChipH * 0.5f - 6) * s : top;
    const float bandBottom = row.look == PanelRow::Look::Show ? top + (kMockShowCy + kChipH * 0.5f + 6) * s : top + stripe * s;
    if (sel)
        fillRRect(cv, {x0, bandTop, x1, bandBottom}, kRowRadius * s * 0.5f, mix(kContainer, kMockPill, 0.75f));
    else if (row.stripe)
        fillRRect(cv, {x0, bandTop, x1, bandBottom}, 1.5f * s, mix(kContainer, kOn, 0.045f));
    if (row.look == PanelRow::Look::Show) {
        TextStyle st{kChipSize * s};
        const float cy = top + kMockShowCy * s;
        const float sx = (kPadX + kTabX) * s; // under the first tab label, as in the mockup
        drawText(cv, sx, cy + capHeight(st.size) * 0.5f, decode(row.label), st, kMockShowC);
        drawChips(cv, row, sx + kMockShowChipsAt * s - kChipPad * s, cy, s);
        return;
    }
    TextStyle name{kMockName * s}, hint{kMockHint * s};
    float textRight = x1 - kRowOut * s;
    if (row.look == PanelRow::Look::Chips) {
        const float w = drawChips(cv, row, 0, 0, s, true);
        const float cx = panelW - kChipRight * s - w;
        drawChips(cv, row, cx, top + kMockChipsCy * s, s);
        textRight = cx - kRowOut * s;
    } else { // Slider
        const float a = panelW * kSliderFrom, b = panelW - kSliderEnd * s, cy = top + kMockSliderCy * s;
        const float v = float(std::clamp(row.value, 0, 100)) / 100.0f, xv = a + (b - a) * v;
        fillRRect(cv, {a, cy - kSliderH * 0.5f * s, b, cy + kSliderH * 0.5f * s}, kSliderH * 0.5f * s, kMockTrack);
        if (xv > a)
            fillRRect(cv, {a, cy - kSliderH * 0.5f * s, xv, cy + kSliderH * 0.5f * s}, kSliderH * 0.5f * s, kMockChipOn);
        fillCircle(cv, xv, cy, kSliderKnob * s, kMockKnob);
        TextStyle vst{kChipSize * s};
        const std::vector<uint32_t> num = decode(std::to_string(std::clamp(row.value, 0, 100)));
        drawText(cv, panelW - kSliderValueRight * s - textWidth(num, vst), cy + capHeight(vst.size) * 0.5f, num, vst, kMockValue);
        textRight = a - kRowOut * s;
    }
    const float avail = std::max(0.0f, textRight - tx);
    drawBold(cv, tx, top + kMockNameBase * s, fitText(row.label, name, avail), name, kQuestText);
    const std::string &second = row.note.empty() ? row.hint : row.note;
    const float hintBase = row.look == PanelRow::Look::Slider ? kMockHintBaseS : kMockHintBase;
    if (!second.empty())
        drawText(cv, tx, top + hintBase * s, fitText(second, hint, avail), hint, row.note.empty() ? kQuestTownC : kMockNote);
    if (!row.extra.empty()) {
        TextStyle est{kMockExtra * s};
        drawText(cv, tx, top + kMockExtraBase * s, fitText(row.extra, est, avail), est, kMockNote);
    }
}

void drawRow(Canvas &cv, const PanelRow &row, bool sel, float top, float h, float s, float panelW) {
    Rgb rowBg = sel ? kPrimaryC : kContainer;
    if (sel)
        fillRRect(cv, {(kPadX - kRowOut) * s, top, panelW - (kPadX - kRowOut) * s, top + h}, kRowRadius * s, kPrimaryC);
    float cy = top + h * 0.5f, right = panelW - kPadX * s, left = kPadX * s;
    float dim = row.disabled ? 0.38f : 1.0f;
    auto fg = [&](Rgb c) { return row.disabled ? mix(rowBg, kOn, dim) : c; };

    // Control on the right; its left edge bounds the label.
    float ctrlLeft = right;
    if (row.toggle) {
        drawSwitch(cv, right, cy, s, row.value != 0, row.disabled, rowBg);
        ctrlLeft = right - kSwW * s;
    } else if (!row.options.empty()) {
        float pillScale = 1;
        std::vector<std::vector<uint32_t>> labels;
        float total = 0;
        for (const std::string &o : row.options)
            labels.push_back(decode(o));
        auto groupW = [&](float k) {
            float w = 0;
            for (auto &l : labels)
                w += textWidth(l, {kPillSize * s * k}) + 2 * kPillPad * s * k;
            return w + kPillGap * s * k * float(labels.size() - 1);
        };
        total = groupW(1);
        float maxGroup = (kPanelW - 2 * kPadX) * 0.64f * s;
        if (total > maxGroup) {
            pillScale = std::max(0.6f, maxGroup / total);
            total = groupW(pillScale);
        }
        float x = right - total, ph = kPillH * s * pillScale;
        ctrlLeft = x;
        for (size_t i = 0; i < labels.size(); ++i) {
            TextStyle st{kPillSize * s * pillScale};
            float tw = textWidth(labels[i], st), pw = tw + 2 * kPillPad * s * pillScale;
            bool on = int(i) == row.value;
            Rgb bg, tx;
            if (row.disabled) {
                bg = mix(rowBg, kOn, on ? 0.20f : 0.08f);
                tx = mix(rowBg, kOn, on ? 0.50f : 0.38f);
            } else if (sel) {
                bg = on ? kOnPrimaryC : kSelPill;
                tx = on ? kSelPillOnText : kSelHint;
            } else {
                bg = on ? kPrimary : kContainerHighest;
                tx = on ? kOnPrimary : kOnVar;
            }
            fillRRect(cv, {x, cy - ph * 0.5f, x + pw, cy + ph * 0.5f}, ph * 0.5f, bg);
            drawText(cv, x + kPillPad * s * pillScale, cy + capHeight(st.size) * 0.5f, labels[i], st, tx);
            x += pw + kPillGap * s * pillScale;
        }
    }

    // Label (+ NEXT START tag), hint / note.
    float avail = std::max(0.0f, ctrlLeft - kRowOut * s - left);
    const std::string &second = row.note.empty() ? row.hint : row.note;
    bool twoLine = !second.empty();
    float labelBase = twoLine ? top + kLabelBase2 * s : cy + capHeight(kLabelSize * s) * 0.5f;
    TextStyle tagSt{kTagSize * s, kTagTrack * s};
    std::vector<uint32_t> tag = decode("NEXT START");
    float tagW = row.nextStart ? textWidth(tag, tagSt) + 2 * kTagPad * s : 0;
    float tagSpace = row.nextStart ? kTagGap * s + tagW : 0;
    TextStyle labSt{kLabelSize * s};
    std::vector<uint32_t> lab = fitText(row.label, labSt, std::max(0.0f, avail - tagSpace));
    float labEnd = drawText(cv, left, labelBase, lab, labSt, fg(sel ? kOnPrimaryC : kOn));
    if (row.nextStart && labEnd + tagSpace <= ctrlLeft) {
        float tx = labEnd + kTagGap * s, th = kTagH * s;
        float tcy = labelBase - capHeight(labSt.size) * 0.5f;
        fillRRect(cv, {tx, tcy - th * 0.5f, tx + tagW, tcy + th * 0.5f}, kTagRadius * s,
                  row.disabled ? mix(rowBg, kTagBg, 0.5f) : kTagBg);
        drawText(cv, tx + kTagPad * s, tcy + capHeight(tagSt.size) * 0.5f, tag, tagSt,
                 row.disabled ? mix(rowBg, kTagText, 0.5f) : kTagText);
    }
    if (twoLine) {
        TextStyle hSt{kHintSize * s};
        std::vector<uint32_t> hint = fitText(second, hSt, avail);
        Rgb hc = !row.note.empty() ? kTertiary : fg(sel ? kSelHint : kOnVar);
        drawText(cv, left, top + kHintBase2 * s, hint, hSt, hc);
    }
}

void renderInto(Canvas &cv, const PanelModel &m, float s) {
    const float W = float(cv.w), H = float(cv.h);
    // Background with straight alpha = coverage of the panel's rounded rect.
    {
        float hw = W * 0.5f, hh = H * 0.5f, r = std::min({kRadius * s, hw, hh});
        float dy = kInset * s;
        for (int y = 0; y < cv.h; ++y) {
            float py = y + 0.5f;
            bool band = std::fabs(py - hh) > hh - r - 1;
            bool inset = py < dy + r + 1;
            uint8_t *row = &cv.px[size_t(y) * size_t(cv.w) * 4];
            auto pixel = [&](int x, uint8_t *p) {
                float px = x + 0.5f, cov;
                if (band)
                    cov = clamp01(0.5f - sdRoundBox(px, py, hw, hh, hw, hh, r));
                else
                    cov = clamp01(0.5f + hw - std::fabs(px - hw));
                Rgb c = kContainer;
                if (inset && cov > 0) {
                    // inside the panel but not inside the panel moved down by dy -> outline-variant line
                    float lineCov = 1.0f - clamp01(0.5f - sdRoundBox(px, py - dy, hw, hh, hw, hh, r));
                    c = mix(kContainer, kOutlineVar, lineCov);
                }
                p[0] = c.r, p[1] = c.g, p[2] = c.b, p[3] = uint8_t(toA(cov));
            };
            // Pixels farther than the corner radius from the side edges do not depend on x: compute one, copy it.
            int e = std::min(cv.w / 2, (band || inset) ? int(std::ceil(r)) + 2 : 2);
            for (int x = 0; x < e; ++x)
                pixel(x, row + size_t(x) * 4);
            for (int x = cv.w - e; x < cv.w; ++x)
                pixel(x, row + size_t(x) * 4);
            if (cv.w - 2 * e > 0) {
                uint8_t mid[4];
                pixel(cv.w / 2, mid);
                uint32_t v;
                std::memcpy(&v, mid, 4);
                uint8_t *q = row + size_t(e) * 4;
                for (int x = e; x < cv.w - e; ++x, q += 4)
                    std::memcpy(q, &v, 4);
            }
        }
    }
    const float left = kPadX * s, right = W - kPadX * s, inner = right - left;

    // Kicker chip.
    {
        TextStyle st{kKickerSize * s};
        std::vector<uint32_t> t = fitText(m.kicker, st, inner - 2 * kKickerPadX * s);
        float tw = textWidth(t, st);
        Box b{left, kPadTop * s, left + tw + 2 * kKickerPadX * s, (kPadTop + kKickerH) * s};
        strokeRRect(cv, b, kKickerRadius * s, kLine * s, kOutline);
        drawText(cv, left + kKickerPadX * s, (b.y0 + b.y1) * 0.5f + capHeight(st.size) * 0.5f, t, st, kOnVar);
    }
    {
        TextStyle st{kTitleSize * s, -0.01f * kTitleSize * s};
        drawText(cv, left - 1.5f * s, kTitleBase * s, fitText(m.title, st, inner, 0.6f), st, kOn);
        TextStyle sst{kSubSize * s};
        drawText(cv, left, kSubBase * s, fitText(m.subtitle, sst, inner), sst, kOnVar);
    }

    // Tab strip (the mockups): the labels in a row, the open one bold on a filled pill; the focus (selected == -1) is
    // a ring around that pill.
    if (!m.tabs.empty()) {
        const float top = kRowsTop * s, pt = top + kTabPillTop * s, pb = pt + kTabPillH * s, base = (pt + pb) * 0.5f;
        const bool focus = m.selected < 0;
        float x = left + kTabX * s;
        for (size_t i = 0; i < m.tabs.size(); ++i) {
            TextStyle st{kTabSize * s};
            const std::vector<uint32_t> t = decode(m.tabs[i]);
            const bool on = int(i) == m.tab;
            const float tw = on ? boldWidth(t, st) : textWidth(t, st);
            if (on) {
                const Box b{x - kTabPillPad * s, pt, x + tw + kTabPillPad * s, pb};
                fillRRect(cv, b, kTabPillR * s, kMockPill);
                if (focus)
                    strokeRRect(cv, {b.x0 - 3 * s, b.y0 - 3 * s, b.x1 + 3 * s, b.y1 + 3 * s}, (kTabPillR + 3) * s, 2 * s, kMockFocus);
                drawBold(cv, x, base + capHeight(st.size) * 0.5f, t, st, kMockTab);
            } else
                drawText(cv, x, base + capHeight(st.size) * 0.5f, t, st, kMockTab);
            x += tw + kTabSpace * s;
        }
    }

    const int shown = m.list.listFirst >= 0 ? int(m.rows.size()) - m.list.listFirst : 0;
    const bool scrolls = shown > 0 && m.list.total > shown;
    float y = (kRowsTop + tabsHeight(m)) * s;
    for (size_t i = 0; i < m.rows.size(); ++i) {
        if (int(i) == m.dividerBefore && i > 0) {
            y += kDivGap * s;
            fillRRect(cv, {left, y, right, y + kLine * s}, 0.5f, kOutlineVar);
            y += (kDivGap + kLine) * s;
        }
        float h = rowHeight(m.rows[i]) * s;
        if (m.rows[i].quest)
            drawQuestRow(cv, m.rows[i], int(i) == m.selected, y, s, W, scrolls);
        else if (m.rows[i].look == PanelRow::Look::Bind || m.rows[i].look == PanelRow::Look::BindHead) {
            const BindInk ink{kContainer, mix(kContainer, kMockPill, 0.75f), mix(kContainer, kOn, 0.045f), kQuestText, kQuestText, kQuestText, kQuestTownC, kMockChipOn, kMockFocus, kPrimary, kOnPrimary, kMockNote};
            drawBind(cv, ink, m.rows[i], int(i) == m.selected, y, s, W, scrolls, TextStyle{kQuestName * s}, false);
        }
        else if (m.rows[i].look != PanelRow::Look::M3)
            drawMockRow(cv, m.rows[i], int(i) == m.selected, y, s, W);
        else
            drawRow(cv, m.rows[i], int(i) == m.selected, y, h, s, W);
        y += h;
    }
    // The list's scroll bar: track over the list rows, thumb at the window's place (only when it does not all fit).
    if (scrolls) {
        float top = (kRowsTop + tabsHeight(m)) * s;
        for (int i = 0; i < m.list.listFirst; ++i) {
            if (i == m.dividerBefore && i > 0)
                top += (kDivGap * 2 + kLine) * s;
            top += rowHeight(m.rows[size_t(i)]) * s;
        }
        const float each = rowHeight(m.rows.back()), len = shown * each * s - (each == kBindH ? kBindH - kBindBand : kQuestRowH - kQuestStripeH) * s, xr = W - (kPadX - kRowOut) * s, xl = xr - kScrollW * s;
        fillRRect(cv, {xl, top, xr, top + len}, kScrollW * 0.5f * s, kContainerHighest);
        const float t0 = len * float(m.list.offset) / float(m.list.total), t1 = len * float(m.list.offset + shown) / float(m.list.total);
        fillRRect(cv, {xl, top + t0, xr, top + t1}, kScrollW * 0.5f * s, kOutline);
    }

    // Footer (below the taller tab's rows: the panel keeps its size when the tab changes); the info line just above.
    y = std::max(y + (m.info.empty() ? 0.0f : kInfoH * s), m.minRowsBottom * s);
    if (!m.info.empty()) {
        if (m.alert)
            drawAlert(cv, left, y - kInfoH * s + kInfoBase * s, m.info, inner, s, kMockNote);
        else
        {
            TextStyle ist{kInfoSize * s};
            drawText(cv, left, y - kInfoH * s + kInfoBase * s, fitText(m.info, ist, inner), ist, kInfoC);
        }
    }
    float lineY = y + kFootGap * s;
    fillRRect(cv, {left, lineY, right, lineY + kLine * s}, 0.5f, kOutlineVar);
    float cy = lineY + (kLine + kFootPadTop + kFootItem * 0.5f) * s;
    TextStyle st{kFootSize * s};
    float x = left;
    const char *names[3] = {"Choose", bindTab(m) ? "Gamepad / keyboard" : "Change", "Close"};
    for (int i = 0; i < (m.noKeys ? 0 : 3); ++i) {
        float kr = kFootItem * 0.5f * s, kcx = x + kr;
        fillCircle(cv, kcx, cy, kr, kContainerHighest);
        if (i == 0)
            drawArrow(cv, kcx, cy, s, true, kOnVar);
        else if (i == 1)
            drawArrow(cv, kcx, cy, s, false, kOnVar);
        else
            strokeCircle(cv, kcx, cy, 6.5f * s, 1.8f * s, kCircle);
        x = drawText(cv, x + kFootItem * s + 9 * s, cy + capHeight(st.size) * 0.5f, decode(names[i]), st, kOnVar);
        x += kFootItemGap * s;
    }
    if (!m.status.empty()) {
        TextStyle sst{kStatusSize * s};
        std::vector<uint32_t> t = fitText(m.status, sst, std::max(0.0f, right - x));
        float tw = textWidth(t, sst);
        if (!t.empty())
            drawText(cv, right - tw, cy + capHeight(sst.size) * 0.5f, t, sst, kOnVar);
    }
    (void)H;
}

#include "panel_looks.inl"

// ---- notice: a parchment card in the menus' gold-brown, Noto Serif, the save icon centred above the text ----
constexpr Rgb kParch = hex(0xdecfa0), kParchEdge = hex(0xd4c392), kFrame = hex(0x7e5a24), kGold = hex(0xac8c42);
constexpr Rgb kInk = hex(0x3a2816), kTitleInk = hex(0x623e12);
constexpr float kNoticeW = 640, kNoticePad = 39, kNoticeRadius = 12, kNoticeTitleSize = 45, kNoticeBodySize = 25.5f;
constexpr float kNoticeLine = 37.5f, kNoticeDivider = 72, kNoticeIconBlock = 99, kNoticeIconScale = 1.5f, kNoticeBodyGap = 27;
constexpr float kNoticeButtonW = 129, kNoticeButtonH = 51, kNoticeButtonGap = 33, kNoticeHintSize = 19.5f;

TextStyle serifStyle(float size, bool bold) { return {size, 0, bold ? &serifBold() : &serif(), bold ? 2 : 1}; }

// Words of text in lines no wider than maxW (a word wider than a line gets a line of its own).
std::vector<std::vector<uint32_t>> wrapText(const std::string &text, TextStyle st, float maxW) {
    std::vector<std::vector<uint32_t>> lines;
    std::vector<uint32_t> line, word;
    const std::vector<uint32_t> cps = decode(text);
    auto flushWord = [&]() {
        if (word.empty())
            return;
        std::vector<uint32_t> trial = line;
        if (!trial.empty())
            trial.push_back(' ');
        trial.insert(trial.end(), word.begin(), word.end());
        if (!line.empty() && textWidth(trial, st) > maxW) {
            lines.push_back(line);
            line = word;
        } else {
            line = std::move(trial);
        }
        word.clear();
    };
    for (uint32_t c : cps) {
        if (c == ' ')
            flushWord();
        else
            word.push_back(c);
    }
    flushWord();
    if (!line.empty())
        lines.push_back(line);
    return lines;
}

// fillRRect for the notice's small shapes: each side at least 1 px (fillRRect's corner clamp needs a half size >= 0.5).
void fillSmall(Canvas &cv, Box b, float r, Rgb c, float opacity = 1) {
    if (b.x1 - b.x0 < 1.0f) {
        const float m = (b.x0 + b.x1) * 0.5f;
        b.x0 = m - 0.5f, b.x1 = m + 0.5f;
    }
    if (b.y1 - b.y0 < 1.0f) {
        const float m = (b.y0 + b.y1) * 0.5f;
        b.y0 = m - 0.5f, b.y1 = m + 0.5f;
    }
    if (!(b.x1 - b.x0 >= 1.0f) || !(b.y1 - b.y0 >= 1.0f)) // float rounding of the centre: grow by a hair
        b.x0 -= 0.001f, b.x1 += 0.001f, b.y0 -= 0.001f, b.y1 += 0.001f;
    fillRRect(cv, b, r, c, opacity);
}

void diamond(Canvas &cv, float cx, float cy, float r, Rgb c) {
    const float top[6] = {cx - r, cy, cx, cy - r, cx + r, cy}, bottom[6] = {cx - r, cy, cx + r, cy, cx, cy + r};
    triangle(cv, top, c);
    triangle(cv, bottom, c);
}

float noticeBodyTop(const NoticeModel &m) { return kNoticePad + kNoticeDivider + kNoticeBodyGap + (m.icon ? kNoticeIconBlock : 0.0f); }

float noticeHeight(const NoticeModel &m, std::vector<std::vector<uint32_t>> &lines, float s) {
    lines = wrapText(m.body, serifStyle(kNoticeBodySize * s, false), (kNoticeW - 2 * kNoticePad - 12) * s);
    return noticeBodyTop(m) + float(lines.size()) * kNoticeLine + kNoticeButtonGap + kNoticeButtonH + kNoticePad;
}

// Parchment: the card's rounded rect, a darker band along the edge and a faint fixed grain; straight alpha =
// coverage (the canvas starts transparent).
void parchment(Canvas &cv, float s, float radius = kNoticeRadius, float bandWidth = 15) {
    const float W = float(cv.w), H = float(cv.h), hw = W * 0.5f, hh = H * 0.5f, r = std::min({radius * s, hw, hh});
    const float band = bandWidth * s, cell = std::max(2.0f, 3 * s);
    for (int y = 0; y < cv.h; ++y)
        for (int x = 0; x < cv.w; ++x) {
            const float d = sdRoundBox(x + 0.5f, y + 0.5f, hw, hh, hw, hh, r);
            const float cov = clamp01(0.5f - d);
            uint8_t *p = &cv.px[(size_t(y) * size_t(cv.w) + size_t(x)) * 4];
            Rgb c = mix(kParchEdge, kParch, clamp01(-d / band));
            uint32_t h = uint32_t(int(float(x) / cell)) * 0x9E3779B1u ^ uint32_t(int(float(y) / cell)) * 0x85EBCA77u;
            h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12;
            if ((h & 0xFF) > 200)
                c = mix(c, hex(0x5a3c14), float((h & 0xFF) - 200) / 55.0f * 0.06f);
            p[0] = c.r, p[1] = c.g, p[2] = c.b, p[3] = uint8_t(toA(cov));
        }
}

void renderNoticeInto(Canvas &cv, const NoticeModel &m, const std::vector<std::vector<uint32_t>> &lines, float s) {
    const float W = float(cv.w), H = float(cv.h), cx = W * 0.5f;
    parchment(cv, s);
    // double frame: brown outer line, thin gold inner line; ornaments on the inner corners
    const float o = 6 * s, in = 13.5f * s;
    strokeRRect(cv, {o, o, W - o, H - o}, 9 * s, 3 * s, kFrame);
    strokeRRect(cv, {in, in, W - in, H - in}, 6 * s, std::max(1.0f, 1.5f * s), kGold);
    const float cin = in + 0.75f * s;
    for (int k = 0; k < 4; ++k) {
        const float x = (k & 1) ? W - cin : cin, y = (k & 2) ? H - cin : cin, sx = (k & 1) ? -1.0f : 1.0f, sy = (k & 2) ? -1.0f : 1.0f;
        diamond(cv, x, y, 9 * s, kFrame);
        diamond(cv, x, y, 4.5f * s, kGold);
        for (int n = 0; n < 3; ++n) {
            const float step = (18 + 9 * float(n)) * s;
            const float d = 1.5f * s;
            fillSmall(cv, {x + sx * step - d, y - d, x + sx * step + d, y + d}, d, kFrame);
            fillSmall(cv, {x - d, y + sy * step - d, x + d, y + sy * step + d}, d, kFrame);
        }
    }
    const float left = kNoticePad * s, right = W - kNoticePad * s;
    // title, centred; the divider below it with a diamond in the middle
    TextStyle tst = serifStyle(kNoticeTitleSize * s, true);
    const std::vector<uint32_t> title = fitText(m.title, tst, right - left, 0.6f);
    drawText(cv, cx - textWidth(title, tst) * 0.5f, (kNoticePad + 6 + kNoticeTitleSize * 0.82f) * s, title, tst, kTitleInk);
    const float dy = (kNoticePad + kNoticeDivider) * s, lw = std::max(1.0f, 1.5f * s);
    fillSmall(cv, {left + 30 * s, dy - lw * 0.5f, cx - 15 * s, dy + lw * 0.5f}, 0.5f, kGold);
    fillSmall(cv, {cx + 15 * s, dy - lw * 0.5f, right - 30 * s, dy + lw * 0.5f}, 0.5f, kGold);
    diamond(cv, cx, dy, 7.5f * s, kFrame);
    // the text, every line centred, under the save icon's place (drawNoticeIcon)
    TextStyle bst = serifStyle(kNoticeBodySize * s, false);
    float base = noticeBodyTop(m) * s + kNoticeBodySize * 0.8f * s;
    for (const std::vector<uint32_t> &line : lines) {
        drawText(cv, cx - textWidth(line, bst) * 0.5f, base, line, bst, kInk);
        base += kNoticeLine * s;
    }
    // OK: a brown plate with a gold inner line, bottom right; the hint at its left
    TextStyle pst = serifStyle(kNoticeBodySize * s, true);
    const std::vector<uint32_t> label = decode(m.button);
    const float bw = std::max(kNoticeButtonW * s, textWidth(label, pst) + 48 * s);
    const float by1 = H - kNoticePad * s, by0 = by1 - kNoticeButtonH * s;
    const Box button{right - bw, by0, right, by1};
    fillSmall(cv, button, 6 * s, kFrame);
    strokeRRect(cv, {button.x0 + 4.5f * s, by0 + 4.5f * s, button.x1 - 4.5f * s, by1 - 4.5f * s}, 4.5f * s, std::max(1.0f, 1.5f * s), kGold);
    drawText(cv, (button.x0 + button.x1 - textWidth(label, pst)) * 0.5f, (by0 + by1) * 0.5f + capHeight(serifBold(), pst.size) * 0.5f, label, pst, kParch);
    if (!m.hint.empty()) {
        TextStyle hst = serifStyle(kNoticeHintSize * s, false);
        std::vector<uint32_t> hint = fitText(m.hint, hst, std::max(0.0f, button.x0 - left - 16 * s));
        drawText(cv, button.x0 - 16 * s - textWidth(hint, hst), (by0 + by1) * 0.5f + capHeight(serif(), hst.size) * 0.5f, hint, hst, kInk);
    }
}

} // namespace

PanelImage renderNotice(const NoticeModel &model, uint32_t areaWidth, uint32_t areaHeight, NoticeIcon &icon) {
    icon = {};
    PanelImage out;
    try {
        if (areaWidth < 320 || areaHeight < 240 || areaWidth > 16384 || areaHeight > 16384 || !serif().ok || !serifBold().ok)
            return out;
        const float aw = float(areaWidth), ah = float(areaHeight);
        float s = std::min(ah / 1080.0f, aw / (kNoticeW + 2 * kPanelX));
        std::vector<std::vector<uint32_t>> lines;
        float contentH = noticeHeight(model, lines, s);
        s = std::min(s, ah / (contentH + 2 * kMarginY));
        contentH = noticeHeight(model, lines, s);
        const int pw = int(std::lround(kNoticeW * s)), ph = int(std::lround(contentH * s));
        if (pw <= 0 || ph <= 0 || uint32_t(pw) > areaWidth || uint32_t(ph) > areaHeight)
            return out;
        Canvas cv;
        cv.w = pw, cv.h = ph;
        cv.px.assign(size_t(pw) * size_t(ph) * 4, 0);
        renderNoticeInto(cv, model, lines, s);
        if (model.icon) {
            icon.cx = pw / 2;
            icon.cy = int(std::lround((kNoticePad + kNoticeDivider + kNoticeBodyGap + kNoticeIconBlock * 0.5f - 9) * s));
            icon.size = float(1080.0 * ps2_save_icon::kSize) * kNoticeIconScale * s;
        }
        out.x = uint32_t(std::max(0L, std::lround((aw - float(pw)) * 0.5f)));
        out.y = uint32_t(std::max(0L, std::lround((ah - float(ph)) * 0.5f)));
        out.width = uint32_t(pw);
        out.height = uint32_t(ph);
        out.rgba = std::make_shared<const std::vector<uint8_t>>(std::move(cv.px));
    } catch (...) {
        return PanelImage{};
    }
    return out;
}

PanelImage drawNoticeIcon(const PanelImage &card, const NoticeIcon &icon, double seconds) {
    if (!card.rgba || icon.size <= 0)
        return card;
    PanelImage out = card;
    try {
        auto px = std::make_shared<std::vector<uint8_t>>(*card.rgba);
        const int w = int(card.width), h = int(card.height);
        // The icon's rectangles never overlap and lie on the card's opaque part: only the colours are mixed.
        ps2_save_icon::stone(icon.cx, icon.cy, icon.size, seconds, [&](int x0, int y0, int x1, int y1, uint32_t rgb, float alpha) {
            const float in[3] = {float(rgb >> 16 & 0xFF), float(rgb >> 8 & 0xFF), float(rgb & 0xFF)};
            for (int y = std::max(y0, 0); y < std::min(y1, h); ++y)
                for (int x = std::max(x0, 0); x < std::min(x1, w); ++x) {
                    uint8_t *p = &(*px)[(size_t(y) * size_t(w) + size_t(x)) * 4];
                    for (int c = 0; c < 3; ++c)
                        p[c] = uint8_t(float(p[c]) + (in[c] - float(p[c])) * alpha + 0.5f);
                }
        });
        out.rgba = std::move(px);
    } catch (...) {
        return card;
    }
    return out;
}

PanelImage renderPanel(const PanelModel &model, uint32_t areaWidth, uint32_t areaHeight) {
    PanelImage out;
    try {
        if (areaWidth < 320 || areaHeight < 240 || areaWidth > 16384 || areaHeight > 16384)
            return out;
        if (!font().ok)
            return out;
        PanelLook look = model.look; // a look whose letters cannot be read is drawn plain
        if ((look == PanelLook::Abyss && !narrow().ok) || (look == PanelLook::Score && (!schola().ok || !scholaBold().ok)))
            look = PanelLook::Plain;
        const float aw = float(areaWidth), ah = float(areaHeight);
        const float contentH = panelHeight(model);
        float s = std::min({ah / 1080.0f, aw / (kPanelW + 2 * kPanelX), ah / (contentH + 2 * kMarginY)});
        int pw = int(std::lround(kPanelW * s)), ph = int(std::lround(contentH * s));
        if (pw <= 0 || ph <= 0 || uint32_t(pw) > areaWidth || uint32_t(ph) > areaHeight)
            return out;
        Canvas cv;
        cv.w = pw, cv.h = ph;
        cv.px.assign(size_t(pw) * size_t(ph) * 4, 0);
        out.x = uint32_t(std::lround(kPanelX * s));
        if (look == PanelLook::Plain)
            renderInto(cv, model, s);
        else {
            const float at = renderLook(cv, model, look == PanelLook::Abyss ? abyssSkin() : scoreSkin(model.tab), s);
            if (look == PanelLook::Abyss) {
                const int reach = std::min(int(std::lround(kNibReach * s)), int(out.x));
                cv = withNib(cv, reach, at, s);
                out.x -= uint32_t(reach), pw += reach;
            }
        }
        out.y = uint32_t(std::max(0L, std::lround((ah - float(ph)) * 0.5f)));
        out.width = uint32_t(pw);
        out.height = uint32_t(ph);
        out.rgba = std::make_shared<const std::vector<uint8_t>>(std::move(cv.px));
    } catch (...) {
        return PanelImage{};
    }
    return out;
}

namespace {
// The button in the skip ring, in ink: the Triangle outline as on the pad, the Xbox Y as a letter, or a key cap with
// the bound key's label (arrows for the arrow keys).
void drawSkipGlyph(Canvas &cv, SkipGlyph glyph, float cx, float cy, float rad, float s) {
    const float t = 2.2f * s;
    if (glyph.kind == SkipGlyph::XboxY) {
        TextStyle st = serifStyle(rad * 1.05f, true);
        const std::vector<uint32_t> y = decode("Y");
        drawText(cv, cx - textWidth(y, st) * 0.5f, cy + capHeight(serifBold(), st.size) * 0.5f, y, st, kInk);
        return;
    }
    char buf[4] = {};
    int n = 0;
    for (; glyph.kind == SkipGlyph::Key && n < 3 && ((glyph.keyLabel >> (8 * n)) & 0xFFu) != 0u; ++n)
        buf[n] = char((glyph.keyLabel >> (8 * n)) & 0xFFu);
    if (n == 0) {
        const float g = rad * 0.46f, gy = cy + g * 0.12f;
        const float ax = cx, ay = gy - g, bx = cx + g * 0.866f, by = gy + g * 0.5f, qx = cx - g * 0.866f, qy = by;
        capsule(cv, ax, ay, bx, by, t * 0.5f, kInk);
        capsule(cv, bx, by, qx, qy, t * 0.5f, kInk);
        capsule(cv, qx, qy, ax, ay, t * 0.5f, kInk);
        return;
    }
    // the cap: a rounded square with a thicker bottom edge (the key's front)
    const float h = rad * 0.62f, lw = std::max(1.0f, 0.75f * t);
    strokeRRect(cv, {cx - h, cy - h, cx + h, cy + h}, std::max(0.5f, h * 0.28f), lw, kInk);
    fillSmall(cv, {cx - h * 0.8f, cy + h - lw * 2.2f, cx + h * 0.8f, cy + h - lw * 1.2f}, 0.5f, kInk);
    const float lift = lw * 0.6f; // the face sits above the front edge
    if (n == 1 && buf[0] >= 1 && buf[0] <= 4) {
        // arrow: up, right, down, left
        const float dx[4] = {0, 1, 0, -1}, dy[4] = {-1, 0, 1, 0}, L = h * 0.55f, hw = t * 0.5f;
        const float ux = dx[buf[0] - 1], uy = dy[buf[0] - 1], ax = cx, ay = cy - lift;
        const float tx = ax + ux * L, ty = ay + uy * L, head = L * 0.55f;
        capsule(cv, ax - ux * L, ay - uy * L, tx, ty, hw, kInk);
        capsule(cv, tx, ty, tx - (ux + uy) * head * 0.7071f, ty - (uy - ux) * head * 0.7071f, hw, kInk);
        capsule(cv, tx, ty, tx - (ux - uy) * head * 0.7071f, ty - (uy + ux) * head * 0.7071f, hw, kInk);
        return;
    }
    // the label scaled to fit the cap (never cut: "PGU" and "PGD" must stay apart)
    TextStyle st = serifStyle(rad * (n == 1 ? 0.8f : 0.5f), true);
    const std::vector<uint32_t> label = decode(std::string(buf, size_t(n)));
    const float maxW = h * 1.7f, tw = textWidth(label, st);
    if (tw > maxW && maxW > 0.0f)
        st = serifStyle(st.size * maxW / tw * 0.98f, true);
    drawText(cv, cx - textWidth(label, st) * 0.5f, cy - lift + capHeight(serifBold(), st.size) * 0.5f, label, st, kInk);
}

// The cutscene skip's plate: the notice card's look at the pill's size (parchment, double frame, corner ornaments), the
// hold ring in the frame's brown over a faint gold track, the Triangle glyph in ink, the label in Noto Serif.
void drawSkipPill(Canvas &cv, float progress, bool skipping, float s, SkipGlyph glyph) {
    const float W = float(cv.w), H = float(cv.h), hh = H * 0.5f;
    parchment(cv, s, 8, 9);
    const float o = 3 * s, in = 6.5f * s;
    strokeRRect(cv, {o, o, W - o, H - o}, 5 * s, std::max(1.0f, 1.6f * s), kFrame);
    strokeRRect(cv, {in, in, W - in, H - in}, 3 * s, std::max(1.0f, 0.8f * s), kGold);
    for (int k = 0; k < 4; ++k) {
        const float x = (k & 1) ? W - in : in, y = (k & 2) ? H - in : in, sx = (k & 1) ? -1.0f : 1.0f;
        diamond(cv, x, y, 4.5f * s, kFrame);
        diamond(cv, x, y, 2.2f * s, kGold);
        for (int n = 0; n < 2; ++n) {
            const float ex = x + sx * (9 + 4.5f * float(n)) * s, d = 0.8f * s;
            fillSmall(cv, {ex - d, y - d, ex + d, y + d}, d, kFrame);
        }
    }
    const float pad = 10.0f * s, rad = hh - pad, cx = pad + rad, cy = hh, sw = 4.0f * s;
    strokeCircle(cv, cx, cy, rad, sw, mix(kParch, kGold, 110.0f / 255.0f)); // the track
    // the filled arc, clockwise from 12 o'clock; its leading edge is anti-aliased over one pixel of arc length
    const float sweep = clamp01(progress) * 6.2831853f, mid = rad - sw * 0.5f;
    if (sweep > 0.0f) {
        const int ix0 = std::max(0, int(std::floor(cx - rad - 1))), ix1 = std::min(cv.w, int(std::ceil(cx + rad + 1)));
        const int iy0 = std::max(0, int(std::floor(cy - rad - 1))), iy1 = std::min(cv.h, int(std::ceil(cy + rad + 1)));
        for (int y = iy0; y < iy1; ++y)
            for (int x = ix0; x < ix1; ++x) {
                const float dx = x + 0.5f - cx, dy = y + 0.5f - cy, dist = std::hypot(dx, dy);
                const float ring = clamp01(0.5f - (std::fabs(dist - mid) - sw * 0.5f));
                if (ring <= 0)
                    continue;
                float theta = std::atan2(dx, -dy); // 0 at the top, growing clockwise
                if (theta < 0)
                    theta += 6.2831853f;
                const float along = sweep >= 6.2831853f ? 1.0f : clamp01((sweep - theta) * std::max(dist, 1.0f) + 0.5f);
                const int a = toA(ring * along);
                if (a)
                    cv.blend(x, y, kFrame, a);
            }
    }
    drawSkipGlyph(cv, glyph, cx, cy, rad, s);
    // the label, centred in the space right of the ring
    TextStyle st = serifStyle(20.0f * s, false);
    const float tx0 = cx + rad + 8.0f * s, tx1 = W - 10.0f * s;
    const std::vector<uint32_t> label = fitText(skipping ? "Skipping\xE2\x80\xA6" : "Hold to skip", st, std::max(0.0f, tx1 - tx0));
    drawText(cv, (tx0 + tx1 - textWidth(label, st)) * 0.5f, cy + capHeight(serif(), st.size) * 0.5f, label, st, skipping ? kTitleInk : kInk);
}

float skipPillWidth(float s) {
    TextStyle st{20.0f * s};
    const float a = textWidth(decode("Hold to skip"), st), b = textWidth(decode("Skipping\xE2\x80\xA6"), st);
    return 56.0f * s + 12.0f * s + std::max(a, b) + 20.0f * s;
}
} // namespace

namespace {
// The side-quest cards (mockup C): the boot notice's look (parchment with its grain, brown / gold double
// frame, corner diamonds with dotted ends, Noto Serif) as a small card sized to its text. Toast 56 from the top-left
// corner, 150 high; last chance = rust title + a thin rust bar inside the frame; note 112 from the top, centred.
// Units: 1080p.
constexpr float kCardInset = 56, kCardH = 150, kNoteTop = 112, kCardPadL = 52, kNotePad = 56, kCardPadR = 56;
constexpr float kSealX = 98, kSealPadL = 164; // the seal's middle, the text behind it
constexpr float kCardTitle = 36, kCardBody = 31, kCardTitleBase = 62, kCardBodyBase = 112;
constexpr Rgb kRust = hex(0xa4401c);

// The notice's frame at the card's size: brown outer line, gold inner line, diamonds + three dots along each side.
void cardFrame(Canvas &cv, float s) {
    const float W = float(cv.w), H = float(cv.h), o = 5 * s, in = 11 * s;
    strokeRRect(cv, {o, o, W - o, H - o}, 8 * s, std::max(1.0f, 2.6f * s), kFrame);
    strokeRRect(cv, {in, in, W - in, H - in}, 5 * s, std::max(1.0f, 1.3f * s), kGold);
    const float cin = in + 0.6f * s;
    for (int k = 0; k < 4; ++k) {
        const float x = (k & 1) ? W - cin : cin, y = (k & 2) ? H - cin : cin, sx = (k & 1) ? -1.0f : 1.0f, sy = (k & 2) ? -1.0f : 1.0f;
        diamond(cv, x, y, 7 * s, kFrame);
        diamond(cv, x, y, 3.5f * s, kGold);
        for (int n = 0; n < 3; ++n) {
            const float step = (14 + 7 * float(n)) * s, d = 1.2f * s;
            fillSmall(cv, {x + sx * step - d, y - d, x + sx * step + d, y + d}, d, kFrame);
            fillSmall(cv, {x - d, y + sy * step - d, x + d, y + sy * step + d}, d, kFrame);
        }
    }
}
} // namespace

float panelRowsBottom(const PanelModel &model) { return rowsBottom(model); }

PanelImage renderQuestCard(QuestCard kind, const std::string &title, const std::string &body, uint32_t areaWidth, uint32_t areaHeight) {
    PanelImage out;
    try {
        if (areaWidth < 320 || areaHeight < 240 || areaWidth > 16384 || areaHeight > 16384 || !font().ok || !serif().ok || !serifBold().ok)
            return out;
        const float s = float(areaHeight) / 1080.0f, aw = float(areaWidth);
        const bool note = kind == QuestCard::Note, last = kind == QuestCard::LastChance, seal = kind == QuestCard::Achievement;
        const float padL = (note ? kNotePad : seal ? kSealPadL : kCardPadL) * s, padR = (note ? kNotePad : kCardPadR) * s;
        const float maxW = aw * 0.9f - (note ? 0.0f : kCardInset * s);
        const float textMax = std::max(0.0f, maxW - padL - padR);
        TextStyle ts = serifStyle(kCardTitle * s, true), bs = serifStyle(kCardBody * s, false); // fitText may shrink them
        const std::vector<uint32_t> t = fitText(title, ts, textMax), b = fitText(body, bs, textMax);
        if (t.empty())
            return out;
        const float textW = std::max(textWidth(t, ts), textWidth(b, bs));
        const int pw = int(std::lround(textW + padL + padR)), ph = int(std::lround(kCardH * s));
        const int top = int(std::lround((note ? kNoteTop : kCardInset) * s));
        const int leftX = note ? (int(areaWidth) - pw) / 2 : int(std::lround(kCardInset * s));
        if (pw <= 0 || ph <= 0 || leftX < 0 || leftX + pw > int(areaWidth) || ph + top > int(areaHeight))
            return out;
        Canvas cv;
        cv.w = pw, cv.h = ph;
        cv.px.assign(size_t(pw) * size_t(ph) * 4, 0);
        parchment(cv, s, 10, 12);
        cardFrame(cv, s);
        if (last) // the one rust accent: a thin bar inside the gold line on the left
            fillSmall(cv, {11 * s + 8 * s, 30 * s, 11 * s + 13 * s, float(ph) - 30 * s}, 2 * s, kRust);
        if (seal) { // the gold ring with seven notches around the diamond of the frame's corners
            const float cx = kSealX * s, cy = float(ph) * 0.5f;
            strokeCircle(cv, cx, cy, 36 * s, 3.5f * s, kFrame);
            strokeCircle(cv, cx, cy, 28 * s, std::max(1.0f, 1.3f * s), kGold);
            for (int i = 0; i < 7; ++i) {
                const float a = -1.5707963f + float(i) * 6.2831853f / 7.0f;
                diamond(cv, cx + std::cos(a) * 36 * s, cy + std::sin(a) * 36 * s, 5.5f * s, kFrame);
            }
            diamond(cv, cx, cy, 14 * s, kRust);
        }
        const float tx = note ? (float(pw) - textWidth(t, ts)) * 0.5f : padL, bx = note ? (float(pw) - textWidth(b, bs)) * 0.5f : padL;
        drawText(cv, tx, kCardTitleBase * s, t, ts, last ? kRust : kTitleInk);
        drawText(cv, bx, kCardBodyBase * s, b, bs, kInk);
        out.x = uint32_t(leftX);
        out.y = uint32_t(top);
        out.width = uint32_t(pw);
        out.height = uint32_t(ph);
        out.rgba = std::make_shared<const std::vector<uint8_t>>(std::move(cv.px));
    } catch (...) {
        return PanelImage{};
    }
    return out;
}

int panelListRowsFit(const PanelModel &head, float bottom) {
    const float each = bindTab(head) ? kBindH : kQuestRowH;
    PanelModel m = head;
    m.minRowsBottom = 0;
    const float divider = m.dividerBefore > 0 && m.dividerBefore == int(m.rows.size()) ? kDivGap * 2 + kLine : 0.0f; // before the list
    return std::max(0, int(std::floor((bottom - rowsBottom(m) - divider) / each + 1e-3f)));
}

bool panelCovers(const std::string &utf8) {
    if (!font().ok || !serif().ok || !serifBold().ok)
        return false;
    for (const uint32_t cp : decode(utf8)) {
#if defined(TOA_REGION_JP) && TOA_REGION_JP
        if (sansJp().ok && serifJp().ok && stbtt_FindGlyphIndex(&sansJp().info, int(cp)) && stbtt_FindGlyphIndex(&serifJp().info, int(cp)))
            continue;
#endif
        if (cp == '?' ? false
                      : !stbtt_FindGlyphIndex(&font().info, int(cp)) || !stbtt_FindGlyphIndex(&serif().info, int(cp)) ||
                            !stbtt_FindGlyphIndex(&serifBold().info, int(cp)))
            return false;
    }
    return true;
}

PanelImage renderSkipRing(float progress, bool skipping, uint32_t areaWidth, uint32_t areaHeight, SkipGlyph glyph) {
    PanelImage out;
    try {
        if (areaWidth < 320 || areaHeight < 240 || areaWidth > 16384 || areaHeight > 16384 || !font().ok || !serif().ok)
            return out;
        const float s = float(areaHeight) / 1080.0f;
        const int pw = int(std::lround(skipPillWidth(s))), ph = int(std::lround(56.0f * s));
        const int margin = int(std::lround(40.0f * s));
        if (pw <= 0 || ph <= 0 || pw + margin > int(areaWidth) || ph + margin > int(areaHeight))
            return out;
        Canvas cv;
        cv.w = pw, cv.h = ph;
        cv.px.assign(size_t(pw) * size_t(ph) * 4, 0);
        drawSkipPill(cv, progress, skipping, s, glyph);
        out.x = areaWidth - uint32_t(pw + margin);
        out.y = areaHeight - uint32_t(ph + margin);
        out.width = uint32_t(pw);
        out.height = uint32_t(ph);
        out.rgba = std::make_shared<const std::vector<uint8_t>>(std::move(cv.px));
    } catch (...) {
        return PanelImage{};
    }
    return out;
}

} // namespace toa::overlay
