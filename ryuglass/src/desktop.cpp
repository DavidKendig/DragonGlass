#include "desktop.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdlib>

#include "apps.hpp"
#include "render.hpp"
#include "server.hpp"
#include "text.hpp"

namespace ryu {

namespace {
constexpr int kIcon = 64;           // icon size
constexpr int kCellW = 108, kCellH = 112;
constexpr int kMargin = 18;         // from the screen edge and the menu bar
constexpr uint64_t kDoubleClickMs = 450;

std::string desktopDir() {
    if (const char* d = getenv("XDG_DESKTOP_DIR"); d && *d) return d;
    const char* home = getenv("HOME");
    return std::string(home && *home ? home : "/tmp") + "/Desktop";
}
}  // namespace

DesktopIcons::DesktopIcons(Server& s) : srv_(s), dir_(desktopDir()) {}
DesktopIcons::~DesktopIcons() = default;

void DesktopIcons::scan() {
    // Signature: the folder's mtime plus every entry's name and mtime.
    std::vector<std::string> files;
    std::string sig;
    struct stat st;
    if (stat(dir_.c_str(), &st) == 0) sig = std::to_string(st.st_mtime);
    if (DIR* d = opendir(dir_.c_str())) {
        while (dirent* e = readdir(d)) {
            std::string n = e->d_name;
            if (n.size() < 9 || n.compare(n.size() - 8, 8, ".desktop") != 0) continue;
            std::string p = dir_ + "/" + n;
            if (stat(p.c_str(), &st) != 0) continue;
            files.push_back(p);
            sig += "|" + n + ":" + std::to_string(st.st_mtime);
        }
        closedir(d);
    }
    if (sig == sig_) return;
    sig_ = sig;
    std::sort(files.begin(), files.end());
    icons_.clear();
    selected_ = hover_ = lastIdx_ = -1;
    for (const auto& f : files)
        if (auto app = srv_.apps->loadEntry(f)) {
            Icon ic;
            ic.app = std::move(app);
            icons_.push_back(std::move(ic));
        }
    layout();
    srv_.damageAll();
}

void DesktopIcons::layout() {
    Rect s = srv_.screen();
    Rect wa = srv_.workArea();
    Font& f = srv_.fonts->ui(12, 600);
    int x = s.right() - kMargin - kCellW, y = wa.y + kMargin;
    for (auto& ic : icons_) {
        if (y + kCellH > wa.bottom() && y > wa.y + kMargin) {  // next column to the left
            y = wa.y + kMargin;
            x -= kCellW;
        }
        ic.cell = {x, y, kCellW, kCellH};
        ic.icon = {x + (kCellW - kIcon) / 2, y + 6, kIcon, kIcon};
        // Wrap the name to two lines of at most the cell width.
        ic.lines.clear();
        std::string rest = ic.app->name, line;
        const int maxW = kCellW - 8;
        while (!rest.empty() && ic.lines.size() < 2) {
            size_t sp = rest.find(' ');
            std::string word = sp == std::string::npos ? rest : rest.substr(0, sp);
            std::string cand = line.empty() ? word : line + " " + word;
            if (f.measure(cand) <= maxW || line.empty()) {
                line = cand;
                rest = sp == std::string::npos ? "" : rest.substr(sp + 1);
            } else {
                ic.lines.push_back(line);
                line.clear();
            }
        }
        if (!line.empty() && ic.lines.size() < 2) ic.lines.push_back(line);
        if (!rest.empty() && !ic.lines.empty()) {  // too long: end the last line with an ellipsis
            std::string& last = ic.lines.back();
            while (!last.empty() && f.measure(last + "…") > maxW) last.pop_back();
            last += "…";
        }
        y += kCellH;
    }
}

void DesktopIcons::render(Painter& p, Output& o) {
    Font& f = srv_.fonts->ui(12, 600);
    for (int i = 0; i < (int)icons_.size(); ++i) {
        Icon& ic = icons_[i];
        if (!p.visible(ic.cell)) continue;
        if (i == selected_) p.roundRect(ic.icon.inflate(7), 12.f, Color::rgb(0x000000, 0.30f));
        else if (i == hover_) p.roundRect(ic.icon.inflate(7), 12.f, Color::rgb(0xffffff, 0.14f));
        if (pixman_image_t* img = ic.app->iconAt(kIcon)) p.image(img, ic.icon);
        int ty = ic.icon.bottom() + 20;
        for (const auto& line : ic.lines) {
            int w = f.measure(line);
            int tx = ic.cell.x + (ic.cell.w - w) / 2;
            if (i == selected_) {
                p.roundRect(Rect{tx - 5, ty - 14, w + 10, 19}, 5.f, Color::rgb(0x2f6fea, 0.92f));
                p.text(tx, ty, line, f, Color::rgb(0xffffff, 1.f));
            } else {
                p.text(tx + 1, ty + 1, line, f, Color::rgb(0x000000, 0.55f));
                p.text(tx, ty + 1, line, f, Color::rgb(0x000000, 0.35f));
                p.text(tx, ty, line, f, Color::rgb(0xffffff, 0.97f));
            }
            ty += 17;
        }
    }
}

int DesktopIcons::hit(double x, double y) const {
    for (int i = 0; i < (int)icons_.size(); ++i) {
        const Icon& ic = icons_[i];
        Rect r = ic.icon.inflate(8).unite(Rect{ic.cell.x, ic.icon.bottom(), ic.cell.w, 8 + 17 * (int)ic.lines.size()});
        if (r.contains(x, y)) return i;
    }
    return -1;
}

void DesktopIcons::damageIcon(int i) {
    if (i >= 0 && i < (int)icons_.size()) srv_.damage(icons_[i].cell.inflate(4));
}

bool DesktopIcons::pointerButton(double x, double y, bool pressed) {
    if (!pressed) return false;
    int i = hit(x, y);
    if (i != selected_) {
        damageIcon(selected_);
        selected_ = i;
        damageIcon(i);
    }
    if (i < 0) {
        lastIdx_ = -1;
        return false;
    }
    uint64_t now = nowMs();
    if (i == lastIdx_ && now - lastClick_ < kDoubleClickMs) {
        srv_.apps->launch(icons_[i].app.get());
        lastIdx_ = -1;
        damageIcon(selected_);
        selected_ = -1;
        return true;
    }
    lastIdx_ = i;
    lastClick_ = now;
    return true;
}

void DesktopIcons::pointerMotion(double x, double y) {
    int i = x < 0 ? -1 : hit(x, y);
    if (i == hover_) return;
    damageIcon(hover_);
    hover_ = i;
    damageIcon(hover_);
}

void DesktopIcons::clearSelection() {
    if (selected_ < 0) return;
    damageIcon(selected_);
    selected_ = -1;
}

}  // namespace ryu
