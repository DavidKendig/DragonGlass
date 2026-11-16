#include "shell.hpp"

#include <linux/input-event-codes.h>
#include <sys/utsname.h>

#include <cstdio>
#include <sstream>

#include "desktop.hpp"
#include "server.hpp"

namespace ryu {

namespace {
constexpr int kDockPad = 10;
constexpr int kDockGap = 8;
constexpr int kDockMargin = 8;
constexpr int kSepW = 17;
constexpr float kMagnify = 1.45f;
constexpr Color kAccent = Color::rgb(0x0a84ff, 0.95f);

// --- tiny calculator for Spotlight ------------------------------------------
struct Calc {
    std::string_view s;
    size_t i = 0;
    bool ok = true;
    void ws() { while (i < s.size() && std::isspace((unsigned char)s[i])) ++i; }
    double expr() {
        double v = term();
        for (;;) {
            ws();
            if (i < s.size() && (s[i] == '+' || s[i] == '-')) { char op = s[i++]; double r = term(); v = op == '+' ? v + r : v - r; }
            else return v;
        }
    }
    double term() {
        double v = power();
        for (;;) {
            ws();
            if (i < s.size() && (s[i] == '*' || s[i] == '/' || s[i] == '%' || s[i] == 'x')) {
                char op = s[i++];
                double r = power();
                if (op == '/') v /= r; else if (op == '%') v = std::fmod(v, r); else v *= r;
            } else return v;
        }
    }
    double power() {
        double b = unary();
        ws();
        if (i < s.size() && s[i] == '^') { ++i; return std::pow(b, power()); }
        return b;
    }
    double unary() {
        ws();
        if (i < s.size() && s[i] == '-') { ++i; return -unary(); }
        if (i < s.size() && s[i] == '+') { ++i; return unary(); }
        return atom();
    }
    double atom() {
        ws();
        if (i < s.size() && s[i] == '(') { ++i; double v = expr(); ws(); if (i < s.size() && s[i] == ')') ++i; else ok = false; return v; }
        if (s.substr(i, 2) == "pi") { i += 2; return M_PI; }
        if (s.substr(i, 4) == "sqrt") { i += 4; return std::sqrt(atom()); }
        size_t st = i;
        while (i < s.size() && (std::isdigit((unsigned char)s[i]) || s[i] == '.')) ++i;
        if (st == i) { ok = false; return 0; }
        return std::strtod(std::string(s.substr(st, i - st)).c_str(), nullptr);
    }
};

bool evaluate(const std::string& q, double& out) {
    bool hasOp = q.find_first_of("+-*/^%x(") != std::string::npos || q.find("sqrt") != std::string::npos;
    bool hasDigit = q.find_first_of("0123456789") != std::string::npos;
    if (!hasOp || !hasDigit) return false;
    Calc c{q};
    out = c.expr();
    c.ws();
    return c.ok && c.i == q.size() && std::isfinite(out);
}

std::string formatNumber(double v) {
    char buf[64];
    if (std::fabs(v - std::round(v)) < 1e-9 && std::fabs(v) < 1e15) snprintf(buf, sizeof buf, "%.0f", v);
    else snprintf(buf, sizeof buf, "%.10g", v);
    return buf;
}

std::string popUtf8(std::string& s) {
    if (s.empty()) return s;
    size_t i = s.size() - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) --i;
    s.erase(i);
    return s;
}
}  // namespace

// ---------------------------------------------------------------------------
Shell::Shell(Server& s) : srv_(s) {
    menubarGlass_.radius = 0;
    menubarGlass_.tint = Color::rgb(0x0e0f14, 0.30f);
    menubarGlass_.saturation = 1.6f;
    menubarGlass_.refraction = 0;
    menubarGlass_.rim = 0.25f;
    menubarGlass_.edgeShade = 0;
    menubarGlass_.blurRadius = 4;

    dockGlass_.radius = 26;
    dockGlass_.tint = Color::rgb(0xffffff, 0.10f);
    dockGlass_.saturation = 1.9f;
    dockGlass_.refraction = 11;
    dockGlass_.rimWidth = 20;
    dockGlass_.rim = 1.0f;
    dockGlass_.edgeShade = 0.08f;

    panelGlass_.radius = 18;
    panelGlass_.tint = Color::rgb(0x18181e, 0.48f);
    panelGlass_.saturation = 1.7f;
    panelGlass_.refraction = 9;
    panelGlass_.rim = 0.9f;

    pillGlass_.radius = 11;
    pillGlass_.tint = Color::rgb(0x18181e, 0.55f);
    pillGlass_.refraction = 3;
    pillGlass_.rimWidth = 8;
    pillGlass_.rim = 0.6f;
    pillGlass_.edgeShade = 0;

    ryuItems_ = {{"About Ryū", "about"},      {"Displays…", "displays"},  {"Next Wallpaper", "wallpaper"},
                 {"Ryū Software", "software"}, {"-", ""},
                 {"Launchpad", "launchpad"},  {"Spotlight Search", "spotlight"},
                 {"Terminal", "terminal"},    {"-", ""},
                 {"Lock Screen", "lock"},     {"Restart…", "reboot"},      {"Shut Down…", "poweroff"},
                 {"-", ""},                   {"Log Out", "logout"}};
}

Shell::~Shell() {
    if (mark_) pixman_image_unref(mark_);
    if (clockTimer_) wl_event_source_remove(clockTimer_);
    if (animTimer_) wl_event_source_remove(animTimer_);
}

void Shell::init() {
    clockTimer_ = wl_event_loop_add_timer(srv_.loop, [](void* d) {
        auto* sh = static_cast<Shell*>(d);
        sh->updateClock(false);
        wl_event_source_timer_update(sh->clockTimer_, 2000);
        return 0;
    }, this);
    wl_event_source_timer_update(clockTimer_, 2000);
    animTimer_ = wl_event_loop_add_timer(srv_.loop, [](void* d) {
        auto* sh = static_cast<Shell*>(d);
        if (sh->animTick()) wl_event_source_timer_update(sh->animTimer_, 16);
        else sh->animRunning_ = false;
        return 0;
    }, this);
    if (pixman_image_t* m = loadPng("/usr/share/icons/ryu/mark.png")) {
        mark_ = scaleImage(m, 20, 20);
        pixman_image_unref(m);
    }
    loadAbout();
    rebuildDock();
    updateClock(true);
    layout();
}

void Shell::startAnim() {
    if (animRunning_) return;
    animRunning_ = true;
    wl_event_source_timer_update(animTimer_, 16);
}

