#include "title_labels.h"

#include "fmv/disc.h"
#include "ps2_fps_bar.h"
#include "ps2x/iop/toasave.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <utility>

// How a label is composed:
//  - a glyph = the fill pixels of one letter (CLUT index >= 13 selected, >= 9 unselected; letters are the runs of
//    columns that hold fill) dilated by 2 px, with the source pixels inside that mask; glyphs merge by the higher index;
//  - "NEW GAME +" = the retail NEW GAME label, then a "+" 8 px (selected) / 5 px (unselected) after it, built from the
//    T of SOUND TEST: its bar moved to mid cap height, its stem's bottom end below and mirrored above;
//  - "LOAD GAME" = L (the E of NEW GAME without its top and middle arms, the cut outlined with index 2 / 1), O of
//    CONTINUE, A of NEW GAME, D of GAME RECORD, then GAME of NEW GAME; gaps 2, 2, 1 and a word gap 10 / 8;
//  - "EXTRAS" = E and A of NEW GAME, T and S of SOUND TEST, R of GAME RECORD and an X shaded like E;
//  - every label is centred on x = 128 like the retail ones.
namespace toa::title_labels
{
namespace
{
    constexpr int kW = 256, kH = 32;
    constexpr int kFirstPic = 3, kLastPic = 12;
    constexpr uint32_t kPicBytes = 0x1070u;     // header 0x30 + 4 bit 256x32 + 16 colour CLUT
    constexpr size_t kPicsAt = 0x43520u;        // picture 3 in the retail file (after the logo and copyright lines)
    // SHA-256 of pictures 3-12 (0x43520-0x4D980) of S_TOA_LOGO.TM2 on both USA and JP discs (TO7ROOT.CVM, 317,824 bytes).
    constexpr const char *kPicsSha = "041329a8fc2dcbe3e6850df227e1069b091e87f0e9d59f2c549f346956865073";

    using Px = std::pair<int, int>; // (x, y)
    using Glyph = std::map<Px, uint8_t>;
    using Image = std::vector<std::vector<uint8_t>>; // [y][x]

    struct Style
    {
        int th, outline, gap, plusGap, gapAD, wordLoad, pic[5]; // pic: NEW GAME, CONTINUE, SOUND TEST, GAME RECORD, unused
    };
    // Pictures: 3/4 NEW GAME, 5/6 CONTINUE, 9/10 SOUND TEST, 11/12 GAME RECORD (selected / unselected).
    constexpr Style kSel{13, 2, 2, 8, 1, 10, {3, 5, 9, 11, 0}};
    constexpr Style kUnsel{9, 1, 2, 5, 1, 8, {4, 6, 10, 12, 0}};

    Image picture(const uint8_t *file, int index)
    {
        const uint8_t *p = file + kPicsAt + size_t(index - kFirstPic) * kPicBytes;
        uint16_t header = 0;
        std::memcpy(&header, p + 12, 2);
        const uint8_t *img = p + header;
        Image out(kH, std::vector<uint8_t>(kW));
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x)
            {
                const uint8_t b = img[(y * kW + x) / 2];
                out[y][x] = (x & 1) ? (b >> 4) : (b & 15);
            }
        return out;
    }

    std::vector<std::pair<int, int>> fillRuns(const Image &px, int th)
    {
        std::vector<std::pair<int, int>> runs;
        int x = 0;
        auto used = [&](int c) {
            for (int y = 0; y < kH; ++y)
                if (px[y][c] >= th)
                    return true;
            return false;
        };
        while (x < kW)
        {
            if (used(x))
            {
                const int s = x;
                while (x < kW && used(x))
                    ++x;
                runs.emplace_back(s, x);
            }
            else
                ++x;
        }
        return runs;
    }

    bool glyphOf(const Image &px, int th, size_t k, Glyph &g)
    {
        const auto runs = fillRuns(px, th);
        if (k >= runs.size())
            return false;
        const auto [s, e] = runs[k];
        g.clear();
        for (int y = 0; y < kH; ++y)
            for (int x = s; x < e; ++x)
                if (px[y][x] >= th)
                    for (int dy = -2; dy <= 2; ++dy)
                        for (int dx = -2; dx <= 2; ++dx)
                        {
                            const int mx = x + dx, my = y + dy;
                            if (mx >= 0 && mx < kW && my >= 0 && my < kH && px[my][mx] != 0)
                                g[{mx, my}] = px[my][mx];
                        }
        return true;
    }

