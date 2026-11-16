// Minimal Wayland toplevel shared by Ryū OS apps (Verso, Ryū Software): shm buffers,
// xdg-shell with server-side decorations, keyboard (xkb + repeat), pointer, clipboard,
// timers and child processes, all driven by one poll() loop. Rendering is done by the
// caller into a pixman image.
#pragma once
#include <pixman.h>
#include <sys/types.h>
#include <xkbcommon/xkbcommon.h>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct wl_buffer;

namespace vw {

enum Mod : uint32_t { Shift = 1, Ctrl = 2, Alt = 4, Super = 8 };
enum class CursorShape { Default, Text, Pointer };

class Window {
public:
    Window();
    ~Window();

    std::function<void(xkb_keysym_t sym, const std::string& utf8, uint32_t mods)> onKey;
    std::function<void(double x, double y)> onMotion;
    std::function<void(double x, double y, uint32_t button, bool pressed, uint32_t timeMs)> onButton;
    std::function<void(double dx, double dy)> onScroll;  // pixels
    std::function<void(pixman_image_t* img, int w, int h)> onDraw;
    std::function<void()> onClose;  // the compositor asked the window to close
    std::function<void()> onLeave;

    bool open(const std::string& title, const std::string& appId, int w, int h);
    int run();
    void quit(int code = 0);
    void redraw() { dirty_ = true; }
    void setTitle(const std::string& t);
    void setCursor(CursorShape s);
    uint32_t mods() const { return mods_; }
    int width() const { return width_; }
    int height() const { return height_; }

    void copy(const std::string& text);
    void paste(std::function<void(const std::string&)> done);

    int addTimer(int ms, bool repeat, std::function<void()> fn);
    void cancelTimer(int id);
    void runProcess(const std::vector<std::string>& argv, std::function<void(int status, const std::string& out)> done);

    // Child process with optional stdin data and output streamed as it arrives.
    struct Proc {
        std::vector<std::string> argv;
        std::string input;          // written to stdin, which is then closed (else /dev/null)
        bool mergeStderr = false;   // stderr goes to the same pipe as stdout
        std::function<void(const std::string& chunk)> onOutput;
    };
    pid_t start(const Proc& p, std::function<void(int status, const std::string& out)> done);
    // Fire-and-forget: runs `sh -c command` in its own session, re-parented to init.
    static void spawnDetached(const std::string& command);

    struct Impl;
    std::unique_ptr<Impl> d;

    // state shared with the Wayland callbacks
    bool dirty_ = true, running_ = true, configured_ = false;
    int exitCode_ = 0, width_ = 0, height_ = 0;
    uint32_t mods_ = 0;
    void draw();
};

}  // namespace vw
