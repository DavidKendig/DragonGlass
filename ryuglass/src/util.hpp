#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include <cctype>
#include <cstring>
#include <ctime>
#include <pixman.h>
#include <unistd.h>

namespace ryu {

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
struct Rect {
    int x = 0, y = 0, w = 0, h = 0;

    bool empty() const { return w <= 0 || h <= 0; }
    int right() const { return x + w; }
    int bottom() const { return y + h; }
    bool contains(double px, double py) const {
        return px >= x && py >= y && px < x + w && py < y + h;
    }
    Rect inflate(int d) const { return {x - d, y - d, w + 2 * d, h + 2 * d}; }
    Rect inflate(int dx, int dy) const { return {x - dx, y - dy, w + 2 * dx, h + 2 * dy}; }
    Rect translate(int dx, int dy) const { return {x + dx, y + dy, w, h}; }
    Rect intersect(const Rect& o) const {
        int x1 = std::max(x, o.x), y1 = std::max(y, o.y);
        int x2 = std::min(right(), o.right()), y2 = std::min(bottom(), o.bottom());
        if (x2 <= x1 || y2 <= y1) return {};
        return {x1, y1, x2 - x1, y2 - y1};
    }
    Rect unite(const Rect& o) const {
        if (empty()) return o;
        if (o.empty()) return *this;
        int x1 = std::min(x, o.x), y1 = std::min(y, o.y);
        int x2 = std::max(right(), o.right()), y2 = std::max(bottom(), o.bottom());
        return {x1, y1, x2 - x1, y2 - y1};
    }
    bool operator==(const Rect& o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
    bool operator!=(const Rect& o) const { return !(*this == o); }
};

// RAII wrapper around pixman_region32_t.
class Region {
public:
    Region() { pixman_region32_init(&r_); }
    explicit Region(const Rect& b) {
        if (b.empty()) pixman_region32_init(&r_);
        else pixman_region32_init_rect(&r_, b.x, b.y, (unsigned)b.w, (unsigned)b.h);
    }
    Region(const Region& o) { pixman_region32_init(&r_); pixman_region32_copy(&r_, o.raw()); }
    Region& operator=(const Region& o) {
        if (this != &o) pixman_region32_copy(&r_, o.raw());
        return *this;
    }
    ~Region() { pixman_region32_fini(&r_); }

    void add(const Rect& b) {
        if (!b.empty()) pixman_region32_union_rect(&r_, &r_, b.x, b.y, (unsigned)b.w, (unsigned)b.h);
    }
    void add(const Region& o) { pixman_region32_union(&r_, &r_, o.raw()); }
    void subtract(const Region& o) { pixman_region32_subtract(&r_, &r_, o.raw()); }
    void clear() { pixman_region32_clear(&r_); }
    void clip(const Rect& b) {
        if (b.empty()) { clear(); return; }
        pixman_region32_intersect_rect(&r_, &r_, b.x, b.y, (unsigned)b.w, (unsigned)b.h);
    }
    void translate(int dx, int dy) { pixman_region32_translate(&r_, dx, dy); }
    bool empty() const { return !pixman_region32_not_empty(raw()); }
    bool intersects(const Rect& b) const {
        if (b.empty()) return false;
        pixman_box32_t box{b.x, b.y, b.x + b.w, b.y + b.h};
        return pixman_region32_contains_rectangle(raw(), &box) != PIXMAN_REGION_OUT;
    }
    Rect extents() const {
        const pixman_box32_t* e = pixman_region32_extents(raw());
        return {e->x1, e->y1, e->x2 - e->x1, e->y2 - e->y1};
    }
    template <class F>
    void forEach(F&& f) const {
        int n = 0;
        const pixman_box32_t* b = pixman_region32_rectangles(raw(), &n);
        for (int i = 0; i < n; ++i) f(Rect{b[i].x1, b[i].y1, b[i].x2 - b[i].x1, b[i].y2 - b[i].y1});
    }
    // Calls f for each box of (this ∩ r).
    template <class F>
    void forEachIn(const Rect& r, F&& f) const {
        forEach([&](const Rect& b) {
            Rect i = b.intersect(r);
            if (!i.empty()) f(i);
        });
    }
    pixman_region32_t* raw() const { return const_cast<pixman_region32_t*>(&r_); }

private:
    pixman_region32_t r_;
};

// ---------------------------------------------------------------------------
// Colours (straight alpha, 0..1)
// ---------------------------------------------------------------------------
struct Color {
    float r = 0, g = 0, b = 0, a = 1;
    static constexpr Color rgb(uint32_t hex, float a = 1.f) {
        return {((hex >> 16) & 0xff) / 255.f, ((hex >> 8) & 0xff) / 255.f, (hex & 0xff) / 255.f, a};
    }
    Color withAlpha(float na) const { return {r, g, b, na}; }
};

inline uint64_t nowMs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline float smoothstep(float e0, float e1, float x) {
    float t = clampf((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
inline float easeOutCubic(float t) { t = clampf(t, 0, 1); float u = 1 - t; return 1 - u * u * u; }

// UTF-8 decoding: returns next code point, advances i.
inline uint32_t utf8Next(std::string_view s, size_t& i) {
    unsigned char c = (unsigned char)s[i++];
    if (c < 0x80) return c;
    int n = (c >= 0xf0) ? 3 : (c >= 0xe0) ? 2 : (c >= 0xc0) ? 1 : 0;
    uint32_t cp = c & (0x3f >> n);
    for (int k = 0; k < n && i < s.size(); ++k) cp = (cp << 6) | ((unsigned char)s[i++] & 0x3f);
    return cp;
}

inline std::string toLower(std::string s) {
    for (auto& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string readFile(const std::string& path);
std::string trim(std::string_view s);

}  // namespace ryu
