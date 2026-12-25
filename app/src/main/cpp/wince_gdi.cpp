#include "wince_gdi.h"
#include "wince_api.h"
#include "dynarmic_emu.h"
#include "vfs.h"
#include <android/log.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#include "stb_truetype.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "GDI", __VA_ARGS__)

struct Gdi::Face { stbtt_fontinfo info; int ascent, descent, avg; };

static constexpr uint32_t kStock = 0x80000000;

static uint32_t fromRef(uint32_t c) { return 0xFF000000 | (c & 0xFF) << 16 | (c & 0xFF00) | (c >> 16 & 0xFF); }
static uint32_t to565(uint32_t c) { return (c >> 8 & 0xF800) | (c >> 5 & 0x7E0) | (c >> 3 & 0x1F); }
static uint32_t rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

static uint32_t mix(uint32_t d, uint32_t s, uint32_t a) {
    if (a >= 255) return s | 0xFF000000;
    uint32_t out = 0xFF000000;
    for (int sh = 0; sh < 24; sh += 8) {
        const uint32_t v = (s >> sh & 0xFF) * a + (d >> sh & 0xFF) * (255 - a) + 127;
        out |= (v / 255) << sh;
    }
    return out;
}

static uint32_t expand(uint32_t v, uint32_t mask) {
    if (!mask) return 0;
    const int shift = __builtin_ctz(mask);
    const uint32_t max = mask >> shift;
    return ((v & mask) >> shift) * 255 / max;
}

static uint32_t reduce(uint32_t v8, uint32_t mask) {
    if (!mask) return 0;
    const int shift = __builtin_ctz(mask);
    const uint32_t max = mask >> shift;
    return ((v8 * max + 127) / 255) << shift;
}

// --- Objects ---

Gdi::Dc* Gdi::dc(uint32_t h) {
    auto it = dcs_.find(h);
    return it != dcs_.end() ? &it->second : nullptr;
}

Gdi::Object* Gdi::object(uint32_t h, Object::Type t) {
    auto it = objects_.find(h);
    return it != objects_.end() && it->second.type == t ? &it->second : nullptr;
}

uint32_t Gdi::add(Object o) {
    const uint32_t h = next_ += 4;
    objects_[h] = std::move(o);
    return h;
}

uint32_t Gdi::memoryDc() {
    const uint32_t h = next_ += 4;
    Dc d;
    d.memory = true;
    dcs_[h] = d;
    return h;
}

uint32_t Gdi::windowDc(uint32_t hwnd) {
    const uint32_t h = memoryDc();
    dcs_[h].memory = false;
    dcs_[h].hwnd = hwnd;
    return h;
}

uint32_t Gdi::compatibleBitmap(int w, int h) {
    if (w <= 0 || h <= 0 || (int64_t)w * h > 16 << 20) return 0;
    Object o{Object::BITMAP};
    o.bmp.w = w; o.bmp.h = h;
    o.bmp.px.assign((size_t)w * h, 0xFF000000);
    return add(std::move(o));
}

uint32_t Gdi::dibBytes(const uint8_t* bmi) {
    const int64_t w = (int32_t)rd32(bmi + 4), h = std::abs((int64_t)(int32_t)rd32(bmi + 8));
    const uint32_t bpp = bmi[14];
    const int64_t bytes = (w * bpp + 31) / 32 * 4 * h;
    return w > 0 && bytes > 0 && bytes < 64 << 20 ? (uint32_t)bytes : 0;
}

bool Gdi::parseDib(const uint8_t* bmi, bool pal, Bitmap& b) {
    const uint32_t size = rd32(bmi), comp = rd32(bmi + 16), used = rd32(bmi + 32);
    const int32_t h = (int32_t)rd32(bmi + 8);
    b.w = (int32_t)rd32(bmi + 4);
    b.h = std::abs(h);
    b.top_down = h < 0;
    b.bpp = bmi[14];
    b.stride = (int)(((int64_t)b.w * b.bpp + 31) / 32 * 4);
    if (size < 40 || !dibBytes(bmi) || (comp != 0 && comp != 3)) return false;
    if (b.bpp == 16) { b.rm = 0x7C00; b.gm = 0x3E0; b.bm = 0x1F; }
    else if (b.bpp == 32) { b.rm = 0xFF0000; b.gm = 0xFF00; b.bm = 0xFF; }
    else if (b.bpp <= 8) {
        uint32_t n = 1u << b.bpp;
        if (used && used < n) n = used;
        b.px.assign(256, 0xFF000000);
        for (uint32_t i = 0; i < n; i++)
            b.px[i] = pal ? 0xFF000000 | i * 0x010101 : 0xFF000000 | rd32(bmi + size + i * 4);
        return b.bpp == 1 || b.bpp == 4 || b.bpp == 8;
    } else return b.bpp == 24;
    if (comp == 3) { b.rm = rd32(bmi + 40); b.gm = rd32(bmi + 44); b.bm = rd32(bmi + 48); }
    return true;
}

uint32_t Gdi::dibSection(uint32_t bmi, uint32_t bits, bool pal) {
    Object o{Object::BITMAP};
    if (!parseDib(ptr_(bmi), pal, o.bmp)) return 0;
    o.bmp.guest = bits;
    return add(std::move(o));
}

uint32_t Gdi::pen(uint32_t style, uint32_t width, uint32_t color) {
    Object o{Object::PEN};
    o.style = style; o.width = std::max(1u, width); o.color = color;
    return add(o);
}

uint32_t Gdi::brush(uint32_t color) {
    Object o{Object::BRUSH};
    o.color = color;
    return add(o);
}

static GdiRect ordered(const GdiRect& r) {
    return {std::min(r.l, r.r), std::min(r.t, r.b), std::max(r.l, r.r), std::max(r.t, r.b)};
}

