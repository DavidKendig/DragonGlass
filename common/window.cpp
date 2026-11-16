#include "window.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "cursor-shape-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

namespace vw {

struct Watch {
    int fd;
    std::function<void()> fn;  // called when readable (or hung up)
};

struct Window::Impl {
    Window* w;
    wl_display* dpy = nullptr;
    wl_compositor* comp = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* ptr = nullptr;
    wl_keyboard* kbd = nullptr;
    wl_data_device_manager* ddm = nullptr;
    wl_data_device* ddev = nullptr;
    wl_data_source* source = nullptr;
    wl_data_offer* selection = nullptr;
    std::map<wl_data_offer*, std::vector<std::string>> offers;
    std::string clipText;
    zxdg_decoration_manager_v1* decoMgr = nullptr;
    wp_cursor_shape_manager_v1* cursorMgr = nullptr;
    wp_cursor_shape_device_v1* cursorDev = nullptr;
    wl_surface* surf = nullptr;
    xdg_surface* xsurf = nullptr;
    xdg_toplevel* top = nullptr;
    wl_callback* frameCb = nullptr;
    xkb_context* xctx = nullptr;
    xkb_keymap* keymap = nullptr;
    xkb_state* xstate = nullptr;
    uint32_t serial = 0, enterSerial = 0;
    int pendingW = 0, pendingH = 0;
    double px = 0, py = 0;
    CursorShape shape = CursorShape::Default;
    // key repeat
    int repeatFd = -1, repeatRate = 30, repeatDelay = 400;
    uint32_t repeatKey = 0;
    // buffers
    struct Buf {
        wl_buffer* b = nullptr;
        void* data = nullptr;
        size_t size = 0;
        int w = 0, h = 0;
        bool busy = false;
        pixman_image_t* img = nullptr;
    } bufs[2];
    // timers & watches
    struct Timer {
        int fd;
        bool repeat;
        std::function<void()> fn;
    };
    std::map<int, Timer> timers;
    int nextTimer = 1;
    std::vector<Watch> watches;

