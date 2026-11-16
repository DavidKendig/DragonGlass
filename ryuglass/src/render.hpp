// CPU renderer: everything RyuGlass draws goes through Painter, which writes
// straight into a system-memory shadow framebuffer (premultiplied ARGB / XRGB).
// Clients are composited with pixman (SIMD-optimised); glass, shadows and
// shapes use hand-written loops that only touch damaged pixels.
#pragma once
#include <array>
#include <map>
#include <memory>

#include "util.hpp"

namespace ryu {

class Font;

struct FBox {
    double x = 0, y = 0, width = 0, height = 0;
};

// "Liquid glass" material parameters.
struct GlassStyle {
    float radius = 16.f;
    Color tint = Color::rgb(0xffffff, 0.12f);
    float saturation = 1.7f;   // vibrancy boost of the blurred backdrop
    float brightness = 1.02f;
    float rim = 1.0f;          // specular rim strength
    float refraction = 8.f;    // lens displacement at the rim (px)
    float rimWidth = 16.f;     // width of the lensing zone (px)
    int blurDownscale = 4;     // blur runs at 1/N resolution
    int blurRadius = 3;        // box radius (low-res px), 3 passes ~ gaussian
    float edgeShade = 0.10f;   // darkening at the bottom inner edge for depth
};

// Pre-rendered 9-slice drop shadow for a rounded rectangle.
class ShadowKit {
public:
    ShadowKit(int cornerRadius, float sigma, float alpha, int offsetY);
    ~ShadowKit();
    ShadowKit(const ShadowKit&) = delete;
    ShadowKit& operator=(const ShadowKit&) = delete;

    int radius() const { return R_; }
    int extent() const { return B_; }    // how far the shadow reaches outside the rect
    int offsetY() const { return dy_; }
    Rect bounds(const Rect& r) const { return r.translate(0, dy_).inflate(B_); }

private:
    friend class Painter;
    int R_, B_, T_, dy_;
    pixman_image_t* corner_[4]{};  // TL, TR, BL, BR
    pixman_image_t* edge_[4]{};    // top, bottom, left, right (1px slices, repeat)
};

// Anti-aliased quarter-circle masks for rounding window corners.
class CornerMasks {
public:
    explicit CornerMasks(int radius);
    ~CornerMasks();
    int radius() const { return r_; }
    pixman_image_t* get(int i) const { return m_[i]; }  // TL, TR, BL, BR (a8)

private:
    int r_;
    pixman_image_t* m_[4]{};
};

class Painter {
public:
    // px: target pixels; ox/oy: layout position of the target; damage: global coords.
    Painter(pixman_image_t* target, int ox, int oy, const Region& damage);
    ~Painter();

    const Region& clipGlobal() const { return clipGlobal_; }
    bool visible(const Rect& r) const { return clipGlobal_.intersects(r); }

    void fill(const Rect& r, Color c);
    void roundRect(const Rect& r, float radius, Color c);
    void roundRectV(const Rect& r, float radius, Color top, Color bottom);  // vertical gradient
    void ring(const Rect& r, float radius, float width, Color c);
    // Specular glass edge drawn over content: bright on the upper-left, fading downward.
    void rim(const Rect& r, float radius, float strength);
    void circle(float cx, float cy, float rad, Color c);
    void image(pixman_image_t* img, const Rect& dst, float opacity = 1.f);
    // clipTo limits the painted area (e.g. only the top part of a shape for title bars).
    void glass(const Rect& r, const GlassStyle& s, float opacity = 1.f, const Rect* clipTo = nullptr);
    void shadow(const Rect& r, const ShadowKit& kit, float opacity = 1.f);
    void dim(const Rect& r, float amount);  // darken (for overlays)

    // Composites a client buffer. src: source box in buffer pixels; dst: on screen.
    // If masks is non-null, the corners of `shape` are rounded.
    void surface(pixman_image_t* img, const Rect& dst, const FBox& src, bool opaque,
                 float opacity, const CornerMasks* masks, const Rect& shape);

    // Text; returns advance width. baseline in global coords.
    int text(int x, int baseline, std::string_view s, Font& f, Color c, int maxWidth = -1);

    // Copies pixels from another image (no blending), e.g. wallpaper.
    void blit(pixman_image_t* src, const Rect& dst);

    int width() const { return w_; }
    int height() const { return h_; }

private:
    pixman_image_t* img_;
    uint32_t* px_;
    int w_, h_, stride_;  // stride in pixels
    int ox_, oy_;
    Region clipGlobal_;   // damage ∩ target, global coords
    Region clipLocal_;    // same, local coords

    template <class F>
    void eachPixelRow(const Rect& globalRect, F&& f);  // f(y_local, x0_local, x1_local, gx0, gy)
};

// Image helpers
pixman_image_t* loadPng(const std::string& path);                       // premultiplied ARGB
bool savePng(pixman_image_t* img, const std::string& path);
pixman_image_t* scaleImage(pixman_image_t* src, int w, int h);           // high quality
pixman_image_t* createImage(int w, int h, bool alpha = true);

// Procedural wallpaper: flowing aurora bands over a deep gradient (GRUB background, fallback).
pixman_image_t* makeWallpaper(int w, int h);

}  // namespace ryu
