#pragma once
#include <list>
#include <memory>
#include <unordered_map>
#include <vector>

#include "apps.hpp"
#include "hook.hpp"
#include "lock.hpp"
#include "wlr.hpp"
#include "render.hpp"
#include "text.hpp"
#include "util.hpp"

namespace ryu {

class Server;
class Shell;
class DesktopIcons;

// Visual constants shared by the compositor and the shell.
namespace theme {
constexpr int kTitlebar = 34;
constexpr int kWindowRadius = 12;
constexpr int kResizeBorder = 6;
constexpr int kMenubar = 30;
}  // namespace theme

struct Config {
    std::string mode = "auto";      // auto | WIDTHxHEIGHT
    std::string terminal = "foot";
    std::string wallpaper;          // one fixed picture (JPEG/PNG), or "generated" for the aurora
    std::string wallpaperDir = "/usr/share/backgrounds/ryu";  // slideshow pictures
    int wallpaperInterval = 300;    // seconds between pictures, 0 = never change
    std::vector<std::string> dock;  // desktop ids pinned to the dock
    std::vector<std::string> blurApps{"foot", "footclient", "ryu-picker", "ryu-software"};
    bool login = true;     // start at the login screen
    int lockAfter = 600;   // idle seconds before locking, 0 = never
    std::string iconTheme = "ryu";  // ryu | original
    void load(const std::string& path);
};

// ---------------------------------------------------------------------------
struct Output {
    Server* srv;
    wlr_output* wo;
    pixman_image_t* shadow = nullptr;  // composited frame (system memory)
    pixman_image_t* wallpaper = nullptr;
    pixman_image_t* wallpaperBlur = nullptr;  // for Launchpad
    pixman_image_t* wallpaperPrev = nullptr;  // fading out after a slideshow change
    uint64_t fadeStart = 0;
    void setWallpaper(pixman_image_t* img, bool fade);
    void drawWallpaper(Painter& p);           // current picture, cross-fading from the previous one
    Region pending;                    // global coords
    wlr_damage_ring ring;
    uint64_t lastDone = 0;
    wl_event_source* doneTimer = nullptr;
    Hook onFrame, onRequestState, onDestroy, onDamage, onNeedsFrame;

    Output(Server* s, wlr_output* o);
    ~Output();
    Rect box() const;
    void ensureBuffers();
    void frame();
    void sendFrameDone();
    void applyMode(bool poll);
    bool setMode(int w, int h);
    wlr_output_mode* findMode(int w, int h) const;
    void commitMode(wlr_output_mode* m, bool relayout);
    int lastPrefW = 0, lastPrefH = 0;
};

// ---------------------------------------------------------------------------
enum class Part { None, Content, Titlebar, Close, Minimize, Maximize, Border };

class View {
public:
    explicit View(Server* s, wlr_xdg_toplevel* t);
    explicit View(Server* s, wlr_xwayland_surface* x);
    ~View();

    Server* srv;
    wlr_xdg_toplevel* xdg = nullptr;
    wlr_xwayland_surface* xw = nullptr;
    wlr_xdg_toplevel_decoration_v1* deco = nullptr;
    bool unmanaged = false;  // X11 override-redirect (menus, tooltips)

    int x = 0, y = 0, w = 0, h = 0;  // content geometry (global)
    bool mapped = false, minimized = false, maximized = false, fullscreen = false;
    bool ssd = false, activated = false, placed = false, blurBehind = false;
    Rect restoreGeom;
    std::string title, appId;
    uint64_t mapTime = 0;
    Rect lastBounds;
    Part hoverPart = Part::None;

    wlr_surface* surface() const;
    Rect content() const { return {x, y, w, h}; }
    int titleH() const { return (ssd && !fullscreen) ? theme::kTitlebar : 0; }
    Rect frame() const { return {x, y - titleH(), w, h + titleH()}; }
    Rect titlebar() const { return {x, y - titleH(), w, titleH()}; }
    Rect bounds() const;        // everything we may paint for this view (incl. shadow, popups)
    bool rounded() const { return !maximized && !fullscreen && !unmanaged; }

    void forEachSurface(const std::function<void(wlr_surface*, int, int)>& fn) const;
    wlr_surface* surfaceAt(double lx, double ly, double* sx, double* sy) const;
    Part hitTest(double lx, double ly, uint32_t* edges) const;

    void setActivated(bool on);
    void close();
    void moveTo(int nx, int ny);
    void resize(int nw, int nh);           // request a new content size
    void setMaximized(bool on);
    void setFullscreen(bool on);
    void setMinimized(bool on);
    void damageAll();                      // damage old and new bounds
    void updateGeometryFromClient();
    void sendEnterOutputs();

private:
    Hook onMap, onUnmap, onCommit, onDestroy, onReqMove, onReqResize, onReqMax, onReqFull, onReqMin, onTitle,
        onAppId, onDecoMode, onDecoDestroy, onAssociate, onDissociate, onReqConfigure, onReqActivate, onSetGeom,
        onSetDecorations, onNewPopup;
    void initXdg();
    void initXw();
    void handleMap();
    void handleUnmap();
    void applyDecorationMode();
    void place();
    friend class Server;
};

struct Keyboard {
    Server* srv;
    wlr_keyboard* kb;
    Hook onKey, onModifiers, onDestroy;
    bool superAlone = false;
};

struct PopupTracker {
    Server* srv;
    wlr_xdg_popup* popup;
    View* owner;
    Hook onCommit, onDestroy, onMap, onUnmap, onNewPopup;
};

struct SurfaceTracker {
    Server* srv;
    wlr_surface* s;
    Hook onCommit, onDestroy;
};

// ---------------------------------------------------------------------------
class Server {
public:
    Server();
    ~Server();
    bool init();
    void run();
    void quit();

