#include "render.hpp"

#include <png.h>

#include <cstdio>
#include <random>

#include "text.hpp"

namespace ryu {

// ---------------------------------------------------------------------------
// Pixel helpers (premultiplied ARGB in uint32, 0xAARRGGBB)
// ---------------------------------------------------------------------------
static inline void unpack(uint32_t p, float& r, float& g, float& b) {
    r = (float)((p >> 16) & 0xff);
    g = (float)((p >> 8) & 0xff);
    b = (float)(p & 0xff);
}
static inline uint32_t pack(float r, float g, float b, float a255) {
    auto c = [](float v) { return (uint32_t)(v < 0 ? 0 : (v > 255 ? 255 : v + 0.5f)); };
    return (c(a255) << 24) | (c(r) << 16) | (c(g) << 8) | c(b);
}
// Blend straight colour (0..1) with coverage alpha a over premultiplied dst.
static inline uint32_t blend(uint32_t d, float r, float g, float b, float a) {
    float ia = 1.f - a;
    float dr, dg, db;
    unpack(d, dr, dg, db);
    float da = (float)(d >> 24);
    return pack(r * 255.f * a + dr * ia, g * 255.f * a + dg * ia, b * 255.f * a + db * ia,
                255.f * a + da * ia);
}

// Signed distance from pixel centre to a rounded rectangle (negative inside).
struct RRect {
    float cx, cy, hx, hy, r;
    RRect(const Rect& rc, float rad) {
        cx = rc.x + rc.w * 0.5f;
        cy = rc.y + rc.h * 0.5f;
        hx = rc.w * 0.5f;
        hy = rc.h * 0.5f;
        r = std::min(rad, std::min(hx, hy));
    }
    inline float sdf(float px, float py) const {
        float qx = std::fabs(px - cx) - hx + r;
        float qy = std::fabs(py - cy) - hy + r;
        if (qx <= 0.f || qy <= 0.f) return std::max(qx, qy) - r;
        return std::sqrt(qx * qx + qy * qy) - r;
    }
    // Outward normal (approximate, unnormalised OK).
    inline void normal(float px, float py, float& nx, float& ny) const {
        float sx = px < cx ? -1.f : 1.f, sy = py < cy ? -1.f : 1.f;
        float qx = std::fabs(px - cx) - hx + r;
        float qy = std::fabs(py - cy) - hy + r;
        if (qx > 0.f && qy > 0.f) {
            float l = std::sqrt(qx * qx + qy * qy) + 1e-6f;
            nx = sx * qx / l;
            ny = sy * qy / l;
        } else if (qx > qy) {
            nx = sx; ny = 0.f;
        } else {
            nx = 0.f; ny = sy;
        }
    }
};

// ---------------------------------------------------------------------------
// Painter
// ---------------------------------------------------------------------------
Painter::Painter(pixman_image_t* target, int ox, int oy, const Region& damage)
    : img_(target), ox_(ox), oy_(oy) {
    px_ = pixman_image_get_data(img_);
    w_ = pixman_image_get_width(img_);
    h_ = pixman_image_get_height(img_);
    stride_ = pixman_image_get_stride(img_) / 4;
    clipGlobal_ = damage;
    clipGlobal_.clip(Rect{ox, oy, w_, h_});
    clipLocal_ = clipGlobal_;
    clipLocal_.translate(-ox, -oy);
    pixman_image_set_clip_region32(img_, clipLocal_.raw());
}

Painter::~Painter() { pixman_image_set_clip_region32(img_, nullptr); }

template <class F>
void Painter::eachPixelRow(const Rect& g, F&& f) {
    clipGlobal_.forEachIn(g, [&](const Rect& b) {
        for (int gy = b.y; gy < b.bottom(); ++gy) {
            uint32_t* row = px_ + (size_t)(gy - oy_) * stride_;
            f(row, gy, b.x, b.right());
        }
    });
}

void Painter::fill(const Rect& r, Color c) {
    if (c.a >= 0.999f) {
        pixman_color_t pc{(uint16_t)(c.r * 0xffff), (uint16_t)(c.g * 0xffff), (uint16_t)(c.b * 0xffff), 0xffff};
        pixman_image_t* solid = pixman_image_create_solid_fill(&pc);
        pixman_image_composite32(PIXMAN_OP_SRC, solid, nullptr, img_, 0, 0, 0, 0, r.x - ox_, r.y - oy_, r.w, r.h);
        pixman_image_unref(solid);
        return;
    }
    eachPixelRow(r, [&](uint32_t* row, int, int x0, int x1) {
        for (int gx = x0; gx < x1; ++gx) {
            uint32_t& p = row[gx - ox_];
            p = blend(p, c.r, c.g, c.b, c.a);
        }
    });
}

void Painter::dim(const Rect& r, float amount) { fill(r, Color{0, 0, 0, amount}); }

void Painter::roundRect(const Rect& r, float radius, Color c) {
    if (radius <= 0.5f) { fill(r, c); return; }
    RRect rr(r, radius);
    eachPixelRow(r, [&](uint32_t* row, int gy, int x0, int x1) {
        float py = gy + 0.5f;
        for (int gx = x0; gx < x1; ++gx) {
            float cov = clampf(0.5f - rr.sdf(gx + 0.5f, py), 0.f, 1.f);
            if (cov <= 0.f) continue;
            uint32_t& p = row[gx - ox_];
            p = blend(p, c.r, c.g, c.b, c.a * cov);
        }
    });
}

void Painter::roundRectV(const Rect& r, float radius, Color top, Color bot) {
    RRect rr(r, radius);
    eachPixelRow(r, [&](uint32_t* row, int gy, int x0, int x1) {
        float py = gy + 0.5f;
        float t = clampf((py - r.y) / std::max(1, r.h), 0.f, 1.f);
        Color c{top.r + (bot.r - top.r) * t, top.g + (bot.g - top.g) * t, top.b + (bot.b - top.b) * t,
                top.a + (bot.a - top.a) * t};
        for (int gx = x0; gx < x1; ++gx) {
            float cov = clampf(0.5f - rr.sdf(gx + 0.5f, py), 0.f, 1.f);
            if (cov <= 0.f) continue;
            uint32_t& p = row[gx - ox_];
            p = blend(p, c.r, c.g, c.b, c.a * cov);
        }
    });
}

void Painter::ring(const Rect& r, float radius, float width, Color c) {
    RRect rr(r, radius);
    eachPixelRow(r, [&](uint32_t* row, int gy, int x0, int x1) {
        float py = gy + 0.5f;
        for (int gx = x0; gx < x1; ++gx) {
            float d = rr.sdf(gx + 0.5f, py);
            float cov = clampf(0.5f - d, 0.f, 1.f) * clampf(0.5f + d + width, 0.f, 1.f);
            if (cov <= 0.f) continue;
            uint32_t& p = row[gx - ox_];
            p = blend(p, c.r, c.g, c.b, c.a * cov);
        }
    });
}

void Painter::rim(const Rect& r, float radius, float strength) {
    RRect rr(r, radius);
    const float width = 1.6f, glow = 10.f;
    // only the border band needs work
    Rect bands[4] = {{r.x, r.y, r.w, (int)glow + 2}, {r.x, r.bottom() - 3, r.w, 3},
                     {r.x, r.y, (int)glow + 2, r.h}, {r.right() - 3, r.y, 3, r.h}};
    Region area;
    for (auto& b : bands) area.add(b);
    area.forEach([&](const Rect& band) {
        eachPixelRow(band, [&](uint32_t* row, int gy, int x0, int x1) {
            float py = gy + 0.5f;
            for (int gx = x0; gx < x1; ++gx) {
                float px = gx + 0.5f;
                float d = rr.sdf(px, py);
                if (d > 0.5f) continue;
                float depth = std::max(0.f, -d);
                float nx, ny;
                rr.normal(px, py, nx, ny);
                float facing = clampf(-ny * 0.85f - nx * 0.3f, 0.f, 1.f);
                float line = clampf(0.5f - d, 0.f, 1.f) * clampf(width - depth, 0.f, 1.f);
                float a = line * (0.18f + 0.62f * facing) + clampf(1.f - depth / glow, 0.f, 1.f) *
                                                             clampf(1.f - depth / glow, 0.f, 1.f) * 0.07f * facing;
                a *= strength;
                if (a <= 0.003f) continue;
                uint32_t& p = row[gx - ox_];
                p = blend(p, 1.f, 1.f, 1.f, clampf(a, 0.f, 1.f));
            }
        });
    });
}

void Painter::circle(float cx, float cy, float rad, Color c) {
    Rect b{(int)std::floor(cx - rad - 1), (int)std::floor(cy - rad - 1), (int)std::ceil(rad * 2 + 3),
           (int)std::ceil(rad * 2 + 3)};
    eachPixelRow(b, [&](uint32_t* row, int gy, int x0, int x1) {
        float dy = gy + 0.5f - cy;
        for (int gx = x0; gx < x1; ++gx) {
            float dx = gx + 0.5f - cx;
            float cov = clampf(rad - std::sqrt(dx * dx + dy * dy) + 0.5f, 0.f, 1.f);
            if (cov <= 0.f) continue;
            uint32_t& p = row[gx - ox_];
            p = blend(p, c.r, c.g, c.b, c.a * cov);
        }
    });
}

void Painter::image(pixman_image_t* src, const Rect& dst, float opacity) {
    if (!src || dst.empty() || !visible(dst)) return;
    int sw = pixman_image_get_width(src), sh = pixman_image_get_height(src);
    bool scaled = sw != dst.w || sh != dst.h;
    if (scaled) {
        pixman_transform_t t;
        pixman_transform_init_scale(&t, pixman_double_to_fixed((double)sw / dst.w),
                                    pixman_double_to_fixed((double)sh / dst.h));
        pixman_image_set_transform(src, &t);
        pixman_image_set_filter(src, PIXMAN_FILTER_BILINEAR, nullptr, 0);
    }
    pixman_image_t* mask = nullptr;
    if (opacity < 0.999f) {
        pixman_color_t mc{0, 0, 0, (uint16_t)(clampf(opacity, 0, 1) * 0xffff)};
        mask = pixman_image_create_solid_fill(&mc);
    }
    pixman_image_composite32(PIXMAN_OP_OVER, src, mask, img_, 0, 0, 0, 0, dst.x - ox_, dst.y - oy_, dst.w, dst.h);
    if (mask) pixman_image_unref(mask);
    if (scaled) {
        pixman_image_set_transform(src, nullptr);
        pixman_image_set_filter(src, PIXMAN_FILTER_NEAREST, nullptr, 0);
    }
}

void Painter::blit(pixman_image_t* src, const Rect& dst) {
    if (!src) return;
    pixman_image_composite32(PIXMAN_OP_SRC, src, nullptr, img_, 0, 0, 0, 0, dst.x - ox_, dst.y - oy_, dst.w, dst.h);
}

void Painter::surface(pixman_image_t* src, const Rect& dst, const FBox& box, bool opaque, float opacity,
                      const CornerMasks* masks, const Rect& shape) {
    if (!src || dst.empty() || !visible(dst)) return;
    double sx = box.width > 0 ? box.width / dst.w : 1.0;
    double sy = box.height > 0 ? box.height / dst.h : 1.0;
    bool transformed = std::fabs(sx - 1.0) > 1e-6 || std::fabs(sy - 1.0) > 1e-6 ||
                       std::fabs(box.x - std::floor(box.x)) > 1e-6 || std::fabs(box.y - std::floor(box.y)) > 1e-6;
    int srcX = 0, srcY = 0;
    if (transformed) {
        pixman_transform_t t;
        pixman_transform_init_scale(&t, pixman_double_to_fixed(sx), pixman_double_to_fixed(sy));
        pixman_transform_translate(&t, nullptr, pixman_double_to_fixed(box.x), pixman_double_to_fixed(box.y));
        pixman_image_set_transform(src, &t);
        pixman_image_set_filter(src, PIXMAN_FILTER_BILINEAR, nullptr, 0);
    } else {
        srcX = (int)box.x;
        srcY = (int)box.y;
    }
    pixman_op_t op = (opaque && opacity >= 0.999f) ? PIXMAN_OP_SRC : PIXMAN_OP_OVER;
    pixman_image_t* omask = nullptr;
    if (opacity < 0.999f) {
        pixman_color_t mc{0, 0, 0, (uint16_t)(clampf(opacity, 0, 1) * 0xffff)};
        omask = pixman_image_create_solid_fill(&mc);
    }

    if (!masks) {
        pixman_image_composite32(op, src, omask, img_, srcX, srcY, 0, 0, dst.x - ox_, dst.y - oy_, dst.w, dst.h);
    } else {
        // Body without the four corner squares of `shape`, then each corner through its mask.
        int r = masks->radius();
        Rect corners[4] = {{shape.x, shape.y, r, r},
                           {shape.right() - r, shape.y, r, r},
                           {shape.x, shape.bottom() - r, r, r},
                           {shape.right() - r, shape.bottom() - r, r, r}};
        Region body(dst);
        Region cut;
        for (auto& c : corners) cut.add(c);
        body.subtract(cut);
        Region bodyClip = clipGlobal_;
        pixman_region32_intersect(bodyClip.raw(), bodyClip.raw(), body.raw());
        bodyClip.translate(-ox_, -oy_);
        pixman_image_set_clip_region32(img_, bodyClip.raw());
        pixman_image_composite32(op, src, omask, img_, srcX, srcY, 0, 0, dst.x - ox_, dst.y - oy_, dst.w, dst.h);
        for (int i = 0; i < 4; ++i) {
            Rect c = corners[i].intersect(dst);
            if (c.empty() || !visible(c)) continue;
            Region cc = clipGlobal_;
            cc.clip(c);
            cc.translate(-ox_, -oy_);
            pixman_image_set_clip_region32(img_, cc.raw());
            // Combine opacity with the corner mask by compositing twice is costly; corners are tiny,
            // so just use the corner mask (opacity < 1 is rare for windows).
            pixman_image_composite32(PIXMAN_OP_OVER, src, masks->get(i), img_, srcX + (c.x - dst.x),
                                     srcY + (c.y - dst.y), c.x - corners[i].x, c.y - corners[i].y, c.x - ox_,
                                     c.y - oy_, c.w, c.h);
        }
        pixman_image_set_clip_region32(img_, clipLocal_.raw());
    }
    if (omask) pixman_image_unref(omask);
    if (transformed) {
        pixman_image_set_transform(src, nullptr);
        pixman_image_set_filter(src, PIXMAN_FILTER_NEAREST, nullptr, 0);
    }
}

// ---------------------------------------------------------------------------
// Liquid glass
// ---------------------------------------------------------------------------
namespace {
struct BlurBuf {
    std::vector<float> r, g, b, tmp;
    int w = 0, h = 0;
    void resize(int nw, int nh) {
        w = nw; h = nh;
        size_t n = (size_t)nw * nh;
        if (r.size() < n) { r.resize(n); g.resize(n); b.resize(n); }
        if (tmp.size() < (size_t)std::max(nw, nh)) tmp.resize(std::max(nw, nh));
    }
};
thread_local BlurBuf tlBlur;

// One box-blur pass over a strided line with clamp-to-edge.
inline void boxLine(float* data, int n, int stride, int rad, float* tmp) {
    float inv = 1.f / (2 * rad + 1);
    float acc = 0.f;
    for (int i = -rad; i <= rad; ++i) acc += data[std::clamp(i, 0, n - 1) * stride];
    for (int i = 0; i < n; ++i) {
        tmp[i] = acc * inv;
        int add = std::min(i + rad + 1, n - 1), sub = std::max(i - rad, 0);
        acc += data[add * stride] - data[sub * stride];
    }
    for (int i = 0; i < n; ++i) data[i * stride] = tmp[i];
}

void boxBlur(std::vector<float>& ch, int w, int h, int rad, int passes, std::vector<float>& tmp) {
    for (int p = 0; p < passes; ++p) {
        for (int y = 0; y < h; ++y) boxLine(ch.data() + (size_t)y * w, w, 1, rad, tmp.data());
        for (int x = 0; x < w; ++x) boxLine(ch.data() + x, h, w, rad, tmp.data());
    }
}

inline float sampleBilinear(const std::vector<float>& ch, int w, int h, float x, float y) {
    x = clampf(x, 0.f, (float)(w - 1));
    y = clampf(y, 0.f, (float)(h - 1));
    int x0 = (int)x, y0 = (int)y;
    int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
    float fx = x - x0, fy = y - y0;
    const float* d = ch.data();
    float a = d[(size_t)y0 * w + x0] + (d[(size_t)y0 * w + x1] - d[(size_t)y0 * w + x0]) * fx;
    float b = d[(size_t)y1 * w + x0] + (d[(size_t)y1 * w + x1] - d[(size_t)y1 * w + x0]) * fx;
    return a + (b - a) * fy;
}
}  // namespace

void Painter::glass(const Rect& r, const GlassStyle& s, float opacity, const Rect* clipTo) {
    Rect paint = clipTo ? r.intersect(*clipTo) : r;
    if (paint.empty() || !visible(paint) || opacity <= 0.f) return;
    const int F = std::max(1, s.blurDownscale);
    const int margin = s.blurRadius * 3 * F + (int)s.refraction + 2;
    Rect src = paint.inflate(margin).intersect(Rect{ox_, oy_, w_, h_});
    if (src.empty()) return;

    // 1. Downsample the backdrop (already composited below us) into planar floats.
    BlurBuf& bb = tlBlur;
    int lw = (src.w + F - 1) / F, lh = (src.h + F - 1) / F;
    bb.resize(lw, lh);
    for (int ly = 0; ly < lh; ++ly) {
        int y0 = src.y + ly * F, y1 = std::min(y0 + F, src.bottom());
        for (int lx = 0; lx < lw; ++lx) {
            int x0 = src.x + lx * F, x1 = std::min(x0 + F, src.right());
            float ar = 0, ag = 0, ab = 0;
            int n = 0;
            for (int y = y0; y < y1; ++y) {
                const uint32_t* row = px_ + (size_t)(y - oy_) * stride_;
                for (int x = x0; x < x1; ++x) {
                    uint32_t p = row[x - ox_];
                    ar += (p >> 16) & 0xff;
                    ag += (p >> 8) & 0xff;
                    ab += p & 0xff;
                    ++n;
                }
            }
            float inv = n ? 1.f / n : 0.f;
            size_t i = (size_t)ly * lw + lx;
            bb.r[i] = ar * inv;
            bb.g[i] = ag * inv;
            bb.b[i] = ab * inv;
        }
    }
    // 2. Blur (3 box passes ~ gaussian).
    boxBlur(bb.r, lw, lh, s.blurRadius, 3, bb.tmp);
    boxBlur(bb.g, lw, lh, s.blurRadius, 3, bb.tmp);
    boxBlur(bb.b, lw, lh, s.blurRadius, 3, bb.tmp);

    // 3. Composite the material.
    RRect rr(r, s.radius);
    const float invF = 1.f / F;
    const float tr = s.tint.r * 255.f, tg = s.tint.g * 255.f, tb = s.tint.b * 255.f, ta = s.tint.a;
    eachPixelRow(paint, [&](uint32_t* row, int gy, int x0, int x1) {
        float py = gy + 0.5f;
        float vy = (py - r.y) / std::max(1, r.h);  // 0 top .. 1 bottom
        for (int gx = x0; gx < x1; ++gx) {
            float px = gx + 0.5f;
            float d = rr.sdf(px, py);
            float cov = clampf(0.5f - d, 0.f, 1.f) * opacity;
            if (cov <= 0.f) continue;
            float depth = -d;  // distance inside the edge
            float sxp = px, syp = py;
            float nx = 0, ny = 0;
            float edge = 0.f;
            if (depth < s.rimWidth) {
                rr.normal(px, py, nx, ny);
                edge = 1.f - std::max(depth, 0.f) / s.rimWidth;
                float k = edge * edge * s.refraction;  // lens: pull in content from beyond the rim
                sxp += nx * k;
                syp += ny * k;
            }
            float lx = (sxp - src.x) * invF - 0.5f, ly = (syp - src.y) * invF - 0.5f;
            float cr = sampleBilinear(bb.r, lw, lh, lx, ly);
            float cg = sampleBilinear(bb.g, lw, lh, lx, ly);
            float cb = sampleBilinear(bb.b, lw, lh, lx, ly);
            // Vibrancy.
            float lum = 0.2126f * cr + 0.7152f * cg + 0.0722f * cb;
            cr = (lum + (cr - lum) * s.saturation) * s.brightness;
            cg = (lum + (cg - lum) * s.saturation) * s.brightness;
            cb = (lum + (cb - lum) * s.saturation) * s.brightness;
            // Tint.
            cr = cr * (1 - ta) + tr * ta;
            cg = cg * (1 - ta) + tg * ta;
            cb = cb * (1 - ta) + tb * ta;
            // Specular rim: bright hairline that is strongest on the upper-left edges,
            // plus a soft inner glow and a little depth shading toward the bottom.
            if (s.rim > 0.f) {
                float line = clampf(1.6f - std::max(depth, 0.f), 0.f, 1.f);
                float facing = 0.55f + 0.45f * clampf(-ny * 0.85f - nx * 0.25f, -1.f, 1.f);
                float spec = line * facing * 0.55f * s.rim + edge * edge * edge * 0.10f * s.rim;
                cr += (255.f - cr) * spec;
                cg += (255.f - cg) * spec;
                cb += (255.f - cb) * spec;
            }
            if (s.edgeShade > 0.f) {
                float shade = 1.f - s.edgeShade * smoothstep(0.55f, 1.f, vy) * (edge > 0 ? 1.f : 0.5f);
                cr *= shade; cg *= shade; cb *= shade;
            }
            uint32_t& p = row[gx - ox_];
            float dr, dg, db;
            unpack(p, dr, dg, db);
            float ic = 1.f - cov;
            p = pack(cr * cov + dr * ic, cg * cov + dg * ic, cb * cov + db * ic, 255.f);
        }
    });
}

// ---------------------------------------------------------------------------
// Shadows
// ---------------------------------------------------------------------------
static pixman_image_t* imageFromAlpha(const std::vector<float>& a, int stride, int x0, int y0, int w, int h,
                                      float alpha) {
    pixman_image_t* img = pixman_image_create_bits(PIXMAN_a8r8g8b8, w, h, nullptr, 0);
    uint32_t* d = pixman_image_get_data(img);
    int ds = pixman_image_get_stride(img) / 4;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = clampf(a[(size_t)(y0 + y) * stride + x0 + x] * alpha, 0.f, 1.f);
            d[y * ds + x] = ((uint32_t)(v * 255.f + 0.5f)) << 24;  // premultiplied black
        }
    return img;
}