    void keyEvent(uint32_t code, bool pressed);
    void dispatchKey(uint32_t code);
    void applyCursor();
};

namespace {
Window::Impl* I(void* d) { return static_cast<Window::Impl*>(d); }

void bufRelease(void* d, wl_buffer*) { static_cast<Window::Impl::Buf*>(d)->busy = false; }
const wl_buffer_listener kBuf = {bufRelease};

void wmPing(void*, xdg_wm_base* wm, uint32_t s) { xdg_wm_base_pong(wm, s); }
const xdg_wm_base_listener kWm = {wmPing};

void xsConfigure(void* d, xdg_surface* s, uint32_t serial) {
    auto* im = I(d);
    xdg_surface_ack_configure(s, serial);
    if (im->pendingW > 0 && im->pendingH > 0) {
        im->w->width_ = im->pendingW;
        im->w->height_ = im->pendingH;
    }
    im->w->configured_ = true;
    im->w->dirty_ = true;
}
const xdg_surface_listener kXs = {xsConfigure};

void topConfigure(void* d, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
    I(d)->pendingW = w;
    I(d)->pendingH = h;
}
void topClose(void* d, xdg_toplevel*) {
    auto* im = I(d);
    if (im->w->onClose) im->w->onClose();
    else im->w->quit();
}
void topBounds(void*, xdg_toplevel*, int32_t, int32_t) {}
void topCaps(void*, xdg_toplevel*, wl_array*) {}
const xdg_toplevel_listener kTop = {topConfigure, topClose, topBounds, topCaps};

void frameDone(void* d, wl_callback* cb, uint32_t) {
    wl_callback_destroy(cb);
    I(d)->frameCb = nullptr;
}
const wl_callback_listener kFrame = {frameDone};

// pointer
void pEnter(void* d, wl_pointer*, uint32_t serial, wl_surface*, wl_fixed_t x, wl_fixed_t y) {
    auto* im = I(d);
    im->enterSerial = serial;
    im->px = wl_fixed_to_double(x);
    im->py = wl_fixed_to_double(y);
    im->applyCursor();
    if (im->w->onMotion) im->w->onMotion(im->px, im->py);
}
void pLeave(void* d, wl_pointer*, uint32_t, wl_surface*) {
    if (I(d)->w->onLeave) I(d)->w->onLeave();
}
void pMotion(void* d, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    auto* im = I(d);
    im->px = wl_fixed_to_double(x);
    im->py = wl_fixed_to_double(y);
    if (im->w->onMotion) im->w->onMotion(im->px, im->py);
}
void pButton(void* d, wl_pointer*, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
    auto* im = I(d);
    im->serial = serial;
    if (im->w->onButton) im->w->onButton(im->px, im->py, button, state == WL_POINTER_BUTTON_STATE_PRESSED, time);
}
void pAxis(void* d, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t v) {
    auto* im = I(d);
    double val = wl_fixed_to_double(v);
    if (!im->w->onScroll) return;
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) im->w->onScroll(0, val);
    else im->w->onScroll(val, 0);
}
void pFrame(void*, wl_pointer*) {}
void pAxisSource(void*, wl_pointer*, uint32_t) {}
void pAxisStop(void*, wl_pointer*, uint32_t, uint32_t) {}
void pAxisDiscrete(void*, wl_pointer*, uint32_t, int32_t) {}
void pAxis120(void*, wl_pointer*, uint32_t, int32_t) {}
void pAxisDir(void*, wl_pointer*, uint32_t, uint32_t) {}
const wl_pointer_listener kPtr = {pEnter, pLeave, pMotion, pButton, pAxis, pFrame,
                                  pAxisSource, pAxisStop, pAxisDiscrete, pAxis120, pAxisDir};

// keyboard
void kKeymap(void* d, wl_keyboard*, uint32_t fmt, int32_t fd, uint32_t size) {
    auto* im = I(d);
    if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char* map = (char*)mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    xkb_keymap* km = xkb_keymap_new_from_string(im->xctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    if (im->xstate) xkb_state_unref(im->xstate);
    if (im->keymap) xkb_keymap_unref(im->keymap);
    im->keymap = km;
    im->xstate = xkb_state_new(km);
}
void kEnter(void* d, wl_keyboard*, uint32_t serial, wl_surface*, wl_array*) { I(d)->serial = serial; }
void kLeave(void* d, wl_keyboard*, uint32_t, wl_surface*) {
    auto* im = I(d);
    im->repeatKey = 0;
    itimerspec off{};
    timerfd_settime(im->repeatFd, 0, &off, nullptr);
}
void kKey(void* d, wl_keyboard*, uint32_t serial, uint32_t, uint32_t key, uint32_t state) {
    I(d)->serial = serial;
    I(d)->keyEvent(key + 8, state == WL_KEYBOARD_KEY_STATE_PRESSED);
}
void kMods(void* d, wl_keyboard*, uint32_t, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    auto* im = I(d);
    if (!im->xstate) return;
    xkb_state_update_mask(im->xstate, dep, lat, lock, 0, 0, group);
    uint32_t m = 0;
    auto on = [&](const char* name) { return xkb_state_mod_name_is_active(im->xstate, name, XKB_STATE_MODS_EFFECTIVE) > 0; };
    if (on(XKB_MOD_NAME_SHIFT)) m |= Shift;
    if (on(XKB_MOD_NAME_CTRL)) m |= Ctrl;
    if (on(XKB_MOD_NAME_ALT)) m |= Alt;
    if (on(XKB_MOD_NAME_LOGO)) m |= Super;
    im->w->mods_ = m;
}
void kRepeat(void* d, wl_keyboard*, int32_t rate, int32_t delay) {
    I(d)->repeatRate = rate;
    I(d)->repeatDelay = delay;
}
const wl_keyboard_listener kKbd = {kKeymap, kEnter, kLeave, kKey, kMods, kRepeat};

// clipboard
void offerOffer(void* d, wl_data_offer* o, const char* mime) { I(d)->offers[o].push_back(mime); }
void offerActions(void*, wl_data_offer*, uint32_t) {}
void offerAction(void*, wl_data_offer*, uint32_t) {}
const wl_data_offer_listener kOffer = {offerOffer, offerActions, offerAction};

void ddOffer(void* d, wl_data_device*, wl_data_offer* o) {
    I(d)->offers[o] = {};
    wl_data_offer_add_listener(o, &kOffer, d);
}
void ddEnter(void*, wl_data_device*, uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t, wl_data_offer* o) {
    if (o) wl_data_offer_destroy(o);
}
void ddLeave(void*, wl_data_device*) {}
void ddMotion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}
void ddDrop(void*, wl_data_device*) {}
void ddSelection(void* d, wl_data_device*, wl_data_offer* o) {
    auto* im = I(d);
    if (im->selection && im->selection != o) {
        im->offers.erase(im->selection);
        wl_data_offer_destroy(im->selection);
    }
    im->selection = o;
}
const wl_data_device_listener kDd = {ddOffer, ddEnter, ddLeave, ddMotion, ddDrop, ddSelection};

void srcTarget(void*, wl_data_source*, const char*) {}
void srcSend(void* d, wl_data_source*, const char*, int32_t fd) {
    const std::string& t = I(d)->clipText;
    size_t off = 0;
    while (off < t.size()) {
        ssize_t n = write(fd, t.data() + off, t.size() - off);
        if (n <= 0) break;
        off += (size_t)n;
    }
    close(fd);
}
void srcCancelled(void* d, wl_data_source* s) {
    auto* im = I(d);
    if (im->source == s) im->source = nullptr;
    wl_data_source_destroy(s);
}
void srcDndDrop(void*, wl_data_source*) {}
void srcDndFinished(void*, wl_data_source*) {}
void srcAction(void*, wl_data_source*, uint32_t) {}
const wl_data_source_listener kSrc = {srcTarget, srcSend, srcCancelled, srcDndDrop, srcDndFinished, srcAction};

void seatCaps(void* d, wl_seat* s, uint32_t caps) {
    auto* im = I(d);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !im->ptr) {
        im->ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(im->ptr, &kPtr, d);
        if (im->cursorMgr) im->cursorDev = wp_cursor_shape_manager_v1_get_pointer(im->cursorMgr, im->ptr);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !im->kbd) {
        im->kbd = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(im->kbd, &kKbd, d);
    }
}
void seatName(void*, wl_seat*, const char*) {}
const wl_seat_listener kSeat = {seatCaps, seatName};

