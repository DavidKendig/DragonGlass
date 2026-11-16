// Login / lock screen and first-login account setup, drawn by the compositor.
//
// While active nothing reaches client windows: they are not drawn and get no input.
// Passwords are checked by the setuid `unix_chkpwd` helper from Linux-PAM (the same
// helper pam_unix uses), run asynchronously so a slow check never blocks the desktop.
#pragma once
#include <sys/types.h>

#include <string>
#include <vector>

#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#include "render.hpp"
#include "util.hpp"

namespace ryu {

class Server;
struct Output;

class LockScreen {
public:
    explicit LockScreen(Server& s);
    ~LockScreen();

    enum class Mode { Off, Login, Locked, Setup };

    void init();  // decides whether the session starts at the login screen
    bool active() const { return mode_ != Mode::Off; }
    void lock();
    void demo(const std::string& what);  // tests/screenshots: "setup"
    void noteActivity();

    void render(Painter& p, Output& o);
    void glassRects(std::vector<Rect>& out) const;
    void key(xkb_keysym_t sym, const std::string& utf8, uint32_t mods);
    void pointerMotion(double x, double y);
    void pointerButton(double x, double y, bool pressed);

private:
    Server& srv_;
    Mode mode_ = Mode::Off;
    bool firstBoot_ = false;
    bool busy_ = false;  // a helper process is running
    std::string user_, fullName_, password_, error_, status_;
    uint64_t shakeStart_ = 0, caretStart_ = 0;
    int lockAfter_ = 600;  // seconds of inactivity, 0 = never
    uint64_t lastActivity_ = 0;
    int hoverBtn_ = -1;

    struct Field {
        std::string label, value, placeholder;
        bool secret = false;
        Rect rect;
    };
    std::vector<Field> fields_;
    int focus_ = 0;
    bool nameEdited_ = false;

    // layout (primary output)
    Rect pill_, card_, submit_;
    struct Button { Rect r; std::string label; std::string action; };
    std::vector<Button> buttons_;
    void layout();

    // helper processes
    pid_t child_ = -1;
    int childFd_ = -1, outFd_ = -1;
    wl_event_source* childSrc_ = nullptr;
    enum class Job { None, Auth, Setup } job_ = Job::None;
    void spawn(Job job, const std::vector<std::string>& argv, const std::string& input);
    void childExited();
    void authDone(bool ok);
    void setupDone(bool ok, const std::string& output);

    void submitLogin();
    void submitSetup();
    void enterSetup();
    void unlock();
    void damage();

    wl_event_source* tick_ = nullptr;
    wl_event_source* anim_ = nullptr;
    bool animating_ = false;
    void startAnim();
    std::string clock_, date_;
    void updateClock();
};

}  // namespace ryu