bool Shell::animTick() {
    bool more = false;
    uint64_t now = nowMs();
    if (launchpad_) {
        float t = clampf((now - lpStart_) / 220.f, 0.f, 1.f);
        lpT_ = lpClosing_ ? 1.f - easeOutCubic(t) : easeOutCubic(t);
        srv_.damageAll();
        if (t < 1.f) more = true;
        else if (lpClosing_) {
            launchpad_ = false;
            lpClosing_ = false;
            srv_.restoreKeyboardFocus();
            srv_.damageAll();
        }
    }
    for (auto& d : dock_) {
        if (!d.bounceStart) continue;
        if (d.running || now - d.bounceStart > 2600) d.bounceStart = 0;
        else more = true;
        srv_.damage(dockArea_);
    }
    return more;
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------
Rect Shell::menubarRect() const {
    Rect s = srv_.screen();
    return {s.x, s.y, s.w, theme::kMenubar};
}

void Shell::layout() {
    if (srv_.desktop) srv_.desktop->layout();  // desktop icons follow the screen size
    Rect mb = menubarRect();
    logoRect_ = {mb.x + 8, mb.y + 3, 30, mb.h - 6};
    Font& bold = srv_.fonts->ui(13, 700);
    std::string name = "Desktop";
    if (View* f = srv_.focused) {
        AppEntry* a = srv_.apps->forWindow(f->appId);
        name = a ? a->name : (!f->appId.empty() ? f->appId : f->title);
    }
    appNameRect_ = {logoRect_.right() + 8, mb.y, bold.measure(name) + 8, mb.h};
    Font& f = srv_.fonts->ui(13, 500);
    int cw = f.measure(clock_);
    clockRect_ = {mb.right() - 14 - cw, mb.y, cw, mb.h};
    searchRect_ = {clockRect_.x - 36, mb.y + 3, 26, mb.h - 6};
    Font& sf = srv_.fonts->ui(12, 500);
    int sw = sf.measure(stats_);
    statsRect_ = {searchRect_.x - 16 - sw, mb.y, sw, mb.h};
    layoutDock();
    if (launchpad_) layoutLaunchpad();
}

void Shell::rebuildDock() {
    std::vector<DockItem> old = std::move(dock_);
    dock_.clear();
    auto prevBounce = [&](AppEntry* a) -> uint64_t {
        for (auto& d : old) if (d.app == a) return d.bounceStart;
        return 0;
    };
    auto has = [&](AppEntry* a) {
        for (auto& d : dock_) if (d.app == a) return true;
        return false;
    };
    auto add = [&](AppEntry* a, bool pinned) {
        if (!a || has(a)) return;
        DockItem d;
        d.app = a;
        d.pinned = pinned;
        d.running = !srv_.viewsFor(a).empty();
        d.bounceStart = d.running ? 0 : prevBounce(a);
        dock_.push_back(d);
    };
    add(srv_.apps->byId("ryu.launchpad"), true);
    if (!srv_.cfg.dock.empty()) {
        for (const auto& id : srv_.cfg.dock) add(srv_.apps->byId(id), true);
    } else {
        add(srv_.apps->byId("foot"), true);
        for (auto& a : srv_.apps->all())
            if (a->id.rfind("ai.storyteller.", 0) == 0 || a->id.rfind("ai.artcraft.", 0) == 0) add(a.get(), true);
    }
    for (View* v : srv_.views) {
        if (!v->mapped || v->unmanaged) continue;
        AppEntry* a = srv_.apps->forWindow(v->appId);
        if (a && !a->hidden) add(a, false);
    }
}

void Shell::layoutDock() {
    Rect s = srv_.screen();
    int n = (int)dock_.size();
    if (n == 0) { dockBg_ = {}; return; }
    bool sep = false;
    for (auto& d : dock_) if (!d.pinned) sep = true;
    int extra = 2 * kDockPad + (n - 1) * kDockGap + (sep ? kSepW : 0);
    int S = 54;
    int maxW = s.w - 48;
    if (n * S + extra > maxW) S = std::max(26, (maxW - extra) / n);
    baseIcon_ = S;

    std::vector<float> scale(n, 1.f);
    if (dockHover_) {
        float start = s.x + (s.w - (n * S + extra)) / 2.f + kDockPad;
        float pos = start;
        for (int i = 0; i < n; ++i) {
            if (i > 0 && dock_[i].pinned != dock_[i - 1].pinned) pos += kSepW;
            float c = pos + S / 2.f;
            float d = std::fabs((float)hoverX_ - c) / (S + kDockGap);
            if (d < 2.6f) scale[i] = 1.f + (kMagnify - 1.f) * (std::cos((float)M_PI * d / 2.6f) + 1.f) / 2.f;
            pos += S + kDockGap;
        }
    }
    float total = (float)extra;
    for (int i = 0; i < n; ++i) total += S * scale[i];
    int bgH = S + 2 * kDockPad;
    int x0 = s.x + (int)std::lround((s.w - total) / 2.f);
    int bgY = s.bottom() - kDockMargin - bgH;
    dockBg_ = {x0, bgY, (int)std::lround(total), bgH};
    float x = x0 + kDockPad;
    int top = bgY;
    for (int i = 0; i < n; ++i) {
        if (i > 0 && dock_[i].pinned != dock_[i - 1].pinned) x += kSepW;
        int sz = (int)std::lround(S * scale[i]);
        dock_[i].rect = {(int)std::lround(x), bgY + kDockPad + S - sz, sz, sz};
        top = std::min(top, dock_[i].rect.y);
        x += S * scale[i] + kDockGap;
    }
    Rect area{dockBg_.x - 8, top - 52, dockBg_.w + 16, dockBg_.bottom() - top + 52 + 8};
    area = area.unite(srv_.shadowPanel->bounds(dockBg_));
    srv_.damage(dockArea_);
    dockArea_ = area;
    srv_.damage(dockArea_);
}

int Shell::dockReserve() const { return baseIcon_ + 2 * kDockPad + kDockMargin + 6; }

bool Shell::chromeHidden() const { return srv_.focused && srv_.focused->fullscreen && !modal(); }
bool Shell::hidesWindows() const { return launchpad_ && !lpClosing_ && lpT_ >= 0.999f; }
bool Shell::modal() const { return spotlight_ || launchpad_ || about_ || ryuMenu_ || displays_; }

void Shell::viewsChanged() {
    rebuildDock();
    layoutDock();
    focusChanged();
}

void Shell::focusChanged() {
    srv_.damage(menubarRect());
    layout();
}

void Shell::glassRects(std::vector<Rect>& out) const {
    if (launchpad_) out.push_back(lpSearch_);
    if (!chromeHidden()) {
        if (!dockBg_.empty()) out.push_back(dockBg_);
        if (!launchpad_) out.push_back(menubarRect());
    }
    Rect tt = tooltipRect();
    if (!tt.empty()) out.push_back(tt);
    if (ryuMenu_) out.push_back(ryuMenuRect_);
    if (spotlight_) out.push_back(spotRect_);
    if (about_) out.push_back(aboutRect_);
    if (displays_) out.push_back(displaysRect_);
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
void Shell::drawMark(Painter& p, float cx, float cy, float r, Color c) {
    if (mark_) {
        int s = (int)std::lround(r * 2.3f);
        p.image(mark_, Rect{(int)std::lround(cx - s / 2.f), (int)std::lround(cy - s / 2.f), s, s}, c.a);
        return;
    }
    p.ring(Rect{(int)(cx - r), (int)(cy - r), (int)(2 * r), (int)(2 * r)}, r, r * 0.24f, c);
    p.circle(cx + r * 0.02f, cy + r * 0.04f, r * 0.34f, c);
    p.circle(cx + r * 0.43f, cy - r * 0.40f, r * 0.15f, c);
}

void Shell::drawMagnifier(Painter& p, float cx, float cy, float r, Color c) {
    float rc = r * 0.55f;
    float ox = cx - r * 0.15f, oy = cy - r * 0.15f;
    p.ring(Rect{(int)std::lround(ox - rc), (int)std::lround(oy - rc), (int)std::lround(2 * rc), (int)std::lround(2 * rc)}, rc, 1.7f, c);
    for (float t = 0.f; t <= 1.f; t += 0.1f) {
        float x = ox + rc * 0.75f + t * r * 0.45f, y = oy + rc * 0.75f + t * r * 0.45f;
        p.circle(x, y, 1.15f, c);
    }
}

void Shell::render(Painter& p, Output& o) {
    (void)o;
    if (launchpad_) renderLaunchpad(p, o);
    if (!chromeHidden()) {
        renderDock(p);
        if (!launchpad_) renderMenubar(p);
    }
    if (ryuMenu_) renderRyuMenu(p);
    if (spotlight_) renderSpotlight(p);
    if (about_) renderAbout(p);
    if (displays_) renderDisplays(p);
}

void Shell::renderBackdrop(Painter& p, Output& o) { p.blit(o.wallpaperBlur, o.box()); }

void Shell::renderMenubar(Painter& p) {
    Rect mb = menubarRect();
    if (!p.visible(mb)) return;
    p.glass(mb, menubarGlass_);
    p.fill(Rect{mb.x, mb.bottom() - 1, mb.w, 1}, Color::rgb(0x000000, 0.22f));
    if (ryuMenu_) p.roundRect(logoRect_, 6, Color::rgb(0xffffff, 0.18f));
    drawMark(p, logoRect_.x + logoRect_.w / 2.f, logoRect_.y + logoRect_.h / 2.f, 8.f, Color::rgb(0xffffff, 0.95f));
    std::string name = "Desktop";
    if (View* f = srv_.focused) {
        AppEntry* a = srv_.apps->forWindow(f->appId);
        name = a ? a->name : (!f->appId.empty() ? f->appId : f->title);
    }
    int base = mb.y + mb.h / 2 + 5;
    p.text(appNameRect_.x, base, name, srv_.fonts->ui(13, 700), Color::rgb(0xffffff, 0.95f), 360);
    p.text(clockRect_.x, base, clock_, srv_.fonts->ui(13, 500), Color::rgb(0xffffff, 0.95f));
    drawMagnifier(p, searchRect_.x + searchRect_.w / 2.f, searchRect_.y + searchRect_.h / 2.f, 9.f,
                  Color::rgb(0xffffff, 0.92f));
    p.text(statsRect_.x, base, stats_, srv_.fonts->ui(12, 500), Color::rgb(0xffffff, 0.78f));
}

Rect Shell::tooltipRect() const {
    if (hoverIdx_ < 0 || hoverIdx_ >= (int)dock_.size() || pressIdx_ >= 0 || modal() || chromeHidden()) return {};
    const AppEntry* a = dock_[hoverIdx_].app;
    Font& f = srv_.fonts->ui(13, 500);
    int w = f.measure(a->name) + 26;
    const Rect& r = dock_[hoverIdx_].rect;
    return {r.x + r.w / 2 - w / 2, r.y - 40, w, 28};
}

void Shell::renderDock(Painter& p) {
    if (dockBg_.empty() || !p.visible(dockArea_)) return;
    p.shadow(dockBg_, *srv_.shadowPanel, 0.7f);
    p.glass(dockBg_, dockGlass_);
    uint64_t now = nowMs();
    for (size_t i = 0; i < dock_.size(); ++i) {
        DockItem& d = dock_[i];
        if (i > 0 && d.pinned != dock_[i - 1].pinned) {
            int sx = d.rect.x - kDockGap / 2 - kSepW / 2;
            p.fill(Rect{sx, dockBg_.y + 14, 1, dockBg_.h - 28}, Color::rgb(0xffffff, 0.28f));
        }
        Rect r = d.rect;
        if (d.bounceStart) {
            float t = (now - d.bounceStart) / 1000.f;
            float h = std::fabs(std::sin(t * (float)M_PI * 2.2f)) * 22.f * std::max(0.f, 1.f - t * 0.35f);
            r = r.translate(0, -(int)h);
        }
        p.image(d.app->iconAt(r.w), r);
        if (pressIdx_ == (int)i) p.roundRect(r, r.w * 0.22f, Color::rgb(0x000000, 0.28f));
        if (d.running) p.circle(r.x + r.w / 2.f, dockBg_.bottom() - 5.f, 2.3f, Color::rgb(0xffffff, 0.9f));
    }
    Rect tt = tooltipRect();
    if (!tt.empty()) {
        p.glass(tt, pillGlass_);
        Font& f = srv_.fonts->ui(13, 500);
        p.text(tt.x + 13, tt.y + 19, dock_[hoverIdx_].app->name, f, Color::rgb(0xffffff, 0.95f));
    }
}

void Shell::renderRyuMenu(Painter& p) {
    p.shadow(ryuMenuRect_, *srv_.shadowPanel, 0.6f);
    GlassStyle g = panelGlass_;
    g.radius = 12;
    p.glass(ryuMenuRect_, g);
    Font& f = srv_.fonts->ui(13, 500);
    int y = ryuMenuRect_.y + 6;
    for (size_t i = 0; i < ryuItems_.size(); ++i) {
        const auto& it = ryuItems_[i];
        if (it.label == "-") {
            p.fill(Rect{ryuMenuRect_.x + 12, y + 4, ryuMenuRect_.w - 24, 1}, Color::rgb(0xffffff, 0.16f));
            y += 9;
            continue;
        }
        Rect row{ryuMenuRect_.x + 5, y, ryuMenuRect_.w - 10, 26};
        if ((int)i == ryuHover_) p.roundRect(row, 6, kAccent);
        p.text(row.x + 10, row.y + 18, it.label, f, Color::rgb(0xffffff, 0.95f));
        y += 26;
    }
}

void Shell::renderSpotlight(Painter& p) {
    const Rect& r = spotRect_;
    p.shadow(r, *srv_.shadowPanel, 0.8f);
    p.glass(r, panelGlass_);
    Font& big = srv_.fonts->ui(22, 400);
    drawMagnifier(p, r.x + 30, r.y + 28, 14.f, Color::rgb(0xffffff, 0.75f));
    int tx = r.x + 54;
    if (query_.empty()) {
        p.text(tx, r.y + 36, "Spotlight Search", big, Color::rgb(0xffffff, 0.40f));
        p.fill(Rect{tx, r.y + 15, 2, 26}, Color::rgb(0xffffff, 0.85f));
    } else {
        int w = p.text(tx, r.y + 36, query_, big, Color::rgb(0xffffff, 0.95f), r.w - 80);
        p.fill(Rect{tx + w + 2, r.y + 15, 2, 26}, Color::rgb(0xffffff, 0.85f));
    }
    if (results_.empty()) return;
    p.fill(Rect{r.x + 14, r.y + 56, r.w - 28, 1}, Color::rgb(0xffffff, 0.14f));
    Font& name = srv_.fonts->ui(15, 500);
    Font& sub = srv_.fonts->ui(12, 400);
    int y = r.y + 64;
    for (size_t i = 0; i < results_.size(); ++i) {
        const Result& res = results_[i];
        Rect row{r.x + 8, y, r.w - 16, 44};
        bool sel = (int)i == sel_;
        if (sel) p.roundRect(row, 9, kAccent);
        Rect icon{row.x + 10, row.y + 7, 30, 30};
        if (res.kind == Result::App && res.app) p.image(res.app->iconAt(30), icon);
        else if (res.kind == Result::Calc) {
            p.roundRect(icon, 8, Color::rgb(0xff9f0a));
            Font& f = srv_.fonts->ui(18, 700);
            p.text(icon.x + 8, icon.y + 22, "=", f, Color::rgb(0xffffff));
        } else {
            p.roundRect(icon, 8, Color::rgb(0x2c2d33));
            p.text(icon.x + 4, icon.y + 21, ">_", srv_.fonts->mono(13), Color::rgb(0x7CFFB2));
        }
        p.text(row.x + 52, row.y + 21, res.text, name, Color::rgb(0xffffff, 0.96f), row.w - 70);
        p.text(row.x + 52, row.y + 37, res.sub, sub, Color::rgb(0xffffff, sel ? 0.85f : 0.55f), row.w - 70);
        y += 44;
    }
}

void Shell::renderAbout(Painter& p) {
    const Rect& r = aboutRect_;
    p.shadow(r, *srv_.shadowPanel, 0.9f);
    GlassStyle g = panelGlass_;
    g.radius = 20;
    p.glass(r, g);
    // close light
    p.circle(r.x + 20, r.y + 20, 6.5f, Color::rgb(0xff5f57));
    if (AppEntry* a = srv_.apps->byId("ryu.about")) {
        Rect ic{r.x + r.w / 2 - 40, r.y + 28, 80, 80};
        p.image(a->iconAt(80), ic);
    }
    Font& title = srv_.fonts->ui(24, 700);
    std::string t = "Ryū OS";
    p.text(r.x + (r.w - title.measure(t)) / 2, r.y + 140, t, title, Color::rgb(0xffffff, 0.97f));
    Font& small = srv_.fonts->ui(13, 400);
    std::string sub = "Liquid-glass desktop on Linux";
    p.text(r.x + (r.w - small.measure(sub)) / 2, r.y + 162, sub, small, Color::rgb(0xffffff, 0.55f));
    Font& lab = srv_.fonts->ui(13, 600);
    int y = r.y + 196;
    int col = r.x + 150;
    for (const auto& [k, v] : aboutInfo_) {
        int lw = lab.measure(k);
        p.text(col - 12 - lw, y, k, lab, Color::rgb(0xffffff, 0.62f));
        p.text(col, y, v, small, Color::rgb(0xffffff, 0.92f), r.right() - col - 20);
        y += 22;
    }
}

void Shell::layoutLaunchpad() {
    Rect s = srv_.screen();
    lpApps_.clear();
    std::string q = toLower(trim(lpQuery_));
    for (AppEntry* a : srv_.apps->visible())
        if (q.empty() || toLower(a->name).find(q) != std::string::npos) lpApps_.push_back(a);
    int icon = s.h < 820 ? 72 : 88;
    int cellW = icon + 56, cellH = icon + 46;
    int cols = std::clamp((s.w - 160) / cellW, 1, 7);
    int rows = std::clamp((s.h - 300) / cellH, 1, 5);
    int per = cols * rows;
    lpPages_ = std::max(1, ((int)lpApps_.size() + per - 1) / per);
    lpPage_ = std::clamp(lpPage_, 0, lpPages_ - 1);
    int gridW = cols * cellW, gridH = rows * cellH;
    int gx = s.x + (s.w - gridW) / 2;
    int gy = s.y + 130 + std::max(0, (s.h - 300 - gridH) / 2);
    lpSearch_ = {s.x + s.w / 2 - 140, s.y + 56, 280, 36};
    lpRects_.clear();
    for (int k = 0; k < per; ++k) {
        int idx = lpPage_ * per + k;
        if (idx >= (int)lpApps_.size()) break;
        int c = k % cols, rr = k / cols;
        lpRects_.push_back({gx + c * cellW + (cellW - icon) / 2, gy + rr * cellH, icon, icon});
    }
}

void Shell::renderLaunchpad(Painter& p, Output& o) {
    float a = lpT_;
    if (!hidesWindows()) p.image(o.wallpaperBlur, o.box(), a);
    // search field
    p.glass(lpSearch_, pillGlass_, a);
    Font& f = srv_.fonts->ui(14, 400);
    drawMagnifier(p, lpSearch_.x + 20, lpSearch_.y + lpSearch_.h / 2.f, 10.f, Color::rgb(0xffffff, 0.7f * a));
    if (lpQuery_.empty()) p.text(lpSearch_.x + 36, lpSearch_.y + 23, "Search", f, Color::rgb(0xffffff, 0.45f * a));
    else p.text(lpSearch_.x + 36, lpSearch_.y + 23, lpQuery_, f, Color::rgb(0xffffff, 0.95f * a), lpSearch_.w - 48);

    Font& label = srv_.fonts->ui(13, 500);
    int per = (int)lpRects_.size();
    int perPage = per;
    {   // recompute the page size used for indexing
        Rect s = srv_.screen();
        int icon = s.h < 820 ? 72 : 88;
        int cols = std::clamp((s.w - 160) / (icon + 56), 1, 7);
        int rows = std::clamp((s.h - 300) / (icon + 46), 1, 5);
        perPage = cols * rows;
    }
    float zoom = 1.f + (1.f - a) * 0.08f;
    Rect s = srv_.screen();
    float cx = s.x + s.w / 2.f, cy = s.y + s.h / 2.f;
    for (int k = 0; k < per; ++k) {
        AppEntry* app = lpApps_[lpPage_ * perPage + k];
        Rect r = lpRects_[k];
        if (zoom != 1.f) {
            float nx = cx + (r.x - cx) * zoom, ny = cy + (r.y - cy) * zoom;
            r = {(int)nx, (int)ny, (int)(r.w * zoom), (int)(r.h * zoom)};
        }
        if (k == lpHover_) p.roundRect(r.inflate(12), 24, Color::rgb(0xffffff, 0.14f * a));
        p.image(app->iconAt(r.w), r, a);
        int lw = std::min(label.measure(app->name), r.w + 44);
        p.text(r.x + r.w / 2 - lw / 2, r.bottom() + 22, app->name, label, Color::rgb(0xffffff, 0.95f * a), r.w + 44);
    }
    if (lpPages_ > 1) {
        int y = s.bottom() - dockReserve() - 24;
        int x = s.x + s.w / 2 - (lpPages_ * 16) / 2;
        for (int i = 0; i < lpPages_; ++i)
            p.circle(x + i * 16 + 8.f, (float)y, 4.f, Color::rgb(0xffffff, (i == lpPage_ ? 0.95f : 0.35f) * a));
    }
}

// ---------------------------------------------------------------------------
// State changes
// ---------------------------------------------------------------------------
void Shell::closeOverlays() {
    if (spotlight_) { spotlight_ = false; srv_.damage(spotRect_.inflate(60)); }
    if (about_) { about_ = false; srv_.damage(aboutRect_.inflate(60)); }
    if (displays_) { displays_ = false; srv_.damage(displaysRect_.inflate(60)); }
    if (ryuMenu_) { ryuMenu_ = false; srv_.damage(ryuMenuRect_.inflate(60)); srv_.damage(menubarRect()); }
    if (launchpad_ && !lpClosing_) { lpClosing_ = true; lpStart_ = nowMs(); startAnim(); }
    srv_.restoreKeyboardFocus();
}

void Shell::toggleSpotlight() {
    if (spotlight_) {
        spotlight_ = false;
        srv_.damage(spotRect_.inflate(60));
        srv_.restoreKeyboardFocus();
        return;
    }
    closeOverlays();
    spotlight_ = true;
    query_.clear();
    results_.clear();
    sel_ = 0;
    Rect s = srv_.screen();
    int w = std::min(680, s.w - 80);
    spotRect_ = {s.x + (s.w - w) / 2, s.y + (int)(s.h * 0.2f), w, 56};
    srv_.damage(spotRect_.inflate(60));
    srv_.restoreKeyboardFocus();
}

void Shell::toggleLaunchpad() {
    if (launchpad_ && !lpClosing_) {
        closeOverlays();
        return;
    }
    closeOverlays();
    launchpad_ = true;
    lpClosing_ = false;
    lpStart_ = nowMs();
    lpT_ = 0.f;
    lpQuery_.clear();
    lpPage_ = 0;
    lpHover_ = -1;
    layoutLaunchpad();
    srv_.restoreKeyboardFocus();
    startAnim();
    srv_.damageAll();
}

void Shell::toggleAbout() {
    if (about_) {
        about_ = false;
        srv_.damage(aboutRect_.inflate(60));
        srv_.restoreKeyboardFocus();
        return;
    }
    closeOverlays();
    loadAbout();
    about_ = true;
    Rect s = srv_.screen();
    int w = 480, h = 210 + (int)aboutInfo_.size() * 22 + 16;
    aboutRect_ = {s.x + (s.w - w) / 2, s.y + std::max(40, (s.h - h) / 2 - 30), w, h};
    srv_.damage(aboutRect_.inflate(60));
    srv_.restoreKeyboardFocus();
}

void Shell::toggleDisplays() {
    if (displays_) {
        displays_ = false;
        srv_.damage(displaysRect_.inflate(60));
        srv_.restoreKeyboardFocus();
        return;
    }
    closeOverlays();
    modes_.clear();
    Output* o = srv_.primary();
    if (!o) return;
    wlr_output_mode* m;
    wl_list_for_each(m, &o->wo->modes, link) {
        if (m->width < 800 || m->height < 600) continue;
        std::pair<int, int> wh{m->width, m->height};
        if (std::find(modes_.begin(), modes_.end(), wh) == modes_.end()) modes_.push_back(wh);
    }
    std::pair<int, int> cur{o->wo->width, o->wo->height};
    if (std::find(modes_.begin(), modes_.end(), cur) == modes_.end()) modes_.push_back(cur);
    std::sort(modes_.begin(), modes_.end(), [](auto& a, auto& b) {
        return a.first * a.second != b.first * b.second ? a.first * a.second > b.first * b.second : a.first > b.first;
    });
    if (modes_.size() > 14) {  // keep the list short: drop the largest modes beyond the current one
        auto it = std::find(modes_.begin(), modes_.end(), cur);
        size_t ci = (size_t)(it - modes_.begin());
        size_t start = ci > 6 ? std::min(ci - 6, modes_.size() - 14) : 0;
        modes_ = std::vector<std::pair<int, int>>(modes_.begin() + start, modes_.begin() + start + 14);
    }
    dispHover_ = -1;
    displays_ = true;
    Rect s = srv_.screen();
    int w = 340, h = 76 + (int)modes_.size() * 30 + 40;
    displaysRect_ = {s.x + (s.w - w) / 2, s.y + std::max(40, (s.h - h) / 2 - 20), w, h};
    srv_.damage(displaysRect_.inflate(60));
    srv_.restoreKeyboardFocus();
}

int Shell::displayRowAt(double x, double y) const {
    if (!displays_ || !displaysRect_.contains(x, y)) return -1;
    int i = (int)((y - displaysRect_.y - 76) / 30);
    if (y < displaysRect_.y + 76 || i < 0 || i >= (int)modes_.size()) return -1;
    return i;
}

void Shell::renderDisplays(Painter& p) {
    const Rect& r = displaysRect_;
    p.shadow(r, *srv_.shadowPanel, 0.9f);
    GlassStyle g = panelGlass_;
    g.radius = 20;
    p.glass(r, g);
    p.circle(r.x + 20, r.y + 20, 6.5f, Color::rgb(0xff5f57));
    Font& title = srv_.fonts->ui(17, 700);
    p.text(r.x + 24, r.y + 50, "Displays", title, Color::rgb(0xffffff, 0.97f));
    Output* o = srv_.primary();
    std::string sub = o ? std::string(o->wo->name) : "";
    Font& small = srv_.fonts->ui(12, 400);
    p.text(r.x + 24, r.y + 68, sub, small, Color::rgb(0xffffff, 0.5f));
    Font& f = srv_.fonts->ui(14, 500);
    for (size_t i = 0; i < modes_.size(); ++i) {
        Rect row{r.x + 10, r.y + 76 + (int)i * 30, r.w - 20, 28};
        bool cur = o && modes_[i].first == o->wo->width && modes_[i].second == o->wo->height;
        if ((int)i == dispHover_) p.roundRect(row, 7, kAccent);
        std::string label = std::to_string(modes_[i].first) + " × " + std::to_string(modes_[i].second);
        p.text(row.x + 14, row.y + 19, label, f, Color::rgb(0xffffff, 0.95f));
        if (cur) p.text(row.right() - 28, row.y + 19, "\xE2\x9C\x93", f, Color::rgb(0xffffff, 0.95f));
    }
    p.text(r.x + 24, r.bottom() - 16, "Saved for this user", small, Color::rgb(0xffffff, 0.45f));
}

void Shell::demo(const std::string& what) {
    if (what == "setup") srv_.lockscreen->demo("setup");
    else if (what == "about") toggleAbout();
    else if (what == "displays") toggleDisplays();
    else if (what == "launchpad") toggleLaunchpad();
    else if (what == "menu") {
        Rect mb = menubarRect();
        pointerButton(logoRect_.x + 4, mb.y + 10, BTN_LEFT, true);
    } else if (what.rfind("spotlight", 0) == 0) {
        toggleSpotlight();
        if (what.size() > 10) {
            query_ = what.substr(10);
            updateResults();
        }
    }
}

void Shell::noteLaunch(AppEntry* app) {
    for (auto& d : dock_)
        if (d.app == app) d.bounceStart = nowMs();
    startAnim();
}

void Shell::activate(AppEntry* app) {
    if (!app) return;
    if (app->builtin == "launchpad") { toggleLaunchpad(); return; }
    if (app->builtin == "about") { toggleAbout(); return; }
    auto vs = srv_.viewsFor(app);
    if (vs.empty()) {
        srv_.apps->launch(app);
        noteLaunch(app);
        return;
    }
    View* top = vs.front();
    for (View* v : vs)
        if (!v->minimized) { top = v; break; }
    srv_.focusView(top);
}

void Shell::runMenuAction(const std::string& a) {
    if (a == "about") toggleAbout();
    else if (a == "displays") toggleDisplays();
    else if (a == "wallpaper") srv_.nextWallpaper();
    else if (a == "software") {
        if (AppEntry* sw = srv_.apps->byId("ryu-software")) activate(sw);
        else AppRegistry::spawn("ryu-software");
    }
    else if (a == "lock") srv_.lockscreen->lock();
    else if (a == "launchpad") toggleLaunchpad();
    else if (a == "spotlight") toggleSpotlight();
    else if (a == "terminal") srv_.launchTerminal();
    else if (a == "reboot") AppRegistry::spawn("sudo -n reboot");
    else if (a == "poweroff") AppRegistry::spawn("sudo -n poweroff");
    else if (a == "logout") srv_.quit();
}

void Shell::updateResults() {
    results_.clear();
    std::string q = trim(query_);
    double v;
    if (evaluate(q, v)) results_.push_back({Result::Calc, nullptr, formatNumber(v), "Calculator  ·  " + q});
    for (AppEntry* a : srv_.apps->search(q, 6))
        results_.push_back({Result::App, a, a->name, a->genericName.empty() ? "Application" : a->genericName});
    if (!q.empty()) results_.push_back({Result::Run, nullptr, "Run “" + q + "” in Terminal", "Command"});
    sel_ = std::clamp(sel_, 0, std::max(0, (int)results_.size() - 1));
    if (!results_.empty() && results_[0].kind == Result::Calc && results_.size() > 1 && sel_ == 0) sel_ = 0;
    srv_.damage(spotRect_.inflate(60));
    spotRect_.h = 56 + (results_.empty() ? 0 : 16 + (int)results_.size() * 44);
    srv_.damage(spotRect_.inflate(60));
}

void Shell::runResult(const Result& r) {
    std::string q = trim(query_);
    toggleSpotlight();
    if (r.kind == Result::App) activate(r.app);
    else if (r.kind == Result::Run) srv_.launchTerminal(q);
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
bool Shell::capturesPointer(double x, double y) const {
    if (modal()) return true;
    if (chromeHidden()) return false;
    if (menubarRect().contains(x, y)) return true;
    if (dockBg_.contains(x, y)) return true;
    for (auto& d : dock_) if (d.rect.contains(x, y)) return true;
    return false;
}

bool Shell::pointerMotion(double x, double y) {
    lastX_ = x;
    lastY_ = y;
    // dock hover / magnification
    bool inDock = !modal() && !chromeHidden() && (dockBg_.contains(x, y) || [&] {
        for (auto& d : dock_) if (d.rect.contains(x, y)) return true;
        return false;
    }());
    int idx = -1;
    if (inDock)
        for (size_t i = 0; i < dock_.size(); ++i) {
            const Rect& r = dock_[i].rect;
            if (x >= r.x - kDockGap / 2.0 && x < r.right() + kDockGap / 2.0) { idx = (int)i; break; }
        }
    if (inDock != dockHover_ || (inDock && std::fabs(x - hoverX_) >= 1.0) || idx != hoverIdx_) {
        Rect tt = tooltipRect();
        srv_.damage(tt.inflate(4));
        dockHover_ = inDock;
        hoverX_ = x;
        hoverIdx_ = idx;
        layoutDock();
        srv_.damage(tooltipRect().inflate(4));
    }
    if (ryuMenu_) {
        int hv = -1;
        if (ryuMenuRect_.contains(x, y)) {
            int yy = ryuMenuRect_.y + 6;
            for (size_t i = 0; i < ryuItems_.size(); ++i) {
                int h = ryuItems_[i].label == "-" ? 9 : 26;
                if (y >= yy && y < yy + h && ryuItems_[i].label != "-") hv = (int)i;
                yy += h;
            }
        }
        if (hv != ryuHover_) { ryuHover_ = hv; srv_.damage(ryuMenuRect_); }
    }
    if (displays_) {
        int hv = displayRowAt(x, y);
        if (hv != dispHover_) { dispHover_ = hv; srv_.damage(displaysRect_); }
    }
    if (spotlight_ && spotRect_.contains(x, y) && y > spotRect_.y + 60) {
        int i = (int)((y - spotRect_.y - 64) / 44);
        if (i >= 0 && i < (int)results_.size() && i != sel_) { sel_ = i; srv_.damage(spotRect_); }
    }
    if (launchpad_) {
        int hv = -1;
        for (size_t i = 0; i < lpRects_.size(); ++i)
            if (lpRects_[i].inflate(12).contains(x, y)) hv = (int)i;
        if (hv != lpHover_) {
            if (lpHover_ >= 0 && lpHover_ < (int)lpRects_.size()) srv_.damage(lpRects_[lpHover_].inflate(14));
            lpHover_ = hv;
            if (hv >= 0) srv_.damage(lpRects_[hv].inflate(14));
        }
    }
    return capturesPointer(x, y);
}

bool Shell::pointerButton(double x, double y, uint32_t button, bool pressed) {
    if (!pressed) {
        if (pressIdx_ >= 0) {
            int i = pressIdx_;
            pressIdx_ = -1;
            srv_.damage(dockArea_);
            if (i < (int)dock_.size() && dock_[i].rect.inflate(kDockGap).contains(x, y) && button == BTN_LEFT)
                activate(dock_[i].app);
            return true;
        }
        return modal();
    }
    if (ryuMenu_) {
        int hit = -1;
        if (ryuMenuRect_.contains(x, y)) hit = ryuHover_;
        ryuMenu_ = false;
        srv_.damage(ryuMenuRect_.inflate(60));
        srv_.damage(menubarRect());
        srv_.restoreKeyboardFocus();
        if (hit >= 0) runMenuAction(ryuItems_[hit].action);
        return true;
    }
    if (displays_) {
        float cdx = x - (displaysRect_.x + 20), cdy = y - (displaysRect_.y + 20);
        int row = displayRowAt(x, y);
        if (row >= 0) {
            auto [w, h] = modes_[row];
            toggleDisplays();
            srv_.setDisplayMode(w, h);
        } else if (!displaysRect_.contains(x, y) || cdx * cdx + cdy * cdy < 100) {
            toggleDisplays();
        }
        return true;
    }
    if (about_) {
        float dx = x - (aboutRect_.x + 20), dy = y - (aboutRect_.y + 20);
        if (!aboutRect_.contains(x, y) || dx * dx + dy * dy < 100) toggleAbout();
        return true;
    }
    if (spotlight_) {
        if (spotRect_.contains(x, y)) {
            if (y > spotRect_.y + 60) {
                int i = (int)((y - spotRect_.y - 64) / 44);
                if (i >= 0 && i < (int)results_.size()) runResult(results_[i]);
            }
        } else {
            toggleSpotlight();
        }
        return true;
    }
    if (launchpad_) {
        for (size_t i = 0; i < lpRects_.size(); ++i)
            if (lpRects_[i].inflate(12).contains(x, y)) {
                Rect s = srv_.screen();
                int icon = s.h < 820 ? 72 : 88;
                int per = std::clamp((s.w - 160) / (icon + 56), 1, 7) * std::clamp((s.h - 300) / (icon + 46), 1, 5);
                AppEntry* a = lpApps_[lpPage_ * per + i];
                closeOverlays();
                activate(a);
                return true;
            }
        if (lpSearch_.contains(x, y)) return true;
        // dock stays usable while Launchpad is open
        for (size_t i = 0; i < dock_.size(); ++i)
            if (dock_[i].rect.contains(x, y)) { closeOverlays(); pressIdx_ = (int)i; return true; }
        closeOverlays();
        return true;
    }
    if (chromeHidden()) return false;
    Rect mb = menubarRect();
    if (mb.contains(x, y)) {
        if (logoRect_.inflate(4).contains(x, y)) {
            ryuMenu_ = true;
            ryuHover_ = -1;
            int h = 12;
            for (auto& it : ryuItems_) h += it.label == "-" ? 9 : 26;
            ryuMenuRect_ = {mb.x + 6, mb.bottom() + 4, 236, h};
            srv_.damage(ryuMenuRect_.inflate(60));
            srv_.damage(mb);
            srv_.restoreKeyboardFocus();
        } else if (searchRect_.inflate(6).contains(x, y)) {
            toggleSpotlight();
        } else if (statsRect_.inflate(6).contains(x, y)) {
            srv_.launchTerminal("htop");
        } else if (clockRect_.inflate(6).contains(x, y)) {
            toggleAbout();
        }
        return true;
    }
    for (size_t i = 0; i < dock_.size(); ++i)
        if (dock_[i].rect.contains(x, y) || (dockBg_.contains(x, y) && x >= dock_[i].rect.x - kDockGap / 2.0 &&
                                             x < dock_[i].rect.right() + kDockGap / 2.0)) {
            pressIdx_ = (int)i;
            srv_.damage(dockArea_);
            return true;
        }
    return dockBg_.contains(x, y);
}

bool Shell::pointerAxis(double delta) {
    if (launchpad_) {
        lpScroll_ += delta;
        if (std::fabs(lpScroll_) > 40) {
            int np = std::clamp(lpPage_ + (lpScroll_ > 0 ? 1 : -1), 0, lpPages_ - 1);
            lpScroll_ = 0;
            if (np != lpPage_) { lpPage_ = np; layoutLaunchpad(); srv_.damageAll(); }
        }
        return true;
    }
    if (modal()) return true;
    return capturesPointer(lastX_, lastY_);
}

bool Shell::key(xkb_keysym_t sym, const std::string& utf8, uint32_t mods) {
    bool printable = !utf8.empty() && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f && !(mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_LOGO));
    if (ryuMenu_) {
        if (sym == XKB_KEY_Escape) { ryuMenu_ = false; srv_.damage(ryuMenuRect_.inflate(60)); srv_.damage(menubarRect()); srv_.restoreKeyboardFocus(); }
        else if (sym == XKB_KEY_Down || sym == XKB_KEY_Up) {
            int n = (int)ryuItems_.size(), i = ryuHover_;
            for (int k = 0; k < n; ++k) {
                i = (i + (sym == XKB_KEY_Down ? 1 : n - 1) + (i < 0 && sym == XKB_KEY_Up ? 1 : 0)) % n;
                if (ryuItems_[i].label != "-") break;
            }
            ryuHover_ = i;
            srv_.damage(ryuMenuRect_);
        } else if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) && ryuHover_ >= 0) {
            std::string a = ryuItems_[ryuHover_].action;
            ryuMenu_ = false;
            srv_.damage(ryuMenuRect_.inflate(60));
            srv_.restoreKeyboardFocus();
            runMenuAction(a);
        }
        return true;
    }
    if (about_) {
        if (sym == XKB_KEY_Escape || sym == XKB_KEY_Return) toggleAbout();
        return true;
    }
    if (displays_) {
        int n = (int)modes_.size();
        if (sym == XKB_KEY_Escape) toggleDisplays();
        else if (n && sym == XKB_KEY_Down) { dispHover_ = (dispHover_ + 1) % n; srv_.damage(displaysRect_); }
        else if (n && sym == XKB_KEY_Up) { dispHover_ = (dispHover_ + n - 1) % n; srv_.damage(displaysRect_); }
        else if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) && dispHover_ >= 0 && dispHover_ < n) {
            auto [w, h] = modes_[dispHover_];
            toggleDisplays();
            srv_.setDisplayMode(w, h);
        }
        return true;
    }
    if (spotlight_) {
        if (sym == XKB_KEY_Escape) {
            if (!query_.empty()) { query_.clear(); updateResults(); }
            else toggleSpotlight();
        } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (!results_.empty()) runResult(results_[sel_]);
        } else if (sym == XKB_KEY_Down) {
            if (!results_.empty()) { sel_ = (sel_ + 1) % (int)results_.size(); srv_.damage(spotRect_); }
        } else if (sym == XKB_KEY_Up) {
            if (!results_.empty()) { sel_ = (sel_ + (int)results_.size() - 1) % (int)results_.size(); srv_.damage(spotRect_); }
        } else if (sym == XKB_KEY_BackSpace) {
            popUtf8(query_);
            sel_ = 0;
            updateResults();
        } else if ((mods & WLR_MODIFIER_CTRL) && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
            query_.clear();
            updateResults();
        } else if (printable && query_.size() < 200) {
            query_ += utf8;
            sel_ = 0;
            updateResults();
        }
        return true;
    }
    if (launchpad_) {
        if (sym == XKB_KEY_Escape) {
            if (!lpQuery_.empty()) { lpQuery_.clear(); layoutLaunchpad(); srv_.damageAll(); }
            else closeOverlays();
        } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
            if (!lpApps_.empty()) { AppEntry* a = lpApps_[0]; closeOverlays(); activate(a); }
        } else if (sym == XKB_KEY_Right || sym == XKB_KEY_Page_Down) {
            if (lpPage_ + 1 < lpPages_) { ++lpPage_; layoutLaunchpad(); srv_.damageAll(); }
        } else if (sym == XKB_KEY_Left || sym == XKB_KEY_Page_Up) {
            if (lpPage_ > 0) { --lpPage_; layoutLaunchpad(); srv_.damageAll(); }
        } else if (sym == XKB_KEY_BackSpace) {
            popUtf8(lpQuery_);
            lpPage_ = 0;
            layoutLaunchpad();
            srv_.damageAll();
        } else if (printable && lpQuery_.size() < 64) {
            lpQuery_ += utf8;
            lpPage_ = 0;
            layoutLaunchpad();
            srv_.damageAll();
        }
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Clock, stats, about
// ---------------------------------------------------------------------------
void Shell::updateClock(bool force) {
    time_t t = time(nullptr);
    tm lt;
    localtime_r(&t, &lt);
    char buf[64];
    strftime(buf, sizeof buf, "%a %b %e  %H:%M", &lt);
    std::string clock = buf;
    // CPU and memory
    std::istringstream st(readFile("/proc/stat"));
    std::string cpu;
    uint64_t v[10] = {0}, total = 0;
    st >> cpu;
    for (int i = 0; i < 10 && st; ++i) { st >> v[i]; total += v[i]; }
    uint64_t idle = v[3] + v[4];
    int pct = 0;
    if (cpuTotal_ && total > cpuTotal_) pct = (int)std::lround(100.0 * (1.0 - double(idle - cpuIdle_) / double(total - cpuTotal_)));
    cpuIdle_ = idle;
    cpuTotal_ = total;
    std::istringstream mi(readFile("/proc/meminfo"));
    std::string k;
    uint64_t val, memTotal = 0, memAvail = 0;
    std::string unit;
    while (mi >> k >> val >> unit) {
        if (k == "MemTotal:") memTotal = val;
        else if (k == "MemAvailable:") memAvail = val;
    }
    char sb[96];
    snprintf(sb, sizeof sb, "CPU %d%%   RAM %.2f / %.1f GB", std::clamp(pct, 0, 100),
             (memTotal - memAvail) / 1048576.0, memTotal / 1048576.0);
    if (force || clock != clock_ || sb != stats_) {
        clock_ = clock;
        stats_ = sb;
        srv_.damage(menubarRect());
        layout();
    }
}

