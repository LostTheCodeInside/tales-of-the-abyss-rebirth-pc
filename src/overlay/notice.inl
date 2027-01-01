// Included in panel_raster.cpp. Notice dimensions are in 1080p units
// until multiplied by the picture scale.
namespace {
constexpr Rgb kPaper{228,216,166}, kGold{150,118,48}, kBrown{97,72,42};
namespace curves = toa::render::hd_outline;

struct NoticeLetter {
    std::vector<std::vector<curves::Point>> contours;
    float left = 24, right = 0;

    void load(uint32_t cp, const curves::Range &range) {
        const float drop = cp == 'g' ? 5.6f : cp == 'p' || cp == 'y' || cp == 'j' ? 5.2f : cp == 'q' ? 2.f : 0; // the font's q is a small Q
        for (int i = 0; i < range.count; ++i) {
            auto &line = contours.emplace_back();
            curves::flatten(curves::kContours[range.first + i], line);
            for (auto &p : line) {
                p.y += drop;
                left = (std::min)(left, p.x);
                right = (std::max)(right, p.x);
            }
        }
    }

    // Even-odd fill. Average eight scanlines, integrating the exact span
    // across each pixel, including the two partial pixels at its ends.
    void draw(Canvas &cv, float x, float base, float scale, Rgb ink) const {
        const float sx = scale * 1.12f, y0 = base - 22.4f * scale;
        const int start = (std::max)(0, int(std::floor(x - 1)));
        const int end = (std::min)(cv.w, int(std::ceil(x + (right-left)*sx + 1)));
        if (start >= end) return;
        std::vector<float> cuts, coverage(end - start);
        for (int y = (std::max)(0, int(std::floor(y0))); y < y0 + 30*scale && y < cv.h; ++y) {
            std::fill(coverage.begin(), coverage.end(), 0.f);
            for (int sample = 0; sample < 8; ++sample) {
                const float v = (y + (sample + .5f)/8 - y0) / scale;
                cuts.clear();
                for (const auto &line : contours) {
                    auto a = line.back();
                    for (const auto &b : line) {
                        if ((a.y > v) != (b.y > v))
                            cuts.push_back(x + (a.x - left + (b.x-a.x)*(v-a.y)/(b.y-a.y))*sx);
                        a = b;
                    }
                }
                std::sort(cuts.begin(), cuts.end());
                for (size_t i = 1; i < cuts.size(); i += 2) {
                    const float l = cuts[i-1] - .12f*scale, r = cuts[i] + .12f*scale;
                    for (int u = (std::max)(start, int(std::floor(l))); u < end && u < r; ++u)
                        coverage[u-start] += (std::min)(r, u+1.f) - (std::max)(l, float(u));
                }
            }
            for (int u = start; u < end; ++u)
                cv.blend(u, y, ink, toA(coverage[u-start]/8));
        }
    }
};

struct NoticeText {
    std::unordered_map<uint32_t, NoticeLetter> letters;
    bool fallback = false;

    explicit NoticeText(const RowText &text) {
        for (auto cp : text) {
            if (cp == ' ' || cp == '\n' || letters.count(cp)) continue;
            const auto *range = curves::letter(cp);
            if (!range) {
                fallback = true;
                break;
            }
            letters[cp].load(cp, *range);
        }
    }
    float width(const RowText &text, float scale) const {
        if (fallback) return textWidth(text, serifStyle(24*scale, false));
        float advance = 0;
        for (auto cp : text) {
            if (cp == ' ') advance += 5.5f;
            else {
                const auto &g = letters.at(cp);
                advance += g.right - g.left + 2;
            }
        }
        return (std::max)(0.f, advance-2)*scale*1.12f;
    }
    void draw(Canvas &cv, const RowText &text, float center, float base, float scale, Rgb ink = kBrown) const {
        float x = center - width(text, scale)*.5f;
        if (fallback) {
            drawText(cv, x, base, text, serifStyle(24*scale, false), ink);
            return;
        }
        for (auto cp : text) {
            if (cp == ' ') x += 5.5f*scale*1.12f;
            else {
                const auto &g = letters.at(cp);
                g.draw(cv, x, base, scale, ink);
                x += (g.right - g.left + 2)*scale*1.12f;
            }
        }
    }