ShadowKit::ShadowKit(int cornerRadius, float sigma, float alpha, int offsetY) {
    R_ = cornerRadius;
    B_ = (int)std::ceil(sigma * 2.6f);
    T_ = R_ + 2 * B_;
    dy_ = std::min(offsetY, R_);
    int N = 2 * T_ + 1;
    std::vector<float> a((size_t)N * N, 0.f), tmp(N);
    Rect rect{B_, B_, N - 2 * B_, N - 2 * B_};
    RRect rr(rect, (float)R_);
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) a[(size_t)y * N + x] = clampf(0.5f - rr.sdf(x + 0.5f, y + 0.5f), 0.f, 1.f);
    int rad = std::max(1, (int)std::round(sigma * 0.9f));
    boxBlur(a, N, N, rad, 3, tmp);
    // Cut out the window itself (window sits dy_ above its shadow).
    RRect win(rect.translate(0, -dy_), (float)R_);
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            float inside = clampf(0.5f - win.sdf(x + 0.5f, y + 0.5f), 0.f, 1.f);
            a[(size_t)y * N + x] *= (1.f - inside);
        }
    int M = T_ + 1;  // index of the tile's middle row/column is T_
    corner_[0] = imageFromAlpha(a, N, 0, 0, T_, T_, alpha);
    corner_[1] = imageFromAlpha(a, N, M, 0, T_, T_, alpha);
    corner_[2] = imageFromAlpha(a, N, 0, M, T_, T_, alpha);
    corner_[3] = imageFromAlpha(a, N, M, M, T_, T_, alpha);
    edge_[0] = imageFromAlpha(a, N, T_, 0, 1, T_, alpha);  // top
    edge_[1] = imageFromAlpha(a, N, T_, M, 1, T_, alpha);  // bottom
    edge_[2] = imageFromAlpha(a, N, 0, T_, T_, 1, alpha);  // left
    edge_[3] = imageFromAlpha(a, N, M, T_, T_, 1, alpha);  // right
    for (auto* e : edge_) pixman_image_set_repeat(e, PIXMAN_REPEAT_NORMAL);
}

