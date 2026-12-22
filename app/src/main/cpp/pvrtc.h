#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

// Software PVRTC1 decoder: only PowerVR GPUs support this format natively.
namespace pvrtc {

struct Color { int r, g, b, a; };

inline Color colorA(uint32_t c) {
    if (c & 0x8000)
        return {int(c >> 10 & 31), int(c >> 5 & 31), int((c & 0x1e) | (c & 0x1e) >> 4), 15};
    int r = c >> 8 & 15, g = c >> 4 & 15, b = c >> 1 & 7;
    return {r << 1 | r >> 3, g << 1 | g >> 3, b << 2 | b >> 1, int(c >> 12 & 7) << 1};
}

inline Color colorB(uint32_t c) {
    c >>= 16;
    if (c & 0x8000)
        return {int(c >> 10 & 31), int(c >> 5 & 31), int(c & 31), 15};
    int r = c >> 8 & 15, g = c >> 4 & 15, b = c & 15;
    return {r << 1 | r >> 3, g << 1 | g >> 3, b << 1 | b >> 3, int(c >> 12 & 7) << 1};
}

inline uint32_t twiddle(uint32_t x, uint32_t y, uint32_t bw, uint32_t bh) {
    uint32_t out = 0, shift = 0, m = std::min(bw, bh), bit = 1;
    for (; bit < m; bit <<= 1, shift += 2) {
        if (y & bit) out |= 1u << shift;
        if (x & bit) out |= 2u << shift;
    }
    uint32_t rest = (bw > bh ? x : y) / m;
    return out | rest << shift;
}

inline size_t dataSize(int w, int h, bool bpp2) {
    size_t pw = std::max(w, bpp2 ? 16 : 8), ph = std::max(h, 8);
    return (pw * ph * (bpp2 ? 2 : 4) + 7) / 8;
}

// Dimensions must be powers of two. Output is tightly packed RGBA8.
inline std::vector<uint8_t> decode(const uint8_t* data, int w, int h, bool bpp2) {
    static const int kLevels[4] = {0, 3, 5, 8};
    const int blkW = bpp2 ? 8 : 4;
    const int pw = std::max(w, bpp2 ? 16 : 8), ph = std::max(h, 8);
    const int bw = pw / blkW, bh = ph / 4;

    struct Block { Color a, b; int mode; };
    std::vector<Block> blocks(size_t(bw) * bh);
    std::vector<uint8_t> mod(size_t(pw) * ph);
    std::vector<uint8_t> punch(size_t(pw) * ph);

    for (int by = 0; by < bh; by++) for (int bx = 0; bx < bw; bx++) {
        const uint8_t* p = data + size_t(twiddle(bx, by, bw, bh)) * 8;
        auto rd = [](const uint8_t* q) { return uint32_t(q[0]) | q[1] << 8 | q[2] << 16 | uint32_t(q[3]) << 24; };
        uint32_t bits = rd(p), col = rd(p + 4);
        Block& blk = blocks[size_t(by) * bw + bx];
        blk = {colorA(col), colorB(col), int(col & 1)};
        if (bpp2 && blk.mode) {
            if (bits & 1) {
                blk.mode = bits & (1u << 20) ? 3 : 2;
                bits = bits & (1u << 21) ? bits | (1u << 20) : bits & ~(1u << 20);
            }
            bits = bits & 2 ? bits | 1 : bits & ~1u;
        }
        for (int y = 0; y < 4; y++) for (int x = 0; x < blkW; x++) {
            size_t i = size_t(by * 4 + y) * pw + bx * blkW + x;
            if (!bpp2) {
                int v = bits & 3; bits >>= 2;
                if (!blk.mode) mod[i] = kLevels[v];
                else { mod[i] = v == 0 ? 0 : v == 3 ? 8 : 4; punch[i] = v == 2; }
            } else if (!blk.mode) {
                mod[i] = bits & 1 ? 8 : 0; bits >>= 1;
            } else if (!((x ^ y) & 1)) {
                mod[i] = kLevels[bits & 3]; bits >>= 2;
            }
        }
    }

    std::vector<uint8_t> out(size_t(w) * h * 4);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
        int m = mod[size_t(y) * pw + x];
        int mode = blocks[size_t(y / 4) * bw + x / blkW].mode;
        if (bpp2 && mode && ((x ^ y) & 1)) {
            auto at = [&](int xx, int yy) { return int(mod[size_t(yy & (ph - 1)) * pw + (xx & (pw - 1))]); };
            int hs = at(x - 1, y) + at(x + 1, y), vs = at(x, y - 1) + at(x, y + 1);
            m = mode == 1 ? (hs + vs + 2) / 4 : mode == 2 ? (hs + 1) / 2 : (vs + 1) / 2;
        }
        int sx = (x - blkW / 2) & (pw - 1), sy = (y - 2) & (ph - 1);
        int x0 = sx / blkW, y0 = sy / 4, x1 = (x0 + 1) & (bw - 1), y1 = (y0 + 1) & (bh - 1);
        int u = sx % blkW, v = sy % 4;
        const Block* q[4] = {&blocks[size_t(y0) * bw + x0], &blocks[size_t(y0) * bw + x1],
                             &blocks[size_t(y1) * bw + x0], &blocks[size_t(y1) * bw + x1]};
        const int wt[4] = {(blkW - u) * (4 - v), u * (4 - v), (blkW - u) * v, u * v};
        auto lerp = [&](Color Block::*side, int Color::*ch, bool alpha) {
            int s = 0;
            for (int i = 0; i < 4; i++) s += (q[i]->*side).*ch * wt[i];
            if (bpp2) return alpha ? (s >> 5) + (s >> 1) : (s >> 7) + (s >> 2);
            return alpha ? (s >> 4) + s : (s >> 6) + (s >> 1);
        };
        auto mix = [&](int Color::*ch, bool alpha) {
            return uint8_t((lerp(&Block::a, ch, alpha) * (8 - m) + lerp(&Block::b, ch, alpha) * m) >> 3);
        };
        uint8_t* o = &out[(size_t(y) * w + x) * 4];
        o[0] = mix(&Color::r, false);
        o[1] = mix(&Color::g, false);
        o[2] = mix(&Color::b, false);
        o[3] = punch[size_t(y) * pw + x] ? 0 : mix(&Color::a, true);
    }
    return out;
}

}  // namespace pvrtc
