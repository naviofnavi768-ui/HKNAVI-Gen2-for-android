// Software GDI: device contexts, bitmaps, fonts and the 800x480 screen the program draws its UI on
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

struct GdiRect { int32_t l, t, r, b; };

class Gdi {
public:
    static constexpr int kW = 800, kH = 480;
    // Screen pixels of this colour (COLORREF 0xC600FF) show the OpenGL picture behind the UI
    static constexpr uint32_t kKey = 0xFFFF00C6;

    using GuestPtr = std::function<uint8_t*(uint32_t)>;
    // Screen position and visible parts of a window; an empty list draws nothing
    using WindowClip = std::function<std::vector<GdiRect>(uint32_t hwnd, int32_t& ox, int32_t& oy)>;

    Gdi(GuestPtr ptr, WindowClip clip) : ptr_(std::move(ptr)), window_clip_(std::move(clip)), screen_(kW * kH, kKey) {}

    void addFont(const std::string& path) { font_paths_.push_back(path); }

    uint32_t windowDc(uint32_t hwnd);
    uint32_t memoryDc();
    void deleteDc(uint32_t dc) { dcs_.erase(dc); }

    uint32_t compatibleBitmap(int w, int h);
    // bits: guest memory for the pixels. Returns 0 for a format that is not supported.
    uint32_t dibSection(uint32_t bmi, uint32_t bits, bool pal_colors);
    static uint32_t dibBytes(const uint8_t* bmi);
    uint32_t pen(uint32_t style, uint32_t width, uint32_t color);
    uint32_t brush(uint32_t color);
    uint32_t font(const uint8_t* logfont);
    uint32_t region(GdiRect r);
    bool rectInRegion(uint32_t rgn, GdiRect r); // true if they overlap
    uint32_t stock(uint32_t index);
    uint32_t select(uint32_t dc, uint32_t obj);
    uint32_t objectBits(uint32_t obj); // guest memory to free along with the object
    bool deleteObject(uint32_t obj);
    uint32_t describe(uint32_t obj, uint32_t size, uint8_t* out);

    uint32_t setTextColor(uint32_t dc, uint32_t c);
    uint32_t setBkColor(uint32_t dc, uint32_t c);
    uint32_t setBkMode(uint32_t dc, uint32_t m);

    bool rectangle(uint32_t dc, GdiRect r);
    bool bitBlt(uint32_t dc, int x, int y, int w, int h, uint32_t src, int sx, int sy, uint32_t rop);
    bool alphaBlend(uint32_t dc, int x, int y, int w, int h, uint32_t src, int sx, int sy, int sw, int sh, uint32_t blend);
    // src may be a DC or a bitmap
    bool transparentImage(uint32_t dc, int x, int y, int w, int h, uint32_t src, int sx, int sy, int sw, int sh, uint32_t key);
    int setDiBits(uint32_t dc, int x, int y, int w, int h, int sx, int sy, uint32_t start, uint32_t lines, uint32_t bits, uint32_t bmi, bool pal);

    int drawText(uint32_t dc, const char16_t* s, int n, GdiRect* r, uint32_t flags);
    bool textOut(uint32_t dc, int x, int y, uint32_t options, const GdiRect* r, const char16_t* s, int n, const int32_t* dx);
    void textExtent(uint32_t dc, const char16_t* s, int n, int max, int32_t* fit, int32_t* dx, int32_t* size);
    void textMetrics(uint32_t dc, uint8_t* out);

    // Fill part of the screen with the colour key
    void clearScreen(GdiRect r);
    // True once anything was drawn on the screen since the last call
    bool takeDirty();
    // out: RGBA. gl: RGBA picture shown where the UI has the colour key, or null.
    void compose(const uint8_t* gl, uint8_t* out);
    std::string describeDc(uint32_t dc);

private:
    struct Bitmap {
        int w = 0, h = 0, bpp = 32, stride = 0;
        bool top_down = true;
        uint32_t guest = 0, header = 0; // DIB section
        uint32_t rm = 0, gm = 0, bm = 0;
        std::vector<uint32_t> px; // host pixels (0xAARRGGBB), or the palette of a DIB
    };
    struct Font;
    struct Object {
        enum Type { BITMAP, PEN, BRUSH, FONT, REGION } type;
        uint32_t color = 0, style = 0, width = 1;
        Bitmap bmp;
        int32_t height = 0, avg_width = 0;
        bool bold = false, italic = false;
        GdiRect rect{};
    };
    struct Dc {
        bool memory = false;
        uint32_t hwnd = 0, bitmap = 0, pen = 0, brush = 0, font = 0;
        uint32_t text = 0, bk = 0xFFFFFF, bk_mode = 2;
    };
    // Pixels a DC draws on
    struct Target {
        Bitmap* bmp = nullptr; // null: the screen
        int32_t ox = 0, oy = 0;
        std::vector<GdiRect> clip;
    };
    struct Face;

    Dc* dc(uint32_t h);
    Object* object(uint32_t h, Object::Type t);
    uint32_t add(Object o);
    bool target(uint32_t dc, Target& t);
    bool parseDib(const uint8_t* bmi, bool pal, Bitmap& b);
    void load(const Target& t, int x, int y, int n, uint32_t* out);
    void store(const Target& t, int x, int y, int n, const uint32_t* in);
    std::vector<uint32_t> grab(const Target& t, int x, int y, int w, int h, int dw, int dh);
    // Run op(destination pixels, x, y, count) for each clipped row; x and y are relative to the rectangle
    void rows(const Target& t, int x, int y, int w, int h, const std::function<void(uint32_t*, int, int, int)>& op);
    void fill(const Target& t, GdiRect r, uint32_t argb);

    Face* face();
    struct Glyph { int w = 0, h = 0, x = 0, y = 0; float advance = 0; std::vector<uint8_t> a; };
    struct Metrics { float sx, sy; int ascent, descent, avg; bool bold, italic; };
    Metrics metrics(uint32_t dc);
    const Glyph& glyph(const Metrics& m, uint32_t ch);
    int measure(const Metrics& m, const char16_t* s, int n);
    void drawRun(const Target& t, const Metrics& m, int x, int y, const char16_t* s, int n, uint32_t argb, const int32_t* dx, const GdiRect* clip);

    GuestPtr ptr_;
    WindowClip window_clip_;
    std::mutex screen_mutex_;
    std::vector<uint32_t> screen_;
    bool dirty_ = false;
    std::map<uint32_t, Dc> dcs_;
    std::map<uint32_t, Object> objects_;
    uint32_t next_ = 0x20000;
    std::vector<std::string> font_paths_;
    std::shared_ptr<Face> face_;
    bool face_tried_ = false;
    std::map<std::tuple<int, int, int, uint32_t>, Glyph> glyphs_;
};