uint32_t Gdi::region(GdiRect r) {
    Object o{Object::REGION};
    o.rect = ordered(r);
    return add(o);
}

bool Gdi::rectInRegion(uint32_t rgn, GdiRect r) {
    Object* o = object(rgn, Object::REGION);
    if (!o) return false;
    r = ordered(r);
    return std::max(r.l, o->rect.l) < std::min(r.r, o->rect.r) && std::max(r.t, o->rect.t) < std::min(r.b, o->rect.b);
}

// LOGFONTW: height, width, escapement, orientation, weight, italic, ...
uint32_t Gdi::font(const uint8_t* lf) {
    Object o{Object::FONT};
    o.height = (int32_t)rd32(lf);
    o.avg_width = (int32_t)rd32(lf + 4);
    o.bold = (int32_t)rd32(lf + 16) >= 600;
    o.italic = lf[20] != 0;
    static int logged = 0;
    if (logged++ < 10) {
        std::string name;
        for (int i = 0; i < 32; i++) {
            const uint32_t c = lf[28 + i * 2] | lf[29 + i * 2] << 8;
            if (!c) break;
            name += c < 128 ? (char)c : '?';
        }
        LOGI("CreateFont: height=%d width=%d weight=%d face='%s'", o.height, o.avg_width, (int)rd32(lf + 16), name.c_str());
    }
    return add(o);
}

uint32_t Gdi::stock(uint32_t index) {
    const uint32_t h = kStock | index;
    if (objects_.count(h)) return h;
    static const uint32_t gray[] = {0xFFFFFF, 0xC0C0C0, 0x808080, 0x404040, 0};
    Object o{Object::BRUSH};
    if (index < 5) o.color = gray[index];
    else if (index == 5) o.style = 1; // NULL_BRUSH
    else if (index <= 8) { o.type = Object::PEN; o.color = index == 6 ? 0xFFFFFF : 0; o.style = index == 8 ? 5 : 0; }
    else { o.type = Object::FONT; o.height = 16; }
    objects_[h] = o;
    return h;
}

uint32_t Gdi::select(uint32_t hdc, uint32_t obj) {
    Dc* d = dc(hdc);
    auto it = objects_.find(obj);
    if (!d || it == objects_.end()) return 0;
    uint32_t* slot = nullptr;
    uint32_t def = 0;
    switch (it->second.type) {
        case Object::BITMAP:
            if (!d->memory) return 0;
            slot = &d->bitmap;
            // A new memory DC holds a 1x1 bitmap, which programs put back when they finish
            if (!d->bitmap) {
                static constexpr uint32_t kDefault = kStock | 0xFF;
                if (!objects_.count(kDefault)) {
                    Object o{Object::BITMAP};
                    o.bmp.w = o.bmp.h = 1;
                    o.bmp.px.assign(1, 0xFF000000);
                    objects_[kDefault] = std::move(o);
                }
                def = kDefault;
            }
            break;
        case Object::PEN: slot = &d->pen; def = stock(7); break;
        case Object::BRUSH: slot = &d->brush; def = stock(0); break;
        case Object::FONT: slot = &d->font; def = stock(13); break;
        case Object::REGION: return 0;
    }
    const uint32_t old = *slot ? *slot : def;
    *slot = obj;
    return old;
}

uint32_t Gdi::objectBits(uint32_t obj) {
    Object* o = object(obj, Object::BITMAP);
    return o ? o->bmp.guest : 0;
}

bool Gdi::deleteObject(uint32_t obj) {
    return !(obj & kStock) && objects_.erase(obj);
}

// BITMAP, followed by the rest of DIBSECTION if there is room
uint32_t Gdi::describe(uint32_t obj, uint32_t size, uint8_t* out) {
    Object* o = object(obj, Object::BITMAP);
    if (!o) return 0;
    const Bitmap& b = o->bmp;
    const int stride = b.guest ? b.stride : b.w * 4;
    uint32_t v[21] = {0, (uint32_t)b.w, (uint32_t)b.h, (uint32_t)stride, 1u | (uint32_t)b.bpp << 16, b.guest,
                      40, (uint32_t)b.w, (uint32_t)b.h, 1u | (uint32_t)b.bpp << 16, b.bpp == 16 ? 3u : 0u,
                      (uint32_t)(stride * b.h), 0, 0, 0, 0, b.rm, b.gm, b.bm, 0, 0};
    const uint32_t n = std::min<uint32_t>(size, b.guest ? 84 : 24);
    if (out) memcpy(out, v, n);
    return out ? n : (b.guest ? 84 : 24);
}

uint32_t Gdi::setTextColor(uint32_t h, uint32_t c) {
    Dc* d = dc(h);
    return d ? std::exchange(d->text, c) : 0xFFFFFFFF;
}
uint32_t Gdi::setBkColor(uint32_t h, uint32_t c) {
    Dc* d = dc(h);
    return d ? std::exchange(d->bk, c) : 0xFFFFFFFF;
}
uint32_t Gdi::setBkMode(uint32_t h, uint32_t m) {
    Dc* d = dc(h);
    return d ? std::exchange(d->bk_mode, m) : 0;
}

// --- Pixels ---

bool Gdi::target(uint32_t h, Target& t) {
    Dc* d = dc(h);
    if (!d) return false;
    if (d->memory) {
        Object* o = object(d->bitmap, Object::BITMAP);
        if (!o) return false;
        t.bmp = &o->bmp;
        t.clip = {{0, 0, t.bmp->w, t.bmp->h}};
        return true;
    }
    if (!d->hwnd) t.clip = {{0, 0, kW, kH}};
    else t.clip = window_clip_(d->hwnd, t.ox, t.oy);
    return true;
}

