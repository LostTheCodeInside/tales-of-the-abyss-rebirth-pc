// The panel in the look of the launcher's themes "The Abyss" (launcher/ui/css/abyss.css) and "Yulia's Score" (score.css).
// Part of panel_raster.cpp, inside its unnamed namespace. The rows, chips, sliders and the footer stand where the plain
// panel has them (the same constants); only what is drawn there differs. Everything is drawn here, nothing is the game's.

constexpr int kNarrowId = 8, kScholaId = 9, kScholaBoldId = 10; // glyph cache ids (+ kJpFaceId: still one of a kind)
const Font &narrow() {
    static const Font f = makeFont(kLookNarrow, 1.0);
    return f;
}
const Font &schola() {
    static const Font f = makeFont(kLookSchola, 0.85);
    return f;
}
const Font &scholaBold() {
    static const Font f = makeFont(kLookScholaBold, 0.9);
    return f;
}

float x0Of(float s) { return (kPadX - kRowOut) * s; } // the rows' left edge

struct Skin {
    bool abyss = false;
    Rgb ground, ink, soft, name, nameSel, accent, onAccent, plate, plateText, note, warn, line, edge, sel;
    Rgb mount{}, bar{}, onBar{}, foot{};             // The Abyss
    Rgb chance, missable, open, done;                // side-quest status
    int fonon = 0;                                   // Yulia's Score: the open tab's line, 1..7
};