    struct Box
    {
        int x0 = 0, x1 = -1, y0 = 0, y1 = -1;
        bool empty() const { return x1 < x0; }
    };
    Box bbox(const Glyph &g, int th)
    {
        Box b{1 << 30, -(1 << 30), 1 << 30, -(1 << 30)};
        for (const auto &[p, v] : g)
            if (v >= th)
            {
                b.x0 = (std::min)(b.x0, p.first), b.x1 = (std::max)(b.x1, p.first);
                b.y0 = (std::min)(b.y0, p.second), b.y1 = (std::max)(b.y1, p.second);
            }
        return b;
    }

    Glyph shifted(const Glyph &g, int dx, int dy = 0)
    {
        Glyph out;
        for (const auto &[p, v] : g)
            out[{p.first + dx, p.second + dy}] = v;
        return out;
    }

    void mergeInto(Glyph &a, const Glyph &b)
    {
        for (const auto &[p, v] : b)
        {
            auto it = a.find(p);
            if (it == a.end())
                a[p] = v;
            else if (v > it->second)
                it->second = v;
        }
    }

    // fill columns per row of [y0, y1] inside [x0, x1]: (min, max), or (-1, -1) for a row without fill
    std::map<int, std::pair<int, int>> rowSpans(const Glyph &g, const Box &b, int th)
    {
        std::map<int, std::pair<int, int>> rows;
        for (int y = b.y0; y <= b.y1; ++y)
        {
            int lo = -1, hi = -1;
            for (int x = b.x0; x <= b.x1; ++x)
            {
                auto it = g.find({x, y});
                if (it != g.end() && it->second >= th)
                {
                    if (lo < 0)
                        lo = x;
                    hi = x;
                }
            }
            rows[y] = {lo, hi};
        }
        return rows;
    }

    bool makeL(const Image &newGame, const Style &st, Glyph &out)
    {
        Glyph e;
        if (!glyphOf(newGame, st.th, 1, e))
            return false;
        const Box b = bbox(e, st.th);
        const auto rows = rowSpans(e, b, st.th);
        int stemR = 1 << 30;
        for (const auto &[y, span] : rows)
            if (span.first >= 0)
                stemR = (std::min)(stemR, span.second);
        std::vector<int> bottom;
        const double limit = (b.y0 + b.y1) / 2.0 + (b.y1 - b.y0) / 4.0;
        for (const auto &[y, span] : rows)
            if (span.first >= 0 && span.second > stemR + 1 && y > limit)
                bottom.push_back(y);
        if (bottom.empty())
            return false;
        const int minBottom = *std::min_element(bottom.begin(), bottom.end());
        Glyph keep;
        for (const auto &[p, v] : e)
            if (p.first <= stemR || p.second >= minBottom - 2)
                keep[p] = v;
        out = keep;
        for (int x = stemR + 1; x <= stemR + 2; ++x)
            for (int y = b.y0 - 2; y <= minBottom - 2; ++y)
            {
                if (keep.count({x, y}))
                    continue;
                bool adjacent = false;
                for (int dy = -1; dy <= 1 && !adjacent; ++dy)
                    for (int dx = -1; dx <= 1 && !adjacent; ++dx)
                    {
                        auto it = keep.find({x + dx, y + dy});
                        adjacent = it != keep.end() && it->second >= st.th;
                    }
                if (adjacent)
                    out[{x, y}] = static_cast<uint8_t>(st.outline);
            }
        return true;
    }

