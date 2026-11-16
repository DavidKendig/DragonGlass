#include "lock.hpp"

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <pwd.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include "server.hpp"
#include "shell.hpp"

namespace ryu {

namespace {
constexpr Color kAccent = Color::rgb(0x0a84ff);
constexpr Color kText = Color::rgb(0xffffff, 0.95f);
constexpr Color kDim = Color::rgb(0xffffff, 0.6f);
constexpr Color kError = Color::rgb(0xff6961);
const char* kFirstBoot = "/etc/ryuos/firstboot";

bool printable(const std::string& u, uint32_t mods) {
    return !u.empty() && (unsigned char)u[0] >= 0x20 && u[0] != 0x7f && !(mods & (WLR_MODIFIER_CTRL | WLR_MODIFIER_LOGO));
}
void popUtf8(std::string& s) {
    if (s.empty()) return;
    size_t i = s.size() - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) --i;
    s.erase(i);
}
size_t utf8Len(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}
// "Alex Morgan" -> "alexmorgan"
std::string deriveAccount(const std::string& full) {
    std::string out;
    for (char c : full) {
        char l = (char)std::tolower((unsigned char)c);
        if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9') || l == '_' || l == '-') out += l;
    }
    while (!out.empty() && (out[0] == '-' || std::isdigit((unsigned char)out[0]))) out.erase(0, 1);
    return out.substr(0, 31);
}
bool validAccount(const std::string& n) {
    if (n.empty() || n.size() > 31) return false;
    if (!((n[0] >= 'a' && n[0] <= 'z') || n[0] == '_')) return false;
    for (char c : n)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    return true;
}
}  // namespace

LockScreen::LockScreen(Server& s) : srv_(s) {}

LockScreen::~LockScreen() {
    if (childSrc_) wl_event_source_remove(childSrc_);
    if (childFd_ >= 0) close(childFd_);
    if (outFd_ >= 0) close(outFd_);
    if (tick_) wl_event_source_remove(tick_);
    if (anim_) wl_event_source_remove(anim_);
}

void LockScreen::init() {
    if (passwd* pw = getpwuid(getuid())) {
        user_ = pw->pw_name;
        std::string g = pw->pw_gecos ? pw->pw_gecos : "";
        fullName_ = trim(g.substr(0, g.find(',')));
    }
    if (fullName_.empty()) fullName_ = user_;
    firstBoot_ = access(kFirstBoot, F_OK) == 0;
    lockAfter_ = srv_.cfg.lockAfter;
    lastActivity_ = nowMs();
    // The live ISO goes straight to the desktop: no login, no account setup, no auto-lock.
    // (The initramfs leaves /run/ryu/live when it booted the live image.)
    const bool live = access("/run/ryu/live", F_OK) == 0;
    if (live) {
        firstBoot_ = false;
        lockAfter_ = 0;
    }

    // Right after first-login setup the session restarts already authenticated.
    bool skip = false;
    if (const char* rt = getenv("XDG_RUNTIME_DIR")) {
        std::string marker = std::string(rt) + "/ryu-skip-login";
        if (access(marker.c_str(), F_OK) == 0) {
            unlink(marker.c_str());
            skip = !firstBoot_;
        }
    }
    if ((srv_.cfg.login || firstBoot_) && !skip && !live) mode_ = Mode::Login;

    tick_ = wl_event_loop_add_timer(srv_.loop, [](void* d) {
        auto* l = static_cast<LockScreen*>(d);
        l->updateClock();
        if (l->mode_ == Mode::Off && l->lockAfter_ > 0 && !l->srv_.views.empty() &&
            nowMs() - l->lastActivity_ > (uint64_t)l->lockAfter_ * 1000)
            l->lock();
        wl_event_source_timer_update(l->tick_, 1000);
        return 0;
    }, this);
    wl_event_source_timer_update(tick_, 1000);
    anim_ = wl_event_loop_add_timer(srv_.loop, [](void* d) {
        auto* l = static_cast<LockScreen*>(d);
        bool more = l->shakeStart_ && nowMs() - l->shakeStart_ < 500;
        if (!more) l->shakeStart_ = 0;
        l->damage();
        if (more) wl_event_source_timer_update(l->anim_, 16);
        else l->animating_ = false;
        return 0;
    }, this);
    updateClock();
    layout();
}