// oklch() of the launcher's css as sRGB, each channel cut to its range.
Rgb oklch(double l, double c, double hue) {
    const double a = c * std::cos(hue * 0.017453292519943295), b = c * std::sin(hue * 0.017453292519943295);
    const double x = l + 0.3963377774 * a + 0.2158037573 * b, y = l - 0.1055613458 * a - 0.0638541728 * b, z = l - 0.0894841775 * a - 1.2914855480 * b;
    const double L = x * x * x, M = y * y * y, S = z * z * z;
    const auto to = [](double v) {
        v = v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055;
        return uint8_t(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
    };
    return {to(4.0767416621 * L - 3.3077115913 * M + 0.2309699292 * S), to(-1.2684380046 * L + 2.6097574011 * M - 0.3413193965 * S),
            to(-0.0041960863 * L - 0.7034186147 * M + 1.7076147010 * S)};
}

Skin abyssSkin() {
    Skin k;
    k.abyss = true;
    k.ground = hex(0xefead2), k.ink = hex(0x2e1b10), k.soft = hex(0x573d2a), k.name = k.ink, k.nameSel = hex(0x7d161c);
    k.accent = hex(0x8c1c22), k.onAccent = hex(0x7d161c), k.plate = hex(0xece5c6), k.plateText = k.soft;
    k.note = hex(0x69500e), k.warn = hex(0x9c2f00), k.line = hex(0xb8a260), k.edge = hex(0xa58a45), k.sel = hex(0xfdf5b8);
    k.mount = hex(0x4e3223), k.bar = hex(0x69500e), k.onBar = hex(0xfbf4d8), k.foot = hex(0xd8c68d);
    k.chance = hex(0x9c2f00), k.missable = hex(0x73540a), k.open = hex(0x3d5c14), k.done = hex(0x6b5a4a);
    return k;
}

// The tabs' fonons, with the hue and chroma of the launcher's page of that fonon: Screen and Graphics share Light (6), Audio in
// Water (4), Game in Earth (2, the launcher's Settings), Side quests in Wind (3).
struct Fonon {
    int line;
    const char *name;
    double hue, ground, light, chroma;
};
constexpr Fonon kFonons[4] = {{6, "Light", 98, 0.022, 0.91, 0.1}, {4, "Water", 246, 0.056, 0.8, 0.1}, {2, "Earth", 62, 0.042, 0.79, 0.105}, {3, "Wind", 164, 0.042, 0.82, 0.12}};

const Fonon &tabFonon(int tab) {
    return kFonons[std::clamp(tab - 1, 0, 3)];
}

Skin scoreSkin(int tab) {
    const Fonon &f = tabFonon(tab);
    const double h = f.hue, g = f.ground;
    Skin k;
    k.fonon = f.line;
    k.ground = oklch(0.25, g, h), k.ink = oklch(0.94, 0.018, 92), k.soft = oklch(0.82, 0.022, h), k.name = k.ink, k.nameSel = k.ink;
    k.accent = oklch(f.light, f.chroma, h), k.onAccent = oklch(0.2, 0.045, h), k.plate = oklch(0.355, g, h), k.plateText = k.ink;
    k.note = oklch(0.85, 0.1, 85), k.warn = oklch(0.83, 0.1, 25), k.line = oklch(0.49, g + 0.01, h), k.edge = oklch(0.7, 0.035, h);
    k.sel = oklch(0.38, g * 1.25, h);
    k.chance = k.warn, k.missable = k.note, k.open = hex(0x62dcae), k.done = oklch(0.78, 0.03, h);
    return k;
}

TextStyle headStyle(const Skin &k, float size, bool bold) {
    if (k.abyss)
        return {size, 0, &narrow(), kNarrowId};
    return {size, 0, bold ? &scholaBold() : &schola(), bold ? kScholaBoldId : kScholaId};
}

// Text with its cap height centred on cy.
float centredText(Canvas &cv, float x, float cy, const std::vector<uint32_t> &t, const TextStyle &st, Rgb c) {
    return drawText(cv, x, cy + capHeight(faceOf(st), st.size) * 0.5f, t, st, c);
}

// A line at least one pixel thick, on whole pixels.
void rule(Canvas &cv, float x0, float x1, float y, float w, Rgb c) {
    const float t = std::max(1.0f, std::round(w)), top = std::round(y - t * 0.5f);
    fillRRect(cv, {x0, top, x1, top + t}, 0.5f, c);
}
void bar(Canvas &cv, float x, float y0, float y1, float w, Rgb c) {
    const float t = std::max(1.0f, std::round(w)), left = std::round(x - t * 0.5f);
    fillRRect(cv, {left, y0, left + t, y1}, 0.5f, c);
}

// A note head: an ellipse, tilted as the launcher's (20 degrees); open = its rim only.
void noteHead(Canvas &cv, float cx, float cy, float rx, float ry, Rgb c, float rim = 0) {
    constexpr float kCos = 0.9396926f, kSin = 0.3420201f;
    const int ix0 = std::max(0, int(std::floor(cx - rx - 1))), ix1 = std::min(cv.w, int(std::ceil(cx + rx + 1)));
    const int iy0 = std::max(0, int(std::floor(cy - rx - 1))), iy1 = std::min(cv.h, int(std::ceil(cy + rx + 1)));
    const auto cover = [&](float px, float py, float a, float b) {
        if (a <= 0 || b <= 0)
            return 0.0f;
        const float u = px * kCos - py * kSin, v = px * kSin + py * kCos;
        const float f = std::hypot(u / a, v / b), g = std::hypot(u / (a * a), v / (b * b));
        return g <= 0 ? 1.0f : clamp01(0.5f - f * (f - 1) / g);
    };
    for (int y = iy0; y < iy1; ++y)
        for (int x = ix0; x < ix1; ++x) {
            const float px = x + 0.5f - cx, py = y + 0.5f - cy;
            const int a = toA(cover(px, py, rx, ry) - (rim > 0 ? cover(px, py, rx - rim, ry - rim) : 0.0f));
            if (a)
                cv.blend(x, y, c, a);
        }
}

// Several choices, one of them taken. The Abyss: plates in a brown mount; the Score: pills. Each choice's text box is
// [x, x + w], `gap` apart; spread = how far a plate reaches past its box into the gap.
void choices(Canvas &cv, const Skin &k, const std::vector<Box> &boxes, const std::vector<std::vector<uint32_t>> &labels, const TextStyle &st, int value,
             float gap, float mount, bool disabled, bool sel, float s) {
    if (boxes.empty())
        return;
    const float cut = k.abyss ? std::max(1.0f, 3.5f * s) : 0, spread = k.abyss ? (gap - cut) * 0.5f : 0, m = mount * s;
    if (k.abyss)
        fillRRect(cv, {boxes.front().x0 - spread - m, boxes.front().y0 - m, boxes.back().x1 + spread + m, boxes.back().y1 + m}, 4 * s,
                  disabled ? k.line : k.mount);
    for (size_t i = 0; i < boxes.size(); ++i) {
        const bool on = int(i) == value;
        const Box b{boxes[i].x0 - spread, boxes[i].y0, boxes[i].x1 + spread, boxes[i].y1};
        const float r = k.abyss ? 1.5f * s : (on ? (b.y1 - b.y0) * 0.5f : 8 * s);
        Rgb fill = on ? (k.abyss ? k.sel : k.accent) : k.plate, text = on ? k.onAccent : k.plateText;
        if (!k.abyss && !on && sel)
            fill = k.ground; // the chosen row is as light as a pill
        if (disabled)
            fill = mix(k.ground, k.ink, on ? 0.2f : 0.08f), text = mix(k.ground, k.ink, on ? 0.88f : 0.74f);
        fillRRect(cv, b, r, fill);
        const float w = textWidth(labels[i], st);
        centredText(cv, (boxes[i].x0 + boxes[i].x1 - w) * 0.5f, (b.y0 + b.y1) * 0.5f, labels[i], st, text);
    }
}

void lookSwitch(Canvas &cv, const Skin &k, float right, float cy, float s, bool on, bool disabled) {
    const Box b{right - kSwW * s, cy - kSwH * 0.5f * s, right, cy + kSwH * 0.5f * s};
    const Rgb edge = disabled ? mix(k.ground, k.ink, 0.35f) : k.edge, live = disabled ? edge : k.accent;
    if (k.abyss) {
        fillRRect(cv, b, 4 * s, on ? live : k.plate);
        if (!on)
            strokeRRect(cv, b, 4 * s, kSwBorder * s, disabled ? edge : k.soft);
        const float cx = on ? b.x1 - 21 * s : b.x0 + 21 * s, h = 12 * s;
        fillRRect(cv, {cx - h, cy - h, cx + h, cy + h}, 2 * s, on ? k.ground : disabled ? edge : k.soft);
        return;
    }
    rule(cv, b.x0, b.x1, cy, 3 * s, on ? live : edge); // a note on its line: open on the left, filled on the right
    if (on)
        noteHead(cv, b.x1 - 20 * s, cy, 21 * s, 14.5f * s, live);
    else {
        noteHead(cv, b.x0 + 20 * s, cy, 18.5f * s, 13 * s, k.ground);
        noteHead(cv, b.x0 + 20 * s, cy, 18.5f * s, 13 * s, edge, 4.5f * s);
    }
}

void lookSlider(Canvas &cv, const Skin &k, float a, float b, float cy, float v, float s) {
    const float xv = a + (b - a) * v;
    if (k.abyss) { // a gauge on a dark foot line
        fillRRect(cv, {a, cy - 7 * s, b, cy + 7 * s}, 0.5f, hex(0xc9b272));
        if (xv - a >= 1)
            fillRRect(cv, {a, cy - 7 * s, xv, cy + 7 * s}, 0.5f, k.accent);
        rule(cv, a, b, cy + 8 * s, 2 * s, k.mount);
        fillRRect(cv, {xv - 8 * s, cy - 18 * s, xv + 8 * s, cy + 18 * s}, 3 * s, k.ground);
        fillRRect(cv, {xv - 5 * s, cy - 15 * s, xv + 5 * s, cy + 15 * s}, 1.5f * s, k.mount);
        return;
    }
    for (int i = 0; i <= 10; ++i) // a mark at every tenth
        bar(cv, a + (b - a) * float(i) * 0.1f, cy - 6.5f * s, cy + 6.5f * s, 1.5f * s, k.edge);
    rule(cv, a, b, cy, 1.5f * s, k.edge);
    if (xv - a >= 1)
        rule(cv, a, xv, cy, 5 * s, k.accent);
    noteHead(cv, xv, cy, 17 * s, 11.5f * s, k.accent);
}

// The row the player stands on. The Abyss: a lit plate (the pen nib points at it); the Score: a lighter ground and a note
// on the bracket.
void lookSelected(Canvas &cv, const Skin &k, Box b, float s) {
    if (k.abyss) {
        fillRRect(cv, b, 2 * s, k.edge);
        const float t = std::max(1.0f, 1.8f * s);
        fillRRect(cv, {b.x0 + t, b.y0 + t, b.x1 - t, b.y1 - t}, 1.5f * s, k.sel);
    } else
        fillRRect(cv, b, 4 * s, k.sel);
}

Rgb statusOf(const Skin &k, uint32_t plain) { // the colours port_overlay.cpp gives a quest's state
    return plain == 0xf0aa5au ? k.chance : plain == 0xdcc878u ? k.missable : plain == 0xaac8aau ? k.open : k.done;
}

void lookQuest(Canvas &cv, const Skin &k, const PanelRow &row, bool sel, float top, float s, float W, bool scrolls) {
    const float x0 = (kPadX - kRowOut) * s, x1 = W - (kPadX - kRowOut) * s - (scrolls ? (kScrollW + kScrollGap) * s : 0.0f);
    const float w = W - 2 * (kPadX - kRowOut) * s, right = x1 - kRowOut * s;
    if (sel)
        lookSelected(cv, k, {x0, top, x1, top + kQuestStripeH * s}, s);
    TextStyle name = headStyle(k, (k.abyss ? 25.0f : 22.0f) * s, true), town{kQuestTown * s}, status{kQuestStatus * s};
    const float bx = x0 + (kQuestBoxX + 3) * s, bh = 11 * s, by = top + 21 * s; // the box, a tick in it once the quest is done
    strokeRRect(cv, {bx, by - bh, bx + 2 * bh, by + bh}, (k.abyss ? 1.5f : 4.0f) * s, std::max(1.0f, 2 * s), k.soft);
    if (row.done) {
        capsule(cv, bx + 5.5f * s, by + 0.5f * s, bx + 9.5f * s, by + 4.5f * s, 1.3f * s, k.soft);
        capsule(cv, bx + 9.5f * s, by + 4.5f * s, bx + 16.5f * s, by - 4.5f * s, 1.3f * s, k.soft);
    }
    const float nameX = x0 + kQuestNameX * s, statusX = x0 + w * kQuestStatusAt, nameW = std::max(0.0f, statusX - nameX - 12 * s);
    bool twice = false; // a Japanese name: as wide as in the plain panel, and as heavy (its letters have one weight only)
#if defined(TOA_REGION_JP) && TOA_REGION_JP
    twice = !fontRuns(decode(row.label), name).empty();
    if (twice && k.abyss)
        name = {kQuestName * s};
#endif
    const std::vector<uint32_t> label = fitText(row.label, name, nameW);
    (twice ? drawBold : drawText)(cv, nameX, top + kQuestNameBase * s, label, name, sel ? k.nameSel : k.name);
    drawText(cv, nameX, top + kQuestTownBase * s, fitText(row.hint, town, nameW), town, k.soft);
    centredText(cv, statusX, top + kQuestStripeH * 0.5f * s, fitText(row.status, status, std::max(0.0f, right - statusX)), status, statusOf(k, row.statusColor));
}

void lookRow(Canvas &cv, const Skin &k, const PanelRow &row, bool sel, float top, float s, float W) {
    using Look = PanelRow::Look;
    const bool m3 = row.look == Look::M3;
    const float x0 = (kPadX - kRowOut) * s, x1 = W - (kPadX - kRowOut) * s;
    const float height = m3 ? rowHeight(row) : row.look == Look::Slider ? kMockStripeSlider : row.extra.empty() ? kMockStripeChips : kMockStripeChipsX;
    const bool show = row.look == Look::Show;
    const float cyShow = top + kMockShowCy * s;
    const Box band = show ? Box{x0, cyShow - (kChipH * 0.5f + 8) * s, x1, cyShow + (kChipH * 0.5f + 8) * s} : Box{x0, top, x1, top + height * s};
    if (sel)
        lookSelected(cv, k, band, s);

    // the control on the right (Show: after its word)
    float textRight = x1 - kRowOut * s;
    const auto options = [&](float size, float h, float pad, float gap, float cy, auto &&place) {
        std::vector<std::vector<uint32_t>> labels;
        std::vector<Box> boxes;
        TextStyle st{size * s};
        float w = gap * s * float(row.options.size() - 1);
        for (const std::string &o : row.options)
            labels.push_back(decode(o)), w += textWidth(labels.back(), st) + 2 * pad * s;
        float f = 1, x = place(w, f);
        st.size *= f;
        for (const auto &l : labels) {
            const float each = textWidth(l, st) + 2 * pad * s * f;
            boxes.push_back({x, cy - h * 0.5f * s * f, x + each, cy + h * 0.5f * s * f});
            x += each + gap * s * f;
        }
        choices(cv, k, boxes, labels, st, row.value, gap * s * f, show ? 3 : 5, row.disabled, sel, s);
        return boxes.front().x0;
    };
    if (show) {
        TextStyle st{kChipSize * s};
        const float sx = (kPadX + kTabX) * s;
        centredText(cv, sx, cyShow, decode(row.label), st, k.soft);
        options(kChipSize, kChipH, kChipPad, kChipGap, cyShow, [&](float, float &) { return sx + (kMockShowChipsAt - kChipPad + (k.abyss ? 16 : 0)) * s; });
        return;
    }
    const float cy = top + (m3 ? height * 0.5f : row.look == Look::Slider ? kMockSliderCy : kMockChipsCy) * s;
    if (row.look == Look::Slider) {
        const float a = W * kSliderFrom, b = W - kSliderEnd * s;
        lookSlider(cv, k, a, b, cy, float(std::clamp(row.value, 0, 100)) / 100.0f, s);
        TextStyle st{kChipSize * s};
        const std::vector<uint32_t> num = decode(std::to_string(std::clamp(row.value, 0, 100)));
        centredText(cv, W - kSliderValueRight * s - textWidth(num, st), cy, num, st, k.ink);
        textRight = a - kRowOut * s;
    } else if (row.toggle) {
        lookSwitch(cv, k, W - kPadX * s, cy, s, row.value != 0, row.disabled);
        textRight = W - (kPadX + kSwW + kRowOut) * s;
    } else if (!row.options.empty() && m3)
        textRight = options(kPillSize, kPillH, kPillPad, kPillGap, cy, [&](float w, float &f) {
                        const float most = (kPanelW - 2 * kPadX) * 0.64f * s;
                        if (w > most)
                            f = std::max(0.6f, most / w);
                        return W - kPadX * s - w * f;
                    }) - kRowOut * s;
    else if (!row.options.empty())
        textRight = options(kChipSize, kChipH, kChipPad, kChipGap, cy, [&](float w, float &) { return W - kChipRight * s - w; }) - kRowOut * s;

    // the name, what it does, and a third line
    const float tx = m3 ? kPadX * s : x0 + kMockTextX * s, avail = std::max(0.0f, textRight - tx);
    const std::string &second = row.note.empty() ? row.hint : row.note;
    TextStyle name = headStyle(k, (m3 ? (k.abyss ? 27.0f : 23.5f) : (k.abyss ? 25.0f : 22.0f)) * s, true);
    TextStyle tag{kTagSize * s, kTagTrack * s};
    const std::vector<uint32_t> tagText = decode("NEXT START");
    const float tagW = row.nextStart ? textWidth(tagText, tag) + 2 * kTagPad * s : 0, tagSpace = row.nextStart ? kTagGap * s + tagW : 0;
    const std::vector<uint32_t> label = fitText(row.label, name, std::max(0.0f, avail - tagSpace));
    const float base = !m3 ? top + kMockNameBase * s : !second.empty() ? top + kLabelBase2 * s : cy + capHeight(faceOf(name), name.size) * 0.5f;
    const Rgb nameC = row.disabled ? mix(sel ? k.sel : k.ground, k.ink, 0.65f) : sel ? k.nameSel : k.name;
    const float end = drawText(cv, tx, base, label, name, nameC);
    if (row.nextStart && end + tagSpace <= textRight + kRowOut * s) {
        const float x = end + kTagGap * s, ty = base - capHeight(faceOf(name), name.size) * 0.5f;
        strokeRRect(cv, {x, ty - kTagH * 0.5f * s, x + tagW, ty + kTagH * 0.5f * s}, (k.abyss ? 2 : 9) * s, std::max(1.0f, 1.5f * s), k.note);
        centredText(cv, x + kTagPad * s, ty, tagText, tag, k.note);
    }
    if (!second.empty()) {
        TextStyle hint{(m3 ? kHintSize : kMockHint) * s};
        const float hintBase = m3 ? kHintBase2 : row.look == Look::Slider ? kMockHintBaseS : kMockHintBase;
        drawText(cv, tx, top + hintBase * s, fitText(second, hint, avail), hint, row.note.empty() ? k.soft : k.note);
    }
    if (!row.extra.empty()) {
        TextStyle est{kMockExtra * s};
        drawText(cv, tx, top + kMockExtraBase * s, fitText(row.extra, est, avail), est, k.note);
    }
}

// Returns the middle of the row the player stands on, for the nib (-1: on the tabs, the open one has a red rim).
float renderLook(Canvas &cv, const PanelModel &m, const Skin &k, float s) {
    const float W = float(cv.w), H = float(cv.h), left = kPadX * s, right = W - kPadX * s, inner = right - left;
    const float rowsTop = (kRowsTop + tabsHeight(m)) * s, rowsEnd = rowsBottom(m) * s, footTop = rowsEnd + kFootGap * s;
    const float rim = (k.abyss ? 10.0f : 2.0f) * s, radius = (k.abyss ? 13.0f : 6.0f) * s;
    { // the panel: one colour with a rim; straight alpha = coverage
        const float hw = W * 0.5f, hh = H * 0.5f;
        const int e = int(std::ceil(std::max(rim, radius))) + 2; // farther in there is only the ground
        const uint8_t in[4] = {k.ground.r, k.ground.g, k.ground.b, 255};
        for (int y = 0; y < cv.h; ++y)
            for (int x = 0; x < cv.w; ++x) {
                if (y >= e && y < cv.h - e && x >= e && x < cv.w - e) {
                    uint8_t *q = &cv.px[(size_t(y) * size_t(cv.w) + size_t(x)) * 4];
                    for (; x < cv.w - e; ++x, q += 4)
                        std::memcpy(q, in, 4);
                }
                const float d = sdRoundBox(x + 0.5f, y + 0.5f, hw, hh, hw, hh, radius);
                const Rgb c = mix(k.ground, k.abyss ? k.mount : k.edge, clamp01(0.5f + d + std::max(1.0f, rim)));
                uint8_t *p = &cv.px[(size_t(y) * size_t(cv.w) + size_t(x)) * 4];
                p[0] = c.r, p[1] = c.g, p[2] = c.b, p[3] = uint8_t(toA(clamp01(0.5f - d)));
            }
    }
    // The hint: The Abyss has it in the gold bar over the page, the Score in an outlined tag where the plain panel has it.
    if (k.abyss) {
        const float top = std::floor(rim), end = std::round(63 * s), cy = (top + end) * 0.5f, x = left;
        fillRRect(cv, {top, top, W - top, end}, 3 * s, k.bar);
        fillRRect(cv, {top, footTop, W - top, H - top}, 3 * s, k.foot);
        const size_t cut = m.kicker.find("  \xC2\xB7  ");
        TextStyle st{kKickerSize * s};
        const std::vector<uint32_t> key = decode(m.kicker.substr(0, cut));
        const float kw = textWidth(key, st) + 2 * kKickerPadX * s;
        strokeRRect(cv, {x, cy - 16 * s, x + kw, cy + 16 * s}, 3 * s, std::max(1.0f, kLine * s), k.onBar);
        centredText(cv, x + kKickerPadX * s, cy, key, st, k.onBar);
        if (cut != std::string::npos)
            centredText(cv, x + kw + 14 * s, cy, fitText(m.kicker.substr(cut + 6), st, inner - kw - 14 * s), st, k.onBar);
    } else {
        TextStyle st{kKickerSize * s};
        const std::vector<uint32_t> t = fitText(m.kicker, st, inner - 2 * kKickerPadX * s);
        const Box b{left, kPadTop * s, left + textWidth(t, st) + 2 * kKickerPadX * s, (kPadTop + kKickerH) * s};
        strokeRRect(cv, b, 4 * s, std::max(1.0f, kLine * s), k.edge);
        centredText(cv, left + kKickerPadX * s, (b.y0 + b.y1) * 0.5f, t, st, k.soft);
    }
    {
        TextStyle st = headStyle(k, (k.abyss ? 62.0f : 54.0f) * s, false), sub{kSubSize * s};
        if (!k.abyss)
            st.tracking = -0.01f * st.size;
        drawText(cv, left - 1.5f * s, (k.abyss ? 146.0f : kTitleBase) * s, fitText(m.title, st, inner, 0.6f), st, k.ink);
        drawText(cv, left, kSubBase * s, fitText(m.subtitle, sub, inner), sub, k.soft);
    }

    float nib = -1;
    // Tabs. The Abyss: plates in a brown band; the Score: seven lines, one per fonon, the open tab a note on them.
    if (!m.tabs.empty()) {
        const float pt = (kRowsTop + kTabPillTop) * s, pb = pt + kTabPillH * s, cy = (pt + pb) * 0.5f;
        const bool focus = m.selected < 0;
        TextStyle st = headStyle(k, (k.abyss ? 24.0f : 21.0f) * s, false), open = headStyle(k, st.size, true);
        if (k.abyss)
            fillRRect(cv, {rim - 1, pt - 5 * s, W - rim + 1, pb + 5 * s}, 0.5f, k.mount);
        else
            for (int n = 1; n <= 7; ++n) {
                const float y = cy + float(n - 4) * 6.5f * s;
                rule(cv, x0Of(s), W - x0Of(s), y, (n == k.fonon ? 3.0f : 1.2f) * s, n == k.fonon ? k.accent : k.line);
            }
        float x = left + (k.abyss ? 0.0f : 6.0f) * s;
        for (size_t i = 0; i < m.tabs.size(); ++i) {
            const bool on = int(i) == m.tab;
            const TextStyle &ts = on ? open : st;
            const std::vector<uint32_t> t = decode(m.tabs[i]);
            const float w = textWidth(t, ts);
            if (k.abyss) {
                const Box b{x - 21 * s, pt, x + w + 21 * s, pb};
                fillRRect(cv, b, 1.5f * s, on ? k.sel : k.plate);
                if (on && focus)
                    strokeRRect(cv, b, 1.5f * s, 3 * s, k.accent);
                centredText(cv, x, cy, t, ts, k.nameSel);
            } else {
                const float hh = kTabPillH * 0.5f * s + 3 * s;
                fillRRect(cv, {x - 8 * s, cy - hh - 2 * s, x + w + 8 * s, cy + hh + 2 * s}, 0.5f, k.ground); // the gap in the lines
                if (on) {
                    if (focus)
                        strokeRRect(cv, {x - 22 * s, cy - hh - 3 * s, x + w + 22 * s, cy + hh + 3 * s}, hh, 2.5f * s, k.ink);
                    fillRRect(cv, {x - 17 * s, cy - hh + 2 * s, x + w + 17 * s, cy + hh - 2 * s}, hh, k.accent);
                }
                centredText(cv, x, cy, t, ts, on ? k.onAccent : k.ink);
            }
            x += w + kTabSpace * s;
        }
        if (!k.abyss) { // the fonon's name at the end of the lines
            TextStyle fs{18 * s};
            const std::vector<uint32_t> t = decode(tabFonon(m.tab).name);
            const float w = textWidth(t, fs), fx = right - w;
            if (fx - 12 * s > x) {
                fillRRect(cv, {fx - 10 * s, cy - 22 * s, fx + w + 10 * s, cy + 22 * s}, 0.5f, k.ground);
                centredText(cv, fx, cy, t, fs, k.accent);
            }
        }
    }

    // Rows, with a line between two of them.
    const int shown = m.list.listFirst >= 0 ? int(m.rows.size()) - m.list.listFirst : 0;
    const bool scrolls = shown > 0 && m.list.total > shown;
    const float bracket = 13 * s;
    float y = rowsTop, note = -1, listTop = rowsTop;
    for (size_t i = 0; i < m.rows.size(); ++i) {
        const PanelRow &row = m.rows[i];
        if (int(i) == m.dividerBefore && i > 0) {
            y += kDivGap * s;
            rule(cv, left, right, y + kLine * 0.5f * s, 2.5f * s, k.edge);
            y += (kDivGap + kLine) * s;
        }
        if (int(i) == m.list.listFirst)
            listTop = y;
        const float h = rowHeight(row) * s, gap = row.quest ? (kQuestRowH - kQuestStripeH) * s : row.look == PanelRow::Look::Chips ? 4 * s : row.look == PanelRow::Look::Slider ? 10 * s : 0;
        const bool sel = int(i) == m.selected;
        if (i + 1 < m.rows.size() && int(i + 1) != m.dividerBefore && !sel && int(i + 1) != m.selected && row.look != PanelRow::Look::Show)
            rule(cv, x0Of(s) + kMockTextX * s, W - x0Of(s) - kMockTextX * s, y + h - gap * 0.5f, 1.3f * s, k.line);
        if (row.quest)
            lookQuest(cv, k, row, sel, y, s, W, scrolls);
        else if (row.look == PanelRow::Look::Bind || row.look == PanelRow::Look::BindHead) {
            const BindInk ink{k.ground, k.sel, k.ground, k.name, k.nameSel, k.ink, k.soft, k.abyss ? k.plate : k.ground, k.accent, k.accent, k.abyss ? k.onBar : k.onAccent, k.warn, k.abyss ? 3.0f : 9.0f};
            if (sel && row.look == PanelRow::Look::Bind)
                lookSelected(cv, k, {x0Of(s), y, W - x0Of(s) - (scrolls ? (kScrollW + kScrollGap) * s : 0.0f), y + kBindBand * s}, s);
            drawBind(cv, ink, row, sel, y, s, W, scrolls, headStyle(k, (k.abyss ? 25.0f : 21.5f) * s, true), true);
        }
        else
            lookRow(cv, k, row, sel, y, s, W);
        if (sel)
            note = nib = row.look == PanelRow::Look::Show ? y + kMockShowCy * s : y + (h - gap) * 0.5f;
        y += h;
    }
    if (scrolls) {
        const float each = rowHeight(m.rows.back()), len = shown * each * s - (each == kBindH ? kBindH - kBindBand : kQuestRowH - kQuestStripeH) * s, xr = W - x0Of(s), xl = xr - kScrollW * s;
        const float t0 = len * float(m.list.offset) / float(m.list.total), t1 = len * float(m.list.offset + shown) / float(m.list.total);
        fillRRect(cv, {xl, listTop, xr, listTop + len}, kScrollW * 0.5f * s, k.line);
        fillRRect(cv, {xl, listTop + t0, xr, listTop + t1}, kScrollW * 0.5f * s, k.abyss ? k.mount : k.accent);
    }
    y = std::max(y + (m.info.empty() ? 0.0f : kInfoH * s), m.minRowsBottom * s);
    if (!m.info.empty()) {
        if (m.alert || bindTab(m))
            drawInfo(cv, left, y - kInfoH * s + kInfoBase * s, m.info, inner, (m.alert ? 20.0f : kInfoSize) * s, m.alert ? k.warn : k.soft);
        else {
            TextStyle ist{kInfoSize * s};
            drawText(cv, left, y - kInfoH * s + kInfoBase * s, fitText(m.info, ist, inner), ist, k.soft);
        }
    }
    if (!k.abyss) { // the bracket that holds the rows together
        const float t = 2.5f * s, b0 = rowsTop - 6 * s, b1 = y;
        bar(cv, bracket, b0, b1, t, k.accent);
        rule(cv, bracket - t * 0.5f, bracket + 11 * s, b0, t, k.accent);
        rule(cv, bracket - t * 0.5f, bracket + 11 * s, b1, t, k.accent);
        if (note >= 0)
            noteHead(cv, bracket + s, note, 11.5f * s, 8 * s, k.accent);
    }

    // Footer. The Abyss: a staff between two bar lines, the keys and the help stand in gaps of it.
    const float cy = y + (kFootGap + kLine + kFootPadTop + kFootItem * 0.5f) * s;
    const Rgb footGround = k.abyss ? k.foot : k.ground;
    if (k.abyss) {
        rule(cv, rim, W - rim, footTop, 2 * s, k.bar);
        const float a = left - 14 * s, b = right + 14 * s;
        for (int n = -2; n <= 2; ++n)
            rule(cv, a, b, cy + float(n) * 8 * s, 1.2f * s, hex(0x8a7030));
        bar(cv, a, cy - 17 * s, cy + 17 * s, 5 * s, k.mount);
        bar(cv, b, cy - 17 * s, cy + 17 * s, 5 * s, k.mount);
    } else
        rule(cv, left, right, footTop + kLine * 0.5f * s, 1.5f * s, k.line);
    TextStyle st{kFootSize * s};
    float x = left;
    const char *names[3] = {"Choose", bindTab(m) ? "Gamepad / keyboard" : "Change", "Close"};
    const auto gapAt = [&](float a, float b) {
        if (k.abyss)
            fillRRect(cv, {a, cy - 20 * s, b, cy + 20 * s}, 0.5f, footGround);
    };
    for (int i = 0; i < (m.noKeys ? 0 : 3); ++i) {
        const float kr = kFootItem * 0.5f * s, kcx = x + kr;
        const std::vector<uint32_t> t = decode(names[i]);
        gapAt(x - 6 * s, x + kFootItem * s + 9 * s + textWidth(t, st) + kFootItemGap * s);
        fillRRect(cv, {x, cy - kr, x + 2 * kr, cy + kr}, k.abyss ? 4 * s : kr, k.abyss ? k.mount : k.plate);
        if (i < 2)
            drawArrow(cv, kcx, cy, s, i == 0, k.abyss ? k.onBar : k.ink);
        else
            strokeCircle(cv, kcx, cy, 6.5f * s, 1.8f * s, k.abyss ? hex(0xffb68f) : kCircle);
        x = centredText(cv, x + kFootItem * s + 9 * s, cy, t, st, k.ink) + kFootItemGap * s;
    }
    if (!m.status.empty()) {
        TextStyle sst{kStatusSize * s};
        const std::vector<uint32_t> t = fitText(m.status, sst, std::max(0.0f, right - x));
        const float tw = textWidth(t, sst);
        if (!t.empty()) {
            gapAt(right - tw - 10 * s, right + 4 * s);
            centredText(cv, right - tw, cy, t, sst, k.abyss ? k.ink : k.soft);
        }
    }
    return nib;
}

// The Abyss' pen nib, as in the launcher's page list: it reaches over the panel's left edge and points at the open row.
// The picture grows by `reach` to the left; returns the picture with it.
constexpr float kNibReach = 30;
Canvas withNib(const Canvas &panel, int reach, float tipY, float s) {
    Canvas cv;
    cv.w = panel.w + reach, cv.h = panel.h;
    cv.px.assign(size_t(cv.w) * size_t(cv.h) * 4, 0);
    for (int y = 0; y < cv.h; ++y)
        std::memcpy(&cv.px[(size_t(y) * size_t(cv.w) + size_t(reach)) * 4], &panel.px[size_t(y) * size_t(panel.w) * 4], size_t(panel.w) * 4);
    if (tipY < 0)
        return cv;
    // the launcher's drawing (44 x 24 units), turned 14 degrees round its tip
    const float u = 1.32f * s, c = 0.9702957f, sn = -0.2419219f, tx = float(reach) + 27 * s;
    const auto X = [&](float x, float y) { return tx + ((x - 43) * c - (y - 12) * sn) * u; };
    const auto Y = [&](float x, float y) { return tipY + ((x - 43) * sn + (y - 12) * c) * u; };
    std::vector<std::pair<float, float>> pen, holder;
    const auto curve = [&](float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3) {
        for (int i = 0; i < 12; ++i) {
            const float t = float(i) / 12, q = 1 - t, a = q * q * q, b = 3 * q * q * t, d = 3 * q * t * t, e = t * t * t;
            const float px = a * x0 + b * x1 + d * x2 + e * x3, py = a * y0 + b * y1 + d * y2 + e * y3;
            pen.push_back({X(px, py), Y(px, py)});
        }
    };
    curve(43, 12, 34, 9.5f, 29, 6, 24, 2.5f);
    for (const auto &[px, py] : {std::pair{24.0f, 2.5f}, {15.0f, 5.0f}, {15.0f, 19.0f}})
        pen.push_back({X(px, py), Y(px, py)});
    curve(24, 21.5f, 29, 18, 34, 14.5f, 43, 12);
    for (const auto &[px, py] : {std::pair{1.0f, 7.5f}, {15.0f, 7.5f}, {15.0f, 16.5f}, {1.0f, 16.5f}})
        holder.push_back({X(px, py), Y(px, py)});
    const auto distance = [](const std::vector<std::pair<float, float>> &p, float x, float y) { // signed, inside < 0
        float best = 1e9f;
        bool in = false;
        for (size_t i = 0, j = p.size() - 1; i < p.size(); j = i++) {
            const float ex = p[j].first - p[i].first, ey = p[j].second - p[i].second, wx = x - p[i].first, wy = y - p[i].second;
            const float len = ex * ex + ey * ey, t = len > 0 ? std::clamp((wx * ex + wy * ey) / len, 0.0f, 1.0f) : 0.0f;
            best = std::min(best, std::hypot(wx - ex * t, wy - ey * t));
            if ((p[i].second > y) != (p[j].second > y) && x < ex * (y - p[i].second) / ey + p[i].first)
                in = !in;
        }
        return in ? -best : best;
    };
    const Rgb dark = hex(0x2c1a10), cream = hex(0xf6efcf), brass = hex(0x9a7424);
    const float half = std::max(0.5f, 0.75f * u);
    for (int y = std::max(0, int(tipY - 30 * s)); y < std::min(cv.h, int(tipY + 34 * s) + 1); ++y)
        for (int x = 0; x < std::min(cv.w, int(tx + 4 * s) + 1); ++x) {
            const float px = x + 0.5f, py = y + 0.5f, dp = distance(pen, px, py), dh = distance(holder, px, py), d = std::min(dp, dh);
            const float cov = clamp01(0.5f - (d - half));
            if (cov <= 0)
                continue;
            const Rgb in = dp < dh ? cream : brass, colour = mix(in, dark, clamp01(0.5f + d + half));
            uint8_t *p = &cv.px[(size_t(y) * size_t(cv.w) + size_t(x)) * 4];
            const float under = float(p[3]) / 255.0f * (1 - cov), a = cov + under; // straight alpha "over"
            const auto put = [&](uint8_t &o, uint8_t v) { o = uint8_t(std::lround((float(v) * cov + float(o) * under) / a)); };
            put(p[0], colour.r), put(p[1], colour.g), put(p[2], colour.b), p[3] = uint8_t(toA(a));
        }
    capsule(cv, X(40, 12), Y(40, 12), X(26, 12), Y(26, 12), std::max(0.4f, 0.55f * u), dark);
    fillCircle(cv, X(24.5f, 12), Y(24.5f, 12), 2.1f * u, dark);
    for (const float hx : {5.5f, 10.0f})
        capsule(cv, X(hx, 8.5f), Y(hx, 8.5f), X(hx, 15.5f), Y(hx, 15.5f), std::max(0.4f, 0.5f * u), dark);
    return cv;
}
