// Icons on the desktop: the .desktop files in ~/Desktop, drawn on the wallpaper under the
// windows in a column at the top right (as on a Mac). Click selects, double-click opens.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "util.hpp"

namespace ryu {

class Server;
class Painter;
struct AppEntry;
struct Output;

class DesktopIcons {
public:
    explicit DesktopIcons(Server& s);
    ~DesktopIcons();
    void scan();  // re-reads ~/Desktop when it changed (cheap; called on the 2 s timer)
    void render(Painter& p, Output& o);
    // Left button on the bare desktop. Returns true when an icon was hit.
    bool pointerButton(double x, double y, bool pressed);
    void pointerMotion(double x, double y);  // hover; (-1, -1) clears it
    void clearSelection();
    void layout();

private:
    struct Icon {
        std::unique_ptr<AppEntry> app;
        Rect cell, icon;
        std::vector<std::string> lines;  // the label, wrapped to two lines at most
    };
    Server& srv_;
    std::string dir_, sig_;
    std::vector<Icon> icons_;
    int selected_ = -1, hover_ = -1, lastIdx_ = -1;
    uint64_t lastClick_ = 0;
    int hit(double x, double y) const;
    void damageIcon(int i);
};

}  // namespace ryu