void LockScreen::startAnim() {
    if (animating_) return;
    animating_ = true;
    wl_event_source_timer_update(anim_, 16);
}

void LockScreen::damage() {
    if (active()) srv_.damageAll();
}

void LockScreen::demo(const std::string& what) {
    if (what == "setup") {
        enterSetup();
        fields_[0].value = "Alex Morgan";
        fields_[1].value = deriveAccount(fields_[0].value);
        fields_[2].value = "secret";
        focus_ = 3;
    }
}

void LockScreen::noteActivity() { lastActivity_ = nowMs(); }

void LockScreen::lock() {
    if (mode_ != Mode::Off) return;
    srv_.shell->closeOverlays();
    mode_ = Mode::Locked;
    password_.clear();
    error_.clear();
    caretStart_ = nowMs();
    wlr_seat_pointer_clear_focus(srv_.seat);
    srv_.restoreKeyboardFocus();
    layout();
    srv_.damageAll();
}

void LockScreen::unlock() {
    mode_ = Mode::Off;
    password_.clear();
    error_.clear();
    status_.clear();
    lastActivity_ = nowMs();
    srv_.restoreKeyboardFocus();
    srv_.damageAll();
    srv_.onUnlocked();
}

void LockScreen::updateClock() {
    time_t t = time(nullptr);
    tm lt;
    localtime_r(&t, &lt);
    char b[64];
    strftime(b, sizeof b, "%H:%M", &lt);
    std::string c = b;
    strftime(b, sizeof b, "%A, %B %e", &lt);
    std::string d = b;
    if (c != clock_ || d != date_) {
        clock_ = c;
        date_ = d;
        damage();
    }
}

void LockScreen::layout() {
    Rect s = srv_.screen();
    int cx = s.x + s.w / 2;
    int avatarY = s.y + (int)(s.h * 0.50f);
    pill_ = {cx - 135, avatarY + 46 + 44, 270, 38};
    buttons_.clear();
    buttons_.push_back({{cx - 124, s.bottom() - 74, 116, 34}, "Restart", "reboot"});
    buttons_.push_back({{cx + 8, s.bottom() - 74, 116, 34}, "Shut Down", "poweroff"});
    int cw = std::min(500, s.w - 40), ch = 470;
    card_ = {cx - cw / 2, s.y + std::max(20, (s.h - ch) / 2), cw, ch};
    int fy = card_.y + 124;
    for (auto& f : fields_) {
        f.rect = {card_.x + 32, fy + 20, card_.w - 64, 38};
        fy += 70;
    }
    submit_ = {card_.right() - 32 - 150, card_.bottom() - 32 - 40, 150, 40};
}