ShadowKit::~ShadowKit() {
    for (auto* c : corner_) if (c) pixman_image_unref(c);
    for (auto* e : edge_) if (e) pixman_image_unref(e);
}

void Painter::shadow(const Rect& win, const ShadowKit& k, float opacity) {
    if (win.empty() || !visible(k.bounds(win)) || opacity <= 0.f) return;
    Rect s = win.translate(0, k.dy_);
    const int R = k.R_, B = k.B_, T = k.T_;
    const int inner = R + B;  // how far a corner tile reaches into the rect
    pixman_image_t* mask = nullptr;
    if (opacity < 0.999f) {
        pixman_color_t mc{0, 0, 0, (uint16_t)(clampf(opacity, 0, 1) * 0xffff)};
        mask = pixman_image_create_solid_fill(&mc);
    }
    int cxm = s.x + s.w / 2, cym = s.y + s.h / 2;  // split point for small rects
    auto put = [&](pixman_image_t* img, int dx, int dy, int w, int h, int sx, int sy) {
        if (w <= 0 || h <= 0) return;
        pixman_image_composite32(PIXMAN_OP_OVER, img, mask, img_, sx, sy, 0, 0, dx - ox_, dy - oy_, w, h);
    };
    // Corners (clamped to their quadrant).
    int lw = std::min(T, cxm - (s.x - B)), rw = std::min(T, (s.right() + B) - cxm);
    int th = std::min(T, cym - (s.y - B)), bh = std::min(T, (s.bottom() + B) - cym);
    put(k.corner_[0], s.x - B, s.y - B, lw, th, 0, 0);
    put(k.corner_[1], s.right() + B - rw, s.y - B, rw, th, T - rw, 0);
    put(k.corner_[2], s.x - B, s.bottom() + B - bh, lw, bh, 0, T - bh);
    put(k.corner_[3], s.right() + B - rw, s.bottom() + B - bh, rw, bh, T - rw, T - bh);
    // Edges.
    int ex0 = s.x + inner, ex1 = s.right() - inner;
    int ey0 = s.y + inner, ey1 = s.bottom() - inner;
    put(k.edge_[0], ex0, s.y - B, ex1 - ex0, T, 0, 0);
    put(k.edge_[1], ex0, s.bottom() + B - T, ex1 - ex0, T, 0, 0);
    put(k.edge_[2], s.x - B, ey0, T, ey1 - ey0, 0, 0);
    put(k.edge_[3], s.right() + B - T, ey0, T, ey1 - ey0, 0, 0);
    if (mask) pixman_image_unref(mask);
}