    std::vector<RowText> wrap(const RowText &text, bool sentences, float &scale, float limit = 1040) const {
        std::vector<RowText> rows;
        RowText line;
        for (size_t i = 0; i < text.size();) {
            const auto cp = text[i];
            if (cp == ' ' || cp == '\n') {
                if (!line.empty() && (cp == '\n' || (sentences && line.back() == '.'))) {
                    rows.push_back(std::move(line));
                    line.clear();
                }
                ++i;
                continue;
            }
            const auto first = i;
            while (i < text.size() && text[i] != ' ' && text[i] != '\n') ++i;
            const size_t n = line.size();
            if (n) line.push_back(' ');
            line.insert(line.end(), text.begin()+first, text.begin()+i);
            if (n && width(line, scale) > limit) {
                rows.emplace_back(line.begin(), line.begin()+n);
                line.assign(text.begin()+first, text.begin()+i);
            }
        }
        if (!line.empty() || rows.empty()) rows.push_back(std::move(line));
        for (const auto &row : rows)
            scale = (std::min)(scale, limit / (std::max)(1.f, width(row, 1)));
        return rows;
    }
};

// Bilinear value noise on a 3.5-unit grid, sampled only on a static redraw.
int grain(float x, float y) {
    const auto value = [](int i, int j) {
        uint32_t n = uint32_t(i)*0x9e3779b1u + uint32_t(j)*0x85ebca77u;
        n = (n ^ (n >> 16))*0x7feb352du;
        return float((n ^ (n >> 15)) % 13u) - 6.f;
    };
    x /= 3.5f;
    y /= 3.5f;
    const int i = int(std::floor(x)), j = int(std::floor(y));
    const auto row = [&](int r) { return value(i,r)*(1-(x-i)) + value(i+1,r)*(x-i); };
    return int(std::lround(row(j)*(1-(y-j)) + row(j+1)*(y-j)));
}

Rgb paper(Rgb color, float x, float y) {
    const int n = grain(x,y);
    return {uint8_t(color.r+n), uint8_t(color.g+n), uint8_t(color.b+n)};
}

void noticeBox(Canvas &cv, float top, float height, float s) {
    const float cx = cv.w*.5f;
    const auto frame = [&](float pad, float radius, Rgb ink) {
        fillSmall(cv, {cx-(560-pad)*s,top+pad*s,cx+(560-pad)*s,top+(height-pad)*s}, radius*s, ink);
    };
    frame(-2,12,{92,70,30});
    frame(0,10,{238,226,170});
    frame(3,8,kGold);
    for (int y = (std::max)(0, int(top+6*s)); y < cv.h && y < top+(height-6)*s; ++y) {
        const float v = (y+.5f-top)/s;
        const bool head = v < 46;
        if (v < 6 || v > height-6 || (!head && v < 49)) continue;
        for (int x = (std::max)(0,int(cx-554*s)); x < cv.w && x < cx+554*s; ++x) {
            const float u = (x+.5f-cx)/s, dx = 554-std::fabs(u);
            if (dx < 0) continue;
            const float dy = (std::min)(v-6,height-6-v);
            const float mask = dx < 6 && dy < 6 ? clamp01(.5f+(6-std::hypot(6-dx,6-dy))*s) : 1;
            Rgb color = paper(head ? Rgb{214,196,136} : kPaper, u, v);
            if (dx < 66 && (head || height-6-v < 40)) {
                const float d = std::hypot(dx, head ? 46-v : height-6-v);
                const float pitch = head ? 14.f : 11.f;
                const float ring = std::clamp(std::round((d-(head?21:15))/pitch), 0.f, head?3.f:2.f);
                const float delta = std::fabs(d - ((head?21.f:15.25f) + ring*pitch));
                const float a = clamp01(.5f+((head?1.f:.75f)-delta)*s);
                color = mix(color,{168,140,70},a*(head?210:190)/255);
            }
            cv.blend(x,y,color,toA(mask));
        }
    }
}

void noticeRule(Canvas &cv, float base, float s) {
    const float half = 525*s;
    for (int y = (std::max)(0,int(base-2.5f*s)); y < cv.h && y < base+12.5f*s; ++y) {
        const float v = clamp01(((y+.5f-base)/s+2.5f)/15);
        const float a = 120.f/255*std::pow((std::max)(0.f,std::sin(3.14159265f*v)),1.3f);
        for (int x = (std::max)(0,int(cv.w*.5f-half)); x < cv.w && x < cv.w*.5f+half; ++x) {
            const float dx = std::fabs(x+.5f-cv.w*.5f);
            cv.blend(x,y,{196,172,96},toA(a*clamp01((half-dx)/(.32f*half))));
        }
    }
}

void noticeBar(Canvas &cv, float top, float s, const NoticeModel &m) {
    const auto label = decode(m.button);
    const NoticeText text(label);
    const float fontScale = (std::min)(1.9f, 500.f/(std::max)(1.f,text.width(label,1)));
    const float labelW = text.width(label,fontScale);
    const bool key = m.glyph.kind == NoticeGlyph::Key && m.glyph.keyLabel;
    std::string name;
    if (key) {
        for (auto code = m.glyph.keyLabel; code && name.size() < 3; code >>= 8)
            name += char(code & 255);
        if (name == "ENT") name = "Enter";
        if (name == "SPC") name = "Space";
    }
    const bool arrow = key && name[0] >= 1 && name[0] <= 4;
    const RowText sign = decode(key ? name : "A");
    const auto style = serifStyle((key ? 29.f : 34.f)*s, true);
    const float signW = key && !arrow ? (std::max)(44*s, textWidth(sign,style)+22*s) : 44*s;
    const float group = signW + (16+labelW)*s;
    const float start = (cv.w-group)*.5f;
    // The canvas ends at the rounded lower edge of the bar. Use that
    // same edge even when fractional letterbox offsets round differently.
    for (int y = (std::max)(0, int(std::lround(top))); y < cv.h; ++y) {
        const float v = (y+.5f-top)/s;
        const float line = 16.5f + 11.25f*std::clamp(std::round((v-16.5f)/11.25f),0.f,4.f);
        const float a = (170.f/255)*clamp01(.5f+(1-std::fabs(v-line))*s);
        for (int x = 0; x < cv.w; ++x) {
            Rgb color = paper(kPaper,x/s,v);
            if (v < 3.5f || v >= 74) color = kGold;
            else if (std::fabs(x+.5f-cv.w*.5f) > group*.5f+26*s)
                color = mix(color,{158,150,62},a);
            cv.blend(x,y,color,255);
        }
    }
    const float cx = start+signW*.5f, cy = top+38.5f*s;
    constexpr Rgb light{250,243,208};
    if (key) {
        fillSmall(cv,{start,cy-22*s,start+signW,cy+22*s},7*s,kBrown);
        fillSmall(cv,{start+3*s,cy-19*s,start+signW-3*s,cy+16*s},5*s,light);
    } else {
        fillCircle(cv,cx,cy,22*s,kBrown);
    }
    if (arrow) {
        const float dx[] = {0,1,0,-1}, dy[] = {-1,0,1,0};
        const float u = dx[name[0]-1]*10*s, v = dy[name[0]-1]*10*s, mid = cy-2*s;
        capsule(cv,cx-u,mid-v,cx+u,mid+v,1.6f*s,kBrown);
        for (float d : {-.7f,.7f})
            capsule(cv,cx+u,mid+v,cx+.3f*u+d*v,mid+.3f*v-d*u,1.6f*s,kBrown);
    } else if (key || m.glyph.kind == NoticeGlyph::XboxA) {
        drawText(cv,cx-textWidth(sign,style)*.5f,cy+capHeight(serifBold(),style.size)*.5f-(key?2*s:0),
                 sign,style,key?kBrown:light);
    } else {
        const float r = 9.24f*s;
        for (float d : {-r,r}) capsule(cv,cx-r,cy-d,cx+r,cy+d,1.75f*s,light);
    }
    text.draw(cv,label,start+signW+(16+.5f*labelW)*s,cy+17*s,fontScale*s);
}

} // namespace

