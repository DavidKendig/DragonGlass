// ryu-picker — Ryū OS file chooser and message dialogs.
//
// Speaks the subset of the `zenity` command line that toolkits use for native
// dialogs (rfd, used by the Craft Apps, falls back to `zenity` when no XDG portal
// is running), so applications get file dialogs without a GTK installation.
//
//   ryu-picker --file-selection [--save] [--directory] [--multiple] [--separator=S]
//              [--filename=PATH] [--file-filter='Name | *.a *.b']... [--title=T]
//   ryu-picker --info|--warning|--error|--question --text=T [--title=T]
//              [--ok-label=L] [--cancel-label=L]
//
// Prints the chosen path(s) on stdout and exits 0; exits 1 when cancelled.
#include <dirent.h>
#include <fnmatch.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "cursor-shape-v1-client-protocol.h"
#include "render.hpp"
#include "text.hpp"
#include "util.hpp"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

using namespace ryu;

namespace {

constexpr Color kAccent = Color::rgb(0x0a84ff);
constexpr Color kText = Color::rgb(0xffffff, 0.94f);
constexpr Color kDim = Color::rgb(0xffffff, 0.55f);
constexpr int kSidebar = 176, kTop = 52, kHeader = 26, kRow = 28, kFooter = 64;

// ---------------------------------------------------------------------------
struct Options {
    enum Mode { File, Info, Warning, Error, Question } mode = File;
    bool save = false, directory = false, multiple = false, confirmOverwrite = true;
    std::string separator = "|", filename, title, text, okLabel, cancelLabel;
    struct Filter {
        std::string name;
        std::vector<std::string> patterns;
    };
    std::vector<Filter> filters;
};

bool parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i], key = a, val;
        bool hasVal = false;
        if (auto eq = a.find('='); a.rfind("--", 0) == 0 && eq != std::string::npos) {
            key = a.substr(0, eq);
            val = a.substr(eq + 1);
            hasVal = true;
        }
        auto take = [&]() -> std::string {
            if (hasVal) return val;
            return (i + 1 < argc) ? std::string(argv[++i]) : std::string();
        };
        if (key == "--file-selection") o.mode = Options::File;
        else if (key == "--info") o.mode = Options::Info;
        else if (key == "--warning") o.mode = Options::Warning;
        else if (key == "--error") o.mode = Options::Error;
        else if (key == "--question") o.mode = Options::Question;
        else if (key == "--save") o.save = true;
        else if (key == "--directory") o.directory = true;
        else if (key == "--multiple") o.multiple = true;
        else if (key == "--confirm-overwrite") o.confirmOverwrite = true;
        else if (key == "--separator") o.separator = take();
        else if (key == "--filename") o.filename = take();
        else if (key == "--title") o.title = take();
        else if (key == "--text") o.text = take();
        else if (key == "--ok-label") o.okLabel = take();
        else if (key == "--cancel-label") o.cancelLabel = take();
        else if (key == "--file-filter") {
            std::string f = take();
            Options::Filter flt;
            std::string pats = f;
            if (auto bar = f.find('|'); bar != std::string::npos) {
                flt.name = trim(f.substr(0, bar));
                pats = f.substr(bar + 1);
            }
            size_t p = 0;
            while (p < pats.size()) {
                while (p < pats.size() && std::isspace((unsigned char)pats[p])) ++p;
                size_t e = p;
                while (e < pats.size() && !std::isspace((unsigned char)pats[e])) ++e;
                if (e > p) flt.patterns.push_back(pats.substr(p, e - p));
                p = e;
            }
            if (flt.name.empty()) flt.name = trim(pats);
            if (!flt.patterns.empty()) o.filters.push_back(flt);
        } else if (key == "--width" || key == "--height" || key == "--timeout" || key == "--icon-name" ||
                   key == "--window-icon" || key == "--attach") {
            take();  // accepted and ignored
        } else if (key == "--modal" || key == "--no-wrap" || key == "--no-markup" || key == "--ellipsize") {
        } else if (key == "--help" || key == "-h") {
            return false;
        }
    }
    return true;
}

struct Entry {
    std::string name;
    bool dir = false;
    off_t size = 0;
    time_t mtime = 0;
};

std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty() || a == "/") return "/" + b;
    return a + "/" + b;
}
bool isDir(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
bool exists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}
std::string humanSize(off_t s) {
    char b[32];
    if (s < 1024) snprintf(b, sizeof b, "%lld B", (long long)s);
    else if (s < 1024 * 1024) snprintf(b, sizeof b, "%.1f KB", s / 1024.0);
    else if (s < 1024LL * 1024 * 1024) snprintf(b, sizeof b, "%.1f MB", s / 1048576.0);
    else snprintf(b, sizeof b, "%.2f GB", s / 1073741824.0);
    return b;
}

// ---------------------------------------------------------------------------
class Dialog {
public:
    explicit Dialog(Options o) : opt_(std::move(o)) {}
    int run();

