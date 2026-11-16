#include <algorithm>

#include "server.hpp"
#include "shell.hpp"

namespace ryu {

static wlr_box xdgGeometry(wlr_xdg_toplevel* t) { return t->base->geometry; }

View::View(Server* s, wlr_xdg_toplevel* t) : srv(s), xdg(t) {
    t->base->data = this;
    initXdg();
}

View::View(Server* s, wlr_xwayland_surface* x) : srv(s), xw(x) {
    x->data = this;
    unmanaged = x->override_redirect;
    initXw();
}

View::~View() {
    if (xdg) xdg->base->data = nullptr;
    if (xw) xw->data = nullptr;
}

wlr_surface* View::surface() const {
    if (xdg) return xdg->base->surface;
    if (xw) return xw->surface;
    return nullptr;
}

// ---------------------------------------------------------------------------
// xdg-shell toplevels
// ---------------------------------------------------------------------------
void View::initXdg() {
    wlr_surface* s = xdg->base->surface;
    srv->owners[s] = this;
    onMap.connect(&s->events.map, [this](void*) { handleMap(); });
    onUnmap.connect(&s->events.unmap, [this](void*) { handleUnmap(); });
    onCommit.connect(&s->events.commit, [this](void*) {
        if (xdg->base->initial_commit) {
            // Let the client pick its size; tell it what we support.
            wlr_xdg_toplevel_set_wm_capabilities(xdg, WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |
                                                          WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE |
                                                          WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN);
            Rect wa = srv->workArea();
            wlr_xdg_toplevel_set_bounds(xdg, wa.w, wa.h - theme::kTitlebar);
            wlr_xdg_toplevel_set_size(xdg, 0, 0);
            applyDecorationMode();
            return;
        }
        if (!mapped) return;
        updateGeometryFromClient();
    });
    onDestroy.connect(&xdg->events.destroy, [this](void*) { srv->onViewDestroyed(this); });
    onReqMove.connect(&xdg->events.request_move, [this](void*) { srv->beginMove(this); });
    onReqResize.connect(&xdg->events.request_resize, [this](void* d) {
        auto* e = static_cast<wlr_xdg_toplevel_resize_event*>(d);
        srv->beginResize(this, e->edges);
    });
    onReqMax.connect(&xdg->events.request_maximize, [this](void*) {
        if (xdg->base->initialized) setMaximized(xdg->requested.maximized);
    });
    onReqFull.connect(&xdg->events.request_fullscreen, [this](void*) {
        if (xdg->base->initialized) setFullscreen(xdg->requested.fullscreen);
    });
    onReqMin.connect(&xdg->events.request_minimize, [this](void*) { setMinimized(true); });
    onTitle.connect(&xdg->events.set_title, [this](void*) {
        title = xdg->title ? xdg->title : "";
        if (mapped && ssd) srv->damage(titlebar());
        if (srv->focused == this) srv->shell->focusChanged();
    });
    onAppId.connect(&xdg->events.set_app_id, [this](void*) {
        appId = xdg->app_id ? xdg->app_id : "";
        if (mapped) srv->shell->viewsChanged();
    });
}

void View::applyDecorationMode() {
    if (!xdg) return;
    bool server = deco != nullptr;
    if (deco && xdg->base->initialized)
        wlr_xdg_toplevel_decoration_v1_set_mode(deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    if (server != ssd) {
        if (mapped) damageAll();
        ssd = server;
        if (mapped) damageAll();
    }
}

// ---------------------------------------------------------------------------
// XWayland surfaces
// ---------------------------------------------------------------------------
void View::initXw() {
    onDestroy.connect(&xw->events.destroy, [this](void*) { srv->onViewDestroyed(this); });
    onAssociate.connect(&xw->events.associate, [this](void*) {
        wlr_surface* s = xw->surface;
        srv->owners[s] = this;
        onMap.connect(&s->events.map, [this](void*) { handleMap(); });
        onUnmap.connect(&s->events.unmap, [this](void*) { handleUnmap(); });
        onCommit.connect(&s->events.commit, [this](void*) {
            if (mapped) updateGeometryFromClient();
        });
    });
    onDissociate.connect(&xw->events.dissociate, [this](void*) {
        if (xw->surface) srv->owners.erase(xw->surface);
        onMap.disconnect();
        onUnmap.disconnect();
        onCommit.disconnect();
    });
    onReqConfigure.connect(&xw->events.request_configure, [this](void* d) {
        auto* e = static_cast<wlr_xwayland_surface_configure_event*>(d);
        if (!mapped || unmanaged) {
            wlr_xwayland_surface_configure(xw, e->x, e->y, e->width, e->height);
            if (unmanaged) { damageAll(); x = e->x; y = e->y; w = e->width; h = e->height; damageAll(); }
            return;
        }
        // Mapped managed window: honour the size, keep our placement.
        wlr_xwayland_surface_configure(xw, (int16_t)x, (int16_t)y, e->width, e->height);
    });
    onSetGeom.connect(&xw->events.set_geometry, [this](void*) {
        if (unmanaged && mapped) {
            damageAll();
            x = xw->x; y = xw->y; w = xw->width; h = xw->height;
            damageAll();
        }
    });
    onReqActivate.connect(&xw->events.request_activate, [this](void*) {
        if (mapped && !unmanaged) srv->focusView(this);
    });
    onReqMove.connect(&xw->events.request_move, [this](void*) { srv->beginMove(this); });
    onReqResize.connect(&xw->events.request_resize, [this](void* d) {
        auto* e = static_cast<wlr_xwayland_resize_event*>(d);
        srv->beginResize(this, e->edges);
    });
    onReqMax.connect(&xw->events.request_maximize, [this](void*) {
        setMaximized(xw->maximized_vert && xw->maximized_horz ? true : !maximized);
    });
    onReqFull.connect(&xw->events.request_fullscreen, [this](void*) { setFullscreen(xw->fullscreen); });
    onReqMin.connect(&xw->events.request_minimize, [this](void* d) {
        auto* e = static_cast<wlr_xwayland_minimize_event*>(d);
        setMinimized(e->minimize);
    });
    onTitle.connect(&xw->events.set_title, [this](void*) {
        title = xw->title ? xw->title : "";
        if (mapped && ssd) srv->damage(titlebar());
        if (srv->focused == this) srv->shell->focusChanged();
    });
    onAppId.connect(&xw->events.set_class, [this](void*) {
        appId = xw->class_ ? xw->class_ : "";
        if (mapped) srv->shell->viewsChanged();
    });
    onSetDecorations.connect(&xw->events.set_decorations, [this](void*) {
        bool want = !(xw->decorations & (WLR_XWAYLAND_SURFACE_DECORATIONS_NO_TITLE | WLR_XWAYLAND_SURFACE_DECORATIONS_NO_BORDER));
        if (mapped && want != ssd) { damageAll(); ssd = want; damageAll(); }
    });
}

// ---------------------------------------------------------------------------
// Map / unmap
// ---------------------------------------------------------------------------
void View::handleMap() {
    mapped = true;
    mapTime = nowMs();
    if (xdg) {
        title = xdg->title ? xdg->title : "";
        appId = xdg->app_id ? xdg->app_id : "";
        wlr_box g = xdgGeometry(xdg);
        w = g.width;
        h = g.height;
        if (w <= 0 || h <= 0) {
            w = xdg->base->surface->current.width;
            h = xdg->base->surface->current.height;
        }
    } else if (xw) {
        title = xw->title ? xw->title : "";
        appId = xw->class_ ? xw->class_ : "";
        w = xw->width;
        h = xw->height;
        if (unmanaged) {
            x = xw->x;
            y = xw->y;
        } else {
            ssd = !(xw->decorations & (WLR_XWAYLAND_SURFACE_DECORATIONS_NO_TITLE | WLR_XWAYLAND_SURFACE_DECORATIONS_NO_BORDER));
        }
    }
    for (const auto& b : srv->cfg.blurApps)
        if (toLower(appId) == toLower(b)) blurBehind = true;
    if (!placed && !unmanaged) place();
    sendEnterOutputs();
    srv->onViewMapped(this);
}

void View::handleUnmap() {
    damageAll();
    mapped = false;
    srv->onViewUnmapped(this);
}

void View::place() {
    placed = true;
    Rect wa = srv->workArea();
    int th = titleH();
    if (xw && !xw->override_redirect && (xw->x != 0 || xw->y != 0) && xw->x >= wa.x && xw->y >= wa.y + th) {
        // honour explicit X11 placement when it is on screen
        x = xw->x;
        y = xw->y;
    } else {
        // centre in the work area, cascading a little per window
        int n = 0;
        for (View* v : srv->views)
            if (v != this && v->mapped && !v->unmanaged) ++n;
        int off = (n % 6) * 28;
        x = wa.x + std::max(0, (wa.w - w) / 2) + off;
        y = wa.y + th + std::max(0, (wa.h - th - h) / 2 - 20) + off;
    }
    // A window that fits stays wholly inside the work area (the cascade offset must not
    // push it under the dock or off the screen); a larger one keeps its title bar reachable.
    if (w <= wa.w) x = std::clamp(x, wa.x, wa.right() - w);
    else x = std::clamp(x, wa.x - w + 120, wa.right() - 120);
    if (th + h <= wa.h) y = std::clamp(y, wa.y + th, wa.bottom() - h);
    else y = std::clamp(y, wa.y + th, std::max(wa.y + th, wa.bottom() - 60));
    if (xw) wlr_xwayland_surface_configure(xw, (int16_t)x, (int16_t)y, (uint16_t)std::max(1, w), (uint16_t)std::max(1, h));
}

void View::updateGeometryFromClient() {
    int nw = w, nh = h;
    if (xdg) {
        wlr_box g = xdgGeometry(xdg);
        nw = g.width;
        nh = g.height;
    } else if (xw) {
        nw = xw->width;
        nh = xw->height;
        if (unmanaged) { x = xw->x; y = xw->y; }
    }
    if (nw <= 0 || nh <= 0) return;
    if (nw != w || nh != h) {
        damageAll();
        // keep the opposite edge fixed during interactive left/top resizes
        if (srv->grab_ == Server::Grab::Resize && srv->grabView_ == this) {
            if (srv->grabEdges_ & WLR_EDGE_LEFT) x = srv->grabGeom_.right() - nw;
            if (srv->grabEdges_ & WLR_EDGE_TOP) y = srv->grabGeom_.bottom() - nh;
            if (xw) wlr_xwayland_surface_configure(xw, (int16_t)x, (int16_t)y, (uint16_t)nw, (uint16_t)nh);
        }
        w = nw;
        h = nh;
        damageAll();
    }
}

void View::sendEnterOutputs() {
    for (auto& o : srv->outputs) {
        Rect ob = o->box();
        if (!ob.intersect(frame()).empty())
            forEachSurface([&](wlr_surface* s, int, int) { wlr_surface_send_enter(s, o->wo); });
    }
}

// ---------------------------------------------------------------------------
// Geometry helpers
// ---------------------------------------------------------------------------
void View::forEachSurface(const std::function<void(wlr_surface*, int, int)>& fn) const {
    struct Ctx {
        const std::function<void(wlr_surface*, int, int)>* fn;
        int ox, oy;
    };
    if (xdg) {
        wlr_box g = xdgGeometry(xdg);
        Ctx c{&fn, x - g.x, y - g.y};
        wlr_xdg_surface_for_each_surface(
            xdg->base,
            [](wlr_surface* s, int sx, int sy, void* d) {
                auto* c = static_cast<Ctx*>(d);
                (*c->fn)(s, c->ox + sx, c->oy + sy);
            },
            &c);
    } else if (xw && xw->surface) {
        Ctx c{&fn, x, y};
        wlr_surface_for_each_surface(
            xw->surface,
            [](wlr_surface* s, int sx, int sy, void* d) {
                auto* c = static_cast<Ctx*>(d);
                (*c->fn)(s, c->ox + sx, c->oy + sy);
            },
            &c);
    }
}

Rect View::bounds() const {
    Rect b = frame();
    forEachSurface([&](wlr_surface* s, int sx, int sy) { b = b.unite(Rect{sx, sy, s->current.width, s->current.height}); });
    if (rounded()) b = b.unite(srv->shadowActive->bounds(frame()));
    if (blurBehind || ssd) b = b.inflate(2);
    return b;
}

void View::damageAll() {
    srv->damage(lastBounds);
    if (mapped) {
        lastBounds = bounds();
        srv->damage(lastBounds);
    }
}

wlr_surface* View::surfaceAt(double lx, double ly, double* sx, double* sy) const {
    if (xdg) {
        wlr_box g = xdgGeometry(xdg);
        double ox = x - g.x, oy = y - g.y;
        return wlr_xdg_surface_surface_at(xdg->base, lx - ox, ly - oy, sx, sy);
    }
    if (xw && xw->surface) return wlr_surface_surface_at(xw->surface, lx - x, ly - y, sx, sy);
    return nullptr;
}

Part View::hitTest(double lx, double ly, uint32_t* edges) const {
    *edges = 0;
    if (unmanaged) {
        double sx, sy;
        return surfaceAt(lx, ly, &sx, &sy) ? Part::Content : Part::None;
    }
    Rect f = frame();
    // popups first: they may extend outside the frame
    double sx, sy;
    if (xdg) {
        wlr_box g = xdgGeometry(xdg);
        if (wlr_xdg_surface_popup_surface_at(xdg->base, lx - (x - g.x), ly - (y - g.y), &sx, &sy)) return Part::Content;
    }
    if (ssd && f.contains(lx, ly) && ly < y) {
        Rect tb = titlebar();
        double cy = tb.y + tb.h / 2.0;
        for (int i = 0; i < 3; ++i) {
            double cx = tb.x + 20 + i * 20;
            if ((lx - cx) * (lx - cx) + (ly - cy) * (ly - cy) <= 8.5 * 8.5)
                return i == 0 ? Part::Close : (i == 1 ? Part::Minimize : Part::Maximize);
        }
        return Part::Titlebar;
    }
    if (surfaceAt(lx, ly, &sx, &sy)) return Part::Content;
    if (!maximized && !fullscreen) {
        Rect outer = f.inflate(theme::kResizeBorder);
        if (outer.contains(lx, ly) && !f.contains(lx, ly)) {
            if (lx < f.x) *edges |= WLR_EDGE_LEFT;
            if (lx >= f.right()) *edges |= WLR_EDGE_RIGHT;
            if (ly < f.y) *edges |= WLR_EDGE_TOP;
            if (ly >= f.bottom()) *edges |= WLR_EDGE_BOTTOM;
            return Part::Border;
        }
    }
    if (f.contains(lx, ly)) return Part::Content;
    return Part::None;
}

// ---------------------------------------------------------------------------
// State changes
// ---------------------------------------------------------------------------
void View::setActivated(bool on) {
    activated = on;
    if (xdg) wlr_xdg_toplevel_set_activated(xdg, on);
    if (xw) {
        wlr_xwayland_surface_activate(xw, on);
        if (on) wlr_xwayland_surface_restack(xw, nullptr, XCB_STACK_MODE_ABOVE);
    }
    if (mapped) damageAll();
}

void View::close() {
    if (xdg) wlr_xdg_toplevel_send_close(xdg);
    if (xw) wlr_xwayland_surface_close(xw);
}

void View::moveTo(int nx, int ny) {
    if (nx == x && ny == y) return;
    damageAll();
    x = nx;
    y = ny;
    if (xw) wlr_xwayland_surface_configure(xw, (int16_t)x, (int16_t)y, (uint16_t)w, (uint16_t)h);
    damageAll();
    sendEnterOutputs();
}

void View::resize(int nw, int nh) {
    nw = std::max(nw, 120);
    nh = std::max(nh, 60);
    if (xdg) wlr_xdg_toplevel_set_size(xdg, nw, nh);
    if (xw) wlr_xwayland_surface_configure(xw, (int16_t)x, (int16_t)y, (uint16_t)nw, (uint16_t)nh);
}

void View::setMaximized(bool on) {
    if (unmanaged || on == maximized) {
        if (xdg && xdg->base->initialized) wlr_xdg_surface_schedule_configure(xdg->base);
        return;
    }
    damageAll();
    if (on) {
        restoreGeom = content();
        Rect wa = srv->workArea();
        int th = ssd ? theme::kTitlebar : 0;
        maximized = true;
        moveTo(wa.x, wa.y + th);
        resize(wa.w, wa.h - th);
    } else {
        maximized = false;
        moveTo(restoreGeom.x, restoreGeom.y);
        resize(restoreGeom.w, restoreGeom.h);
    }
    if (xdg) wlr_xdg_toplevel_set_maximized(xdg, on);
    if (xw) wlr_xwayland_surface_set_maximized(xw, on, on);
    damageAll();
}

void View::setFullscreen(bool on) {
    if (unmanaged || on == fullscreen) {
        if (xdg && xdg->base->initialized) wlr_xdg_surface_schedule_configure(xdg->base);
        return;
    }
    damageAll();
    if (on) {
        if (!maximized) restoreGeom = content();
        Rect s = srv->screen();
        fullscreen = true;
        moveTo(s.x, s.y);
        resize(s.w, s.h);
    } else {
        fullscreen = false;
        moveTo(restoreGeom.x, restoreGeom.y);
        resize(restoreGeom.w, restoreGeom.h);
    }
    if (xdg) wlr_xdg_toplevel_set_fullscreen(xdg, on);
    if (xw) wlr_xwayland_surface_set_fullscreen(xw, on);
    srv->damageAll();
}

void View::setMinimized(bool on) {
    if (on == minimized || unmanaged) return;
    damageAll();
    minimized = on;
    if (xw) wlr_xwayland_surface_set_minimized(xw, on);
    if (on && srv->focused == this) {
        srv->focused = nullptr;
        setActivated(false);
        srv->cycleFocus(false);
    }
    if (!on) srv->focusView(this);
    damageAll();
    srv->shell->viewsChanged();
}

}  // namespace ryu