PanelImage renderNotice(const NoticeModel &model, uint32_t areaWidth, uint32_t areaHeight, NoticeIcon &icon, float aspect) {
    icon = {};
    try {
        if (areaWidth < 320 || areaHeight < 240 || areaWidth > 16384 || areaHeight > 16384 ||
            !serif().ok || !serifBold().ok || model.body.size() > 4096 || model.title.size() > 256 || model.button.size() > 256)
            return {};
        const auto [w,h] = pictureSize(areaWidth,areaHeight,aspect);
        if (w < 160 || h < 90) return {};
        const float s = (std::min)(h/1080.f,w/1440.f);
        const float offset = (areaHeight-1080*s)*.5f;
        const auto body = decode(model.body);
        const NoticeText text(body);
        // The longer slot warning fits three complete lines at this size.
        float scale = model.title.empty() ? 1.5f : 1.45f;
        const auto rows = text.wrap(body, model.icon, scale);
        const float height = (model.icon ? 244.f : 146.f) + 50.f*float(rows.size()-1);
        if (height > 840) return {};
        const float top = 521-height*.5f;
        const int y = int(std::floor(offset+(top-3)*s));
        Canvas cv;
        cv.w = int(std::lround(w));
        cv.h = int(std::lround(offset+1024*s))-y;
        if (size_t(cv.w)*cv.h > 16u*1024*1024) return {};
        cv.px.resize(size_t(cv.w)*cv.h*4);
        cv.composeAlpha = true;
        const float boxY = offset+top*s-y;
        noticeBox(cv,boxY,height,s);
        if (!model.title.empty()) {
            auto title = decode(model.title);
            const NoticeText heading(title);
            heading.draw(cv,title,cv.w*.5f,boxY+38*s,
                         s*(std::min)(1.28f, 940.f/(std::max)(1.f,heading.width(title,1))));
        }
        float base = boxY+103*s;
        for (const auto &row : rows) {
            noticeRule(cv,base,s);
            text.draw(cv,row,cv.w*.5f,base,scale*s);
            base += 50*s;
        }
        noticeBar(cv,offset+947*s-y,s,model);
        if (model.icon)
            icon = {int(std::lround(cv.w*.5f)),int(std::lround(base+20*s)),98.34f*s};
        return {uint32_t(std::lround((areaWidth-w)*.5f)),uint32_t(y),uint32_t(cv.w),uint32_t(cv.h),
                std::make_shared<const std::vector<uint8_t>>(std::move(cv.px))};
    } catch (...) {
        icon = {};
        return {};
    }
}