void LockScreen::glassRects(std::vector<Rect>& out) const {
    if (mode_ == Mode::Setup) {
        out.push_back(card_);
        return;
    }
    out.push_back(pill_.inflate(16, 0));
    for (auto& b : buttons_) out.push_back(b.r);
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
void LockScreen::render(Painter& p, Output& o) {
    // The current photo, sharp like a phone's lock screen. Soft shading at the top and
    // bottom keeps the clock and the controls readable over bright pictures.
    o.drawWallpaper(p);
    Rect ob = o.box();
    p.fill(ob, Color::rgb(0x000000, mode_ == Mode::Setup ? 0.22f : 0.10f));
    p.roundRectV(Rect{ob.x, ob.y, ob.w, ob.h * 2 / 5}, 0.f, Color::rgb(0x000000, 0.40f), Color::rgb(0x000000, 0.f));
    p.roundRectV(Rect{ob.x, ob.bottom() - ob.h / 3, ob.w, ob.h / 3}, 0.f, Color::rgb(0x000000, 0.f), Color::rgb(0x000000, 0.42f));
    if (&o != srv_.primary()) return;
    Rect s = srv_.screen();
    int cx = s.x + s.w / 2;
    GlassStyle glass;
    glass.radius = 19;
    glass.tint = Color::rgb(0xffffff, 0.10f);
    glass.refraction = 5;
    glass.rimWidth = 10;
    glass.edgeShade = 0;

    if (mode_ == Mode::Setup) {
        GlassStyle cg = glass;
        cg.radius = 22;
        cg.tint = Color::rgb(0x16171f, 0.50f);
        cg.refraction = 10;
        cg.rimWidth = 18;
        p.shadow(card_, *srv_.shadowPanel, 0.9f);
        p.glass(card_, cg);
        Font& title = srv_.fonts->ui(25, 700);
        p.text(card_.x + 32, card_.y + 52, "Welcome to Ryū OS", title, kText);
        Font& sub = srv_.fonts->ui(13, 400);
        p.text(card_.x + 32, card_.y + 78, "Before you start, rename the temporary “ryu” account", sub, kDim, card_.w - 64);
        p.text(card_.x + 32, card_.y + 96, "and choose your own password.", sub, kDim, card_.w - 64);
        Font& lab = srv_.fonts->ui(12, 600);
        Font& val = srv_.fonts->ui(15, 500);
        bool caretOn = ((nowMs() - caretStart_) / 530) % 2 == 0;
        for (size_t i = 0; i < fields_.size(); ++i) {
            const Field& f = fields_[i];
            p.text(f.rect.x + 2, f.rect.y - 7, f.label, lab, kDim);
            bool foc = (int)i == focus_;
            p.roundRect(f.rect, 9, Color::rgb(0x000000, 0.32f));
            p.ring(f.rect, 9, foc ? 2.f : 1.f, foc ? kAccent : Color::rgb(0xffffff, 0.14f));
            std::string shown = f.secret ? std::string(utf8Len(f.value) * 3, ' ') : f.value;
            int tx = f.rect.x + 12, w = 0;
            if (f.secret) {
                for (size_t k = 0; k < utf8Len(f.value) && k < 40; ++k) p.circle(tx + 5 + k * 13.f, f.rect.y + 19.f, 4.f, kText);
                w = (int)std::min<size_t>(utf8Len(f.value), 40) * 13;
            } else if (!f.value.empty()) {
                w = p.text(tx, f.rect.y + 25, f.value, val, kText, f.rect.w - 24);
            } else {
                p.text(tx, f.rect.y + 25, f.placeholder, val, Color::rgb(0xffffff, 0.32f), f.rect.w - 24);
            }
            if (foc && caretOn && !busy_) p.fill(Rect{tx + w + (f.secret && w ? 2 : 0), f.rect.y + 9, 2, 20}, Color::rgb(0xffffff, 0.9f));
        }
        if (fields_.size() > 1) {
            Font& hint = srv_.fonts->ui(11, 400);
            std::string h = "lowercase letters, digits, - and _";
            p.text(fields_[1].rect.right() - 2 - hint.measure(h), fields_[1].rect.y - 7, h, hint, Color::rgb(0xffffff, 0.4f));
        }
        Color bc = busy_ ? Color::rgb(0x0a84ff, 0.5f) : (hoverBtn_ == 100 ? Color::rgb(0x3a9bff) : kAccent);
        p.roundRect(submit_, 10, bc);
        Font& bf = srv_.fonts->ui(14, 600);
        std::string bl = busy_ ? "Setting up…" : "Continue";
        p.text(submit_.x + (submit_.w - bf.measure(bl)) / 2, submit_.y + 26, bl, bf, Color::rgb(0xffffff));
        Font& ef = srv_.fonts->ui(13, 500);
        if (!error_.empty()) p.text(card_.x + 32, submit_.y + 26, error_, ef, kError, submit_.x - card_.x - 44);
        else if (!status_.empty()) p.text(card_.x + 32, submit_.y + 26, status_, ef, kDim, submit_.x - card_.x - 44);
        return;
    }

    // Text over a photo: a soft dark shadow keeps it readable on bright or busy pictures.
    auto shadowed = [&](int x, int y, const std::string& s, Font& f, Color c) {
        p.text(x + 1, y + 2, s, f, Color::rgb(0x000000, 0.45f));
        p.text(x, y + 1, s, f, Color::rgb(0x000000, 0.35f));
        p.text(x, y, s, f, c);
    };

    // clock
    Font& big = srv_.fonts->ui(104, 200);
    shadowed(cx - big.measure(clock_) / 2, s.y + (int)(s.h * 0.27f), clock_, big, Color::rgb(0xffffff, 0.95f));
    Font& df = srv_.fonts->ui(20, 500);
    shadowed(cx - df.measure(date_) / 2, s.y + (int)(s.h * 0.27f) + 40, date_, df, Color::rgb(0xffffff, 0.92f));

    // avatar
    int ay = s.y + (int)(s.h * 0.50f);
    uint32_t h = 0;
    for (char c : user_) h = h * 31 + (unsigned char)c;
    const uint32_t pal[][2] = {{0x5b8cff, 0xa35bff}, {0x22c1c3, 0x3a47d5}, {0xff7a59, 0xff3d71}, {0x43e97b, 0x2e8b57}};
    auto& pc = pal[h % 4];
    p.roundRectV(Rect{cx - 46, ay - 46, 92, 92}, 46, Color::rgb(pc[0]), Color::rgb(pc[1]));
    p.ring(Rect{cx - 46, ay - 46, 92, 92}, 46, 1.5f, Color::rgb(0xffffff, 0.35f));
    Font& initial = srv_.fonts->ui(40, 600);
    std::string ini = fullName_.empty() ? "?" : std::string(1, (char)std::toupper((unsigned char)fullName_[0]));
    p.text(cx - initial.measure(ini) / 2, ay + 15, ini, initial, Color::rgb(0xffffff));
    Font& nf = srv_.fonts->ui(18, 600);
    shadowed(cx - nf.measure(fullName_) / 2, ay + 46 + 30, fullName_, nf, kText);

    // password pill (shakes after a wrong password)
    int dx = 0;
    if (shakeStart_) {
        float t = (nowMs() - shakeStart_) / 500.f;
        dx = (int)(std::sin(t * (float)M_PI * 7.f) * 14.f * (1.f - t));
    }
    Rect pill = pill_.translate(dx, 0);
    p.glass(pill, glass);
    Font& pf = srv_.fonts->ui(15, 400);
    if (busy_) {
        std::string w = "Checking…";
        p.text(pill.x + (pill.w - pf.measure(w)) / 2, pill.y + 25, w, pf, kDim);
    } else if (password_.empty()) {
        std::string ph = "Enter Password";
        p.text(pill.x + (pill.w - pf.measure(ph)) / 2, pill.y + 25, ph, pf, Color::rgb(0xffffff, 0.5f));
    } else {
        size_t n = std::min<size_t>(utf8Len(password_), 16);
        float x0 = pill.x + 18.f;
        for (size_t k = 0; k < n; ++k) p.circle(x0 + k * 13.f, pill.y + 19.f, 4.f, kText);
        // "go" arrow
        float ax = pill.right() - 20.f, ayy = pill.y + 19.f;
        p.circle(ax, ayy, 12.f, Color::rgb(0xffffff, hoverBtn_ == 200 ? 0.35f : 0.22f));
        for (float t = 0; t <= 1.f; t += 0.1f) {
            p.circle(ax - 5 + 10 * t, ayy, 1.1f, kText);
            p.circle(ax + 5 - 4 * t, ayy - 4 * t, 1.1f, kText);
            p.circle(ax + 5 - 4 * t, ayy + 4 * t, 1.1f, kText);
        }
    }
    Font& sf = srv_.fonts->ui(13, 500);
    int hy = pill.bottom() + 28;
    if (!error_.empty()) shadowed(cx - sf.measure(error_) / 2, hy, error_, sf, kError);
    else if (firstBoot_ && mode_ == Mode::Login) {
        std::string hint = "First login: the password is “linux”";
        shadowed(cx - sf.measure(hint) / 2, hy, hint, sf, Color::rgb(0xffffff, 0.88f));
    } else if (mode_ == Mode::Locked) {
        std::string hint = "Locked";
        shadowed(cx - sf.measure(hint) / 2, hy, hint, sf, Color::rgb(0xffffff, 0.75f));
    }
    // power buttons
    GlassStyle bg = glass;
    bg.radius = 17;
    Font& bf = srv_.fonts->ui(13, 600);
    for (size_t i = 0; i < buttons_.size(); ++i) {
        const Button& b = buttons_[i];
        p.glass(b.r, bg);
        if ((int)i == hoverBtn_) p.roundRect(b.r, 17, Color::rgb(0xffffff, 0.12f));
        p.text(b.r.x + (b.r.w - bf.measure(b.label)) / 2, b.r.y + 22, b.label, bf, kText);
    }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------
void LockScreen::pointerMotion(double x, double y) {
    int hv = -1;
    if (mode_ == Mode::Setup) {
        if (submit_.contains(x, y)) hv = 100;
    } else {
        for (size_t i = 0; i < buttons_.size(); ++i)
            if (buttons_[i].r.contains(x, y)) hv = (int)i;
        if (!password_.empty() && Rect{pill_.right() - 34, pill_.y, 34, pill_.h}.contains(x, y)) hv = 200;
    }
    if (hv != hoverBtn_) {
        hoverBtn_ = hv;
        damage();
    }
}

void LockScreen::pointerButton(double x, double y, bool pressed) {
    if (!pressed || busy_) return;
    if (mode_ == Mode::Setup) {
        for (size_t i = 0; i < fields_.size(); ++i)
            if (fields_[i].rect.contains(x, y)) { focus_ = (int)i; caretStart_ = nowMs(); damage(); }
        if (submit_.contains(x, y)) submitSetup();
        return;
    }
    for (auto& b : buttons_)
        if (b.r.contains(x, y)) {
            AppRegistry::spawn("sudo -n " + b.action);
            return;
        }
    if (!password_.empty() && Rect{pill_.right() - 34, pill_.y, 34, pill_.h}.contains(x, y)) submitLogin();
}

void LockScreen::key(xkb_keysym_t sym, const std::string& utf8, uint32_t mods) {
    if (busy_) return;
    caretStart_ = nowMs();
    bool enter = sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter;
    if (mode_ == Mode::Setup) {
        Field& f = fields_[focus_];
        int n = (int)fields_.size();
        if (sym == XKB_KEY_Tab || sym == XKB_KEY_Down) focus_ = (focus_ + 1) % n;
        else if (sym == XKB_KEY_ISO_Left_Tab || sym == XKB_KEY_Up) focus_ = (focus_ + n - 1) % n;
        else if (enter) {
            if (focus_ < n - 1) ++focus_;
            else submitSetup();
        } else if (sym == XKB_KEY_BackSpace) {
            popUtf8(f.value);
            if (focus_ == 1) nameEdited_ = !f.value.empty();
        } else if ((mods & WLR_MODIFIER_CTRL) && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
            f.value.clear();
        } else if (printable(utf8, mods) && f.value.size() < 128) {
            if (focus_ == 1) {  // account name: only valid characters, lowercase
                for (char c : utf8) {
                    char l = (char)std::tolower((unsigned char)c);
                    if ((l >= 'a' && l <= 'z') || (l >= '0' && l <= '9') || l == '_' || l == '-') f.value += l;
                }
                nameEdited_ = true;
            } else {
                f.value += utf8;
            }
        }
        if (focus_ == 0 || (&f == &fields_[0])) {
            if (!nameEdited_) fields_[1].value = deriveAccount(fields_[0].value);
        }
        error_.clear();
        damage();
        return;
    }
    if (enter) submitLogin();
    else if (sym == XKB_KEY_BackSpace) popUtf8(password_);
    else if (sym == XKB_KEY_Escape || ((mods & WLR_MODIFIER_CTRL) && (sym == XKB_KEY_u || sym == XKB_KEY_U))) password_.clear();
    else if (printable(utf8, mods) && password_.size() < 256) password_ += utf8;
    if (sym != XKB_KEY_Return) error_.clear();
    damage();
}

// ---------------------------------------------------------------------------
// Helpers: password check and account setup run as child processes
// ---------------------------------------------------------------------------
void LockScreen::spawn(Job job, const std::vector<std::string>& argv, const std::string& input) {
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) < 0) return;
    if (pipe2(out, O_CLOEXEC) < 0) { close(in[0]); close(in[1]); return; }
    pid_t pid = fork();
    if (pid < 0) {
        for (int fd : {in[0], in[1], out[0], out[1]}) close(fd);
        return;
    }
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(out[1], 2);
        sigset_t set;
        sigemptyset(&set);
        sigprocmask(SIG_SETMASK, &set, nullptr);
        std::vector<char*> args;
        for (auto& a : argv) args.push_back(const_cast<char*>(a.c_str()));
        args.push_back(nullptr);
        execv(args[0], args.data());
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    (void)!write(in[1], input.data(), input.size());  // tiny: fits in the pipe buffer
    close(in[1]);
    child_ = pid;
    outFd_ = out[0];
    fcntl(outFd_, F_SETFL, O_NONBLOCK);
    childFd_ = (int)syscall(SYS_pidfd_open, pid, 0);
    job_ = job;
    busy_ = true;
    if (childFd_ < 0) {  // very old kernel: wait synchronously
        childExited();
        return;
    }
    childSrc_ = wl_event_loop_add_fd(srv_.loop, childFd_, WL_EVENT_READABLE, [](int, uint32_t, void* d) {
        static_cast<LockScreen*>(d)->childExited();
        return 0;
    }, this);
    damage();
}