// ---------------------------------------------------------------------------
// Corner masks
// ---------------------------------------------------------------------------
CornerMasks::CornerMasks(int radius) : r_(radius) {
    for (int i = 0; i < 4; ++i) {
        m_[i] = pixman_image_create_bits(PIXMAN_a8, r_, r_, nullptr, 0);
        uint8_t* d = (uint8_t*)pixman_image_get_data(m_[i]);
        int stride = pixman_image_get_stride(m_[i]);
        for (int y = 0; y < r_; ++y)
            for (int x = 0; x < r_; ++x) {
                // distance from the arc centre, which sits at the inner corner of the square
                float cx = (i == 0 || i == 2) ? r_ : 0.f;
                float cy = (i == 0 || i == 1) ? r_ : 0.f;
                float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
                float cov = clampf(r_ - std::sqrt(dx * dx + dy * dy) + 0.5f, 0.f, 1.f);
                d[y * stride + x] = (uint8_t)(cov * 255.f + 0.5f);
            }
    }
}
CornerMasks::~CornerMasks() {
    for (auto* m : m_) if (m) pixman_image_unref(m);
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------
int Painter::text(int x, int baseline, std::string_view s, Font& f, Color c, int maxWidth) {
    int pen = x;
    bool truncate = maxWidth > 0 && f.measure(s) > maxWidth;
    int limit = truncate ? x + maxWidth - f.glyph(0x2026).advance : INT32_MAX;
    size_t i = 0;
    bool ellipsis = false;
    while (i < s.size() || ellipsis) {
        uint32_t cp = ellipsis ? 0x2026u : utf8Next(s, i);
        const Glyph& g = f.glyph(cp);
        if (!ellipsis && truncate && pen + g.advance > limit) {
            ellipsis = true;
            continue;
        }
        int gx = pen + g.left, gy = baseline - g.top;
        Rect gr{gx, gy, g.w, g.h};
        if (g.w > 0 && visible(gr)) {
            clipGlobal_.forEachIn(gr, [&](const Rect& b) {
                for (int yy = b.y; yy < b.bottom(); ++yy) {
                    uint32_t* row = px_ + (size_t)(yy - oy_) * stride_;
                    const uint8_t* src = g.bitmap.data() + (size_t)(yy - gy) * g.w;
                    for (int xx = b.x; xx < b.right(); ++xx) {
                        uint8_t cov = src[xx - gx];
                        if (!cov) continue;
                        uint32_t& p = row[xx - ox_];
                        p = blend(p, c.r, c.g, c.b, c.a * (cov / 255.f));
                    }
                }
            });
        }
        pen += g.advance;
        if (ellipsis) break;
    }
    return pen - x;
}

// ---------------------------------------------------------------------------
// Images
// ---------------------------------------------------------------------------
pixman_image_t* createImage(int w, int h, bool alpha) {
    return pixman_image_create_bits(alpha ? PIXMAN_a8r8g8b8 : PIXMAN_x8r8g8b8, w, h, nullptr, 0);
}

pixman_image_t* loadPng(const std::string& path) {
    png_image im;
    std::memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_file(&im, path.c_str())) return nullptr;
    im.format = PNG_FORMAT_BGRA;  // little-endian ARGB32 byte order
    std::vector<uint8_t> buf(PNG_IMAGE_SIZE(im));
    if (!png_image_finish_read(&im, nullptr, buf.data(), 0, nullptr)) {
        png_image_free(&im);
        return nullptr;
    }
    int w = (int)im.width, h = (int)im.height;
    pixman_image_t* img = createImage(w, h, true);
    uint32_t* d = pixman_image_get_data(img);
    int ds = pixman_image_get_stride(img) / 4;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint8_t* s = &buf[((size_t)y * w + x) * 4];
            uint32_t a = s[3];
            uint32_t b = s[0] * a / 255, g = s[1] * a / 255, r = s[2] * a / 255;
            d[y * ds + x] = (a << 24) | (r << 16) | (g << 8) | b;
        }
    return img;
}