// Laid out for a 1920 x 1080 picture; the box stays in the middle of a narrower or wider one.
PanelImage renderTip(const std::string &title, const std::string &body, uint32_t areaWidth, uint32_t areaHeight, NoticeIcon &icon, float aspect) {
    icon = {};
    try {
        if (areaWidth < 320 || areaHeight < 240 || areaWidth > 16384 || areaHeight > 16384 ||
            !serif().ok || !serifBold().ok || title.size() > 256 || body.size() > 4096)
            return {};
        const auto [w,h] = pictureSize(areaWidth,areaHeight,aspect);
        if (w < 160 || h < 90) return {};
        const float s = (std::min)(h/1080.f,w/1440.f);
        const auto head = decode("Today's Tip!"), name = decode(title), words = decode(body);
        const NoticeText heading(head), tab(name), text(words);
        float scale = 1.72f;
        const auto rows = text.wrap(words,false,scale,1220);
        if (rows.size() > 9) return {};
        const float offset = (areaHeight-1080*s)*.5f, left = w*.5f-960*s;
        const float end = 284+24+66*float(rows.size())+16;
        const int y = int(std::floor(offset+20*s)); // room for the stone's whole tile
        Canvas cv;
        cv.w = int(std::lround(w));
        cv.h = int(std::ceil(offset+(end+4)*s))-y;
        if (size_t(cv.w)*cv.h > 16u*1024*1024) return {};
        cv.px.resize(size_t(cv.w)*cv.h*4);
        cv.composeAlpha = true;
        const float up = offset-y;
        const auto frame = [&](float x0, float y0, float x1, float y1, Rgb color, bool rings) {
            const auto box = [&](float pad, float radius, Rgb ink) {
                fillSmall(cv,{left+(x0+pad)*s,up+(y0+pad)*s,left+(x1-pad)*s,up+(y1-pad)*s},radius*s,ink);
            };
            box(-2,8,{92,70,30});
            box(0,6,{238,226,170});
            box(3,4,kGold);
            const float l = x0+6, t = y0+6, r = x1-6, b = y1-6;
            for (int j = (std::max)(0,int(up+t*s)); j < cv.h && j < up+b*s; ++j)
                for (int i = (std::max)(0,int(left+l*s)); i < cv.w && i < left+r*s; ++i) {
                    const float u = (i+.5f-left)/s, v = (j+.5f-up)/s;
                    const float mask = clamp01(.5f+(std::min)((std::min)(u-l,r-u),(std::min)(v-t,b-v))*s);
                    Rgb c = paper(color,u,v);
                    if (rings) {
                        const float d = std::hypot(r-u,v-t);
                        const float ring = 24+16*std::clamp(std::round((d-24)/16),0.f,3.f);
                        c = mix(c,{168,140,70},clamp01(.5f+(.9f-std::fabs(d-ring))*s)*190/255);
                    }
                    cv.blend(i,j,c,toA(mask));
                }
        };
        // A 4:3 picture ends left of the drawing's margin: the stone and the heading move in.
        const float stone = (std::max)(left+150*s,100*s);
        icon = {int(std::lround(stone)),int(std::lround(up+104*s)),120*s};
        // a thin dark edge: the light blue is weak on the orange of the Load Game page
        for (const auto &[ex,ey] : std::initializer_list<std::pair<float,float>>{{-2,0},{2,0},{0,-2},{0,2},{-1.5f,-1.5f},{1.5f,-1.5f},{-1.5f,1.5f},{1.5f,1.5f}})
            heading.draw(cv,head,stone+(90+ex)*s+heading.width(head,1.75f*s)*.5f,up+(182+ey)*s,1.75f*s,{58,38,14});
        heading.draw(cv,head,stone+90*s+heading.width(head,1.75f*s)*.5f,up+182*s,1.75f*s,{128,226,220});
        const float nameScale = (std::min)(2.f,1200.f/(std::max)(1.f,tab.width(name,1)));
        const float nameWidth = tab.width(name,nameScale);
        frame(303,284,1617,end,kPaper,true);
        frame(285,202,285+nameWidth+64,296,{214,196,136},false);
        tab.draw(cv,name,left+(317+nameWidth*.5f)*s,up+270*s,nameScale*s);
        float base = 356;
        for (const auto &row : rows) {
            const float y0 = up+(base+12)*s, y1 = up+(base+14)*s, x0 = left+340*s, x1 = left+1580*s;
            fillSmall(cv,{x0,y0,x1,(std::max)(y1,y0+1)},0,{178,152,84});
            text.draw(cv,row,left+352*s+text.width(row,scale*s)*.5f,up+base*s,scale*s);
            base += 66;
        }
        return {uint32_t(std::lround((areaWidth-w)*.5f)),uint32_t(y),uint32_t(cv.w),uint32_t(cv.h),
                std::make_shared<const std::vector<uint8_t>>(std::move(cv.px))};
    } catch (...) {
        return {};
    }
}

