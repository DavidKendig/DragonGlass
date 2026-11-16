#include "server.hpp"

#include <linux/input-event-codes.h>
#include <signal.h>
#include <sys/stat.h>

#include <algorithm>
#include <fstream>
#include <random>
#include <sstream>

#include "desktop.hpp"
#include "shell.hpp"
#include "wallpaper.hpp"

namespace ryu {

// ---------------------------------------------------------------------------
// Config
// ---------------------------------------------------------------------------
static std::vector<std::string> splitList(const std::string& v) {
    std::vector<std::string> out;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, ',')) {
        item = trim(item);
        if (!item.empty()) out.push_back(item);
    }
    return out;
}

void Config::load(const std::string& path) {
    std::istringstream in(readFile(path));
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == '[') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "mode") mode = v;
        else if (k == "terminal") terminal = v;
        else if (k == "wallpaper") wallpaper = v;
        else if (k == "wallpapers") wallpaperDir = v;
        else if (k == "wallpaper_interval") {
            wallpaperInterval = std::max(0, atoi(v.c_str()));
            if (wallpaperInterval > 0 && wallpaperInterval < 10) wallpaperInterval = 10;
        }
        else if (k == "dock") dock = splitList(v);
        else if (k == "blur_apps") blurApps = splitList(v);
        else if (k == "login") login = !(v == "no" || v == "false" || v == "0");
        else if (k == "lock_after") lockAfter = std::max(0, atoi(v.c_str()));
        else if (k == "icon_theme") iconTheme = v;
    }
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------
Server::Server() = default;

// wlroots asserts that no listeners remain on objects it destroys, so tear down in order:
// clients (views), our hooks, XWayland, the backend (outputs/inputs), then the globals.
Server::~Server() {
    if (!display) return;
    wl_display_destroy_clients(display);
    for (Hook* h : {&onNewOutput, &onNewInput, &onNewToplevel, &onNewPopup, &onNewDeco, &onNewSurface,
                    &onCursorMotion, &onCursorMotionAbs, &onCursorButton, &onCursorAxis, &onCursorFrame,
                    &onReqCursor, &onReqSelection, &onReqPrimarySelection, &onCursorShape, &onActivate,
                    &onXwReady, &onXwNewSurface, &onKdeDeco})
        h->disconnect();
    for (wl_event_source* s : {sigint_, sigterm_, modeTimer_, wallpaperTimer_})
        if (s) wl_event_source_remove(s);
    if (xwayland) wlr_xwayland_destroy(xwayland);
    for (View* v : std::vector<View*>(views)) onViewDestroyed(v);
    if (backend) wlr_backend_destroy(backend);  // fires output/keyboard destroy hooks (needs shell)
    outputs.clear();
    keyboards.clear();
    popups_.clear();
    surfaces_.clear();
    lockscreen.reset();
    shell.reset();
    if (xcursor) wlr_xcursor_manager_destroy(xcursor);
    if (cursor) wlr_cursor_destroy(cursor);
    if (allocator) wlr_allocator_destroy(allocator);
    if (renderer) wlr_renderer_destroy(renderer);
    wl_display_destroy(display);
}