    Config cfg;
    std::unique_ptr<Fonts> fonts;
    std::unique_ptr<AppRegistry> apps;
    std::unique_ptr<Shell> shell;
    std::unique_ptr<LockScreen> lockscreen;
    std::unique_ptr<DesktopIcons> desktop;  // ~/Desktop launchers on the wallpaper
    std::vector<std::string> autostart;  // run once, after the first unlock
    bool autostartDone = false;
    void onUnlocked();
    bool locked() const { return lockscreen && lockscreen->active(); }

    wl_display* display = nullptr;
    wl_event_loop* loop = nullptr;
    wlr_backend* backend = nullptr;
    wlr_session* session = nullptr;
    wlr_renderer* renderer = nullptr;
    wlr_allocator* allocator = nullptr;
    wlr_compositor* compositor = nullptr;
    wlr_output_layout* layout = nullptr;
    wlr_xdg_shell* xdgShell = nullptr;
    wlr_xdg_decoration_manager_v1* decoMgr = nullptr;
    wlr_server_decoration_manager* kdeDecoMgr = nullptr;
    wlr_cursor* cursor = nullptr;
    wlr_xcursor_manager* xcursor = nullptr;
    wlr_seat* seat = nullptr;
    wlr_cursor_shape_manager_v1* cursorShape = nullptr;
    wlr_xdg_activation_v1* activation = nullptr;
    wlr_xwayland* xwayland = nullptr;

    std::vector<std::unique_ptr<Output>> outputs;
    std::vector<View*> views;        // stacking order: back() is topmost
    std::vector<View*> unmanaged;    // X11 override-redirect windows
    std::vector<std::unique_ptr<Keyboard>> keyboards;
    std::unordered_map<wlr_surface*, View*> owners;  // root surface -> view
    View* focused = nullptr;

    std::unique_ptr<ShadowKit> shadowActive, shadowInactive, shadowPanel;
    std::unique_ptr<CornerMasks> cornerMasks;

    // damage & frames
    void damage(const Rect& r);
    void damage(const Region& r);
    void damageAll();
    Output* primary() const { return outputs.empty() ? nullptr : outputs.front().get(); }
    Rect screen() const;     // primary output box
    Rect workArea() const;   // screen minus menubar and dock
    void expandGlassDamage(Region& dmg);
    void renderScene(Painter& p, Output& o);
    std::vector<View*> visibleViews() const;

    // window management
    void focusView(View* v, bool raise = true);
    void raise(View* v);
    void cycleFocus(bool reverse);
    void onViewMapped(View* v);
    void onViewUnmapped(View* v);
    void onViewDestroyed(View* v);
    View* viewAt(double lx, double ly) const;
    View* topViewFor(AppEntry* app) const;
    std::vector<View*> viewsFor(AppEntry* app) const;
    void beginMove(View* v);
    void beginResize(View* v, uint32_t edges);
    void restoreKeyboardFocus();
    void setCursor(const char* name);
    void launchTerminal(const std::string& cmd = "");
    bool setDisplayMode(int w, int h);  // primary output; persisted to ~/.config/ryuos/desktop.conf
    void checkApps();                   // live reload of installed apps
    // Wallpaper slideshow: a shuffled list of pictures, advanced every cfg.wallpaperInterval.
    std::string currentWallpaper() const;
    void nextWallpaper();
    pixman_image_t* loadWallpaperFor(int w, int h) const;  // current picture at w x h (generated fallback)

    uint32_t modifiers() const;
    bool superHeld = false;

private:
    Hook onNewOutput, onNewInput, onNewToplevel, onNewPopup, onNewDeco, onNewSurface, onCursorMotion,
        onCursorMotionAbs, onCursorButton, onCursorAxis, onCursorFrame, onReqCursor, onReqSelection,
        onReqPrimarySelection, onCursorShape, onActivate, onXwReady, onXwNewSurface, onKdeDeco;
    std::vector<std::unique_ptr<PopupTracker>> popups_;
    std::vector<std::unique_ptr<SurfaceTracker>> surfaces_;

    enum class Grab { None, Move, Resize, Button } grab_ = Grab::None;
    View* grabView_ = nullptr;
    double grabX_ = 0, grabY_ = 0;
    Rect grabGeom_;
    uint32_t grabEdges_ = 0;
    Part pressedPart_ = Part::None;
    View* pressedView_ = nullptr;
    uint64_t lastTitleClick_ = 0;
    View* lastTitleClickView_ = nullptr;
    wlr_surface* pointerSurface_ = nullptr;
    double pointerOriginX_ = 0, pointerOriginY_ = 0;  // global origin of pointer-focused surface
    wl_event_source* sigint_ = nullptr;
    wl_event_source* sigterm_ = nullptr;
    wl_event_source* modeTimer_ = nullptr;
    std::string appsSig_, appsPending_;
    std::vector<std::string> wallpapers_;
    size_t wallpaperIdx_ = 0;
    wl_event_source* wallpaperTimer_ = nullptr;

    void handleNewOutput(wlr_output* o);
    void handleNewInput(wlr_input_device* d);
    void handleKey(Keyboard* k, wlr_keyboard_key_event* e);
    bool handleShortcut(xkb_keysym_t sym, uint32_t mods);
    void processMotion(uint32_t time);
    void handleButton(wlr_pointer_button_event* e);
    void trackPopup(wlr_xdg_popup* p);
    void trackSurface(wlr_surface* s);
    void setupXwayland();
    void updateSeatCaps();
    friend class View;
    friend struct Output;
};

}  // namespace ryu