void LockScreen::childExited() {
    int st = 0;
    waitpid(child_, &st, 0);
    std::string output;
    char buf[512];
    ssize_t n;
    while (outFd_ >= 0 && (n = read(outFd_, buf, sizeof buf)) > 0) output.append(buf, (size_t)n);
    if (childSrc_) wl_event_source_remove(childSrc_);
    childSrc_ = nullptr;
    if (childFd_ >= 0) close(childFd_);
    if (outFd_ >= 0) close(outFd_);
    childFd_ = outFd_ = -1;
    child_ = -1;
    busy_ = false;
    bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    Job j = job_;
    job_ = Job::None;
    if (j == Job::Auth) authDone(ok);
    else if (j == Job::Setup) setupDone(ok, output);
}

void LockScreen::submitLogin() {
    if (password_.empty() || busy_) return;
    const char* helper = access("/usr/bin/unix_chkpwd", X_OK) == 0 ? "/usr/bin/unix_chkpwd" : "/usr/sbin/unix_chkpwd";
    std::string input = password_;
    input.push_back('\0');
    spawn(Job::Auth, {helper, user_, "nonull"}, input);
}

void LockScreen::authDone(bool ok) {
    password_.clear();
    if (!ok) {
        error_ = "Incorrect password";
        shakeStart_ = nowMs();
        startAnim();
        damage();
        return;
    }
    if (firstBoot_ && access(kFirstBoot, F_OK) == 0) enterSetup();
    else unlock();
}