void regGlobal(void* d, wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    auto* im = I(d);
    std::string i = iface;
    auto vmin = [](uint32_t a, uint32_t b) { return a < b ? a : b; };
    if (i == wl_compositor_interface.name) im->comp = (wl_compositor*)wl_registry_bind(r, name, &wl_compositor_interface, vmin(ver, 4));
    else if (i == wl_shm_interface.name) im->shm = (wl_shm*)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (i == xdg_wm_base_interface.name) {
        im->wm = (xdg_wm_base*)wl_registry_bind(r, name, &xdg_wm_base_interface, vmin(ver, 5));
        xdg_wm_base_add_listener(im->wm, &kWm, d);
    } else if (i == wl_seat_interface.name && !im->seat) {
        im->seat = (wl_seat*)wl_registry_bind(r, name, &wl_seat_interface, vmin(ver, 7));
        wl_seat_add_listener(im->seat, &kSeat, d);
    } else if (i == wl_data_device_manager_interface.name)
        im->ddm = (wl_data_device_manager*)wl_registry_bind(r, name, &wl_data_device_manager_interface, vmin(ver, 3));
    else if (i == zxdg_decoration_manager_v1_interface.name)
        im->decoMgr = (zxdg_decoration_manager_v1*)wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
    else if (i == wp_cursor_shape_manager_v1_interface.name)
        im->cursorMgr = (wp_cursor_shape_manager_v1*)wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
}
void regRemove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kReg = {regGlobal, regRemove};
}  // namespace

// ---------------------------------------------------------------------------
void Window::Impl::applyCursor() {
    if (!cursorDev || !enterSerial) return;
    auto s = shape == CursorShape::Text ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT
           : shape == CursorShape::Pointer ? WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER
                                           : WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    wp_cursor_shape_device_v1_set_shape(cursorDev, enterSerial, s);
}

void Window::Impl::dispatchKey(uint32_t code) {
    if (!xstate || !w->onKey) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(xstate, code);
    char buf[64] = {0};
    xkb_state_key_get_utf8(xstate, code, buf, sizeof buf);
    w->onKey(sym, buf, w->mods_);
}