    // Wayland plumbing (public so the C callbacks can reach it)
    wl_display* dpy = nullptr;
    wl_compositor* comp = nullptr;
    wl_shm* shm = nullptr;
    xdg_wm_base* wm = nullptr;
    wl_seat* seat = nullptr;
    wl_pointer* ptr = nullptr;
    wl_keyboard* kbd = nullptr;
    zxdg_decoration_manager_v1* decoMgr = nullptr;
    wp_cursor_shape_manager_v1* cursorMgr = nullptr;
    wp_cursor_shape_device_v1* cursorDev = nullptr;
    wl_surface* surf = nullptr;
    xdg_surface* xsurf = nullptr;
    xdg_toplevel* top = nullptr;
    xkb_context* xctx = nullptr;
    xkb_keymap* keymap = nullptr;
    xkb_state* xstate = nullptr;
    int tfd = -1, repeatRate = 30, repeatDelay = 400;
    uint32_t repeatKey = 0;
    int width = 0, height = 0, pendingW = 0, pendingH = 0;
    bool configured = false, dirty = true, running = true;
    int exitCode = 1;
    double px = -1, py = -1;

    struct Buffer {
        wl_buffer* b = nullptr;
        void* data = nullptr;
        size_t size = 0;
        int w = 0, h = 0;
        bool busy = false;
        pixman_image_t* img = nullptr;
    } bufs[2];

    void key(xkb_keysym_t sym, const std::string& utf8, bool ctrl);
    void click(double x, double y, uint32_t button, uint32_t time);
    void wheel(double dy);
    void motion(double x, double y);

private:
    Options opt_;
    Fonts fonts_;
    std::string cwd_, nameField_, status_;
    bool nameSelected_ = false;  // the whole name is selected: typing replaces it
    std::vector<Entry> entries_;
    std::set<int> selected_;
    int cursor_ = -1, scroll_ = 0, filter_ = 0, hoverBtn_ = -1, hoverRow_ = -1, hoverPlace_ = -1;
    bool showHidden_ = false, confirm_ = false;
    uint32_t lastClick_ = 0;
    int lastClickRow_ = -1;
    std::vector<std::pair<std::string, std::string>> places_;
    struct Button {
        Rect r;
        std::string label;
        int id;
        bool primary;
    };
    std::vector<Button> buttons_;
    std::vector<std::string> lines_;  // wrapped message text

    bool fileMode() const { return opt_.mode == Options::File; }
    void setup();
    void load(const std::string& dir);
    bool visibleEntry(const Entry& e) const;
    void accept();
    void finish(int code, const std::string& out = "");
    Buffer* nextBuffer();
    void draw();
    void drawFile(Painter& p);
    void drawMessage(Painter& p);
    void layoutButtons();
    int listRows() const { return std::max(1, (height - kTop - kHeader - kFooter) / kRow); }
    void ensureVisible();
};

// ---------------------------------------------------------------------------
// Wayland listeners
// ---------------------------------------------------------------------------
void bufRelease(void* d, wl_buffer*) { static_cast<Dialog::Buffer*>(d)->busy = false; }
const wl_buffer_listener kBufListener = {bufRelease};