// x, y: pixels of the bitmap or screen, already clipped
void Gdi::load(const Target& t, int x, int y, int n, uint32_t* out) {
    if (!t.bmp) { memcpy(out, &screen_[y * kW + x], n * 4); return; }
    const Bitmap& b = *t.bmp;
    if (!b.guest) { memcpy(out, &b.px[(size_t)y * b.w + x], n * 4); return; }
    const uint8_t* row = ptr_(b.guest) + (size_t)(b.top_down ? y : b.h - 1 - y) * b.stride;
    switch (b.bpp) {
        case 32:
            for (int i = 0; i < n; i++) out[i] = rd32(row + (x + i) * 4);
            break;
        case 24:
            for (int i = 0; i < n; i++) {
                const uint8_t* p = row + (x + i) * 3;
                out[i] = 0xFF000000 | p[2] << 16 | p[1] << 8 | p[0];
            }
            break;
        case 16:
            for (int i = 0; i < n; i++) {
                const uint32_t v = row[(x + i) * 2] | row[(x + i) * 2 + 1] << 8;
                out[i] = 0xFF000000 | expand(v, b.rm) << 16 | expand(v, b.gm) << 8 | expand(v, b.bm);
            }
            break;
        default: // palette
            for (int i = 0; i < n; i++) {
                const int bit = (x + i) * b.bpp;
                out[i] = b.px[row[bit / 8] >> (8 - b.bpp - bit % 8) & ((1 << b.bpp) - 1)];
            }
    }
}

void Gdi::store(const Target& t, int x, int y, int n, const uint32_t* in) {
    if (!t.bmp) { memcpy(&screen_[y * kW + x], in, n * 4); return; }
    Bitmap& b = *t.bmp;
    if (!b.guest) { memcpy(&b.px[(size_t)y * b.w + x], in, n * 4); return; }
    uint8_t* row = ptr_(b.guest) + (size_t)(b.top_down ? y : b.h - 1 - y) * b.stride;
    for (int i = 0; i < n; i++) {
        const uint32_t c = in[i];
        if (b.bpp == 32) memcpy(row + (x + i) * 4, &c, 4);
        else if (b.bpp == 24) memcpy(row + (x + i) * 3, &c, 3);
        else if (b.bpp == 16) {
            const uint32_t v = reduce(c >> 16 & 0xFF, b.rm) | reduce(c >> 8 & 0xFF, b.gm) | reduce(c & 0xFF, b.bm);
            row[(x + i) * 2] = (uint8_t)v;
            row[(x + i) * 2 + 1] = (uint8_t)(v >> 8);
        }
    }
}

void Gdi::rows(const Target& t, int x, int y, int w, int h, const std::function<void(uint32_t*, int, int, int)>& op) {
    std::unique_lock<std::mutex> lk(screen_mutex_, std::defer_lock);
    if (!t.bmp) lk.lock();
    x += t.ox; y += t.oy;
    std::vector<uint32_t> px;
    for (const GdiRect& c : t.clip) {
        const int l = std::max(x, c.l), r = std::min(x + w, c.r);
        const int top = std::max(y, c.t), bottom = std::min(y + h, c.b);
        if (l >= r) continue;
        px.resize(r - l);
        for (int py = top; py < bottom; py++) {
            load(t, l, py, r - l, px.data());
            op(px.data(), l - x, py - y, r - l);
            store(t, l, py, r - l, px.data());
            if (!t.bmp) dirty_ = true;
        }
    }
}

// Copy a source rectangle, scaled to dw x dh. Pixels outside the source are black.
std::vector<uint32_t> Gdi::grab(const Target& t, int x, int y, int w, int h, int dw, int dh) {
    std::vector<uint32_t> out((size_t)dw * dh, 0xFF000000);
    std::unique_lock<std::mutex> lk(screen_mutex_, std::defer_lock);
    if (!t.bmp) lk.lock();
    const int bw = t.bmp ? t.bmp->w : kW, bh = t.bmp ? t.bmp->h : kH;
    x += t.ox; y += t.oy;
    std::vector<uint32_t> row(bw);
    int loaded = -1;
    for (int dy = 0; dy < dh; dy++) {
        const int sy = y + (int)((int64_t)dy * h / dh);
        if (sy < 0 || sy >= bh) continue;
        if (sy != loaded) { load(t, 0, sy, bw, row.data()); loaded = sy; }
        uint32_t* d = &out[(size_t)dy * dw];
        if (w == dw) {
            const int from = std::max(0, -x), to = std::min(dw, bw - x);
            if (from < to) memcpy(d + from, &row[x + from], (size_t)(to - from) * 4);
        } else {
            for (int dx = 0; dx < dw; dx++) {
                const int sx = x + (int)((int64_t)dx * w / dw);
                if (sx >= 0 && sx < bw) d[dx] = row[sx];
            }
        }
    }
    return out;
}

void Gdi::fill(const Target& t, GdiRect r, uint32_t argb) {
    rows(t, r.l, r.t, r.r - r.l, r.b - r.t, [=](uint32_t* d, int, int, int n) { std::fill_n(d, n, argb); });
}

bool Gdi::rectangle(uint32_t h, GdiRect r) {
    Target t;
    if (!target(h, t)) return false;
    Dc* d = dc(h);
    Object* b = object(d->brush ? d->brush : stock(0), Object::BRUSH);
    Object* p = object(d->pen ? d->pen : stock(7), Object::PEN);
    if (b && b->style != 1) fill(t, r, fromRef(b->color));
    if (p && p->style != 5) {
        const uint32_t c = fromRef(p->color);
        const int w = (int)p->width;
        fill(t, {r.l, r.t, r.r, std::min(r.b, r.t + w)}, c);
        fill(t, {r.l, std::max(r.t, r.b - w), r.r, r.b}, c);
        fill(t, {r.l, r.t, std::min(r.r, r.l + w), r.b}, c);
        fill(t, {std::max(r.l, r.r - w), r.t, r.r, r.b}, c);
    }
    return true;
}