    bool makePlus(const Image &soundTest, const Style &st, Glyph &out)
    {
        Glyph t;
        if (!glyphOf(soundTest, st.th, 5, t)) // S O U N D T: the T of TEST
            return false;
        const Box b = bbox(t, st.th);
        const auto rows = rowSpans(t, b, st.th);
        std::vector<int> bar;
        for (const auto &[y, span] : rows)
            if (span.first >= 0 && span.second - span.first > (b.x1 - b.x0) * 0.6)
                bar.push_back(y);
        int sl = 1 << 30, sr = -1;
        for (int x = b.x0; x <= b.x1; ++x)
        {
            auto it = t.find({x, b.y1});
            if (it != t.end() && it->second >= st.th)
                sl = (std::min)(sl, x), sr = (std::max)(sr, x);
        }
        if (bar.empty() || sr < 0)
            return false;
        const int barLo = *std::min_element(bar.begin(), bar.end()), barHi = *std::max_element(bar.begin(), bar.end());
        const int size = b.x1 - b.x0 + 1, capMid = (b.y0 + b.y1) / 2, half = size / 2;
        Glyph hb, low;
        for (const auto &[p, v] : t)
        {
            if (p.second >= barLo - 2 && p.second <= barHi + 2)
                hb[p] = v;
            if (p.first >= sl - 2 && p.first <= sr + 2 && p.second >= b.y1 - half + 1 && p.second <= b.y1 + 2)
                low[p] = v;
        }
        hb = shifted(hb, 0, capMid - (barLo + barHi) / 2);
        low = shifted(low, 0, capMid + half - b.y1);
        Glyph up;
        for (const auto &[p, v] : low)
            up[{p.first, 2 * capMid - p.second}] = v;
        out = hb;
        mergeInto(out, low);
        mergeInto(out, up);
        return true;
    }

    // Rasterize the X in cap-height units. Sample the E's fill ramp one row at a time.
    Glyph makeX(const Glyph &e, const Style &st)
    {
        struct Point { double x, y; };
        static constexpr Point path[] = {{2.2, 2.3}, {5.6, 1.8}, {9.8, 8.5}, {13.4, 1.9}, {16.7, 2.2}, {11.7, 11.3},
                                         {17.3, 20.8}, {13.9, 21.4}, {9.6, 14.3}, {5.5, 21.3}, {2.0, 21.0}, {7.5, 11.5}};
        const auto inside = [](double x, double y) {
            bool in = false;
            Point a = path[11];
            for (Point b : path)
            {
                if ((a.y > y) != (b.y > y) && x < a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y))
                    in = !in;
                a = b;
            }
            return in;
        };
        const Box b = bbox(e, st.th);
        const double scale = (b.y1 - b.y0 + 1) / 19.0;
        Glyph out;
        for (int y = b.y0; y <= b.y1; ++y)
        {
            int fill = st.th;
            for (int x = b.x0; x <= b.x1; ++x)
                if (auto it = e.find({x, y}); it != e.end() && it->second > fill)
                    fill = it->second;
            for (int x = 0; x < 15.3 * scale; ++x)
            {
                int hits = 0;
                for (int j = 0; j < 4; ++j)
                    for (int i = 0; i < 4; ++i)
                        hits += inside(2.0 + (x + (i + 0.5) / 4) / scale, 2.0 + (y - b.y0 + (j + 0.5) / 4) / scale);
                if (hits == 0)
                    continue;
                if (hits >= 8)
                    for (int dy = -1; dy <= 1; ++dy)
                        for (int dx = -1; dx <= 1; ++dx)
                            if (y + dy >= 0 && y + dy < kH)
                                out.try_emplace({x + dx, y + dy}, static_cast<uint8_t>(st.outline));
                // A half-covered pixel belongs to the fill run used for spacing.
                const int ink = hits >= 8 ? st.th + (fill - st.th) * (hits - 8) / 8
                                          : st.outline + (st.th - st.outline) * hits / 8;
                out[{x, y}] = static_cast<uint8_t>(ink);
            }
        }
        return out;
    }

    // Python's floor division for the centring (all values here are positive, kept for clarity).
    int floorDiv(int a, int b) { return (a >= 0) ? a / b : -((-a + b - 1) / b); }

    Glyph place(const std::vector<std::pair<Glyph, int>> &parts, int th)
    {
        Glyph out;
        bool first = true;
        int cursor = 0;
        for (const auto &[g, gap] : parts)
        {
            const Box b = bbox(g, th);
            const Glyph s = shifted(g, first ? 0 : cursor + gap - b.x0);
            mergeInto(out, s);
            cursor = bbox(s, th).x1 + 1;
            first = false;
        }
        const Box b = bbox(out, th);
        return shifted(out, 128 - floorDiv(b.x0 + b.x1 + 1, 2));
    }

    bool toImage(const Glyph &g, std::vector<uint8_t> &out)
    {
        out.assign(kW * kH, 0u);
        for (const auto &[p, v] : g)
        {
            if (p.first < 0 || p.first >= kW || p.second < 0 || p.second >= kH)
                return false;
            out[p.second * kW + p.first] = v;
        }
        return true;
    }

    std::string hexSha(const uint8_t *data, size_t size)
    {
        ps2x::toasave::Sha256 sha;
        sha.update(data, size);
        static const char *digits = "0123456789abcdef";
        std::string hex;
        for (const uint8_t b : sha.finish())
        {
            hex += digits[b >> 4];
            hex += digits[b & 15u];
        }
        return hex;
    }

    bool composeStyle(const uint8_t *file, const Style &st, std::vector<uint8_t> &ngPlus,
                      std::vector<uint8_t> &load, std::vector<uint8_t> &extras)
    {
        const Image newGame = picture(file, st.pic[0]), cont = picture(file, st.pic[1]);
        const Image sound = picture(file, st.pic[2]), record = picture(file, st.pic[3]);
        Glyph whole, plus, L, O, A, D, game, E, T, R, S;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x)
                if (newGame[y][x] != 0)
                    whole[{x, y}] = newGame[y][x];
        if (!makePlus(sound, st, plus) || !makeL(newGame, st, L) || !glyphOf(cont, st.th, 1, O) ||
            !glyphOf(newGame, st.th, 4, A) || !glyphOf(record, st.th, 9, D) ||
            !glyphOf(newGame, st.th, 1, E) || !glyphOf(sound, st.th, 5, T) ||
            !glyphOf(record, st.th, 4, R) || !glyphOf(sound, st.th, 0, S))
            return false;
        const auto runs = fillRuns(newGame, st.th);
        if (runs.size() < 5)
            return false;
        // The two texels taken round the A reach the foot of the M: not in EXTRAS.
        Glyph extrasA;
        for (const auto &[p, v] : A)
            if (p.first <= runs[4].second || v <= st.outline)
                extrasA[p] = v;
        const int gameFrom = runs[3].first - 2; // GAME of NEW GAME: from its G on
        for (const auto &[p, v] : whole)
            if (p.first >= gameFrom)
                game[p] = v;
        return toImage(place({{whole, 0}, {plus, st.plusGap}}, st.th), ngPlus) &&
               toImage(place({{L, 0}, {O, st.gap}, {A, st.gap}, {D, st.gapAD}, {game, st.wordLoad}}, st.th), load) &&
               toImage(place({{E, 0}, {makeX(E, st), st.gap}, {T, st.gap}, {R, st.gap}, {extrasA, st.gap}, {S, st.gap}}, st.th), extras);
    }
}