void Window::Impl::keyEvent(uint32_t code, bool pressed) {
    itimerspec ts{};
    if (pressed) {
        dispatchKey(code);
        if (keymap && xkb_keymap_key_repeats(keymap, code) && repeatRate > 0) {
            repeatKey = code;
            ts.it_value.tv_sec = repeatDelay / 1000;
            ts.it_value.tv_nsec = (long)(repeatDelay % 1000) * 1000000L;
            ts.it_interval.tv_nsec = 1000000000L / repeatRate;
        } else {
            repeatKey = 0;
        }
    } else if (code != repeatKey) {
        return;
    } else {
        repeatKey = 0;
    }
    timerfd_settime(repeatFd, 0, &ts, nullptr);
}

Window::Window() : d(std::make_unique<Impl>()) { d->w = this; }

Window::~Window() {
    for (auto& [id, t] : d->timers) close(t.fd);
    if (d->repeatFd >= 0) close(d->repeatFd);
    if (d->dpy) wl_display_disconnect(d->dpy);
}

bool Window::open(const std::string& title, const std::string& appId, int w, int h) {
    d->dpy = wl_display_connect(nullptr);
    if (!d->dpy) return false;
    d->xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    d->repeatFd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    wl_registry* reg = wl_display_get_registry(d->dpy);
    wl_registry_add_listener(reg, &kReg, d.get());
    wl_display_roundtrip(d->dpy);
    wl_display_roundtrip(d->dpy);
    if (!d->comp || !d->shm || !d->wm) return false;
    if (d->ddm && d->seat) {
        d->ddev = wl_data_device_manager_get_data_device(d->ddm, d->seat);
        wl_data_device_add_listener(d->ddev, &kDd, d.get());
    }
    width_ = w;
    height_ = h;
    d->surf = wl_compositor_create_surface(d->comp);
    d->xsurf = xdg_wm_base_get_xdg_surface(d->wm, d->surf);
    xdg_surface_add_listener(d->xsurf, &kXs, d.get());
    d->top = xdg_surface_get_toplevel(d->xsurf);
    xdg_toplevel_add_listener(d->top, &kTop, d.get());
    xdg_toplevel_set_title(d->top, title.c_str());
    xdg_toplevel_set_app_id(d->top, appId.c_str());
    xdg_toplevel_set_min_size(d->top, 420, 260);
    if (d->decoMgr) {
        auto* deco = zxdg_decoration_manager_v1_get_toplevel_decoration(d->decoMgr, d->top);
        zxdg_toplevel_decoration_v1_set_mode(deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    wl_surface_commit(d->surf);
    return true;
}

void Window::setTitle(const std::string& t) {
    if (d->top) xdg_toplevel_set_title(d->top, t.c_str());
}

void Window::setCursor(CursorShape s) {
    if (s == d->shape) return;
    d->shape = s;
    d->applyCursor();
}

void Window::quit(int code) {
    exitCode_ = code;
    running_ = false;
}

void Window::draw() {
    if (!configured_ || !dirty_ || d->frameCb) return;
    Impl::Buf* b = nullptr;
    for (auto& c : d->bufs)
        if (!c.busy) { b = &c; break; }
    if (!b) return;
    if (b->w != width_ || b->h != height_) {
        if (b->b) {
            wl_buffer_destroy(b->b);
            pixman_image_unref(b->img);
            munmap(b->data, b->size);
            b->b = nullptr;
        }
        int stride = width_ * 4;
        b->size = (size_t)stride * height_;
        int fd = memfd_create("vw-buffer", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)b->size) < 0) return;
        b->data = mmap(nullptr, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        wl_shm_pool* pool = wl_shm_create_pool(d->shm, fd, (int32_t)b->size);
        b->b = wl_shm_pool_create_buffer(pool, 0, width_, height_, stride, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        wl_buffer_add_listener(b->b, &kBuf, b);
        b->img = pixman_image_create_bits(PIXMAN_a8r8g8b8, width_, height_, (uint32_t*)b->data, stride);
        b->w = width_;
        b->h = height_;
    }
    std::memset(b->data, 0, b->size);
    if (onDraw) onDraw(b->img, width_, height_);
    d->frameCb = wl_surface_frame(d->surf);
    wl_callback_add_listener(d->frameCb, &kFrame, d.get());
    wl_surface_attach(d->surf, b->b, 0, 0);
    wl_surface_damage_buffer(d->surf, 0, 0, width_, height_);
    wl_surface_commit(d->surf);
    b->busy = true;
    dirty_ = false;
}

// ---------------------------------------------------------------------------
void Window::copy(const std::string& text) {
    if (!d->ddm || !d->ddev) return;
    d->clipText = text;
    if (d->source) wl_data_source_destroy(d->source);
    d->source = wl_data_device_manager_create_data_source(d->ddm);
    wl_data_source_add_listener(d->source, &kSrc, d.get());
    for (const char* m : {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", "TEXT"})
        wl_data_source_offer(d->source, m);
    wl_data_device_set_selection(d->ddev, d->source, d->serial);
}

void Window::paste(std::function<void(const std::string&)> done) {
    if (d->source) {  // we own the clipboard
        done(d->clipText);
        return;
    }
    if (!d->selection) return;
    const auto& mimes = d->offers[d->selection];
    std::string mime;
    for (const char* want : {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", "TEXT"})
        for (const auto& m : mimes)
            if (m == want && mime.empty()) mime = m;
    if (mime.empty()) return;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0) return;
    wl_data_offer_receive(d->selection, mime.c_str(), fds[1]);
    close(fds[1]);
    wl_display_flush(d->dpy);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    auto buf = std::make_shared<std::string>();
    int rfd = fds[0];
    d->watches.push_back({rfd, [this, rfd, buf, done]() {
        char tmp[8192];
        for (;;) {
            ssize_t n = read(rfd, tmp, sizeof tmp);
            if (n > 0) { buf->append(tmp, (size_t)n); continue; }
            if (n < 0 && errno == EAGAIN) return;  // more later
            break;                                  // EOF or error
        }
        close(rfd);
        d->watches.erase(std::remove_if(d->watches.begin(), d->watches.end(), [rfd](const Watch& w) { return w.fd == rfd; }),
                         d->watches.end());
        done(*buf);
    }});
}

int Window::addTimer(int ms, bool repeat, std::function<void()> fn) {
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    itimerspec ts{};
    ts.it_value.tv_sec = ms / 1000;
    ts.it_value.tv_nsec = (long)(ms % 1000) * 1000000L;
    if (repeat) ts.it_interval = ts.it_value;
    timerfd_settime(fd, 0, &ts, nullptr);
    int id = d->nextTimer++;
    d->timers[id] = {fd, repeat, std::move(fn)};
    return id;
}

void Window::cancelTimer(int id) {
    auto it = d->timers.find(id);
    if (it == d->timers.end()) return;
    close(it->second.fd);
    d->timers.erase(it);
}

void Window::runProcess(const std::vector<std::string>& argv, std::function<void(int, const std::string&)> done) {
    Proc p;
    p.argv = argv;
    start(p, std::move(done));
}

pid_t Window::start(const Proc& p, std::function<void(int, const std::string&)> done) {
    if (p.argv.empty()) return -1;
    int out[2], in[2] = {-1, -1};
    if (pipe2(out, O_CLOEXEC) < 0) return -1;
    if (!p.input.empty() && pipe2(in, O_CLOEXEC) < 0) { close(out[0]); close(out[1]); return -1; }
    pid_t pid = fork();
    if (pid < 0) {
        close(out[0]); close(out[1]);
        if (in[0] >= 0) { close(in[0]); close(in[1]); }
        return -1;
    }
    if (pid == 0) {
        dup2(out[1], 1);
        if (p.mergeStderr) dup2(out[1], 2);
        if (in[0] >= 0) dup2(in[0], 0);
        else {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) dup2(devnull, 0);
        }
        signal(SIGPIPE, SIG_DFL);
        std::vector<char*> a;
        for (auto& s : p.argv) a.push_back(const_cast<char*>(s.c_str()));
        a.push_back(nullptr);
        execvp(a[0], a.data());
        _exit(127);
    }
    close(out[1]);
    if (in[0] >= 0) {
        close(in[0]);
        // Inputs are small (a password line): they fit in the pipe buffer, so this never blocks.
        size_t off = 0;
        while (off < p.input.size()) {
            ssize_t n = write(in[1], p.input.data() + off, p.input.size() - off);
            if (n <= 0) break;
            off += (size_t)n;
        }
        close(in[1]);
    }
    fcntl(out[0], F_SETFL, O_NONBLOCK);
    auto buf = std::make_shared<std::string>();
    int rfd = out[0];
    auto onOutput = p.onOutput;
    d->watches.push_back({rfd, [this, rfd, pid, buf, done, onOutput]() {
        char tmp[4096];
        for (;;) {
            ssize_t n = read(rfd, tmp, sizeof tmp);
            if (n > 0) {
                buf->append(tmp, (size_t)n);
                if (onOutput) onOutput(std::string(tmp, (size_t)n));
                continue;
            }
            if (n < 0 && errno == EAGAIN) return;
            break;
        }
        close(rfd);
        d->watches.erase(std::remove_if(d->watches.begin(), d->watches.end(), [rfd](const Watch& w) { return w.fd == rfd; }),
                         d->watches.end());
        int st = 0;
        waitpid(pid, &st, 0);
        if (done) done(WIFEXITED(st) ? WEXITSTATUS(st) : 255, *buf);
    }});
    return pid;
}

void Window::spawnDetached(const std::string& command) {
    if (command.empty()) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        setsid();
        sigset_t set;
        sigemptyset(&set);
        sigprocmask(SIG_SETMASK, &set, nullptr);
        signal(SIGPIPE, SIG_DFL);
        if (fork() == 0) {
            int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) { dup2(devnull, 0); dup2(devnull, 1); }
            if (const char* home = getenv("HOME")) (void)!chdir(home);
            execl("/bin/sh", "/bin/sh", "-c", command.c_str(), (char*)nullptr);
            _exit(127);
        }
        _exit(0);
    }
    waitpid(pid, nullptr, 0);
}

int Window::run() {
    while (running_) {
        draw();
        while (wl_display_prepare_read(d->dpy) != 0) wl_display_dispatch_pending(d->dpy);
        wl_display_flush(d->dpy);
        std::vector<pollfd> fds;
        fds.push_back({wl_display_get_fd(d->dpy), POLLIN, 0});
        fds.push_back({d->repeatFd, POLLIN, 0});
        std::vector<int> timerIds;
        for (auto& [id, t] : d->timers) {
            fds.push_back({t.fd, POLLIN, 0});
            timerIds.push_back(id);
        }
        size_t watchBase = fds.size();
        std::vector<int> watchFds;
        for (auto& w : d->watches) {
            fds.push_back({w.fd, POLLIN, 0});
            watchFds.push_back(w.fd);
        }
        if (poll(fds.data(), fds.size(), -1) < 0) {
            wl_display_cancel_read(d->dpy);
            continue;
        }
        if (fds[0].revents & POLLIN) {
            if (wl_display_read_events(d->dpy) < 0) break;
        } else {
            wl_display_cancel_read(d->dpy);
        }
        if (fds[0].revents & (POLLERR | POLLHUP)) break;
        if (wl_display_dispatch_pending(d->dpy) < 0) break;
        if (fds[1].revents & POLLIN) {
            uint64_t n;
            if (read(d->repeatFd, &n, sizeof n) > 0 && d->repeatKey) d->dispatchKey(d->repeatKey);
        }
        for (size_t k = 0; k < timerIds.size(); ++k) {
            if (!(fds[2 + k].revents & POLLIN)) continue;
            auto it = d->timers.find(timerIds[k]);
            if (it == d->timers.end()) continue;
            uint64_t n;
            (void)!read(it->second.fd, &n, sizeof n);
            auto fn = it->second.fn;
            if (!it->second.repeat) cancelTimer(timerIds[k]);
            fn();
        }
        for (size_t k = 0; k < watchFds.size(); ++k) {
            if (!(fds[watchBase + k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            for (auto& w : d->watches)
                if (w.fd == watchFds[k]) {
                    auto fn = w.fn;  // may erase itself
                    fn();
                    break;
                }
        }
    }
    return exitCode_;
}

}  // namespace vw