void wmPing(void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
const xdg_wm_base_listener kWmListener = {wmPing};

void xsConfigure(void* d, xdg_surface* s, uint32_t serial) {
    auto* dl = static_cast<Dialog*>(d);
    xdg_surface_ack_configure(s, serial);
    if (dl->pendingW > 0 && dl->pendingH > 0) {
        dl->width = dl->pendingW;
        dl->height = dl->pendingH;
    }
    dl->configured = true;
    dl->dirty = true;
}
const xdg_surface_listener kXsListener = {xsConfigure};

void topConfigure(void* d, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
    auto* dl = static_cast<Dialog*>(d);
    dl->pendingW = w;
    dl->pendingH = h;
}
void topClose(void* d, xdg_toplevel*) { static_cast<Dialog*>(d)->running = false; }
void topBounds(void*, xdg_toplevel*, int32_t, int32_t) {}
void topCaps(void*, xdg_toplevel*, wl_array*) {}
const xdg_toplevel_listener kTopListener = {topConfigure, topClose, topBounds, topCaps};

// pointer
void pEnter(void* d, wl_pointer*, uint32_t serial, wl_surface*, wl_fixed_t x, wl_fixed_t y) {
    auto* dl = static_cast<Dialog*>(d);
    if (dl->cursorDev) wp_cursor_shape_device_v1_set_shape(dl->cursorDev, serial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    dl->motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
void pLeave(void* d, wl_pointer*, uint32_t, wl_surface*) { static_cast<Dialog*>(d)->motion(-1, -1); }
void pMotion(void* d, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    static_cast<Dialog*>(d)->motion(wl_fixed_to_double(x), wl_fixed_to_double(y));
}
void pButton(void* d, wl_pointer*, uint32_t, uint32_t time, uint32_t button, uint32_t state) {
    auto* dl = static_cast<Dialog*>(d);
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) dl->click(dl->px, dl->py, button, time);
}
void pAxis(void* d, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t v) {
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) static_cast<Dialog*>(d)->wheel(wl_fixed_to_double(v));
}
void pFrame(void*, wl_pointer*) {}
void pAxisSource(void*, wl_pointer*, uint32_t) {}
void pAxisStop(void*, wl_pointer*, uint32_t, uint32_t) {}
void pAxisDiscrete(void*, wl_pointer*, uint32_t, int32_t) {}
void pAxis120(void*, wl_pointer*, uint32_t, int32_t) {}
void pAxisDir(void*, wl_pointer*, uint32_t, uint32_t) {}
const wl_pointer_listener kPtrListener = {pEnter, pLeave, pMotion, pButton, pAxis, pFrame,
                                          pAxisSource, pAxisStop, pAxisDiscrete, pAxis120, pAxisDir};

// keyboard
void kKeymap(void* d, wl_keyboard*, uint32_t fmt, int32_t fd, uint32_t size) {
    auto* dl = static_cast<Dialog*>(d);
    if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
    char* map = (char*)mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return;
    xkb_keymap* km = xkb_keymap_new_from_string(dl->xctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(map, size);
    if (!km) return;
    if (dl->xstate) xkb_state_unref(dl->xstate);
    if (dl->keymap) xkb_keymap_unref(dl->keymap);
    dl->keymap = km;
    dl->xstate = xkb_state_new(km);
}
void kEnter(void*, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {}
void kLeave(void* d, wl_keyboard*, uint32_t, wl_surface*) {
    auto* dl = static_cast<Dialog*>(d);
    dl->repeatKey = 0;
    itimerspec off{};
    timerfd_settime(dl->tfd, 0, &off, nullptr);
}
void dispatchKey(Dialog* dl, uint32_t code) {
    if (!dl->xstate) return;
    xkb_keysym_t sym = xkb_state_key_get_one_sym(dl->xstate, code);
    char buf[64] = {0};
    xkb_state_key_get_utf8(dl->xstate, code, buf, sizeof buf);
    bool ctrl = xkb_state_mod_name_is_active(dl->xstate, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
    dl->key(sym, buf, ctrl);
}
void kKey(void* d, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state) {
    auto* dl = static_cast<Dialog*>(d);
    uint32_t code = key + 8;
    itimerspec ts{};
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        dispatchKey(dl, code);
        if (dl->keymap && xkb_keymap_key_repeats(dl->keymap, code) && dl->repeatRate > 0) {
            dl->repeatKey = code;
            ts.it_value.tv_nsec = (long)dl->repeatDelay * 1000000L;
            ts.it_interval.tv_nsec = 1000000000L / dl->repeatRate;
        }
    } else if (code == dl->repeatKey) {
        dl->repeatKey = 0;
    } else {
        return;
    }
    timerfd_settime(dl->tfd, 0, &ts, nullptr);
}
void kMods(void* d, wl_keyboard*, uint32_t, uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
    auto* dl = static_cast<Dialog*>(d);
    if (dl->xstate) xkb_state_update_mask(dl->xstate, dep, lat, lock, 0, 0, group);
}
void kRepeat(void* d, wl_keyboard*, int32_t rate, int32_t delay) {
    auto* dl = static_cast<Dialog*>(d);
    dl->repeatRate = rate;
    dl->repeatDelay = delay;
}
const wl_keyboard_listener kKbdListener = {kKeymap, kEnter, kLeave, kKey, kMods, kRepeat};

void seatCaps(void* d, wl_seat* s, uint32_t caps) {
    auto* dl = static_cast<Dialog*>(d);
    if ((caps & WL_SEAT_CAPABILITY_POINTER) && !dl->ptr) {
        dl->ptr = wl_seat_get_pointer(s);
        wl_pointer_add_listener(dl->ptr, &kPtrListener, dl);
        if (dl->cursorMgr) dl->cursorDev = wp_cursor_shape_manager_v1_get_pointer(dl->cursorMgr, dl->ptr);
    }
    if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !dl->kbd) {
        dl->kbd = wl_seat_get_keyboard(s);
        wl_keyboard_add_listener(dl->kbd, &kKbdListener, dl);
    }
}
void seatName(void*, wl_seat*, const char*) {}
const wl_seat_listener kSeatListener = {seatCaps, seatName};

void regGlobal(void* d, wl_registry* r, uint32_t name, const char* iface, uint32_t ver) {
    auto* dl = static_cast<Dialog*>(d);
    std::string i = iface;
    if (i == wl_compositor_interface.name)
        dl->comp = (wl_compositor*)wl_registry_bind(r, name, &wl_compositor_interface, std::min(ver, 4u));
    else if (i == wl_shm_interface.name)
        dl->shm = (wl_shm*)wl_registry_bind(r, name, &wl_shm_interface, 1);
    else if (i == xdg_wm_base_interface.name) {
        dl->wm = (xdg_wm_base*)wl_registry_bind(r, name, &xdg_wm_base_interface, std::min(ver, 5u));
        xdg_wm_base_add_listener(dl->wm, &kWmListener, dl);
    } else if (i == wl_seat_interface.name && !dl->seat) {
        dl->seat = (wl_seat*)wl_registry_bind(r, name, &wl_seat_interface, std::min(ver, 7u));
        wl_seat_add_listener(dl->seat, &kSeatListener, dl);
    } else if (i == zxdg_decoration_manager_v1_interface.name)
        dl->decoMgr = (zxdg_decoration_manager_v1*)wl_registry_bind(r, name, &zxdg_decoration_manager_v1_interface, 1);
    else if (i == wp_cursor_shape_manager_v1_interface.name)
        dl->cursorMgr = (wp_cursor_shape_manager_v1*)wl_registry_bind(r, name, &wp_cursor_shape_manager_v1_interface, 1);
}
void regRemove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegListener = {regGlobal, regRemove};

// ---------------------------------------------------------------------------
// Dialog logic
// ---------------------------------------------------------------------------
void Dialog::setup() {
    const char* home = getenv("HOME");
    std::string h = home ? home : "/";
    places_.push_back({"Home", h});
    for (const char* d : {"Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos", "Projects"})
        if (isDir(h + "/" + d)) places_.push_back({d, h + "/" + d});
    places_.push_back({"Computer", "/"});
    if (fileMode()) {
        std::string start = h;
        if (!opt_.filename.empty()) {
            std::string f = opt_.filename;
            if (f[0] != '/') {
                char buf[4096];
                if (getcwd(buf, sizeof buf)) f = std::string(buf) + "/" + f;
            }
            if (isDir(f)) start = f;
            else {
                auto slash = f.rfind('/');
                std::string dir = slash == std::string::npos ? h : f.substr(0, std::max<size_t>(slash, 1));
                if (isDir(dir)) start = dir;
                if (opt_.save) { nameField_ = f.substr(slash + 1); nameSelected_ = !nameField_.empty(); }
            }
        }
        while (start.size() > 1 && start.back() == '/') start.pop_back();
        load(start);
    }
}

bool Dialog::visibleEntry(const Entry& e) const {
    if (!showHidden_ && !e.name.empty() && e.name[0] == '.') return false;
    if (e.dir) return true;
    if (opt_.directory) return false;
    if (opt_.filters.empty() || filter_ >= (int)opt_.filters.size()) return true;
    for (const auto& pat : opt_.filters[filter_].patterns)
        if (fnmatch(pat.c_str(), e.name.c_str(), FNM_CASEFOLD) == 0) return true;
    return false;
}

void Dialog::load(const std::string& dir) {
    DIR* d = opendir(dir.c_str());
    if (!d) {
        status_ = "Cannot open " + dir;
        dirty = true;
        return;
    }
    status_.clear();
    cwd_ = dir;
    entries_.clear();
    while (dirent* de = readdir(d)) {
        std::string n = de->d_name;
        if (n == "." || n == "..") continue;
        Entry e;
        e.name = n;
        struct stat st;
        if (stat(joinPath(dir, n).c_str(), &st) == 0) {
            e.dir = S_ISDIR(st.st_mode);
            e.size = st.st_size;
            e.mtime = st.st_mtime;
        }
        if (visibleEntry(e)) entries_.push_back(e);
    }
    closedir(d);
    std::sort(entries_.begin(), entries_.end(), [](const Entry& a, const Entry& b) {
        if (a.dir != b.dir) return a.dir;
        return toLower(a.name) < toLower(b.name);
    });
    selected_.clear();
    cursor_ = entries_.empty() ? -1 : 0;
    scroll_ = 0;
    confirm_ = false;
    dirty = true;
}

void Dialog::finish(int code, const std::string& out) {
    if (!out.empty()) {
        fputs(out.c_str(), stdout);
        fputc('\n', stdout);
        fflush(stdout);
    }
    exitCode = code;
    running = false;
}

void Dialog::accept() {
    if (!fileMode()) { finish(0); return; }
    if (opt_.save) {
        std::string n = trim(nameField_);
        if (n.empty()) { status_ = "Type a file name"; dirty = true; return; }
        std::string path = n[0] == '/' ? n : joinPath(cwd_, n);
        if (isDir(path)) { nameField_.clear(); load(path); return; }
        if (exists(path) && opt_.confirmOverwrite && !confirm_) {
            confirm_ = true;
            status_ = "“" + n + "” already exists. Press Save again to replace it.";
            dirty = true;
            return;
        }
        finish(0, path);
        return;
    }
    if (opt_.directory) {
        if (selected_.size() == 1 && entries_[*selected_.begin()].dir)
            finish(0, joinPath(cwd_, entries_[*selected_.begin()].name));
        else finish(0, cwd_);
        return;
    }
    std::vector<std::string> files;
    for (int i : selected_) {
        if (entries_[i].dir) {
            if (selected_.size() == 1) { load(joinPath(cwd_, entries_[i].name)); return; }
            continue;
        }
        files.push_back(joinPath(cwd_, entries_[i].name));
    }
    if (files.empty()) { status_ = "Select a file"; dirty = true; return; }
    std::string out;
    for (size_t i = 0; i < files.size(); ++i) out += (i ? opt_.separator : "") + files[i];
    finish(0, out);
}

void Dialog::ensureVisible() {
    if (cursor_ < 0) return;
    int rows = listRows();
    if (cursor_ < scroll_) scroll_ = cursor_;
    if (cursor_ >= scroll_ + rows) scroll_ = cursor_ - rows + 1;
}

void Dialog::key(xkb_keysym_t sym, const std::string& utf8, bool ctrl) {
    dirty = true;
    if (sym == XKB_KEY_Escape) { finish(1); return; }
    if (!fileMode()) {
        if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space) finish(0);
        return;
    }
    int n = (int)entries_.size();
    switch (sym) {
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
        if (!opt_.save && cursor_ >= 0 && selected_.empty()) selected_.insert(cursor_);
        accept();
        return;
    case XKB_KEY_Down:
        if (n) { cursor_ = std::min(n - 1, cursor_ + 1); selected_ = {cursor_}; ensureVisible(); }
        if (opt_.save && cursor_ >= 0 && !entries_[cursor_].dir) { nameField_ = entries_[cursor_].name; nameSelected_ = true; }
        return;
    case XKB_KEY_Up:
        if (n) { cursor_ = std::max(0, cursor_ - 1); selected_ = {cursor_}; ensureVisible(); }
        if (opt_.save && cursor_ >= 0 && !entries_[cursor_].dir) { nameField_ = entries_[cursor_].name; nameSelected_ = true; }
        return;
    case XKB_KEY_Page_Down: if (n) { cursor_ = std::min(n - 1, cursor_ + listRows()); selected_ = {cursor_}; ensureVisible(); } return;
    case XKB_KEY_Page_Up: if (n) { cursor_ = std::max(0, cursor_ - listRows()); selected_ = {cursor_}; ensureVisible(); } return;
    case XKB_KEY_BackSpace:
        if (opt_.save && nameSelected_) {
            nameField_.clear();
            nameSelected_ = false;
            confirm_ = false;
        } else if (opt_.save && !nameField_.empty()) {
            size_t i = nameField_.size() - 1;
            while (i > 0 && ((unsigned char)nameField_[i] & 0xC0) == 0x80) --i;
            nameField_.erase(i);
            confirm_ = false;
        } else if (cwd_ != "/") {
            load(cwd_.substr(0, std::max<size_t>(cwd_.rfind('/'), 1)));
        }
        return;
    default: break;
    }
    if (ctrl && (sym == XKB_KEY_h || sym == XKB_KEY_H)) { showHidden_ = !showHidden_; load(cwd_); return; }
    if (ctrl && (sym == XKB_KEY_a || sym == XKB_KEY_A) && opt_.save) {
        nameSelected_ = !nameField_.empty();
        return;
    }
    if (ctrl && (sym == XKB_KEY_a || sym == XKB_KEY_A) && opt_.multiple) {
        for (int i = 0; i < n; ++i) if (!entries_[i].dir) selected_.insert(i);
        return;
    }
    if (!ctrl && !utf8.empty() && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f) {
        if (opt_.save) {
            if (nameSelected_) nameField_.clear();
            nameSelected_ = false;
            nameField_ += utf8;
            confirm_ = false;
            return;
        }
        // type-ahead: jump to the first entry starting with the typed character
        std::string c = toLower(utf8);
        for (int i = 0; i < n; ++i)
            if (toLower(entries_[i].name).rfind(c, 0) == 0) { cursor_ = i; selected_ = {i}; ensureVisible(); break; }
    }
}

void Dialog::motion(double x, double y) {
    px = x;
    py = y;
    int hb = -1, hr = -1, hp = -1;
    for (auto& b : buttons_) if (b.r.contains(x, y)) hb = b.id;
    if (fileMode()) {
        if (x >= kSidebar && y >= kTop + kHeader && y < height - kFooter) {
            int r = scroll_ + (int)((y - kTop - kHeader) / kRow);
            if (r < (int)entries_.size()) hr = r;
        }
        if (x < kSidebar) {
            int i = (int)((y - 40) / 30);
            if (y >= 40 && i >= 0 && i < (int)places_.size()) hp = i;
        }
    }
    if (hb != hoverBtn_ || hr != hoverRow_ || hp != hoverPlace_) {
        hoverBtn_ = hb;
        hoverRow_ = hr;
        hoverPlace_ = hp;
        dirty = true;
    }
}

void Dialog::wheel(double dy) {
    if (!fileMode()) return;
    int maxScroll = std::max(0, (int)entries_.size() - listRows());
    scroll_ = std::clamp(scroll_ + (dy > 0 ? 3 : -3), 0, maxScroll);
    dirty = true;
}

void Dialog::click(double x, double y, uint32_t button, uint32_t time) {
    dirty = true;
    for (auto& b : buttons_) {
        if (!b.r.contains(x, y)) continue;
        switch (b.id) {
        case 0: finish(1); return;  // cancel / no
        case 1: accept(); return;   // ok / open / save
        case 2:                     // up
            if (cwd_ != "/") load(cwd_.substr(0, std::max<size_t>(cwd_.rfind('/'), 1)));
            return;
        case 3:  // filter cycle
            filter_ = (filter_ + 1) % (int)(opt_.filters.size() + 1);
            load(cwd_);
            return;
        }
    }
    if (!fileMode()) return;
    if (x < kSidebar) {
        if (hoverPlace_ >= 0) load(places_[hoverPlace_].second);
        return;
    }
    if (y >= kTop + kHeader && y < height - kFooter) {
        int r = scroll_ + (int)((y - kTop - kHeader) / kRow);
        if (r >= (int)entries_.size()) { selected_.clear(); return; }
        bool dbl = (r == lastClickRow_ && time - lastClick_ < 400);
        lastClick_ = time;
        lastClickRow_ = r;
        bool ctrl = xstate && xkb_state_mod_name_is_active(xstate, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
        if (ctrl && opt_.multiple) {
            if (selected_.count(r)) selected_.erase(r); else selected_.insert(r);
        } else {
            selected_ = {r};
        }
        cursor_ = r;
        confirm_ = false;
        if (opt_.save && !entries_[r].dir) { nameField_ = entries_[r].name; nameSelected_ = true; }
        if (dbl) {
            if (entries_[r].dir) load(joinPath(cwd_, entries_[r].name));
            else if (!opt_.directory) { selected_ = {r}; accept(); }
        }
    }
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
Dialog::Buffer* Dialog::nextBuffer() {
    for (auto& b : bufs) {
        if (b.busy) continue;
        if (b.w != width || b.h != height) {
            if (b.b) {
                wl_buffer_destroy(b.b);
                pixman_image_unref(b.img);
                munmap(b.data, b.size);
                b.b = nullptr;
            }
            int stride = width * 4;
            b.size = (size_t)stride * height;
            int fd = memfd_create("ryu-picker", MFD_CLOEXEC);
            if (fd < 0 || ftruncate(fd, (off_t)b.size) < 0) return nullptr;
            b.data = mmap(nullptr, b.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            wl_shm_pool* pool = wl_shm_create_pool(shm, fd, (int32_t)b.size);
            b.b = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
            wl_shm_pool_destroy(pool);
            close(fd);
            wl_buffer_add_listener(b.b, &kBufListener, &b);
            b.img = pixman_image_create_bits(PIXMAN_a8r8g8b8, width, height, (uint32_t*)b.data, stride);
            b.w = width;
            b.h = height;
        }
        return &b;
    }
    return nullptr;
}

static void glyphFolder(Painter& p, int x, int y, int s, Color c) {
    p.roundRect(Rect{x, y + s / 6, s / 2, s / 4}, 2, c);
    p.roundRect(Rect{x, y + s / 4, s, s * 3 / 4 - 1}, 3, c);
}
static void glyphFile(Painter& p, int x, int y, int s, Color c) {
    p.roundRect(Rect{x + s / 8, y, s * 3 / 4, s}, 3, c);
    p.fill(Rect{x + s / 4, y + s / 3, s / 2, 1}, Color::rgb(0x000000, 0.35f));
    p.fill(Rect{x + s / 4, y + s / 2, s / 2, 1}, Color::rgb(0x000000, 0.35f));
}

void Dialog::layoutButtons() {
    buttons_.clear();
    Font& f = fonts_.ui(13, 600);
    auto addBtn = [&](const std::string& label, int id, bool primary, int& right) {
        int w = std::max(84, f.measure(label) + 32);
        Rect r{right - w, height - 44, w, 30};
        buttons_.push_back({r, label, id, primary});
        right -= w + 10;
    };
    int right = width - 18;
    std::string ok = opt_.okLabel, cancel = opt_.cancelLabel;
    if (fileMode()) {
        if (ok.empty()) ok = opt_.save ? (confirm_ ? "Replace" : "Save") : (opt_.directory ? "Select" : "Open");
        if (cancel.empty()) cancel = "Cancel";
        addBtn(ok, 1, true, right);
        addBtn(cancel, 0, false, right);
        buttons_.push_back({Rect{kSidebar + 12, 12, 30, 28}, "\xE2\x80\xB9", 2, false});  // up
        if (!opt_.filters.empty() && !opt_.directory) {
            std::string label = filter_ < (int)opt_.filters.size() ? opt_.filters[filter_].name : "All files";
            int w = std::min(220, f.measure(label) + 40);
            buttons_.push_back({Rect{width - w - 18, 12, w, 28}, label, 3, false});
        }
    } else if (opt_.mode == Options::Question) {
        addBtn(ok.empty() ? "Yes" : ok, 1, true, right);
        addBtn(cancel.empty() ? "No" : cancel, 0, false, right);
    } else {
        addBtn(ok.empty() ? "OK" : ok, 1, true, right);
    }
}

void Dialog::draw() {
    Buffer* b = nextBuffer();
    if (!b) return;
    std::memset(b->data, 0, b->size);
    layoutButtons();
    Region all(Rect{0, 0, width, height});
    {
        Painter p(b->img, 0, 0, all);
        // translucent body: RyūGlass frosts what is behind it (ryu-picker is in blur_apps)
        p.fill(Rect{0, 0, width, height}, Color::rgb(0x15161c, 0.86f));
        if (fileMode()) drawFile(p);
        else drawMessage(p);
        Font& bf = fonts_.ui(13, 600);
        for (auto& bt : buttons_) {
            bool hov = bt.id == hoverBtn_;
            if (bt.id == 2) {  // "up" chevron, drawn as two short strokes
                p.roundRect(bt.r, 7, Color::rgb(0xffffff, hov ? 0.16f : 0.08f));
                float cx = bt.r.x + bt.r.w / 2.f + 1.5f, cy = bt.r.y + bt.r.h / 2.f;
                for (float t = 0.f; t <= 1.f; t += 0.08f) {
                    p.circle(cx - 5.f * t, cy - 5.f * (1.f - t), 1.2f, kText);
                    p.circle(cx - 5.f * t, cy + 5.f * (1.f - t), 1.2f, kText);
                }
                continue;
            }
            if (bt.id == 3) {
                p.roundRect(bt.r, 7, Color::rgb(0xffffff, hov ? 0.16f : 0.08f));
                p.text(bt.r.x + 12, bt.r.y + 19, bt.label, bf, kText, bt.r.w - 34);
                p.text(bt.r.right() - 20, bt.r.y + 19, "\xE2\x96\xBE", bf, kDim);
                continue;
            }
            Color c = bt.primary ? kAccent : Color::rgb(0xffffff, 0.12f);
            if (hov) c = bt.primary ? Color::rgb(0x3a9bff) : Color::rgb(0xffffff, 0.2f);
            p.roundRect(bt.r, 8, c);
            int tw = bf.measure(bt.label);
            p.text(bt.r.x + (bt.r.w - tw) / 2, bt.r.y + 20, bt.label, bf, Color::rgb(0xffffff));
        }
    }
    wl_surface_attach(surf, b->b, 0, 0);
    wl_surface_damage_buffer(surf, 0, 0, width, height);
    wl_surface_commit(surf);
    b->busy = true;
    dirty = false;
}

void Dialog::drawFile(Painter& p) {
    // sidebar
    p.fill(Rect{0, 0, kSidebar, height}, Color::rgb(0x000000, 0.18f));
    p.fill(Rect{kSidebar - 1, 0, 1, height}, Color::rgb(0xffffff, 0.08f));
    Font& small = fonts_.ui(11, 700);
    p.text(18, 28, "PLACES", small, kDim);
    Font& f = fonts_.ui(13, 500);
    for (size_t i = 0; i < places_.size(); ++i) {
        Rect row{8, 40 + (int)i * 30, kSidebar - 16, 28};
        bool active = places_[i].second == cwd_;
        if (active) p.roundRect(row, 7, Color::rgb(0xffffff, 0.16f));
        else if ((int)i == hoverPlace_) p.roundRect(row, 7, Color::rgb(0xffffff, 0.08f));
        glyphFolder(p, row.x + 10, row.y + 7, 15, Color::rgb(0x5aa9ff));
        p.text(row.x + 34, row.y + 19, places_[i].first, f, kText, row.w - 40);
    }
    // path bar
    Font& pf = fonts_.ui(14, 600);
    std::string shown = cwd_;
    if (const char* home = getenv("HOME"); home && shown.rfind(home, 0) == 0) shown = "~" + shown.substr(strlen(home));
    int pathMax = width - kSidebar - 60 - (opt_.filters.empty() ? 20 : 240);
    p.text(kSidebar + 52, 31, shown, pf, kText, pathMax);
    // header
    int y0 = kTop;
    p.fill(Rect{kSidebar, y0, width - kSidebar, kHeader}, Color::rgb(0xffffff, 0.04f));
    Font& hf = fonts_.ui(11, 600);
    int colSize = width - 250, colDate = width - 160;
    p.text(kSidebar + 44, y0 + 17, "Name", hf, kDim);
    p.text(colSize, y0 + 17, "Size", hf, kDim);
    p.text(colDate, y0 + 17, "Modified", hf, kDim);
    // rows
    int rows = listRows();
    for (int k = 0; k < rows; ++k) {
        int i = scroll_ + k;
        if (i >= (int)entries_.size()) break;
        const Entry& e = entries_[i];
        Rect row{kSidebar + 6, y0 + kHeader + k * kRow, width - kSidebar - 12, kRow};
        bool sel = selected_.count(i) > 0;
        if (sel) p.roundRect(row, 6, kAccent);
        else if (i == hoverRow_) p.roundRect(row, 6, Color::rgb(0xffffff, 0.07f));
        else if (k % 2) p.fill(row, Color::rgb(0xffffff, 0.025f));
        if (e.dir) glyphFolder(p, row.x + 12, row.y + 6, 16, sel ? Color::rgb(0xffffff) : Color::rgb(0x5aa9ff));
        else glyphFile(p, row.x + 12, row.y + 6, 16, sel ? Color::rgb(0xffffff) : Color::rgb(0xc8cdd6));
        p.text(row.x + 38, row.y + 19, e.name, f, kText, colSize - row.x - 50);
        Font& mf = fonts_.ui(12, 400);
        if (!e.dir) p.text(colSize, row.y + 19, humanSize(e.size), mf, sel ? kText : kDim);
        char date[40];
        tm lt;
        localtime_r(&e.mtime, &lt);
        strftime(date, sizeof date, "%b %e %Y  %H:%M", &lt);
        p.text(colDate, row.y + 19, date, mf, sel ? kText : kDim, width - colDate - 12);
    }
    if (entries_.empty()) p.text(kSidebar + 44, y0 + kHeader + 24, "This folder is empty", f, kDim);
    // scrollbar
    int total = (int)entries_.size();
    if (total > rows) {
        int trackH = rows * kRow;
        int th = std::max(24, trackH * rows / total);
        int ty = y0 + kHeader + (trackH - th) * scroll_ / std::max(1, total - rows);
        p.roundRect(Rect{width - 8, ty, 4, th}, 2, Color::rgb(0xffffff, 0.3f));
    }
    // footer
    int fy = height - kFooter;
    p.fill(Rect{kSidebar, fy, width - kSidebar, 1}, Color::rgb(0xffffff, 0.08f));
    if (opt_.save) {
        Font& lf = fonts_.ui(13, 600);
        p.text(kSidebar + 16, fy + 39, "Name", lf, kDim);
        int fieldW = std::max(120, buttons_[1].r.x - kSidebar - 90);
        Rect field{kSidebar + 62, fy + 18, fieldW, 30};
        p.roundRect(field, 7, Color::rgb(0x000000, 0.35f));
        p.ring(field, 7, 1.5f, kAccent);
        int tw = p.text(field.x + 10, field.y + 20, nameField_, f, kText, field.w - 24);
        if (nameSelected_ && tw > 0)
            p.roundRect(Rect{field.x + 8, field.y + 5, tw + 4, 20}, 4, Color::rgb(0x0a84ff, 0.40f));
        else
            p.fill(Rect{field.x + 11 + tw, field.y + 7, 2, 17}, Color::rgb(0xffffff, 0.85f));
    }
    if (!status_.empty()) {
        Font& sf = fonts_.ui(12, 500);
        int sx = opt_.save ? kSidebar + 16 : kSidebar + 16;
        int sy = opt_.save ? fy + 12 : fy + 38;
        p.text(sx, sy, status_, sf, Color::rgb(0xffb340), width - sx - 260);
    } else if (!opt_.save) {
        Font& sf = fonts_.ui(12, 400);
        std::string hint = opt_.multiple ? "Ctrl-click to select several · Ctrl+H shows hidden files"
                                         : "Double-click to open · Ctrl+H shows hidden files";
        p.text(kSidebar + 16, fy + 38, hint, sf, kDim, buttons_.back().r.x - kSidebar - 30);
    }
}

void Dialog::drawMessage(Painter& p) {
    Color ic = opt_.mode == Options::Error ? Color::rgb(0xff453a)
             : opt_.mode == Options::Warning ? Color::rgb(0xffb340)
             : opt_.mode == Options::Question ? kAccent : Color::rgb(0x64d2ff);
    const char* glyph = opt_.mode == Options::Question ? "?" : (opt_.mode == Options::Info ? "i" : "!");
    p.circle(46, 46, 22, ic);
    Font& gf = fonts_.ui(26, 800);
    p.text(46 - gf.measure(glyph) / 2, 56, glyph, gf, Color::rgb(0xffffff));
    Font& f = fonts_.ui(14, 400);
    int y = 38;
    for (const auto& l : lines_) {
        p.text(86, y, l, f, kText);
        y += 21;
    }
}

int Dialog::run() {
    dpy = wl_display_connect(nullptr);
    if (!dpy) {
        fprintf(stderr, "ryu-picker: cannot connect to a Wayland display\n");
        return 5;
    }
    xctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    tfd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    wl_registry* reg = wl_display_get_registry(dpy);
    wl_registry_add_listener(reg, &kRegListener, this);
    wl_display_roundtrip(dpy);
    wl_display_roundtrip(dpy);
    if (!comp || !shm || !wm) {
        fprintf(stderr, "ryu-picker: compositor lacks xdg-shell\n");
        return 5;
    }
    if (cursorMgr && ptr && !cursorDev) cursorDev = wp_cursor_shape_manager_v1_get_pointer(cursorMgr, ptr);

    setup();
    if (fileMode()) {
        width = 820;
        height = 540;
    } else {
        // wrap message text
        Font& f = fonts_.ui(14, 400);
        std::string text = opt_.text.empty() ? std::string(" ") : opt_.text;
        size_t s = 0;
        while (s <= text.size()) {
            size_t nl = text.find('\n', s);
            std::string para = text.substr(s, nl == std::string::npos ? std::string::npos : nl - s);
            std::string line;
            size_t w0 = 0;
            while (w0 <= para.size()) {
                size_t sp = para.find(' ', w0);
                std::string word = para.substr(w0, sp == std::string::npos ? std::string::npos : sp - w0);
                std::string cand = line.empty() ? word : line + " " + word;
                if (f.measure(cand) > 330 && !line.empty()) { lines_.push_back(line); line = word; }
                else line = cand;
                if (sp == std::string::npos) break;
                w0 = sp + 1;
            }
            lines_.push_back(line);
            if (nl == std::string::npos) break;
            s = nl + 1;
        }
        width = 440;
        height = std::max(150, 44 + (int)lines_.size() * 21 + 70);
    }

    surf = wl_compositor_create_surface(comp);
    xsurf = xdg_wm_base_get_xdg_surface(wm, surf);
    xdg_surface_add_listener(xsurf, &kXsListener, this);
    top = xdg_surface_get_toplevel(xsurf);
    xdg_toplevel_add_listener(top, &kTopListener, this);
    std::string title = opt_.title;
    if (title.empty()) {
        if (!fileMode()) title = opt_.mode == Options::Question ? "Question" : (opt_.mode == Options::Error ? "Error" : (opt_.mode == Options::Warning ? "Warning" : "Information"));
        else title = opt_.save ? "Save File" : (opt_.directory ? "Select Folder" : "Open File");
    }
    xdg_toplevel_set_title(top, title.c_str());
    xdg_toplevel_set_app_id(top, "ryu-picker");
    if (fileMode()) xdg_toplevel_set_min_size(top, 560, 360);
    else {
        xdg_toplevel_set_min_size(top, width, height);
        xdg_toplevel_set_max_size(top, width, height);
    }
    if (decoMgr) {
        auto* deco = zxdg_decoration_manager_v1_get_toplevel_decoration(decoMgr, top);
        zxdg_toplevel_decoration_v1_set_mode(deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }
    wl_surface_commit(surf);

    while (running) {
        if (configured && dirty) draw();
        while (wl_display_prepare_read(dpy) != 0) wl_display_dispatch_pending(dpy);
        wl_display_flush(dpy);
        pollfd fds[2] = {{wl_display_get_fd(dpy), POLLIN, 0}, {tfd, POLLIN, 0}};
        if (poll(fds, 2, -1) < 0) {
            wl_display_cancel_read(dpy);
            continue;
        }
        if (fds[0].revents & POLLIN) {
            if (wl_display_read_events(dpy) < 0) break;
        } else {
            wl_display_cancel_read(dpy);
        }
        if (fds[0].revents & (POLLERR | POLLHUP)) break;
        if (wl_display_dispatch_pending(dpy) < 0) break;
        if (fds[1].revents & POLLIN) {
            uint64_t n;
            if (read(tfd, &n, sizeof n) > 0 && repeatKey) dispatchKey(this, repeatKey);
        }
    }
    wl_display_disconnect(dpy);
    return exitCode;
}

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!parseArgs(argc, argv, o)) {
        puts("usage: ryu-picker --file-selection [--save] [--directory] [--multiple] [--separator=S]\n"
             "                  [--filename=PATH] [--file-filter='Name | *.ext ...'] [--title=T]\n"
             "       ryu-picker --info|--warning|--error|--question --text=T [--title=T]");
        return 0;
    }
    Dialog d(std::move(o));
    return d.run();
}