// The stone is independent of the paper. Expand its coverage for a fine
// brown keyline, retaining the original soft shadow and rotating highlight.
PanelImage noticeIconTile(const PanelImage &card, const NoticeIcon &icon, double seconds, bool keyline) {
    if (!card.rgba || card.width > 16384 || card.height > 16384 || card.rgba->size() != size_t(card.width)*card.height*4 ||
        !(icon.size > 0) || !std::isfinite(seconds) || !std::isfinite(icon.size))
        return {};
    try {
        const float size = (std::min)(384.f,icon.size);
        const float radius = (std::max)(1.f,size/98.34f);
        const int half = int(std::ceil(size*.53f+radius))+3, side = 2*half;
        if (icon.cx < half || icon.cy < half || unsigned(icon.cx)+half > card.width || unsigned(icon.cy)+half > card.height)
            return {};
        Canvas cv;
        cv.w = cv.h = side;
        cv.px.resize(size_t(side)*side*4);
        cv.composeAlpha = true;
        ps2_save_icon::stone(half,half,size,seconds,[&](int x0,int y0,int x1,int y1,uint32_t rgb,float alpha) {
            for (int y = (std::max)(0,y0); y < (std::min)(side,y1); ++y)
                for (int x = (std::max)(0,x0); x < (std::min)(side,x1); ++x)
                    cv.blend(x,y,hex(rgb),toA(alpha));
        });
        if (!keyline)
            return {card.x+icon.cx-half,card.y+icon.cy-half,uint32_t(side),uint32_t(side),
                    std::make_shared<const std::vector<uint8_t>>(std::move(cv.px))};
        std::vector<uint8_t> mask(side*side);
        const int reach = int(std::ceil(radius));
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x) {
                const auto a = cv.px[(y*side+x)*4+3];
                if (!a) continue;
                for (int j = (std::max)(0,y-reach); j <= (std::min)(side-1,y+reach); ++j)
                    for (int i = (std::max)(0,x-reach); i <= (std::min)(side-1,x+reach); ++i) {
                        auto &p = mask[j*side+i];
                        p = (std::max)(p,uint8_t(a*clamp01(radius+1-(std::max)(std::abs(i-x),std::abs(j-y)))));
                    }
            }
        for (int i = 0; i < side*side; ++i) {
            uint8_t *p = cv.px.data()+4*i;
            const int edge = mask[i]*(255-p[3])/255;
            if (!edge) continue;
            p[3] += uint8_t(edge);
            const Rgb c = mix({p[0],p[1],p[2]},kBrown,float(edge)/p[3]);
            p[0]=c.r; p[1]=c.g; p[2]=c.b;
        }
        return {card.x+icon.cx-half,card.y+icon.cy-half,uint32_t(side),uint32_t(side),
                std::make_shared<const std::vector<uint8_t>>(std::move(cv.px))};
    } catch (...) {
        return {};
    }
}