bool Server::init() {
    display = wl_display_create();
    loop = wl_display_get_event_loop(display);
    backend = wlr_backend_autocreate(loop, &session);
    if (!backend) {
        wlr_log(WLR_ERROR, "failed to create backend");
        return false;
    }
    // Software renderer on purpose: the desktop never loads Mesa/LLVM, keeping RSS low,
    // and it behaves identically on every virtual GPU (VMSVGA, VBoxVGA, virtio, bochs).
    renderer = wlr_pixman_renderer_create();
    if (!renderer || !wlr_renderer_init_wl_display(renderer, display)) return false;
    allocator = wlr_allocator_autocreate(backend, renderer);
    if (!allocator) {
        wlr_log(WLR_ERROR, "failed to create allocator");
        return false;
    }
    compositor = wlr_compositor_create(display, 6, renderer);
    wlr_subcompositor_create(display);
    wlr_data_device_manager_create(display);
    wlr_primary_selection_v1_device_manager_create(display);
    wlr_data_control_manager_v1_create(display);
    wlr_viewporter_create(display);
    wlr_single_pixel_buffer_manager_v1_create(display);
    wlr_screencopy_manager_v1_create(display);
    layout = wlr_output_layout_create(display);
    wlr_xdg_output_manager_v1_create(display, layout);
    xdgShell = wlr_xdg_shell_create(display, 6);
    decoMgr = wlr_xdg_decoration_manager_v1_create(display);
    kdeDecoMgr = wlr_server_decoration_manager_create(display);
    wlr_server_decoration_manager_set_default_mode(kdeDecoMgr, WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
    activation = wlr_xdg_activation_v1_create(display);
    cursorShape = wlr_cursor_shape_manager_v1_create(display, 1);

    cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(cursor, layout);
    const char* theme = getenv("XCURSOR_THEME");
    int csize = getenv("XCURSOR_SIZE") ? atoi(getenv("XCURSOR_SIZE")) : 24;
    xcursor = wlr_xcursor_manager_create(theme, csize > 0 ? csize : 24);
    wlr_xcursor_manager_load(xcursor, 1);
    seat = wlr_seat_create(display, "seat0");

    fonts = std::make_unique<Fonts>();
    apps = std::make_unique<AppRegistry>(*fonts);
    apps->terminal = cfg.terminal;
    apps->themed = cfg.iconTheme != "original";
    apps->load();
    // Wallpaper: one fixed picture, the generated aurora ("generated"), or (default) a
    // shuffled slideshow of the photos in /usr/share/backgrounds/ryu.
    if (cfg.wallpaper == "generated" || cfg.wallpaper == "ryu-tide") {
        wallpapers_.clear();
    } else if (!cfg.wallpaper.empty()) {
        wallpapers_ = {cfg.wallpaper};
    } else {
        wallpapers_ = listWallpapers(cfg.wallpaperDir);
        std::mt19937 rng((unsigned)time(nullptr) ^ ((unsigned)getpid() << 16));
        std::shuffle(wallpapers_.begin(), wallpapers_.end(), rng);
    }
    shadowActive = std::make_unique<ShadowKit>(theme::kWindowRadius, 16.f, 0.55f, 12);
    shadowInactive = std::make_unique<ShadowKit>(theme::kWindowRadius, 10.f, 0.35f, 6);
    shadowPanel = std::make_unique<ShadowKit>(24, 14.f, 0.35f, 8);
    cornerMasks = std::make_unique<CornerMasks>(theme::kWindowRadius);
    shell = std::make_unique<Shell>(*this);
    lockscreen = std::make_unique<LockScreen>(*this);
    desktop = std::make_unique<DesktopIcons>(*this);
    desktop->scan();

    onNewOutput.connect(&backend->events.new_output, [this](void* d) { handleNewOutput(static_cast<wlr_output*>(d)); });
    onNewInput.connect(&backend->events.new_input, [this](void* d) { handleNewInput(static_cast<wlr_input_device*>(d)); });
    onNewToplevel.connect(&xdgShell->events.new_toplevel, [this](void* d) { new View(this, static_cast<wlr_xdg_toplevel*>(d)); });
    onNewPopup.connect(&xdgShell->events.new_popup, [this](void* d) { trackPopup(static_cast<wlr_xdg_popup*>(d)); });
    onNewSurface.connect(&compositor->events.new_surface, [this](void* d) { trackSurface(static_cast<wlr_surface*>(d)); });
    onNewDeco.connect(&decoMgr->events.new_toplevel_decoration, [this](void* d) {
        auto* deco = static_cast<wlr_xdg_toplevel_decoration_v1*>(d);
        View* v = static_cast<View*>(deco->toplevel->base->data);
        if (!v) return;
        v->deco = deco;
        v->onDecoMode.connect(&deco->events.request_mode, [v](void*) { v->applyDecorationMode(); });
        v->onDecoDestroy.connect(&deco->events.destroy, [v](void*) {
            v->deco = nullptr;
            v->onDecoMode.disconnect();
            v->onDecoDestroy.disconnect();
            if (v->mapped) v->damageAll();
            v->ssd = false;
            if (v->mapped) v->damageAll();
        });
        v->applyDecorationMode();
    });

    onCursorMotion.connect(&cursor->events.motion, [this](void* d) {
        auto* e = static_cast<wlr_pointer_motion_event*>(d);
        wlr_cursor_move(cursor, &e->pointer->base, e->delta_x, e->delta_y);
        processMotion(e->time_msec);
    });
    onCursorMotionAbs.connect(&cursor->events.motion_absolute, [this](void* d) {
        auto* e = static_cast<wlr_pointer_motion_absolute_event*>(d);
        wlr_cursor_warp_absolute(cursor, &e->pointer->base, e->x, e->y);
        processMotion(e->time_msec);
    });
    onCursorButton.connect(&cursor->events.button, [this](void* d) { handleButton(static_cast<wlr_pointer_button_event*>(d)); });
    onCursorAxis.connect(&cursor->events.axis, [this](void* d) {
        auto* e = static_cast<wlr_pointer_axis_event*>(d);
        lockscreen->noteActivity();
        if (locked()) return;
        if (e->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL && shell->pointerAxis(e->delta)) return;
        wlr_seat_pointer_notify_axis(seat, e->time_msec, e->orientation, e->delta, e->delta_discrete, e->source,
                                     e->relative_direction);
    });
    onCursorFrame.connect(&cursor->events.frame, [this](void*) { wlr_seat_pointer_notify_frame(seat); });
    onReqCursor.connect(&seat->events.request_set_cursor, [this](void* d) {
        auto* e = static_cast<wlr_seat_pointer_request_set_cursor_event*>(d);
        if (e->seat_client == seat->pointer_state.focused_client)
            wlr_cursor_set_surface(cursor, e->surface, e->hotspot_x, e->hotspot_y);
    });
    onCursorShape.connect(&cursorShape->events.request_set_shape, [this](void* d) {
        auto* e = static_cast<wlr_cursor_shape_manager_v1_request_set_shape_event*>(d);
        if (e->seat_client == seat->pointer_state.focused_client)
            wlr_cursor_set_xcursor(cursor, xcursor, wlr_cursor_shape_v1_name(e->shape));
    });
    onReqSelection.connect(&seat->events.request_set_selection, [this](void* d) {
        auto* e = static_cast<wlr_seat_request_set_selection_event*>(d);
        wlr_seat_set_selection(seat, e->source, e->serial);
    });
    onReqPrimarySelection.connect(&seat->events.request_set_primary_selection, [this](void* d) {
        auto* e = static_cast<wlr_seat_request_set_primary_selection_event*>(d);
        wlr_seat_set_primary_selection(seat, e->source, e->serial);
    });
    onActivate.connect(&activation->events.request_activate, [this](void* d) {
        auto* e = static_cast<wlr_xdg_activation_v1_request_activate_event*>(d);
        auto it = owners.find(e->surface);
        if (it != owners.end() && it->second && it->second->mapped && !it->second->unmanaged) focusView(it->second);
    });

    const char* socket = wl_display_add_socket_auto(display);
    if (!socket) return false;
    setenv("WAYLAND_DISPLAY", socket, true);
    if (!wlr_backend_start(backend)) {
        wlr_log(WLR_ERROR, "failed to start backend");
        return false;
    }
    setupXwayland();
    shell->init();
    lockscreen->init();

    auto onSig = [](int, void* data) {
        static_cast<Server*>(data)->quit();
        return 0;
    };
    sigint_ = wl_event_loop_add_signal(loop, SIGINT, onSig, this);
    sigterm_ = wl_event_loop_add_signal(loop, SIGTERM, onSig, this);
    signal(SIGPIPE, SIG_IGN);

    // Follow the host window size in VirtualBox/QEMU: when the preferred mode changes
    // (display hot-plug from VBoxDRMClient / vboxvideo / virtio-gpu), switch to it.
    // The same tick notices apps installed or removed (Ryū Software, xbps, Flatpak).
    appsSig_ = apps->signature();
    modeTimer_ = wl_event_loop_add_timer(loop, [](void* data) {
        auto* s = static_cast<Server*>(data);
        if (s->cfg.mode == "auto")
            for (auto& o : s->outputs) o->applyMode(true);
        s->checkApps();
        wl_event_source_timer_update(s->modeTimer_, 2000);
        return 0;
    }, this);
    wl_event_source_timer_update(modeTimer_, 2000);
    if (wallpapers_.size() > 1 && cfg.wallpaperInterval > 0) {
        wallpaperTimer_ = wl_event_loop_add_timer(loop, [](void* data) {
            auto* s = static_cast<Server*>(data);
            s->nextWallpaper();
            wl_event_source_timer_update(s->wallpaperTimer_, s->cfg.wallpaperInterval * 1000);
            return 0;
        }, this);
        wl_event_source_timer_update(wallpaperTimer_, cfg.wallpaperInterval * 1000);
    }
    wlr_log(WLR_INFO, "RyuGlass running on WAYLAND_DISPLAY=%s", socket);
    return true;
}

void Server::run() { wl_display_run(display); }

std::string Server::currentWallpaper() const {
    return wallpapers_.empty() ? std::string() : wallpapers_[wallpaperIdx_ % wallpapers_.size()];
}

pixman_image_t* Server::loadWallpaperFor(int w, int h) const {
    if (pixman_image_t* img = loadWallpaper(currentWallpaper(), w, h)) return img;
    return makeWallpaper(w, h);
}

void Server::nextWallpaper() {
    if (wallpapers_.size() < 2) return;
    for (size_t tries = 0; tries < wallpapers_.size(); ++tries) {  // skip unreadable files
        wallpaperIdx_ = (wallpaperIdx_ + 1) % wallpapers_.size();
        bool ok = true;
        for (auto& o : outputs) {
            int w = o->wo->width, h = o->wo->height;
            if (w <= 0 || h <= 0) continue;
            pixman_image_t* img = loadWallpaper(currentWallpaper(), w, h);
            if (!img) { ok = false; break; }
            o->setWallpaper(img, true);
        }
        if (ok) break;
    }
}

void Server::checkApps() {
    if (desktop) desktop->scan();  // launchers added to or removed from ~/Desktop
    // A session D-Bus started after login (turning on Flatpak) is passed on to new apps.
    if (!getenv("DBUS_SESSION_BUS_ADDRESS")) {
        if (const char* rt = getenv("XDG_RUNTIME_DIR")) {
            std::string bus = std::string(rt) + "/bus";
            struct stat st;
            if (stat(bus.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) setenv("DBUS_SESSION_BUS_ADDRESS", ("unix:path=" + bus).c_str(), 1);
        }
    }
    // Reload once the application directories have stopped changing for one tick.
    std::string sig = apps->signature();
    if (sig == appsSig_) {
        appsPending_.clear();
        return;
    }
    if (sig != appsPending_) {
        appsPending_ = sig;
        return;
    }
    appsSig_ = sig;
    appsPending_.clear();
    if (apps->reload()) {
        shell->viewsChanged();
        damageAll();
    }
}
void Server::quit() { wl_display_terminate(display); }

void Server::setupXwayland() {
    xwayland = wlr_xwayland_create(display, compositor, true);
    if (!xwayland) {
        wlr_log(WLR_INFO, "XWayland not available; X11 apps disabled");
        unsetenv("DISPLAY");
        return;
    }
    setenv("DISPLAY", xwayland->display_name, true);
    wlr_xwayland_set_seat(xwayland, seat);
    onXwReady.connect(&xwayland->events.ready, [this](void*) {
        wlr_xcursor* xc = wlr_xcursor_manager_get_xcursor(xcursor, "default", 1);
        if (!xc) xc = wlr_xcursor_manager_get_xcursor(xcursor, "left_ptr", 1);
        if (xc) {
            wlr_xcursor_image* img = xc->images[0];
            wlr_xwayland_set_cursor(xwayland, img->buffer, img->width * 4, img->width, img->height, img->hotspot_x,
                                    img->hotspot_y);
        }
    });
    onXwNewSurface.connect(&xwayland->events.new_surface, [this](void* d) {
        new View(this, static_cast<wlr_xwayland_surface*>(d));
    });
}

// ---------------------------------------------------------------------------
// Popups and generic surface damage tracking
// ---------------------------------------------------------------------------
void Server::trackPopup(wlr_xdg_popup* p) {
    auto t = std::make_unique<PopupTracker>();
    t->srv = this;
    t->popup = p;
    View* owner = nullptr;
    if (p->parent) {
        auto it = owners.find(p->parent);
        if (it != owners.end()) owner = it->second;
    }
    t->owner = owner;
    owners[p->base->surface] = owner;
    PopupTracker* raw = t.get();
    t->onCommit.connect(&p->base->surface->events.commit, [this, raw](void*) {
        wlr_xdg_popup* p = raw->popup;
        if (p->base->initial_commit) {
            if (View* v = raw->owner; v && v->xdg) {
                Rect s = screen();
                wlr_box g = v->xdg->base->geometry;
                wlr_box box{s.x - v->x + g.x, s.y - v->y + g.y, s.w, s.h};
                wlr_xdg_popup_unconstrain_from_box(p, &box);
            }
            wlr_xdg_surface_schedule_configure(p->base);
        }
    });
    t->onMap.connect(&p->base->surface->events.map, [raw](void*) {
        if (raw->owner && raw->owner->mapped) raw->owner->damageAll();
    });
    t->onUnmap.connect(&p->base->surface->events.unmap, [raw](void*) {
        if (raw->owner && raw->owner->mapped) raw->owner->damageAll();
    });
    t->onDestroy.connect(&p->events.destroy, [this, raw](void*) {
        owners.erase(raw->popup->base->surface);
        if (raw->owner && raw->owner->mapped) raw->owner->damageAll();
        popups_.erase(std::remove_if(popups_.begin(), popups_.end(), [raw](auto& u) { return u.get() == raw; }),
                      popups_.end());
    });
    popups_.push_back(std::move(t));
}

void Server::trackSurface(wlr_surface* s) {
    auto t = std::make_unique<SurfaceTracker>();
    t->srv = this;
    t->s = s;
    SurfaceTracker* raw = t.get();
    t->onCommit.connect(&s->events.commit, [this, raw](void*) {
        wlr_surface* s = raw->s;
        View* v = nullptr;
        auto it = owners.find(s);
        if (it == owners.end()) it = owners.find(wlr_surface_get_root_surface(s));
        if (it != owners.end()) v = it->second;
        for (auto& o : outputs) wlr_output_schedule_frame(o->wo);  // frame callbacks
        if (!v || !v->mapped || v->minimized) return;
        bool found = false;
        int gx = 0, gy = 0;
        v->forEachSurface([&](wlr_surface* q, int sx, int sy) {
            if (q == s) { found = true; gx = sx; gy = sy; }
        });
        if (!found) return;
        Region d;
        wlr_surface_get_effective_damage(s, d.raw());
        d.translate(gx, gy);
        damage(d);
        // Size or position changes of sub-surfaces: repaint the whole view.
        if (s != v->surface()) {
            Rect cur{gx, gy, s->current.width, s->current.height};
            if (cur != v->lastBounds.intersect(cur)) v->damageAll();
        }
    });
    t->onDestroy.connect(&s->events.destroy, [this, raw](void*) {
        owners.erase(raw->s);
        surfaces_.erase(std::remove_if(surfaces_.begin(), surfaces_.end(), [raw](auto& u) { return u.get() == raw; }),
                        surfaces_.end());
    });
    surfaces_.push_back(std::move(t));
}

// ---------------------------------------------------------------------------
// Outputs
// ---------------------------------------------------------------------------
void Server::handleNewOutput(wlr_output* wo) {
    auto o = std::make_unique<Output>(this, wo);
    Output* raw = o.get();
    outputs.push_back(std::move(o));
    raw->ensureBuffers();
    shell->layout();
    damageAll();
}

Rect Server::screen() const {
    Output* o = primary();
    return o ? o->box() : Rect{0, 0, 1280, 800};
}

Rect Server::workArea() const {
    Rect s = screen();
    int top = theme::kMenubar;
    int bottom = shell ? shell->dockReserve() : 0;
    return {s.x, s.y + top, s.w, s.h - top - bottom};
}

// ---------------------------------------------------------------------------
// Damage
// ---------------------------------------------------------------------------
void Server::damage(const Rect& r) {
    if (r.empty()) return;
    for (auto& o : outputs) {
        Rect i = r.intersect(o->box());
        if (i.empty()) continue;
        o->pending.add(i);
        wlr_output_schedule_frame(o->wo);
    }
}

void Server::damage(const Region& r) {
    if (r.empty()) return;
    for (auto& o : outputs) {
        Region i = r;
        i.clip(o->box());
        if (i.empty()) continue;
        o->pending.add(i);
        wlr_output_schedule_frame(o->wo);
    }
}

void Server::damageAll() {
    for (auto& o : outputs) {
        o->pending.add(o->box());
        wlr_output_schedule_frame(o->wo);
    }
}

std::vector<View*> Server::visibleViews() const {
    std::vector<View*> v;
    for (View* x : views)
        if (x->mapped && !x->minimized) v.push_back(x);
    return v;
}

// Glass samples what lies under it, so a glass element that overlaps damage must be
// repainted completely, together with the margin its blur reads from.
void Server::expandGlassDamage(Region& dmg) {
    std::vector<Rect> glass;
    if (locked()) {
        lockscreen->glassRects(glass);
    } else if (!shell->hidesWindows()) {
        for (View* v : views) {
            if (!v->mapped || v->minimized) continue;
            if (v->blurBehind) glass.push_back(v->frame());
            else if (v->ssd && !v->fullscreen) glass.push_back(v->titlebar());
        }
    }
    if (!locked()) shell->glassRects(glass);
    const int margin = 48;
    for (int iter = 0; iter < 4; ++iter) {
        bool changed = false;
        for (const Rect& g : glass) {
            Rect e = g.inflate(margin);
            if (!dmg.intersects(e)) continue;
            pixman_box32_t box{e.x, e.y, e.right(), e.bottom()};
            if (pixman_region32_contains_rectangle(dmg.raw(), &box) == PIXMAN_REGION_IN) continue;
            dmg.add(e);
            changed = true;
        }
        if (!changed) break;
    }
}

// ---------------------------------------------------------------------------
// Focus & stacking
// ---------------------------------------------------------------------------
void Server::raise(View* v) {
    auto it = std::find(views.begin(), views.end(), v);
    if (it == views.end() || it == views.end() - 1) return;
    views.erase(it);
    views.push_back(v);
    v->damageAll();
}

void Server::focusView(View* v, bool doRaise) {
    if (!v || !v->mapped || v->unmanaged) return;
    if (v->minimized) {
        v->minimized = false;
        if (v->xw) wlr_xwayland_surface_set_minimized(v->xw, false);
        v->damageAll();
        shell->viewsChanged();
    }
    if (focused != v) {
        if (focused) focused->setActivated(false);
        focused = v;
        v->setActivated(true);
    }
    if (doRaise) raise(v);
    restoreKeyboardFocus();
    shell->focusChanged();
}

void Server::restoreKeyboardFocus() {
    if (locked() || shell->modal() || !focused || !focused->surface()) {
        wlr_seat_keyboard_notify_clear_focus(seat);
        return;
    }
    wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
    if (kb) wlr_seat_keyboard_notify_enter(seat, focused->surface(), kb->keycodes, kb->num_keycodes, &kb->modifiers);
    else wlr_seat_keyboard_notify_enter(seat, focused->surface(), nullptr, 0, nullptr);
}

void Server::cycleFocus(bool reverse) {
    std::vector<View*> cand;
    for (View* v : views)
        if (v->mapped && !v->unmanaged) cand.push_back(v);
    if (cand.empty()) {
        if (focused) focused->setActivated(false);
        focused = nullptr;
        wlr_seat_keyboard_notify_clear_focus(seat);
        shell->focusChanged();
        return;
    }
    if (reverse) {
        // send the current top to the bottom, focus the new top
        View* top = cand.back();
        if (cand.size() > 1 && top == focused) {
            views.erase(std::find(views.begin(), views.end(), top));
            views.insert(views.begin(), top);
            top->damageAll();
        }
        for (auto it = views.rbegin(); it != views.rend(); ++it)
            if ((*it)->mapped && !(*it)->unmanaged && !(*it)->minimized) { focusView(*it); return; }
        focusView(views.back());
    } else {
        // bring the bottom-most window to the front (cycles through all, incl. minimized)
        View* pick = nullptr;
        for (View* v : views)
            if (v->mapped && !v->unmanaged && v != focused) { pick = v; break; }
        if (!pick) pick = cand.back();
        focusView(pick);
    }
}

static void focusTopmost(Server* s) {
    for (auto it = s->views.rbegin(); it != s->views.rend(); ++it)
        if ((*it)->mapped && !(*it)->minimized && !(*it)->unmanaged) {
            s->focusView(*it, false);
            return;
        }
    s->focused = nullptr;
    wlr_seat_keyboard_notify_clear_focus(s->seat);
    s->shell->focusChanged();
}

void Server::onViewMapped(View* v) {
    if (v->unmanaged) {
        unmanaged.push_back(v);
        v->lastBounds = v->bounds();
        damage(v->lastBounds);
        if (v->xw && wlr_xwayland_surface_override_redirect_wants_focus(v->xw)) {
            wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
            wlr_seat_keyboard_notify_enter(seat, v->surface(), kb ? kb->keycodes : nullptr, kb ? kb->num_keycodes : 0,
                                           kb ? &kb->modifiers : nullptr);
        }
        return;
    }
    views.push_back(v);
    v->lastBounds = v->bounds();
    damage(v->lastBounds);
    focusView(v);
    shell->viewsChanged();
}

void Server::onViewUnmapped(View* v) {
    auto rm = [v](std::vector<View*>& list) { list.erase(std::remove(list.begin(), list.end(), v), list.end()); };
    rm(views);
    rm(unmanaged);
    if (grabView_ == v) { grab_ = Grab::None; grabView_ = nullptr; }
    if (pressedView_ == v) { pressedView_ = nullptr; pressedPart_ = Part::None; }
    if (lastTitleClickView_ == v) lastTitleClickView_ = nullptr;
    pointerSurface_ = nullptr;
    if (focused == v) {
        focused = nullptr;
        focusTopmost(this);
    } else if (v->unmanaged) {
        restoreKeyboardFocus();
    }
    shell->viewsChanged();
}

void Server::onViewDestroyed(View* v) {
    if (v->mapped) {
        v->mapped = false;
        v->damageAll();
        onViewUnmapped(v);
    }
    for (auto it = owners.begin(); it != owners.end();)
        it = (it->second == v) ? owners.erase(it) : std::next(it);
    for (auto& p : popups_)
        if (p->owner == v) p->owner = nullptr;
    delete v;
}

View* Server::viewAt(double lx, double ly) const {
    uint32_t edges;
    for (auto it = unmanaged.rbegin(); it != unmanaged.rend(); ++it)
        if ((*it)->hitTest(lx, ly, &edges) != Part::None) return *it;
    for (auto it = views.rbegin(); it != views.rend(); ++it) {
        View* v = *it;
        if (!v->mapped || v->minimized) continue;
        if (v->hitTest(lx, ly, &edges) != Part::None) return v;
    }
    return nullptr;
}

std::vector<View*> Server::viewsFor(AppEntry* app) const {
    std::vector<View*> out;
    for (auto it = views.rbegin(); it != views.rend(); ++it)
        if (app && (*it)->mapped && !(*it)->unmanaged && app->matches((*it)->appId)) out.push_back(*it);
    return out;
}

View* Server::topViewFor(AppEntry* app) const {
    auto v = viewsFor(app);
    return v.empty() ? nullptr : v.front();
}

// ---------------------------------------------------------------------------
// Interactive move / resize
// ---------------------------------------------------------------------------
void Server::beginMove(View* v) {
    if (!v || !v->mapped || v->fullscreen || v->unmanaged) return;
    if (v->maximized) {
        // un-maximise under the cursor, keeping the grab point proportional
        double rel = (cursor->x - v->x) / std::max(1, v->w);
        v->setMaximized(false);
        int nx = (int)(cursor->x - rel * v->restoreGeom.w);
        v->moveTo(nx, std::max((int)cursor->y + v->titleH() / 2, theme::kMenubar + v->titleH()));
    }
    grab_ = Grab::Move;
    grabView_ = v;
    grabX_ = cursor->x;
    grabY_ = cursor->y;
    grabGeom_ = v->content();
    wlr_seat_pointer_clear_focus(seat);
    pointerSurface_ = nullptr;
}

void Server::beginResize(View* v, uint32_t edges) {
    if (!v || !v->mapped || v->fullscreen || v->maximized || v->unmanaged || !edges) return;
    grab_ = Grab::Resize;
    grabView_ = v;
    grabX_ = cursor->x;
    grabY_ = cursor->y;
    grabGeom_ = v->content();
    grabEdges_ = edges;
    if (v->xdg) wlr_xdg_toplevel_set_resizing(v->xdg, true);
    wlr_seat_pointer_clear_focus(seat);
    pointerSurface_ = nullptr;
    setCursor(wlr_xcursor_get_resize_name((wlr_edges)edges));
}

void Server::setCursor(const char* name) { wlr_cursor_set_xcursor(cursor, xcursor, name); }

// ---------------------------------------------------------------------------
// Pointer
// ---------------------------------------------------------------------------
void Server::processMotion(uint32_t time) {
    double cx = cursor->x, cy = cursor->y;
    lockscreen->noteActivity();
    if (locked()) {
        grab_ = Grab::None;
        grabView_ = nullptr;
        wlr_seat_pointer_clear_focus(seat);
        pointerSurface_ = nullptr;
        setCursor("default");
        lockscreen->pointerMotion(cx, cy);
        return;
    }
    if (grab_ == Grab::Move && grabView_) {
        int nx = grabGeom_.x + (int)std::lround(cx - grabX_);
        int ny = grabGeom_.y + (int)std::lround(cy - grabY_);
        ny = std::max(ny, theme::kMenubar + grabView_->titleH());
        grabView_->moveTo(nx, ny);
        return;
    }
    if (grab_ == Grab::Resize && grabView_) {
        double dx = cx - grabX_, dy = cy - grabY_;
        Rect g = grabGeom_;
        int nw = g.w, nh = g.h;
        if (grabEdges_ & WLR_EDGE_RIGHT) nw = g.w + (int)dx;
        if (grabEdges_ & WLR_EDGE_LEFT) nw = g.w - (int)dx;
        if (grabEdges_ & WLR_EDGE_BOTTOM) nh = g.h + (int)dy;
        if (grabEdges_ & WLR_EDGE_TOP) nh = g.h - (int)dy;
        nw = std::max(nw, 160);
        nh = std::max(nh, 80);
        if (grabView_->xw) {
            grabView_->damageAll();
            if (grabEdges_ & WLR_EDGE_LEFT) grabView_->x = g.right() - nw;
            if (grabEdges_ & WLR_EDGE_TOP) grabView_->y = g.bottom() - nh;
        }
        grabView_->resize(nw, nh);
        return;
    }
    // Implicit grab: keep sending motion to the surface a button was pressed on.
    if (grab_ == Grab::Button && pointerSurface_ && seat->pointer_state.button_count > 0) {
        wlr_seat_pointer_notify_motion(seat, time, cx - pointerOriginX_, cy - pointerOriginY_);
        return;
    }
    bool overShell = shell->pointerMotion(cx, cy);
    View* v = overShell ? nullptr : viewAt(cx, cy);
    if (desktop) desktop->pointerMotion(overShell || v ? -1 : cx, overShell || v ? -1 : cy);
    for (View* o : views) {  // traffic-light hover state
        Part hp = Part::None;
        if (o == v) {
            uint32_t e;
            Part p = v->hitTest(cx, cy, &e);
            if (p == Part::Close || p == Part::Minimize || p == Part::Maximize) hp = p;
        }
        if (o->hoverPart != hp) {
            o->hoverPart = hp;
            damage(o->titlebar());
        }
    }
    if (overShell) {
        wlr_seat_pointer_clear_focus(seat);
        pointerSurface_ = nullptr;
        setCursor("default");
        return;
    }
    if (v) {
        uint32_t edges = 0;
        Part part = v->hitTest(cx, cy, &edges);
        if (part == Part::Content) {
            double sx, sy;
            wlr_surface* s = v->surfaceAt(cx, cy, &sx, &sy);
            if (s) {
                if (s != seat->pointer_state.focused_surface) wlr_seat_pointer_notify_enter(seat, s, sx, sy);
                wlr_seat_pointer_notify_motion(seat, time, sx, sy);
                pointerSurface_ = s;
                pointerOriginX_ = cx - sx;
                pointerOriginY_ = cy - sy;
                return;
            }
        }
        wlr_seat_pointer_clear_focus(seat);
        pointerSurface_ = nullptr;
        if (part == Part::Border) setCursor(wlr_xcursor_get_resize_name((wlr_edges)edges));
        else setCursor("default");
        return;
    }
    wlr_seat_pointer_clear_focus(seat);
    pointerSurface_ = nullptr;
    setCursor("default");
}

void Server::handleButton(wlr_pointer_button_event* e) {
    bool pressed = e->state == WL_POINTER_BUTTON_STATE_PRESSED;
    double cx = cursor->x, cy = cursor->y;
    lockscreen->noteActivity();
    if (locked()) {
        lockscreen->pointerButton(cx, cy, pressed);
        return;
    }
    if (pressed)  // Super+click is a move/resize, not a "Super tap" for Spotlight
        for (auto& k : keyboards) k->superAlone = false;
    if (!pressed) {
        if (grab_ == Grab::Move || grab_ == Grab::Resize) {
            if (grab_ == Grab::Resize && grabView_ && grabView_->xdg) wlr_xdg_toplevel_set_resizing(grabView_->xdg, false);
            grab_ = Grab::None;
            grabView_ = nullptr;
            processMotion(e->time_msec);
            return;
        }
        if (pressedPart_ != Part::None) {
            View* v = pressedView_;
            Part was = pressedPart_;
            pressedPart_ = Part::None;
            pressedView_ = nullptr;
            uint32_t edges;
            if (v && v->mapped && v->hitTest(cx, cy, &edges) == was) {
                if (was == Part::Close) v->close();
                else if (was == Part::Minimize) v->setMinimized(true);
                else if (was == Part::Maximize) v->setMaximized(!v->maximized);
            }
            return;
        }
        if (shell->pointerButton(cx, cy, e->button, false)) return;
        wlr_seat_pointer_notify_button(seat, e->time_msec, e->button, e->state);
        if (grab_ == Grab::Button && seat->pointer_state.button_count == 0) {
            grab_ = Grab::None;
            processMotion(e->time_msec);
        }
        return;
    }

    if (grab_ == Grab::Button) {  // additional buttons during an implicit grab
        wlr_seat_pointer_notify_button(seat, e->time_msec, e->button, e->state);
        return;
    }
    if (shell->pointerButton(cx, cy, e->button, true)) return;
    View* v = viewAt(cx, cy);
    if (!v) {  // the bare desktop: its icons
        if (desktop && e->button == BTN_LEFT) desktop->pointerButton(cx, cy, true);
        return;
    }
    if (desktop) desktop->clearSelection();
    if (!v->unmanaged) focusView(v);
    // Super + drag moves (left) or resizes (right) from anywhere in the window.
    if (modifiers() & WLR_MODIFIER_LOGO) {
        if (e->button == BTN_LEFT) { beginMove(v); return; }
        if (e->button == BTN_RIGHT) {
            Rect f = v->frame();
            uint32_t edges = (cx < f.x + f.w / 2 ? WLR_EDGE_LEFT : WLR_EDGE_RIGHT) |
                             (cy < f.y + f.h / 2 ? WLR_EDGE_TOP : WLR_EDGE_BOTTOM);
            beginResize(v, edges);
            return;
        }
    }
    uint32_t edges = 0;
    Part part = v->hitTest(cx, cy, &edges);
    switch (part) {
    case Part::Titlebar: {
        uint64_t t = nowMs();
        if (lastTitleClickView_ == v && t - lastTitleClick_ < 400) {
            v->setMaximized(!v->maximized);
            lastTitleClickView_ = nullptr;
            return;
        }
        lastTitleClick_ = t;
        lastTitleClickView_ = v;
        if (e->button == BTN_LEFT) beginMove(v);
        return;
    }
    case Part::Close:
    case Part::Minimize:
    case Part::Maximize:
        pressedPart_ = part;
        pressedView_ = v;
        return;
    case Part::Border:
        beginResize(v, edges);
        return;
    default:
        break;
    }
    // Content: make sure the pointer focus is on the right surface, then forward.
    double sx, sy;
    wlr_surface* s = v->surfaceAt(cx, cy, &sx, &sy);
    if (s) {
        if (s != seat->pointer_state.focused_surface) wlr_seat_pointer_notify_enter(seat, s, sx, sy);
        pointerSurface_ = s;
        pointerOriginX_ = cx - sx;
        pointerOriginY_ = cy - sy;
        grab_ = Grab::Button;
    }
    wlr_seat_pointer_notify_button(seat, e->time_msec, e->button, e->state);
}

// ---------------------------------------------------------------------------
// Keyboard
// ---------------------------------------------------------------------------
uint32_t Server::modifiers() const {
    wlr_keyboard* kb = wlr_seat_get_keyboard(seat);
    return kb ? wlr_keyboard_get_modifiers(kb) : 0;
}

void Server::handleNewInput(wlr_input_device* d) {
    if (d->type == WLR_INPUT_DEVICE_KEYBOARD) {
        auto k = std::make_unique<Keyboard>();
        k->srv = this;
        k->kb = wlr_keyboard_from_input_device(d);
        xkb_context* ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        xkb_keymap* km = xkb_keymap_new_from_names(ctx, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);  // XKB_DEFAULT_* env
        if (km) wlr_keyboard_set_keymap(k->kb, km);
        xkb_keymap_unref(km);
        xkb_context_unref(ctx);
        wlr_keyboard_set_repeat_info(k->kb, 30, 400);
        Keyboard* raw = k.get();
        k->onKey.connect(&k->kb->events.key, [this, raw](void* e) { handleKey(raw, static_cast<wlr_keyboard_key_event*>(e)); });
        k->onModifiers.connect(&k->kb->events.modifiers, [this, raw](void*) {
            wlr_seat_set_keyboard(seat, raw->kb);
            wlr_seat_keyboard_notify_modifiers(seat, &raw->kb->modifiers);
        });
        k->onDestroy.connect(&d->events.destroy, [this, raw](void*) {
            keyboards.erase(std::remove_if(keyboards.begin(), keyboards.end(), [raw](auto& u) { return u.get() == raw; }),
                            keyboards.end());
            updateSeatCaps();
        });
        wlr_seat_set_keyboard(seat, k->kb);
        keyboards.push_back(std::move(k));
    } else if (d->type == WLR_INPUT_DEVICE_POINTER || d->type == WLR_INPUT_DEVICE_TOUCH ||
               d->type == WLR_INPUT_DEVICE_TABLET) {
        wlr_cursor_attach_input_device(cursor, d);
    }
    updateSeatCaps();
}

void Server::updateSeatCaps() {
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!keyboards.empty()) caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    wlr_seat_set_capabilities(seat, caps);
}

void Server::launchTerminal(const std::string& cmd) {
    if (cmd.empty()) {
        AppRegistry::spawn(cfg.terminal);
        return;
    }
    std::string esc;
    for (char c : cmd) esc += (c == '\'') ? std::string("'\\''") : std::string(1, c);
    AppRegistry::spawn(cfg.terminal + " sh -c '" + esc + "; exec ${SHELL:-/bin/bash}'");
}

void Server::onUnlocked() {
    if (autostartDone) return;
    autostartDone = true;
    for (const auto& cmd : autostart) AppRegistry::spawn(cmd);
}

bool Server::setDisplayMode(int w, int h) {
    Output* o = primary();
    if (!o || !o->setMode(w, h)) return false;
    cfg.mode = std::to_string(w) + "x" + std::to_string(h);
    const char* home = getenv("HOME");
    if (!home) return true;
    std::string cfgDir = std::string(home) + "/.config", dir = cfgDir + "/ryuos", path = dir + "/desktop.conf";
    mkdir(cfgDir.c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    std::string out;
    bool replaced = false;
    std::istringstream in(readFile(path));
    std::string line;
    while (std::getline(in, line)) {
        std::string t = trim(line);
        if (t.rfind("mode", 0) == 0 && t.find('=') != std::string::npos && trim(t.substr(0, t.find('='))) == "mode") {
            line = "mode=" + cfg.mode;
            replaced = true;
        }
        out += line + "\n";
    }
    if (!replaced) out += "mode=" + cfg.mode + "\n";
    std::ofstream(path, std::ios::trunc) << out;
    return true;
}

bool Server::handleShortcut(xkb_keysym_t sym, uint32_t mods) {
    const uint32_t L = WLR_MODIFIER_LOGO, A = WLR_MODIFIER_ALT, C = WLR_MODIFIER_CTRL, S = WLR_MODIFIER_SHIFT;
    if (sym >= XKB_KEY_XF86Switch_VT_1 && sym <= XKB_KEY_XF86Switch_VT_12) {
        if (session) wlr_session_change_vt(session, sym - XKB_KEY_XF86Switch_VT_1 + 1);
        return true;
    }
    if ((mods & (C | A)) == (C | A) && sym == XKB_KEY_BackSpace) { quit(); return true; }
    if ((mods & (C | A)) == (C | A) && (sym == XKB_KEY_t || sym == XKB_KEY_T)) { launchTerminal(); return true; }
    if (sym == XKB_KEY_Print) {
        AppRegistry::spawn("mkdir -p \"$HOME/Pictures\" && grim \"$HOME/Pictures/Screenshot-$(date +%Y%m%d-%H%M%S).png\"");
        return true;
    }
    if ((mods & A) && sym == XKB_KEY_F4) { if (focused) focused->close(); return true; }
    if ((mods & (A | L)) && (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab)) {
        cycleFocus(mods & S);
        return true;
    }
    if (!(mods & L)) return false;
    switch (sym) {
    case XKB_KEY_Return: launchTerminal(); return true;
    case XKB_KEY_space:
    case XKB_KEY_d: shell->toggleSpotlight(); return true;
    case XKB_KEY_a: shell->toggleLaunchpad(); return true;
    case XKB_KEY_i: shell->toggleAbout(); return true;
    case XKB_KEY_l: lockscreen->lock(); return true;
    case XKB_KEY_q:
    case XKB_KEY_w: if (focused) focused->close(); return true;
    case XKB_KEY_m:
    case XKB_KEY_h: if (focused) focused->setMinimized(true); return true;
    case XKB_KEY_f:
    case XKB_KEY_Up: if (focused) focused->setMaximized(!focused->maximized); return true;
    case XKB_KEY_Down: if (focused) { if (focused->maximized) focused->setMaximized(false); else focused->setMinimized(true); } return true;
    case XKB_KEY_F11: if (focused) focused->setFullscreen(!focused->fullscreen); return true;
    default: return false;
    }
}

void Server::handleKey(Keyboard* k, wlr_keyboard_key_event* e) {
    uint32_t keycode = e->keycode + 8;
    const xkb_keysym_t* syms = nullptr;
    int n = xkb_state_key_get_syms(k->kb->xkb_state, keycode, &syms);
    uint32_t mods = wlr_keyboard_get_modifiers(k->kb);
    bool pressed = e->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    bool isSuper = n > 0 && (syms[0] == XKB_KEY_Super_L || syms[0] == XKB_KEY_Super_R);
    bool handled = false;
    lockscreen->noteActivity();
    if (locked()) {  // only VT switching works while locked; everything else goes to the lock screen
        if (pressed && n > 0) {
            if (syms[0] >= XKB_KEY_XF86Switch_VT_1 && syms[0] <= XKB_KEY_XF86Switch_VT_12) {
                handleShortcut(syms[0], mods);
            } else {
                char buf[64] = {0};
                xkb_state_key_get_utf8(k->kb->xkb_state, keycode, buf, sizeof buf);
                lockscreen->key(syms[0], buf, mods);
            }
        }
        k->superAlone = false;
        return;
    }

    if (pressed) {
        k->superAlone = isSuper;
        if (!isSuper)
            for (int i = 0; i < n && !handled; ++i) handled = handleShortcut(syms[i], mods);
        if (!handled && shell->modal() && n > 0) {
            char buf[64] = {0};
            xkb_state_key_get_utf8(k->kb->xkb_state, keycode, buf, sizeof buf);
            shell->key(syms[0], buf, mods);
            handled = true;
        }
    } else {
        if (isSuper && k->superAlone) {  // tap Super on its own: Spotlight
            k->superAlone = false;
            shell->toggleSpotlight();
            handled = true;
        }
        if (shell->modal()) handled = true;
    }
    if (handled) return;
    wlr_seat_set_keyboard(seat, k->kb);
    wlr_seat_keyboard_notify_key(seat, e->time_msec, e->keycode, e->state);
}

}  // namespace ryu