std::vector<std::vector<uint8_t>> composeIndices(const uint8_t *logoTm2, size_t size, std::string &why)
{
    const size_t end = kPicsAt + size_t(kLastPic - kFirstPic + 1) * kPicBytes;
    if (logoTm2 == nullptr || size < end || std::memcmp(logoTm2, "TIM2", 4) != 0)
    {
        why = "S_ToA_logo.tm2 is not the expected TIM2";
        return {};
    }
    if (hexSha(logoTm2 + kPicsAt, end - kPicsAt) != kPicsSha)
    {
        why = "S_ToA_logo.tm2 label pictures differ from the USA disc";
        return {};
    }
    std::vector<std::vector<uint8_t>> out(kPictureCount);
    if (!composeStyle(logoTm2, kSel, out[0], out[2], out[4]) || !composeStyle(logoTm2, kUnsel, out[1], out[3], out[5]))
    {
        why = "a label glyph was not found";
        return {};
    }
    return out;
}

Built build(const uint8_t *logoTm2, size_t size)
{
    Built built;
    const auto pics = composeIndices(logoTm2, size, built.why);
    if (pics.empty())
        return built;
    const uint8_t *p3 = logoTm2 + kPicsAt;
    uint16_t header = 0;
    std::memcpy(&header, p3 + 12, 2);
    const size_t imageBytes = kW * kH / 2, clutAt = header + imageBytes;
    auto &t = built.tim2;
    t.insert(t.end(), logoTm2, logoTm2 + 6);
    t.push_back(static_cast<uint8_t>(pics.size()));
    t.push_back(0u);
    t.insert(t.end(), logoTm2 + 8, logoTm2 + 16);
    for (const auto &idx : pics)
    {
        t.insert(t.end(), p3, p3 + header);
        for (size_t i = 0; i < idx.size(); i += 2)
            t.push_back(static_cast<uint8_t>((idx[i] & 15u) | ((idx[i + 1] & 15u) << 4)));
        t.insert(t.end(), p3 + clutAt, p3 + kPicBytes);
    }
    return built;
}