void LockScreen::enterSetup() {
    mode_ = Mode::Setup;
    fields_ = {{"Full Name", "", "Your name", false, {}},
               {"Account Name", "", "e.g. alex", false, {}},
               {"New Password", "", "At least 4 characters", true, {}},
               {"Confirm Password", "", "Type it again", true, {}}};
    focus_ = 0;
    nameEdited_ = false;
    error_.clear();
    status_.clear();
    layout();
    damage();
}

void LockScreen::submitSetup() {
    if (busy_) return;
    std::string full = trim(fields_[0].value), name = trim(fields_[1].value);
    const std::string &pw = fields_[2].value, &pw2 = fields_[3].value;
    auto fail = [&](const std::string& m, int f) {
        error_ = m;
        focus_ = f;
        damage();
    };
    if (!validAccount(name)) return fail("Enter an account name (lowercase letters first)", 1);
    if (name == "ryu" || name == user_) return fail("Choose a new name for the account", 1);
    if (getpwnam(name.c_str())) return fail("That account name is already in use", 1);
    if (utf8Len(pw) < 4) return fail("Use at least 4 characters for the password", 2);
    if (pw == "linux") return fail("Choose a password other than the temporary one", 2);
    if (pw != pw2) return fail("The passwords don’t match", 3);
    if (pw.find('\n') != std::string::npos) return fail("The password can’t contain line breaks", 2);
    std::string cleanFull;
    for (char c : full)
        if (c != ':' && c != ',' && c != '\n') cleanFull += c;
    if (cleanFull.empty()) cleanFull = name;
    error_.clear();
    status_ = "Creating your account…";
    spawn(Job::Setup, {"/usr/bin/sudo", "-n", "/usr/libexec/ryuos/account-setup", name, cleanFull}, pw + "\n");
}

void LockScreen::setupDone(bool ok, const std::string& output) {
    if (!ok) {
        std::string msg = trim(output);
        if (auto nl = msg.rfind('\n'); nl != std::string::npos) msg = msg.substr(nl + 1);
        error_ = msg.empty() ? "Account setup failed" : msg;
        status_.clear();
        damage();
        return;
    }
    busy_ = true;  // keep the form disabled until the session restarts
    status_ = "All set. Restarting your session…";
    damage();
    // The session restarts as the new account (tty1 auto-login), already signed in.
    wl_event_source* t = wl_event_loop_add_timer(srv_.loop, [](void* d) {
        static_cast<Server*>(d)->quit();
        return 0;
    }, &srv_);
    wl_event_source_timer_update(t, 1500);
}

}  // namespace ryu