void Shell::loadAbout() {
    aboutInfo_.clear();
    std::string version = "0.1.26";
    std::istringstream os(readFile("/etc/os-release"));
    std::string line;
    while (std::getline(os, line))
        if (line.rfind("VERSION=", 0) == 0) {
            version = line.substr(8);
            version.erase(std::remove(version.begin(), version.end(), '"'), version.end());
        }
    aboutInfo_.push_back({"Version", version});
    utsname u;
    if (uname(&u) == 0) aboutInfo_.push_back({"Kernel", std::string("Linux ") + u.release});
    std::istringstream ci(readFile("/proc/cpuinfo"));
    std::string model;
    while (std::getline(ci, line))
        if (line.rfind("model name", 0) == 0) { model = trim(line.substr(line.find(':') + 1)); break; }
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (!model.empty()) aboutInfo_.push_back({"Processor", model + " ×" + std::to_string(n)});
    std::istringstream mi(readFile("/proc/meminfo"));
    std::string k, unit;
    uint64_t val;
    while (mi >> k >> val >> unit)
        if (k == "MemTotal:") {
            char b[32];
            snprintf(b, sizeof b, "%.1f GB", val / 1048576.0);
            aboutInfo_.push_back({"Memory", b});
            break;
        }
    aboutInfo_.push_back({"Desktop", "RyūGlass · C++ · wlroots · pixman"});
    aboutInfo_.push_back({"Created by", "David Kendig"});
    std::istringstream tc(readFile("/etc/ryuos/toolchains"));
    while (std::getline(tc, line)) {
        auto eq = line.find('=');
        if (eq != std::string::npos) aboutInfo_.push_back({trim(line.substr(0, eq)), trim(line.substr(eq + 1))});
    }
}

}  // namespace ryu