Built buildPlain()
{
    // A TIM2 picture header as the console's tools write it: 256x32, 4 bit, one 16-colour RGBA32 CLUT, no GS registers.
    constexpr uint8_t kHeader[0x30] = {0x70, 0x10, 0, 0, 0x40, 0, 0, 0, 0x00, 0x10, 0, 0, 0x30, 0, 0x10, 0,
                                       0x00, 0x01, 0x03, 0x04, 0x00, 0x01, 0x20, 0x00};
    constexpr uint8_t kFileHeader[16] = {'T', 'I', 'M', '2', 4, 0, kPictureCount, 0};
    struct Text
    {
        const char *text;
        uint8_t grey;
    };
    constexpr Text kTexts[kPictureCount] = {
        {"NEW GAME +", 0xFF}, {"NEW GAME +", 0x90}, {"LOAD GAME", 0xFF}, {"LOAD GAME", 0x90}, {"EXTRAS", 0xFF}, {"EXTRAS", 0x90}};
    constexpr int kScale = 2, kGlyphW = 7, kGlyphH = 10, kAdvance = (kGlyphW + 1) * kScale, kTop = (kH - kGlyphH * kScale) / 2;
    Built built;
    auto &t = built.tim2;
    t.insert(t.end(), std::begin(kFileHeader), std::end(kFileHeader));
    for (const Text &label : kTexts)
    {
        std::vector<uint8_t> px(kW * kH, 0u); // 0 clear, 1 outline, 2 fill
        const int left = (kW - static_cast<int>(std::strlen(label.text)) * kAdvance) / 2;
        for (int pass = 1; pass <= 2; ++pass)
            for (int c = 0; label.text[c] != '\0'; ++c)
            {
                const uint8_t *glyph = ps2_fps_bar::kBig[static_cast<uint8_t>(label.text[c]) - 32u];
                for (int gy = 0; gy < kGlyphH * kScale; ++gy)
                    for (int gx = 0; gx < kGlyphW * kScale; ++gx)
                    {
                        if (((glyph[gy / kScale] >> (kGlyphW - 1 - gx / kScale)) & 1) == 0)
                            continue;
                        const int x = left + c * kAdvance + gx, y = kTop + gy, r = pass == 1 ? 1 : 0;
                        for (int dy = -r; dy <= r; ++dy)
                            for (int dx = -r; dx <= r; ++dx)
                                if (x + dx >= 0 && x + dx < kW && y + dy >= 0 && y + dy < kH)
                                    px[(y + dy) * kW + x + dx] = static_cast<uint8_t>(pass);
                    }
            }
        t.insert(t.end(), std::begin(kHeader), std::end(kHeader));
        for (size_t i = 0; i < px.size(); i += 2)
            t.push_back(static_cast<uint8_t>(px[i] | (px[i + 1] << 4)));
        uint8_t clut[64] = {}; // RGBA, alpha as in the retail label CLUT (0xFF)
        clut[4 + 3] = 0xFF;
        clut[8] = clut[9] = clut[10] = label.grey;
        clut[11] = 0xFF;
        t.insert(t.end(), std::begin(clut), std::end(clut));
    }
    return built;
}

std::vector<uint8_t> readLogo(const std::filesystem::path &discImage, std::string &why)
{
    constexpr uint64_t kMaxBytes = 4u << 20; // the retail file has 317,824
    toa::fmv::DiscFile file;
    if (!toa::fmv::findCvmFile(discImage, "TO7ROOT.CVM", "S_TOA_LOGO.TM2", file, why))
        return {};
    if (file.size == 0u || file.size > kMaxBytes)
    {
        why = "S_TOA_LOGO.TM2 has an unexpected size";
        return {};
    }
    std::vector<uint8_t> data(static_cast<size_t>(file.size));
    std::ifstream in(discImage, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(file.offset));
    in.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!in)
    {
        why = "S_TOA_LOGO.TM2 could not be read from the disc image";
        return {};
    }
    return data;
}
}