static uint32_t applyRop(uint8_t rop, uint32_t d, uint32_t s, uint32_t p) {
    uint32_t out = 0;
    for (int i = 0; i < 8; i++)
        if (rop >> i & 1) out |= (i & 1 ? d : ~d) & (i & 2 ? s : ~s) & (i & 4 ? p : ~p);
    return out | 0xFF000000;
}

bool Gdi::bitBlt(uint32_t dst, int x, int y, int w, int h, uint32_t src, int sx, int sy, uint32_t rop) {
    Target t, s;
    if (!target(dst, t) || w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    const uint8_t code = rop >> 16;
    const bool uses_src = ((code >> 2) ^ code) & 0x33;
    std::vector<uint32_t> px;
    if (uses_src) {
        if (!target(src, s)) return false;
        px = grab(s, sx, sy, w, h, w, h);
    }
    if (code == 0xCC) {
        rows(t, x, y, w, h, [&](uint32_t* d, int rx, int ry, int n) {
            const uint32_t* p = &px[(size_t)ry * w + rx];
            for (int i = 0; i < n; i++) d[i] = p[i] | 0xFF000000;
        });
        return true;
    }
    Dc* dc_ = dc(dst);
    Object* b = object(dc_->brush ? dc_->brush : stock(0), Object::BRUSH);
    const uint32_t pat = b ? fromRef(b->color) : 0;
    rows(t, x, y, w, h, [&](uint32_t* d, int rx, int ry, int n) {
        for (int i = 0; i < n; i++) d[i] = applyRop(code, d[i], uses_src ? px[(size_t)ry * w + rx + i] : 0, pat);
    });
    return true;
}

// blend: BlendOp, BlendFlags, SourceConstantAlpha, AlphaFormat
bool Gdi::alphaBlend(uint32_t dst, int x, int y, int w, int h, uint32_t src, int sx, int sy, int sw, int sh, uint32_t blend) {
    Target t, s;
    if (!target(dst, t) || !target(src, s) || w <= 0 || h <= 0 || sw <= 0 || sh <= 0 || w > 8192 || h > 8192) return false;
    const uint32_t constant = blend >> 16 & 0xFF;
    const bool per_pixel = (blend >> 24 & 1) && s.bmp && s.bmp->guest && s.bmp->bpp == 32;
    const auto px = grab(s, sx, sy, sw, sh, w, h);
    rows(t, x, y, w, h, [&](uint32_t* d, int rx, int ry, int n) {
        const uint32_t* p = &px[(size_t)ry * w + rx];
        for (int i = 0; i < n; i++) {
            if (!per_pixel) { d[i] = mix(d[i], p[i], constant); continue; }
            const uint32_t a = (p[i] >> 24) * constant / 255;
            uint32_t out = 0xFF000000;
            for (int k = 0; k < 24; k += 8) // source colours are premultiplied
                out |= std::min(255u, (p[i] >> k & 0xFF) * constant / 255 + (d[i] >> k & 0xFF) * (255 - a) / 255) << k;
            d[i] = out;
        }
    });
    return true;
}

bool Gdi::transparentImage(uint32_t dst, int x, int y, int w, int h, uint32_t src, int sx, int sy, int sw, int sh, uint32_t key) {
    Target t, s;
    if (!target(dst, t) || w <= 0 || h <= 0 || sw <= 0 || sh <= 0 || w > 8192 || h > 8192) return false;
    if (Object* o = object(src, Object::BITMAP)) s.bmp = &o->bmp;
    else if (!target(src, s)) return false;
    const auto px = grab(s, sx, sy, sw, sh, w, h);
    const uint32_t k = to565(fromRef(key)); // the original display has 16-bit colour
    rows(t, x, y, w, h, [&](uint32_t* d, int rx, int ry, int n) {
        const uint32_t* p = &px[(size_t)ry * w + rx];
        for (int i = 0; i < n; i++) if (to565(p[i]) != k) d[i] = p[i] | 0xFF000000;
    });
    return true;
}

int Gdi::setDiBits(uint32_t dst, int x, int y, int w, int h, int sx, int sy, uint32_t start, uint32_t lines, uint32_t bits, uint32_t bmi, bool pal) {
    Target t, s;
    Bitmap b;
    if (!bits || !bmi || !target(dst, t) || !parseDib(ptr_(bmi), pal, b) || w <= 0 || h <= 0 || w > 8192 || h > 8192) return 0;
    if (start != 0 || lines < (uint32_t)b.h) b.h = (int)std::min(lines, (uint32_t)b.h);
    b.guest = bits;
    s.bmp = &b;
    const auto px = grab(s, sx, b.h - sy - h, w, h, w, h); // sy counts from the lower edge
    rows(t, x, y, w, h, [&](uint32_t* d, int rx, int ry, int n) {
        const uint32_t* p = &px[(size_t)ry * w + rx];
        for (int i = 0; i < n; i++) d[i] = p[i] | 0xFF000000;
    });
    return (int)lines;
}

// --- Text ---

Gdi::Face* Gdi::face() {
    if (face_tried_) return face_.get();
    face_tried_ = true;
    for (const auto& path : font_paths_) {
        const int fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) continue;
        struct stat st;
        void* p = MAP_FAILED;
        if (fstat(fd, &st) == 0 && st.st_size > 1024) p = mmap(nullptr, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (p == MAP_FAILED) continue;
        auto f = std::make_shared<Face>();
        const auto* data = (const uint8_t*)p;
        const int off = stbtt_GetFontOffsetForIndex(data, 0);
        int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
        // Needs outlines for Hangul
        if (off >= 0 && stbtt_InitFont(&f->info, data, off) && stbtt_FindGlyphIndex(&f->info, 0xAC00) &&
            stbtt_GetCodepointBox(&f->info, 0xAC00, &x0, &y0, &x1, &y1) && x1 > x0) {
            int gap, lsb, total = 0;
            stbtt_GetFontVMetrics(&f->info, &f->ascent, &f->descent, &gap);
            for (int c = 'a'; c <= 'z'; c++) { int adv; stbtt_GetCodepointHMetrics(&f->info, c, &adv, &lsb); total += adv; }
            f->avg = std::max(1, total / 26);
            face_ = f;
            LOGI("Font: %s", path.c_str());
            return f.get();
        }
        LOGI("Font not usable: %s", path.c_str());
        munmap(p, st.st_size);
    }
    LOGI("No Korean font found, text is not drawn");
    return nullptr;
}

Gdi::Metrics Gdi::metrics(uint32_t h) {
    Dc* d = dc(h);
    Object* o = object(d && d->font ? d->font : stock(13), Object::FONT);
    const int height = o && o->height ? o->height : 16;
    Metrics m{1, 1, height < 0 ? -height : height * 4 / 5, 0, 8, o && o->bold, o && o->italic};
    Face* f = face();
    if (!f) { m.descent = std::abs(height) / 5; return m; }
    // Positive heights include ascent and descent, negative ones are the em size
    m.sy = height > 0 ? (float)height / (float)(f->ascent - f->descent) : stbtt_ScaleForMappingEmToPixels(&f->info, (float)-height);
    m.sx = o && o->avg_width ? (float)std::abs(o->avg_width) / (float)f->avg : m.sy;
    m.ascent = (int)lroundf(f->ascent * m.sy);
    m.descent = (int)lroundf(-f->descent * m.sy);
    m.avg = std::max(1, (int)lroundf(f->avg * m.sx));
    return m;
}

// The search DLL returns an unfinished syllable as a conjoining jamo (U+1100...), which many fonts
// lack or draw off its place. Use the jamo that stands alone.
static uint32_t standaloneJamo(uint32_t ch) {
    static constexpr char16_t kLead[] = u"ㄱㄲㄴㄷㄸㄹㅁㅂㅃㅅㅆㅇㅈㅉㅊㅋㅌㅍㅎ";
    static constexpr char16_t kTail[] = u"ㄱㄲㄳㄴㄵㄶㄷㄹㄺㄻㄼㄽㄾㄿㅀㅁㅂㅄㅅㅆㅇㅈㅊㅋㅌㅍㅎ";
    if (ch >= 0x1100 && ch <= 0x1112) return kLead[ch - 0x1100];
    if (ch >= 0x1161 && ch <= 0x1175) return ch - 0x1161 + 0x314F;
    if (ch >= 0x11A8 && ch <= 0x11C2) return kTail[ch - 0x11A8];
    return ch;
}

const Gdi::Glyph& Gdi::glyph(const Metrics& m, uint32_t ch) {
    ch = standaloneJamo(ch);
    const auto key = std::make_tuple((int)(m.sx * 65536), (int)(m.sy * 65536), (int)m.bold | m.italic << 1, ch);
    auto it = glyphs_.find(key);
    if (it != glyphs_.end()) return it->second;
    if (glyphs_.size() > 4000) glyphs_.clear();
    Glyph g;
    if (Face* f = face()) {
        const int idx = stbtt_FindGlyphIndex(&f->info, (int)ch);
        int adv, lsb;
        stbtt_GetGlyphHMetrics(&f->info, idx, &adv, &lsb);
        g.advance = roundf(adv * m.sx);
        uint8_t* bits = stbtt_GetGlyphBitmap(&f->info, m.sx, m.sy, idx, &g.w, &g.h, &g.x, &g.y);
        if (bits) {
            const int extra = (m.bold ? 1 : 0) + (m.italic ? g.h / 5 : 0);
            g.a.assign((size_t)(g.w + extra) * g.h, 0);
            for (int y = 0; y < g.h; y++)
                for (int x = 0; x < g.w; x++) {
                    const uint8_t v = bits[y * g.w + x];
                    uint8_t* o = &g.a[(size_t)y * (g.w + extra) + x + (m.italic ? (g.h - 1 - y) / 5 : 0)];
                    o[0] = std::max(o[0], v);
                    if (m.bold) o[1] = std::max(o[1], v);
                }
            g.w += extra;
            stbtt_FreeBitmap(bits, nullptr);
        }
    } else {
        g.advance = (float)(ch < 128 ? m.avg : m.avg * 2);
    }
    return glyphs_[key] = std::move(g);
}

int Gdi::measure(const Metrics& m, const char16_t* s, int n) {
    int w = 0;
    for (int i = 0; i < n; i++) w += (int)glyph(m, s[i]).advance;
    return w;
}

void Gdi::drawRun(const Target& t, const Metrics& m, int x, int y, const char16_t* s, int n, uint32_t argb, const int32_t* dx, const GdiRect* clip) {
    Target c = t;
    if (clip) {
        for (auto& r : c.clip) {
            r.l = std::max(r.l, clip->l + t.ox); r.t = std::max(r.t, clip->t + t.oy);
            r.r = std::min(r.r, clip->r + t.ox); r.b = std::min(r.b, clip->b + t.oy);
        }
    }
    for (int i = 0; i < n; i++) {
        const Glyph& g = glyph(m, s[i]);
        if (g.w && s[i] >= 32)
            rows(c, x + g.x, y + m.ascent + g.y, g.w, g.h, [&](uint32_t* d, int rx, int ry, int cnt) {
                const uint8_t* a = &g.a[(size_t)ry * g.w + rx];
                for (int k = 0; k < cnt; k++) if (a[k]) d[k] = mix(d[k], argb, a[k]);
            });
        x += dx ? dx[i] : (int)g.advance;
    }
}

int Gdi::drawText(uint32_t h, const char16_t* s, int n, GdiRect* r, uint32_t flags) {
    enum { CENTER = 1, RIGHT = 2, VCENTER = 4, BOTTOM = 8, WORDBREAK = 0x10, SINGLE = 0x20, NOCLIP = 0x100,
           CALCRECT = 0x400, NOPREFIX = 0x800, ELLIPSIS = 0x8000 | 0x40000 };
    Dc* d = dc(h);
    if (!d || !s || !r) return 0;
    if (n < 0) for (n = 0; s[n]; n++) {}
    std::u16string text;
    for (int i = 0; i < n && s[i]; i++) {
        if (s[i] == '&' && !(flags & NOPREFIX)) { if (i + 1 >= n || s[i + 1] != '&') continue; i++; }
        text += s[i];
    }
    const Metrics m = metrics(h);
    const int line_h = std::max(1, m.ascent + m.descent), width = r->r - r->l;
    std::vector<std::u16string> lines(1);
    for (size_t i = 0; i < text.size(); i++) {
        const char16_t c = text[i];
        if (flags & SINGLE) { if (c != '\r' && c != '\n') lines.back() += c; continue; }
        if (c == '\r') { if (i + 1 < text.size() && text[i + 1] == '\n') i++; lines.emplace_back(); continue; }
        if (c == '\n') { lines.emplace_back(); continue; }
        std::u16string& cur = lines.back();
        cur += c;
        if ((flags & WORDBREAK) && width > 0 && cur.size() > 1 && measure(m, cur.data(), (int)cur.size()) > width) {
            // Break after the last space, or between two characters where there is none
            const size_t sp = cur.rfind(u' ', cur.size() - 2);
            const size_t cut = c == ' ' ? cur.size() - 1 : sp != std::u16string::npos && sp > 0 ? sp + 1 : cur.size() - 1;
            std::u16string rest = c == ' ' ? std::u16string() : cur.substr(cut);
            cur.resize(cut);
            lines.push_back(std::move(rest));
        }
    }
    const int total = line_h * (int)lines.size();
    if (flags & CALCRECT) {
        int w = 0;
        for (auto& l : lines) w = std::max(w, measure(m, l.data(), (int)l.size()));
        r->r = r->l + w;
        r->b = r->t + total;
        return total;
    }
    Target t;
    if (!target(h, t)) return 0;
    int y = r->t;
    if (flags & SINGLE) {
        if (flags & VCENTER) y = r->t + (r->b - r->t - line_h) / 2;
        else if (flags & BOTTOM) y = r->b - line_h;
    }
    for (auto& l : lines) {
        int w = measure(m, l.data(), (int)l.size());
        if ((flags & ELLIPSIS) && w > width) {
            const int dots = measure(m, u"...", 3);
            while (!l.empty() && w + dots > width) { l.pop_back(); w = measure(m, l.data(), (int)l.size()); }
            l += u"...";
            w += dots;
        }
        const int x = flags & CENTER ? r->l + (width - w) / 2 : flags & RIGHT ? r->r - w : r->l;
        if (d->bk_mode == 2) fill(t, {x, y, x + w, y + line_h}, fromRef(d->bk));
        drawRun(t, m, x, y, l.data(), (int)l.size(), fromRef(d->text), nullptr, flags & NOCLIP ? nullptr : r);
        y += line_h;
    }
    return total;
}

bool Gdi::textOut(uint32_t h, int x, int y, uint32_t options, const GdiRect* r, const char16_t* s, int n, const int32_t* dx) {
    Target t;
    if (!target(h, t)) return false;
    Dc* d = dc(h);
    if ((options & 2 /*ETO_OPAQUE*/) && r) fill(t, *r, fromRef(d->bk));
    if (!s || n <= 0) return true;
    const Metrics m = metrics(h);
    if (d->bk_mode == 2 && !(options & 2)) fill(t, {x, y, x + measure(m, s, n), y + m.ascent + m.descent}, fromRef(d->bk));
    drawRun(t, m, x, y, s, n, fromRef(d->text), dx, (options & 4 /*ETO_CLIPPED*/) ? r : nullptr);
    return true;
}

void Gdi::textExtent(uint32_t h, const char16_t* s, int n, int max, int32_t* fit, int32_t* dx, int32_t* size) {
    const Metrics m = metrics(h);
    int w = 0, fits = 0;
    for (int i = 0; i < n; i++) {
        w += (int)glyph(m, s[i]).advance;
        if (dx) dx[i] = w;
        if (w <= max) fits = i + 1;
    }
    if (fit) *fit = fits;
    if (size) { size[0] = w; size[1] = m.ascent + m.descent; }
}

void Gdi::textMetrics(uint32_t h, uint8_t* out) {
    const Metrics m = metrics(h);
    Dc* d = dc(h);
    Object* o = object(d && d->font ? d->font : stock(13), Object::FONT);
    const int height = m.ascent + m.descent, em = o && o->height < 0 ? -o->height : height;
    const int32_t v[11] = {height, m.ascent, m.descent, height - em, 0, m.avg, height, m.bold ? 700 : 400, 0, 96, 96};
    memcpy(out, v, 44);
    const uint16_t chars[4] = {0x20, 0xFFFD, 0x3F, 0x20};
    memcpy(out + 44, chars, 8);
    const uint8_t rest[5] = {m.italic, 0, 0, 0x27, 129 /*HANGEUL_CHARSET*/};
    memcpy(out + 52, rest, 5);
}

// --- Screen ---

void Gdi::clearScreen(GdiRect r) {
    Target t;
    t.clip = {{0, 0, kW, kH}};
    fill(t, r, kKey);
}

bool Gdi::takeDirty() {
    std::lock_guard<std::mutex> lk(screen_mutex_);
    return std::exchange(dirty_, false);
}

// gl holds its bottom row first
void Gdi::compose(const uint8_t* gl, uint8_t* out) {
    // Same as comparing to565(), in a form the compiler turns into vector code
    static constexpr uint32_t k565 = 0xF8FCF8, key = kKey & k565;
    static const std::vector<uint32_t> black(kW);
    auto* dst = reinterpret_cast<uint32_t*>(out);
    std::lock_guard<std::mutex> lk(screen_mutex_);
    for (int y = 0; y < kH; y++, dst += kW) {
        const uint32_t* ui = &screen_[y * kW];
        const uint32_t* map = gl ? reinterpret_cast<const uint32_t*>(gl) + (kH - 1 - y) * kW : black.data();
        for (int x = 0; x < kW; x++) {
            const uint32_t c = ui[x];
            const uint32_t rgba = (c >> 16 & 0xFF) | (c & 0xFF00) | (c & 0xFF) << 16;
            dst[x] = ((c & k565) == key ? map[x] : rgba) | 0xFF000000;
        }
    }
}

std::string Gdi::describeDc(uint32_t h) {
    char b[80];
    Dc* d = dc(h);
    if (!d) snprintf(b, sizeof b, "%X:none", h);
    else if (!d->memory) snprintf(b, sizeof b, "%X:window %X", h, d->hwnd);
    else if (Object* o = object(d->bitmap, Object::BITMAP))
        snprintf(b, sizeof b, "%X:%s %dx%dx%d", h, o->bmp.guest ? "dib" : "bitmap", o->bmp.w, o->bmp.h, o->bmp.bpp);
    else snprintf(b, sizeof b, "%X:no bitmap", h);
    return b;
}

// --- API ---

#define GPTR(addr) (emu_.getMemPtr((uint32_t)(addr)))

// Screen area of a window without the parts covered by other top-level windows
std::vector<GdiRect> WinCEApi::windowRegion(uint32_t hwnd, int32_t& ox, int32_t& oy) {
    windowOrigin(hwnd, ox, oy);
    if (!windowShown(hwnd)) return {};
    GdiRect r{0, 0, Gdi::kW, Gdi::kH};
    uint32_t root = hwnd;
    for (uint32_t h = hwnd; Window* w = window(h); h = w->parent) {
        int32_t x, y;
        windowOrigin(h, x, y);
        r = {std::max(r.l, x), std::max(r.t, y), std::min(r.r, x + w->w), std::min(r.b, y + w->h)};
        root = h;
    }
    std::vector<GdiRect> out;
    if (r.l < r.r && r.t < r.b) out.push_back(r);
    const uint32_t z = window(root)->z;
    for (auto& [h, w] : windows_) {
        if (w.parent || h == root || w.z <= z || !(w.style & 0x10000000)) continue;
        const GdiRect c{w.x, w.y, w.x + w.w, w.y + w.h};
        std::vector<GdiRect> next;
        for (const GdiRect& p : out) {
            const GdiRect i{std::max(p.l, c.l), std::max(p.t, c.t), std::min(p.r, c.r), std::min(p.b, c.b)};
            if (i.l >= i.r || i.t >= i.b) { next.push_back(p); continue; }
            for (const GdiRect& q : {GdiRect{p.l, p.t, p.r, i.t}, GdiRect{p.l, i.b, p.r, p.b},
                                     GdiRect{p.l, i.t, i.l, i.b}, GdiRect{i.r, i.t, p.r, i.b}})
                if (q.l < q.r && q.t < q.b) next.push_back(q);
        }
        out = std::move(next);
    }
    return out;
}

void WinCEApi::registerGdi() {
    auto& L = loader_;
    gdi_ = std::make_unique<Gdi>([this](uint32_t a) { return GPTR(a); },
                                 [this](uint32_t h, int32_t& x, int32_t& y) { return windowRegion(h, x, y); });
    gdi_->addFont(vfs_.resolve("\\DiskA2\\map\\image\\egl_data\\hdb_a.ttf"));
    for (const char* f : {"NotoSansCJK-Regular.ttc", "NotoSansKR-Regular.otf", "SECCJK-Regular.ttc", "NanumGothic.ttf",
                          "DroidSansFallback.ttf"})
        gdi_->addFont(std::string("/system/fonts/") + f);

    auto api = [&](const char* name, std::function<uint32_t(uint32_t*)> f) {
        L.registerApi("coredll.dll", name, [f = std::move(f)](uint32_t* a, int) { return f(a); });
    };
    // Describe the first drawing calls in the log
    auto log = [this](const char* name, uint32_t* a, uint32_t src, uint32_t extra) {
        static int count = 0;
        if (++count <= 80 || count % 5000 == 0)
            LOGI("#%d %s -> %s at %d,%d %dx%d from %s (0x%X)", count, name, gdi_->describeDc(a[0]).c_str(), (int)a[1],
                 (int)a[2], (int)a[3], (int)a[4], gdi_->describeDc(src).c_str(), extra);
    };

    api("GetDC", [this](uint32_t* a) { return gdi_->windowDc(a[0]); });
    api("GetWindowDC", [this](uint32_t* a) { return gdi_->windowDc(a[0]); });
    api("ReleaseDC", [this](uint32_t* a) { gdi_->deleteDc(a[1]); return TRUE_VAL; });
    api("CreateCompatibleDC", [this](uint32_t*) { return gdi_->memoryDc(); });
    api("CreateDCW", [this](uint32_t*) { return gdi_->windowDc(0); });
    api("DeleteDC", [this](uint32_t* a) { gdi_->deleteDc(a[0]); return TRUE_VAL; });
    // PAINTSTRUCT: hdc, fErase, rcPaint, fRestore, fIncUpdate, rgbReserved[32]
    api("BeginPaint", [this](uint32_t* a) -> uint32_t {
        Window* w = window(a[0]);
        if (!w || !a[1]) return 0;
        w->dirty = false;
        auto* ps = (uint32_t*)GPTR(a[1]);
        memset(ps, 0, 64);
        ps[4] = w->w;
        ps[5] = w->h;
        return ps[0] = gdi_->windowDc(a[0]);
    });
    api("EndPaint", [this](uint32_t* a) {
        if (a[1]) gdi_->deleteDc(*(uint32_t*)GPTR(a[1]));
        return TRUE_VAL;
    });

    api("CreateCompatibleBitmap", [this](uint32_t* a) { return gdi_->compatibleBitmap((int)a[1], (int)a[2]); });
    api("CreateDIBSection", [this](uint32_t* a) -> uint32_t {
        if (a[3]) *(uint32_t*)GPTR(a[3]) = 0;
        if (!a[1]) return 0;
        const uint8_t* bmi = GPTR(a[1]);
        const uint32_t size = Gdi::dibBytes(bmi), bits = size ? emu_.guestAlloc(size) : 0;
        const uint32_t h = bits ? gdi_->dibSection(a[1], bits, a[2] == 1) : 0;
        static int logged = 0;
        if (logged++ < 20 || !h) {
            const auto* v = (const uint32_t*)bmi;
            LOGI("CreateDIBSection: %dx%d bpp=%d compression=%u -> %X", (int)v[1], (int)v[2], v[3] >> 16, v[4], h);
        }
        if (!h) { if (bits) emu_.guestFree(bits); return 0; }
        memset(GPTR(bits), 0, size);
        if (a[3]) *(uint32_t*)GPTR(a[3]) = bits;
        return h;
    });
    api("DeleteObject", [this](uint32_t* a) -> uint32_t {
        const uint32_t bits = gdi_->objectBits(a[0]);
        const bool ok = gdi_->deleteObject(a[0]);
        if (ok && bits) emu_.guestFree(bits);
        return ok;
    });
    api("SelectObject", [this](uint32_t* a) { return gdi_->select(a[0], a[1]); });
    api("GetStockObject", [this](uint32_t* a) { return gdi_->stock(a[0]); });
    api("GetObjectW", [this](uint32_t* a) { return gdi_->describe(a[0], a[1], a[2] ? GPTR(a[2]) : nullptr); });
    api("CreatePen", [this](uint32_t* a) { return gdi_->pen(a[0], a[1], a[2]); });
    api("CreateSolidBrush", [this](uint32_t* a) { return gdi_->brush(a[0]); });
    api("CreateFontIndirectW", [this](uint32_t* a) { return a[0] ? gdi_->font(GPTR(a[0])) : 0; });
    api("CreateRectRgn", [this](uint32_t* a) {
        return gdi_->region({(int32_t)a[0], (int32_t)a[1], (int32_t)a[2], (int32_t)a[3]});
    });
    // The program ignores touches on windows that this reports to be under its zoom bar
    api("RectInRegion", [this](uint32_t* a) -> uint32_t {
        return a[1] && gdi_->rectInRegion(a[0], *(const GdiRect*)GPTR(a[1]));
    });
    api("SetTextColor", [this](uint32_t* a) { return gdi_->setTextColor(a[0], a[1]); });
    api("SetBkColor", [this](uint32_t* a) { return gdi_->setBkColor(a[0], a[1]); });
    api("SetBkMode", [this](uint32_t* a) { return gdi_->setBkMode(a[0], a[1]); });

    api("Rectangle", [this](uint32_t* a) -> uint32_t {
        return gdi_->rectangle(a[0], {(int32_t)a[1], (int32_t)a[2], (int32_t)a[3], (int32_t)a[4]});
    });
    api("BitBlt", [this, log](uint32_t* a) -> uint32_t {
        log("BitBlt", a, a[5], a[8]);
        return gdi_->bitBlt(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8]);
    });
    api("AlphaBlend", [this, log](uint32_t* a) -> uint32_t {
        log("AlphaBlend", a, a[5], a[10]);
        return gdi_->alphaBlend(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]);
    });
    api("TransparentImage", [this, log](uint32_t* a) -> uint32_t {
        log("TransparentImage", a, a[5], a[10]);
        return gdi_->transparentImage(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10]);
    });
    api("SetDIBitsToDevice", [this, log](uint32_t* a) -> uint32_t {
        log("SetDIBitsToDevice", a, 0, a[9]);
        return gdi_->setDiBits(a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11] == 1);
    });

    api("DrawTextW", [this](uint32_t* a) -> uint32_t {
        if (!a[1] || !a[3]) return 0;
        return gdi_->drawText(a[0], (const char16_t*)GPTR(a[1]), (int)a[2], (GdiRect*)GPTR(a[3]), a[4]);
    });
    api("ExtTextOutW", [this](uint32_t* a) -> uint32_t {
        return gdi_->textOut(a[0], a[1], a[2], a[3], a[4] ? (const GdiRect*)GPTR(a[4]) : nullptr,
                             a[5] ? (const char16_t*)GPTR(a[5]) : nullptr, (int)a[6],
                             a[7] ? (const int32_t*)GPTR(a[7]) : nullptr);
    });
    // hdc, string, length, max extent, fit, dx, size
    api("GetTextExtentExPointW", [this](uint32_t* a) -> uint32_t {
        auto p = [this](uint32_t v) { return v ? (int32_t*)GPTR(v) : nullptr; };
        if (!a[1]) return FALSE_VAL;
        gdi_->textExtent(a[0], (const char16_t*)GPTR(a[1]), (int)a[2], a[4] ? (int)a[3] : INT32_MAX, p(a[4]), p(a[5]), p(a[6]));
        return TRUE_VAL;
    });
    api("GetTextMetricsW", [this](uint32_t* a) -> uint32_t {
        if (!a[1]) return FALSE_VAL;
        gdi_->textMetrics(a[0], GPTR(a[1]));
        return TRUE_VAL;
    });
    L.registerApi("coredll.dll", "GetSystemMetrics", [](uint32_t* a, int) -> uint32_t {
        return a[0] == 0 ? Gdi::kW : a[0] == 1 ? Gdi::kH : 0;
    });
}