PanelImage drawNoticeIcon(const PanelImage &card, const NoticeIcon &icon, double seconds, NoticeFrame *frame) {
    const auto tile = noticeIconTile(card,icon,seconds);
    if (!tile.rgba) return card;
    try {
        // PanelShow accepts a single image. Keep a private backing buffer
        // and restore only the stone's rectangle from the immutable paper.
        NoticeFrame single;
        auto &dst = frame ? *frame : single;
        if (dst.paper != card.rgba || dst.pixels.use_count() != 1 || dst.pixels->size() != card.rgba->size()) {
            dst.pixels = std::make_shared<std::vector<uint8_t>>(*card.rgba);
            dst.paper = card.rgba;
        }
        for (uint32_t y = 0; y < tile.height; ++y) {
            const size_t row = 4*((tile.y-card.y+y)*card.width + tile.x-card.x);
            for (uint32_t x = 0; x < tile.width; ++x) {
                const auto *p = tile.rgba->data() + 4*(y*tile.width+x);
                const auto *bg = card.rgba->data() + row + 4*x;
                auto *out = dst.pixels->data() + row + 4*x;
                // The entire tile lies over opaque paper.
                for (int c = 0; c < 3; ++c)
                    out[c] = uint8_t((bg[c]*(255-p[3]) + p[c]*p[3] + 127)/255);
            }
        }
        return {card.x, card.y, card.width, card.height, dst.pixels};
    } catch (...) {
        return card;
    }
}