bool savePng(pixman_image_t* img, const std::string& path) {
    int w = pixman_image_get_width(img), h = pixman_image_get_height(img);
    uint32_t* s = pixman_image_get_data(img);
    int ss = pixman_image_get_stride(img) / 4;
    std::vector<uint8_t> buf((size_t)w * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            uint32_t p = s[y * ss + x];
            uint8_t* o = &buf[((size_t)y * w + x) * 3];
            o[0] = (p >> 16) & 0xff;
            o[1] = (p >> 8) & 0xff;
            o[2] = p & 0xff;
        }
    png_image im;
    std::memset(&im, 0, sizeof im);
    im.version = PNG_IMAGE_VERSION;
    im.width = (uint32_t)w;
    im.height = (uint32_t)h;
    im.format = PNG_FORMAT_RGB;
    return png_image_write_to_file(&im, path.c_str(), 0, buf.data(), 0, nullptr) != 0;
}

pixman_image_t* scaleImage(pixman_image_t* src, int w, int h) {
    int sw = pixman_image_get_width(src), sh = pixman_image_get_height(src);
    pixman_image_t* dst = createImage(w, h, true);
    pixman_transform_t t;
    pixman_transform_init_scale(&t, pixman_double_to_fixed((double)sw / w), pixman_double_to_fixed((double)sh / h));
    pixman_image_set_transform(src, &t);
    // Separable convolution gives proper area filtering when shrinking icons.
    int nparams = 0;
    pixman_fixed_t* params = pixman_filter_create_separable_convolution(
        &nparams, pixman_double_to_fixed((double)sw / w), pixman_double_to_fixed((double)sh / h),
        PIXMAN_KERNEL_IMPULSE, PIXMAN_KERNEL_IMPULSE, PIXMAN_KERNEL_BOX, PIXMAN_KERNEL_BOX, 4, 4);
    pixman_image_set_filter(src, PIXMAN_FILTER_SEPARABLE_CONVOLUTION, params, nparams);
    pixman_image_composite32(PIXMAN_OP_SRC, src, nullptr, dst, 0, 0, 0, 0, 0, 0, w, h);
    free(params);
    pixman_image_set_transform(src, nullptr);
    pixman_image_set_filter(src, PIXMAN_FILTER_NEAREST, nullptr, 0);
    return dst;
}

