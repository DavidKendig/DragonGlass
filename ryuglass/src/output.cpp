#include "desktop.hpp"
#include "server.hpp"
#include "shell.hpp"

namespace ryu {

Output::Output(Server* s, wlr_output* o) : srv(s), wo(o) {
    o->data = this;
    wlr_output_init_render(wo, srv->allocator, srv->renderer);
    wlr_damage_ring_init(&ring);
    applyMode(false);
    wlr_output_layout_add_auto(srv->layout, wo);

    onFrame.connect(&wo->events.frame, [this](void*) { frame(); });
    onRequestState.connect(&wo->events.request_state, [this](void* d) {
        auto* e = static_cast<wlr_output_event_request_state*>(d);
        wlr_output_commit_state(wo, e->state);
        ensureBuffers();
        srv->shell->layout();
        srv->damageAll();
    });
    onDamage.connect(&wo->events.damage, [this](void* d) {
        // software cursor moved: re-copy that area from the shadow buffer
        auto* e = static_cast<wlr_output_event_damage*>(d);
        Region r;
        pixman_region32_copy(r.raw(), const_cast<pixman_region32_t*>(e->damage));
        Rect b = box();
        r.translate(b.x, b.y);
        pending.add(r);
        wlr_output_schedule_frame(wo);
    });
    onNeedsFrame.connect(&wo->events.needs_frame, [this](void*) { wlr_output_schedule_frame(wo); });
    onDestroy.connect(&wo->events.destroy, [this](void*) {
        auto& outs = srv->outputs;
        Server* s = srv;
        outs.erase(std::remove_if(outs.begin(), outs.end(), [this](auto& u) { return u.get() == this; }), outs.end());
        s->shell->layout();
        s->damageAll();
    });
    doneTimer = wl_event_loop_add_timer(srv->loop, [](void* d) {
        static_cast<Output*>(d)->sendFrameDone();
        return 0;
    }, this);
}

Output::~Output() {
    if (doneTimer) wl_event_source_remove(doneTimer);
    wlr_damage_ring_finish(&ring);
    if (shadow) pixman_image_unref(shadow);
    if (wallpaper) pixman_image_unref(wallpaper);
    if (wallpaperBlur) pixman_image_unref(wallpaperBlur);
    if (wallpaperPrev) pixman_image_unref(wallpaperPrev);
    wo->data = nullptr;
}

Rect Output::box() const {
    wlr_box b;
    wlr_output_layout_get_box(srv->layout, wo, &b);
    if (wlr_box_empty(&b)) return {0, 0, wo->width, wo->height};
    return {b.x, b.y, b.width, b.height};
}

static bool parseMode(const std::string& s, int& w, int& h) {
    return sscanf(s.c_str(), "%dx%d", &w, &h) == 2 && w > 0 && h > 0;
}

wlr_output_mode* Output::findMode(int w, int h) const {
    wlr_output_mode *best = nullptr, *m;
    wl_list_for_each(m, &wo->modes, link) {
        if (m->width == w && m->height == h && (!best || m->refresh > best->refresh)) best = m;
    }
    return best;
}

// Picks and applies a mode.
//  poll == false: startup. Configured WIDTHxHEIGHT, else the preferred mode; virtual GPUs
//                 often prefer 800x600/1024x768, so a comfortable 1280x800 is used instead.
//  poll == true:  hot-plug poll. Follows the preferred mode only when it *changes*, i.e. the
//                 host asked for a new size (VirtualBox/QEMU window resize).
void Output::applyMode(bool poll) {
    wlr_output_mode* pref = wlr_output_preferred_mode(wo);
    wlr_output_mode* want = nullptr;
    if (poll) {
        if (!pref || (pref->width == lastPrefW && pref->height == lastPrefH)) return;
        lastPrefW = pref->width;
        lastPrefH = pref->height;
        if (wo->current_mode && pref->width == wo->current_mode->width && pref->height == wo->current_mode->height)
            return;
        want = pref;
    } else {
        if (pref) { lastPrefW = pref->width; lastPrefH = pref->height; }
        int cw = 0, ch = 0;
        if (parseMode(srv->cfg.mode, cw, ch)) want = findMode(cw, ch);
        if (!want && pref && (pref->width < 1280 || pref->height < 720) && !wl_list_empty(&wo->modes)) {
            const int prefs[][2] = {{1280, 800}, {1280, 720}, {1366, 768}, {1440, 900}};
            for (auto& p : prefs)
                if ((want = findMode(p[0], p[1]))) break;
        }
        if (!want) want = pref;
    }
    commitMode(want, poll);
}

bool Output::setMode(int w, int h) {
    wlr_output_mode* m = findMode(w, h);
    if (!m) return false;
    commitMode(m, true);
    return wo->current_mode == m;
}

void Output::commitMode(wlr_output_mode* want, bool relayout) {
    bool preferredOnly = relayout;
    wlr_output_state st;
    wlr_output_state_init(&st);
    wlr_output_state_set_enabled(&st, true);
    if (want) wlr_output_state_set_mode(&st, want);
    bool ok = wlr_output_commit_state(wo, &st);
    wlr_output_state_finish(&st);
    if (!ok && want) {  // fall back to any working mode
        wlr_output_mode* m;
        wl_list_for_each(m, &wo->modes, link) {
            wlr_output_state_init(&st);
            wlr_output_state_set_enabled(&st, true);
            wlr_output_state_set_mode(&st, m);
            ok = wlr_output_commit_state(wo, &st);
            wlr_output_state_finish(&st);
            if (ok) break;
        }
    }
    if (preferredOnly && ok) {
        wlr_log(WLR_INFO, "output %s: switched to %dx%d", wo->name, wo->width, wo->height);
        ensureBuffers();
        srv->shell->layout();
        for (View* v : srv->views)
            if (v->maximized) { v->setMaximized(false); v->setMaximized(true); }
        srv->damageAll();
    }
}

void Output::ensureBuffers() {
    int w = wo->width, h = wo->height;
    if (w <= 0 || h <= 0) return;
    if (shadow && pixman_image_get_width(shadow) == w && pixman_image_get_height(shadow) == h) return;
    if (shadow) pixman_image_unref(shadow);
    shadow = createImage(w, h, false);
    setWallpaper(srv->loadWallpaperFor(w, h), false);
}

// Installs a new wallpaper (already w x h). With `fade`, the old one cross-fades out.
void Output::setWallpaper(pixman_image_t* img, bool fade) {
    if (!img) return;
    int w = pixman_image_get_width(img), h = pixman_image_get_height(img);
    if (wallpaperPrev) pixman_image_unref(wallpaperPrev);
    wallpaperPrev = nullptr;
    if (fade && wallpaper && pixman_image_get_width(wallpaper) == w && pixman_image_get_height(wallpaper) == h) {
        wallpaperPrev = wallpaper;
        fadeStart = nowMs();
    } else if (wallpaper) {
        pixman_image_unref(wallpaper);
    }
    wallpaper = img;
    if (wallpaperBlur) pixman_image_unref(wallpaperBlur);
    // Cheap, smooth blur for Launchpad: shrink 16x with an area filter, stretch back bilinearly.
    pixman_image_t* small = scaleImage(wallpaper, std::max(1, w / 16), std::max(1, h / 16));
    wallpaperBlur = createImage(w, h, false);
    {
        pixman_transform_t t;
        pixman_transform_init_scale(&t, pixman_double_to_fixed((double)pixman_image_get_width(small) / w),
                                    pixman_double_to_fixed((double)pixman_image_get_height(small) / h));
        pixman_image_set_transform(small, &t);
        pixman_image_set_filter(small, PIXMAN_FILTER_BILINEAR, nullptr, 0);
        pixman_image_set_repeat(small, PIXMAN_REPEAT_PAD);
        pixman_image_composite32(PIXMAN_OP_SRC, small, nullptr, wallpaperBlur, 0, 0, 0, 0, 0, 0, w, h);
        pixman_color_t dim{0, 0, 0, 0x5000};
        pixman_image_t* solid = pixman_image_create_solid_fill(&dim);
        pixman_image_composite32(PIXMAN_OP_OVER, solid, nullptr, wallpaperBlur, 0, 0, 0, 0, 0, 0, w, h);
        pixman_image_unref(solid);
    }
    pixman_image_unref(small);
    pending.add(box());
    wlr_damage_ring_add_whole(&ring);
    wlr_output_schedule_frame(wo);
}

void Output::drawWallpaper(Painter& p) {
    Rect b = box();
    p.blit(wallpaper, b);
    if (!wallpaperPrev) return;
    constexpr float kFadeMs = 1600.f;
    float t = (nowMs() - fadeStart) / kFadeMs;
    if (t >= 1.f) {
        pixman_image_unref(wallpaperPrev);
        wallpaperPrev = nullptr;
        return;
    }
    float e = t * t * (3.f - 2.f * t);  // smoothstep
    p.image(wallpaperPrev, b, 1.f - e);
    srv->damage(b);  // keep the cross-fade going next frame
}

void Output::sendFrameDone() {
    timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    Rect b = box();
    auto send = [&](View* v) {
        if (!v->mapped || v->minimized) return;
        if (b.intersect(v->bounds()).empty()) return;
        v->forEachSurface([&](wlr_surface* s, int, int) { wlr_surface_send_frame_done(s, &now); });
    };
    for (View* v : srv->views) send(v);
    for (View* v : srv->unmanaged) send(v);
    lastDone = nowMs();
}

void Output::frame() {
    if (!wo->enabled || !shadow) return;
    Rect ob = box();
    Region dmg = pending;
    dmg.clip(ob);
    pending.clear();
    if (dmg.empty()) {
        // Nothing changed on screen: still pace clients' frame callbacks (~60 Hz).
        uint64_t since = nowMs() - lastDone;
        if (since >= 16) sendFrameDone();
        else wl_event_source_timer_update(doneTimer, (int)(16 - since));
        return;
    }
    srv->expandGlassDamage(dmg);
    dmg.clip(ob);
    {
        Painter p(shadow, ob.x, ob.y, dmg);
        srv->renderScene(p, *this);
    }

    wlr_output_state st;
    wlr_output_state_init(&st);
    wlr_render_pass* pass = wlr_output_begin_render_pass(wo, &st, nullptr);
    if (!pass) {
        wlr_output_state_finish(&st);
        pending.add(dmg);
        return;
    }
    Region local = dmg;
    local.translate(-ob.x, -ob.y);
    wlr_damage_ring_add(&ring, local.raw());
    Region bufDmg;
    wlr_damage_ring_rotate_buffer(&ring, st.buffer, bufDmg.raw());
    bufDmg.clip(Rect{0, 0, wo->width, wo->height});
    if (pixman_image_t* target = wlr_pixman_renderer_get_buffer_image(srv->renderer, st.buffer)) {
        pixman_image_set_clip_region32(target, bufDmg.raw());
        pixman_image_composite32(PIXMAN_OP_SRC, shadow, nullptr, target, 0, 0, 0, 0, 0, 0, wo->width, wo->height);
        pixman_image_set_clip_region32(target, nullptr);
    }
    wlr_output_add_software_cursors_to_render_pass(wo, pass, bufDmg.raw());
    wlr_render_pass_submit(pass);
    wlr_output_state_set_damage(&st, bufDmg.raw());
    if (!wlr_output_commit_state(wo, &st)) {
        wlr_damage_ring_add_whole(&ring);
        pending.add(dmg);
    }
    wlr_output_state_finish(&st);
    sendFrameDone();
}

// ---------------------------------------------------------------------------
// Scene
// ---------------------------------------------------------------------------
static void drawTitlebar(Server& srv, Painter& p, View* v, float alpha) {
    Rect tb = v->titlebar();
    if (!p.visible(tb)) return;
    const int R = v->rounded() ? theme::kWindowRadius : 0;
    bool active = v == srv.focused;
    GlassStyle g;
    g.radius = (float)R;
    if (v->blurBehind)  // the body is already glass: keep the bar light so both read as one slab
        g.tint = active ? Color::rgb(0x1a2030, 0.30f) : Color::rgb(0x1a1d26, 0.45f);
    else
        g.tint = active ? Color::rgb(0x26262c, 0.62f) : Color::rgb(0x1e1e22, 0.72f);
    g.saturation = 1.5f;
    g.refraction = 0.f;
    g.rim = 0.55f;
    g.edgeShade = 0.f;
    g.blurRadius = 3;
    p.glass(Rect{tb.x, tb.y, tb.w, tb.h + R}, g, alpha, &tb);
    // hairline between title bar and content
    p.fill(Rect{tb.x, tb.bottom() - 1, tb.w, 1}, Color::rgb(0x000000, 0.35f * alpha));

    // traffic lights
    const Color lights[3] = {Color::rgb(0xff5f57), Color::rgb(0xfebc2e), Color::rgb(0x28c840)};
    bool hover = v->hoverPart == Part::Close || v->hoverPart == Part::Minimize || v->hoverPart == Part::Maximize;
    float cy = tb.y + tb.h / 2.f;
    for (int i = 0; i < 3; ++i) {
        float cx = tb.x + 20.f + i * 20.f;
        Color c = (active || hover) ? lights[i] : Color::rgb(0x4a4a50);
        c.a *= alpha;
        p.circle(cx, cy, 6.5f, c);
        p.circle(cx, cy - 2.5f, 3.5f, Color::rgb(0xffffff, 0.18f * alpha));  // glossy highlight
        if (hover) {
            Font& f = srv.fonts->ui(11, 800);
            const char* glyph = i == 0 ? "\xC3\x97" : (i == 1 ? "\xE2\x88\x92" : "+");
            int gw = f.measure(glyph);
            p.text((int)(cx - gw / 2.f), (int)(cy + 4), glyph, f, Color::rgb(0x3b0d0c, 0.85f * alpha));
        }
    }
    // title
    Font& f = srv.fonts->ui(13, 600);
    int maxw = tb.w - 180;
    if (maxw > 20 && !v->title.empty()) {
        int tw = std::min(f.measure(v->title), maxw);
        int tx = tb.x + (tb.w - tw) / 2;
        tx = std::max(tx, tb.x + 84);
        p.text(tx, tb.y + tb.h / 2 + 5, v->title, f, Color::rgb(0xffffff, (active ? 0.92f : 0.5f) * alpha), maxw);
    }
}

static void drawSurfaces(Server& srv, Painter& p, View* v, float alpha) {
    const bool round = v->rounded();
    Rect shape = v->ssd ? Rect{v->x, v->y - theme::kWindowRadius, v->w, v->h + theme::kWindowRadius} : v->content();
    wlr_surface* root = v->surface();
    v->forEachSurface([&](wlr_surface* s, int sx, int sy) {
        wlr_texture* tex = wlr_surface_get_texture(s);
        if (!tex) return;
        pixman_image_t* img = wlr_pixman_texture_get_image(tex);
        if (!img) return;
        Rect dst{sx, sy, s->current.width, s->current.height};
        if (!p.visible(dst)) return;
        wlr_fbox src;
        wlr_surface_get_buffer_source_box(s, &src);
        pixman_format_code_t fmt = pixman_image_get_format(img);
        bool opaque = PIXMAN_FORMAT_A(fmt) == 0;
        // Hold shm access while reading client memory (guards against SIGBUS).
        wlr_buffer* srcBuf = s->buffer ? s->buffer->source : nullptr;
        void* data;
        uint32_t f;
        size_t stride;
        bool access = srcBuf && wlr_buffer_begin_data_ptr_access(srcBuf, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &f, &stride);
        const CornerMasks* masks = (round && s == root && alpha >= 0.999f) ? srv.cornerMasks.get() : nullptr;
        p.surface(img, dst, FBox{src.x, src.y, src.width, src.height}, opaque, alpha, masks, shape);
        if (access) wlr_buffer_end_data_ptr_access(srcBuf);
    });
}

void Server::renderScene(Painter& p, Output& o) {
    if (locked()) {
        lockscreen->render(p, o);
        return;
    }
    if (shell->hidesWindows()) {
        shell->renderBackdrop(p, o);
        shell->render(p, o);
        return;
    }
    o.drawWallpaper(p);
    if (desktop) desktop->render(p, o);
    uint64_t now = nowMs();
    for (View* v : views) {
        if (!v->mapped || v->minimized) continue;
        Rect b = v->bounds();
        if (!p.visible(b)) continue;
        float alpha = 1.f;
        uint64_t age = now - v->mapTime;
        if (age < 180) {
            alpha = easeOutCubic(age / 180.f);
            damage(b);  // keep the fade-in going next frame
        }
        Rect fr = v->frame();
        if (v->rounded()) p.shadow(fr, v == focused ? *shadowActive : *shadowInactive, alpha);
        if (v->blurBehind) {
            // Frosted, refractive glass slab under translucent windows (terminal, Verso, picker).
            GlassStyle g;
            g.radius = v->rounded() ? (float)theme::kWindowRadius : 0.f;
            g.tint = Color::rgb(0xdfe8ff, 0.07f);
            g.saturation = 1.9f;
            g.brightness = 1.05f;
            g.refraction = 9.f;
            g.rimWidth = 16.f;
            g.rim = 0.8f;
            g.edgeShade = 0.06f;
            g.blurRadius = 4;
            p.glass(fr, g, alpha);
        }
        if (v->ssd && !v->fullscreen) drawTitlebar(*this, p, v, alpha);
        drawSurfaces(*this, p, v, alpha);
        if (v->blurBehind && v->rounded()) p.rim(fr, (float)theme::kWindowRadius, (v == focused ? 1.f : 0.6f) * alpha);
        else if (v->rounded()) p.ring(fr, (float)theme::kWindowRadius, 1.f, Color::rgb(0xffffff, 0.10f * alpha));
    }
    for (View* u : unmanaged)
        if (u->mapped) drawSurfaces(*this, p, u, 1.f);
    shell->render(p, o);
}

}  // namespace ryu
