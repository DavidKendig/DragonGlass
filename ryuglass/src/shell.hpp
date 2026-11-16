// The desktop shell drawn inside the compositor: menu bar, dock, Spotlight,
// Launchpad, the Ryū menu and the About panel. Living in-process means no
// extra client processes, toolkits or buffers for the desktop chrome.
#pragma once
#include <string>
#include <vector>

#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#include "render.hpp"
#include "util.hpp"

namespace ryu {

class Server;
struct AppEntry;
struct Output;

class Shell {
public:
    explicit Shell(Server& s);
    ~Shell();
    void init();
    void layout();

    void render(Painter& p, Output& o);
    void renderBackdrop(Painter& p, Output& o);  // Launchpad backdrop (replaces windows)
    void glassRects(std::vector<Rect>& out) const;
    bool hidesWindows() const;      // Launchpad fully open
    bool chromeHidden() const;      // focused view is fullscreen

    bool pointerMotion(double x, double y);
    bool pointerButton(double x, double y, uint32_t button, bool pressed);
    bool pointerAxis(double delta);
    bool key(xkb_keysym_t sym, const std::string& utf8, uint32_t mods);
    bool modal() const;
    bool capturesPointer(double x, double y) const;

    void demo(const std::string& what);
    void toggleSpotlight();
    void toggleLaunchpad();
    void toggleAbout();
    void toggleDisplays();
    void closeOverlays();
    void viewsChanged();
    void focusChanged();
    void noteLaunch(AppEntry* app);
    void activate(AppEntry* app);

    int dockReserve() const;  // pixels at the bottom used by the dock
    Rect menubarRect() const;

private:
    Server& srv_;
    GlassStyle menubarGlass_, dockGlass_, panelGlass_, pillGlass_, titleGlass_;

    // ---- dock
    struct DockItem {
        AppEntry* app = nullptr;
        bool pinned = false;
        bool running = false;
        uint64_t bounceStart = 0;
        Rect rect;  // icon rect (after magnification)
    };
    std::vector<DockItem> dock_;
    Rect dockBg_, dockBgPrev_, dockArea_;
    bool dockHover_ = false;
    double hoverX_ = 0;
    int hoverIdx_ = -1, pressIdx_ = -1;
    int baseIcon_ = 54;
    void rebuildDock();
    void layoutDock();
    void renderDock(Painter& p);
    Rect tooltipRect() const;

    // ---- menu bar
    std::string clock_, stats_;
    Rect logoRect_, appNameRect_, statsRect_, clockRect_, searchRect_;
    bool ryuMenu_ = false;
    int ryuHover_ = -1;
    Rect ryuMenuRect_;
    struct MenuItem { std::string label; std::string action; };
    std::vector<MenuItem> ryuItems_;
    void renderMenubar(Painter& p);
    void renderRyuMenu(Painter& p);
    void runMenuAction(const std::string& action);
    void updateClock(bool force);
    uint64_t cpuIdle_ = 0, cpuTotal_ = 0;

    // ---- spotlight
    struct Result {
        enum Kind { App, Calc, Run } kind = App;
        AppEntry* app = nullptr;
        std::string text, sub;
    };
    bool spotlight_ = false;
    std::string query_;
    std::vector<Result> results_;
    int sel_ = 0;
    Rect spotRect_;
    void updateResults();
    void renderSpotlight(Painter& p);
    void runResult(const Result& r);

    // ---- launchpad
    bool launchpad_ = false, lpClosing_ = false;
    uint64_t lpStart_ = 0;
    float lpT_ = 0.f;  // 0..1 animation progress
    std::string lpQuery_;
    int lpHover_ = -1, lpPage_ = 0, lpPages_ = 1;
    std::vector<AppEntry*> lpApps_;
    std::vector<Rect> lpRects_;
    Rect lpSearch_;
    void layoutLaunchpad();
    void renderLaunchpad(Painter& p, Output& o);

    // ---- about
    bool about_ = false;
    Rect aboutRect_;
    std::vector<std::pair<std::string, std::string>> aboutInfo_;
    void loadAbout();
    void renderAbout(Painter& p);

    // ---- displays (resolution picker)
    bool displays_ = false;
    Rect displaysRect_;
    std::vector<std::pair<int, int>> modes_;
    int dispHover_ = -1;
    int displayRowAt(double x, double y) const;
    void renderDisplays(Painter& p);

    double lastX_ = 0, lastY_ = 0, lpScroll_ = 0;

    // ---- timers / animation
    wl_event_source* clockTimer_ = nullptr;
    wl_event_source* animTimer_ = nullptr;
    bool animRunning_ = false;
    void startAnim();
    bool animTick();
    void drawMark(Painter& p, float cx, float cy, float r, Color c);
    pixman_image_t* mark_ = nullptr;  // /usr/share/icons/ryu/mark.png
    void drawMagnifier(Painter& p, float cx, float cy, float r, Color c);
};

}  // namespace ryu