// ---------------------------------------------------------------------------
// Wallpaper: deep indigo base, luminous aurora ribbons and soft colour fields.
// ---------------------------------------------------------------------------
pixman_image_t* makeWallpaper(int w, int h) {
    pixman_image_t* img = createImage(w, h, false);
    uint32_t* d = pixman_image_get_data(img);
    int ds = pixman_image_get_stride(img) / 4;
    struct Blob { float x, y, rad; float r, g, b, k; };
    const Blob blobs[] = {
        {0.18f, 0.22f, 0.55f, 0.10f, 0.55f, 1.00f, 0.85f},  // azure
        {0.82f, 0.18f, 0.50f, 0.55f, 0.30f, 1.00f, 0.80f},  // violet
        {0.70f, 0.88f, 0.55f, 1.00f, 0.30f, 0.55f, 0.75f},  // magenta
        {0.10f, 0.95f, 0.45f, 1.00f, 0.55f, 0.20f, 0.55f},  // ember
        {0.50f, 0.50f, 0.35f, 0.20f, 0.85f, 0.85f, 0.30f},  // teal core
    };
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> noise(-0.5f, 0.5f);
    const float aspect = (float)w / std::max(1, h);
    for (int y = 0; y < h; ++y) {
        float v = (y + 0.5f) / h;
        for (int x = 0; x < w; ++x) {
            float u = (x + 0.5f) / w;
            // base vertical gradient
            float r = 0.020f + 0.05f * v, g = 0.030f + 0.02f * v, b = 0.110f + 0.06f * (1 - v);
            for (const Blob& bl : blobs) {
                float dx = (u - bl.x) * aspect, dy = v - bl.y;
                float f = std::exp(-(dx * dx + dy * dy) / (bl.rad * bl.rad * 0.35f)) * bl.k;
                r += bl.r * f * 0.55f; g += bl.g * f * 0.55f; b += bl.b * f * 0.55f;
            }
            // aurora ribbons
            for (int k = 0; k < 3; ++k) {
                float phase = k * 2.1f;
                float cy = 0.42f + 0.18f * std::sin(u * (3.0f + k) + phase) + 0.07f * std::sin(u * 9.0f + phase * 1.7f) +
                           (k - 1) * 0.16f;
                float dist = std::fabs(v - cy);
                float width = 0.035f + 0.02f * std::sin(u * 5.f + k);
                float band = std::exp(-(dist * dist) / (width * width)) * (0.35f - 0.08f * k);
                float glow = std::exp(-(dist * dist) / (width * width * 9.f)) * 0.10f;
                float cr = k == 0 ? 0.45f : (k == 1 ? 0.95f : 0.30f);
                float cg = k == 0 ? 0.80f : (k == 1 ? 0.55f : 0.95f);
                float cb = k == 0 ? 1.00f : (k == 1 ? 0.95f : 0.90f);
                r += cr * (band + glow); g += cg * (band + glow); b += cb * (band + glow);
            }
            // vignette + filmic tone curve + dither
            float vx = u - 0.5f, vy = v - 0.5f;
            float vig = 1.f - 0.35f * (vx * vx + vy * vy) * 2.f;
            auto tone = [](float c) { c = std::max(c, 0.f); return c / (1.f + c * 0.65f) * 1.25f; };
            float n = noise(rng) / 255.f * 1.5f;
            r = tone(r * vig) + n; g = tone(g * vig) + n; b = tone(b * vig) + n;
            d[y * ds + x] = pack(clampf(r, 0, 1) * 255.f, clampf(g, 0, 1) * 255.f, clampf(b, 0, 1) * 255.f, 255.f);
        }
    }
    return img;
}

}  // namespace ryu
