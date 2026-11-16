#include "apps.hpp"

#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <fstream>
#include <set>
#include <sstream>

#include "render.hpp"
#include "text.hpp"

namespace ryu {

static bool fileExists(const std::string& p) { return access(p.c_str(), R_OK) == 0; }

AppEntry::~AppEntry() {
    if (icon) pixman_image_unref(icon);
    for (auto& [s, img] : scaled) pixman_image_unref(img);
}

pixman_image_t* AppEntry::iconAt(int size) {
    if (!icon || size <= 0) return nullptr;
    size = std::min(size, 512);
    auto it = scaled.find(size);
    if (it != scaled.end()) return it->second;
    if (scaled.size() > 24) {  // keep memory bounded while the dock magnifies
        for (auto& [s, img] : scaled) pixman_image_unref(img);
        scaled.clear();
    }
    pixman_image_t* img = scaleImage(icon, size, size);
    scaled[size] = img;
    return img;
}

bool AppEntry::matches(const std::string& appId) const {
    if (appId.empty()) return false;
    std::string a = toLower(appId);
    if (toLower(id) == a || toLower(wmClass) == a) return true;
    std::string bin = exec.substr(0, exec.find(' '));
    bin = bin.substr(bin.rfind('/') + 1);
    if (!bin.empty() && toLower(bin) == a) return true;
    // reverse-DNS ids: "ai.storyteller.gridcraft" vs app_id "gridcraft"
    std::string tail = id.substr(id.rfind('.') + 1);
    return toLower(tail) == a || toLower(name) == a;
}

static std::string dataHome() {
    const char* x = getenv("XDG_DATA_HOME");
    if (x && *x) return x;
    const char* h = getenv("HOME");
    return std::string(h ? h : "/tmp") + "/.local/share";
}

// Earlier directories win. Flatpak's exports hold the apps installed from Flathub.
std::vector<std::string> AppRegistry::dirs() const {
    std::string dh = dataHome();
    return {dh + "/applications", dh + "/flatpak/exports/share/applications", "/var/lib/flatpak/exports/share/applications",
            "/usr/local/share/applications", "/usr/share/applications"};
}

std::string AppRegistry::signature() const {
    std::string s;
    for (const auto& d : dirs()) {
        struct stat st;
        if (stat(d.c_str(), &st) == 0)
            s += d + ':' + std::to_string(st.st_mtim.tv_sec) + '.' + std::to_string(st.st_mtim.tv_nsec) + ';';
    }
    return s;
}

std::unique_ptr<AppEntry> AppRegistry::parse(const std::string& path, const std::string& id) {
    std::istringstream in(readFile(path));
    std::string line;
    bool inEntry = false;
    auto app = std::make_unique<AppEntry>();
    app->id = id;
    bool hidden = false;
    std::string type;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '[') {
            inEntry = (line == "[Desktop Entry]");
            continue;
        }
        if (!inEntry) continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
        if (k == "Name") app->name = v;
        else if (k == "GenericName") app->genericName = v;
        else if (k == "Comment") app->comment = v;
        else if (k == "Exec") app->exec = v;
        else if (k == "Icon") app->iconName = v;
        else if (k == "StartupWMClass") app->wmClass = v;
        else if (k == "Keywords") app->keywords = v;
        else if (k == "Categories") app->categories = v;
        else if (k == "Terminal") app->terminal = (v == "true");
        else if (k == "Type") type = v;
        else if ((k == "NoDisplay" || k == "Hidden") && v == "true") hidden = true;
    }
    if (type != "Application" || app->name.empty() || app->exec.empty()) return nullptr;
    app->hidden = hidden;
    // Strip field codes (%f %F %u %U %i %c %k ...).
    std::string clean;
    for (size_t i = 0; i < app->exec.size(); ++i) {
        if (app->exec[i] == '%' && i + 1 < app->exec.size()) {
            if (app->exec[i + 1] == '%') clean += '%';
            ++i;
            continue;
        }
        clean += app->exec[i];
    }
    app->exec = trim(clean);
    return app;
}

void AppRegistry::scan(std::vector<std::unique_ptr<AppEntry>>& out) {
    std::set<std::string> seen;
    for (const auto& d : dirs()) {
        DIR* dir = opendir(d.c_str());
        if (!dir) continue;
        while (dirent* e = readdir(dir)) {
            std::string n = e->d_name;
            if (n.size() < 9 || n.compare(n.size() - 8, 8, ".desktop") != 0) continue;
            std::string id = n.substr(0, n.size() - 8);
            if (seen.count(id)) continue;  // earlier directories win
            if (auto a = parse(d + "/" + n, id)) {
                seen.insert(id);
                out.push_back(std::move(a));
            }
        }
        closedir(dir);
    }
}

pixman_image_t* AppRegistry::findIcon(const std::string& name) {
    if (name.empty()) return nullptr;
    if (name[0] == '/') return fileExists(name) && name.size() > 4 && name.compare(name.size() - 4, 4, ".png") == 0 ? loadPng(name) : nullptr;
    static const char* sizes[] = {"256x256", "512x512", "128x128", "192x192", "96x96", "64x64", "48x48"};
    std::string dh = dataHome();
    const std::string bases[] = {"/usr/share/icons/hicolor", "/usr/local/share/icons/hicolor", dh + "/icons/hicolor",
                                 dh + "/flatpak/exports/share/icons/hicolor", "/var/lib/flatpak/exports/share/icons/hicolor"};
    for (const auto& base : bases)
        for (const char* s : sizes) {
            std::string p = base + "/" + s + "/apps/" + name + ".png";
            if (fileExists(p)) return loadPng(p);
        }
    std::string p = "/usr/share/pixmaps/" + name + ".png";
    if (fileExists(p)) return loadPng(p);
    return nullptr;
}

// Ryū icon theme: PNGs named after the desktop-file id (or the Icon= name), rendered at
// build time from tools/icons/make_icons.py.
pixman_image_t* AppRegistry::themedIcon(const std::string& id, const std::string& iconName) {
    if (!themed) return nullptr;
    for (const std::string& n : {id, iconName}) {
        if (n.empty() || n.find('/') != std::string::npos) continue;
        std::string p = "/usr/share/icons/ryu/256x256/apps/" + n + ".png";
        if (fileExists(p)) return loadPng(p);
    }
    return nullptr;
}

// Big-Sur style squircle icon drawn procedurally (fallback when no themed icon exists).
pixman_image_t* AppRegistry::drawIcon(const std::string& kind, const std::string& label, uint32_t c1, uint32_t c2) {
    const int S = 256;
    pixman_image_t* img = createImage(S, S, true);
    Rect all{0, 0, S, S};
    Region dmg(all);
    Painter p(img, 0, 0, dmg);
    Rect body{16, 16, S - 32, S - 32};
    p.roundRectV(body, 54, Color::rgb(c1), Color::rgb(c2));
    p.ring(body, 54, 2.f, Color::rgb(0xffffff, 0.18f));
    if (kind == "terminal") {
        Font& f = fonts_.mono(92);
        p.text(46, 150, ">_", f, Color::rgb(0x7CFFB2));
    } else if (kind == "launchpad") {
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) {
                Color col = Color::rgb(0xffffff, 0.92f);
                p.roundRect(Rect{58 + c * 50, 58 + r * 50, 38, 38}, 11, col);
            }
    } else if (kind == "about") {
        // Ryū mark: a ring with a flowing "tide" stroke.
        p.ring(Rect{68, 68, 120, 120}, 60, 10.f, Color::rgb(0xffffff, 0.95f));
        p.circle(128, 128, 22, Color::rgb(0xffffff, 0.95f));
        p.circle(150, 108, 10, Color::rgb(c2));
    } else {
        Font& f = fonts_.ui(120, 700);
        std::string l = label.empty() ? "?" : label.substr(0, 1);
        int w = f.measure(l);
        p.text((S - w) / 2, 172, l, f, Color::rgb(0xffffff, 0.95f));
    }
    return img;
}

void AppRegistry::addBuiltins() {
    auto add = [&](const std::string& id, const std::string& name, const std::string& generic,
                   const std::string& builtin, const std::string& exec, pixman_image_t* icon) {
        if (byId(id)) return;
        auto a = std::make_unique<AppEntry>();
        a->id = id;
        a->name = name;
        a->genericName = generic;
        a->builtin = builtin;
        a->exec = exec;
        a->icon = icon;
        apps_.push_back(std::move(a));
    };
    pixman_image_t* lp = themedIcon("ryu.launchpad", "");
    add("ryu.launchpad", "Launchpad", "All applications", "launchpad", "", lp ? lp : drawIcon("launchpad", "", 0x5b8cff, 0xa35bff));
    pixman_image_t* ab = themedIcon("ryu.about", "");
    add("ryu.about", "About Ryū", "System information", "about", "", ab ? ab : drawIcon("about", "", 0x22c1c3, 0x3a47d5));
    // The terminal gets our own icon even though foot ships a .desktop file.
    if (AppEntry* t = byId("foot")) {
        if (t->icon) pixman_image_unref(t->icon);
        t->icon = themedIcon("foot", "");
        if (!t->icon) t->icon = drawIcon("terminal", "", 0x34363d, 0x141518);
        t->name = "Terminal";
    }
    for (const char* hide : {"footclient", "foot-server"}) {
        apps_.erase(std::remove_if(apps_.begin(), apps_.end(), [&](auto& a) { return a->id == hide; }), apps_.end());
    }
}

void AppRegistry::fallbackIcon(AppEntry* a, size_t k) {
    static const uint32_t palette[][2] = {{0xff7a59, 0xff3d71}, {0x4facfe, 0x00c6fb}, {0x43e97b, 0x38a169},
                                          {0xfa709a, 0xfee140}, {0x667eea, 0x764ba2}, {0xf093fb, 0xf5576c}};
    if (!a->icon) a->icon = themedIcon(a->id, a->iconName);
    if (!a->icon) a->icon = findIcon(a->iconName);
    if (!a->icon) a->icon = drawIcon("letter", a->name, palette[k % 6][0], palette[k % 6][1]);
}

void AppRegistry::load() {
    apps_.clear();
    scan(apps_);
    for (auto& a : apps_) {
        if (!a->icon) a->icon = themedIcon(a->id, a->iconName);
        if (!a->icon) a->icon = findIcon(a->iconName);
    }
    addBuiltins();
    size_t k = 0;
    for (auto& a : apps_)
        if (!a->icon) fallbackIcon(a.get(), k++);
    std::sort(apps_.begin(), apps_.end(), [](auto& a, auto& b) { return toLower(a->name) < toLower(b->name); });
}

bool AppRegistry::reload() {
    std::vector<std::unique_ptr<AppEntry>> fresh;
    scan(fresh);
    std::set<std::string> present;
    bool changed = false;
    size_t k = apps_.size();
    for (auto& f : fresh) {
        if (f->id == "footclient" || f->id == "foot-server") continue;
        present.insert(f->id);
        AppEntry* cur = nullptr;
        for (auto& a : apps_)
            if (a->id == f->id && a->builtin.empty()) cur = a.get();
        if (!cur) {  // newly installed
            fallbackIcon(f.get(), k++);
            apps_.push_back(std::move(f));
            changed = true;
            continue;
        }
        if (cur->removed) {
            cur->removed = false;
            changed = true;
        }
        if (cur->id == "foot") continue;  // keeps its "Terminal" name and icon
        if (cur->name != f->name || cur->exec != f->exec || cur->hidden != f->hidden || cur->iconName != f->iconName) changed = true;
        cur->name = f->name;
        cur->genericName = f->genericName;
        cur->comment = f->comment;
        cur->exec = f->exec;
        cur->wmClass = f->wmClass;
        cur->keywords = f->keywords;
        cur->categories = f->categories;
        cur->terminal = f->terminal;
        cur->hidden = f->hidden;
        if (cur->iconName != f->iconName) {
            cur->iconName = f->iconName;
            if (cur->icon) pixman_image_unref(cur->icon);
            for (auto& [s, img] : cur->scaled) pixman_image_unref(img);
            cur->scaled.clear();
            cur->icon = nullptr;
            fallbackIcon(cur, k++);
        }
    }
    for (auto& a : apps_)
        if (a->builtin.empty() && !a->removed && !present.count(a->id)) {
            a->removed = true;  // uninstalled
            changed = true;
        }
    if (changed)
        std::sort(apps_.begin(), apps_.end(), [](auto& a, auto& b) { return toLower(a->name) < toLower(b->name); });
    return changed;
}

AppEntry* AppRegistry::byId(const std::string& id) const {
    for (auto& a : apps_)
        if (a->id == id && !a->removed) return a.get();
    return nullptr;
}

AppEntry* AppRegistry::forWindow(const std::string& appId) const {
    for (auto& a : apps_)
        if (a->builtin.empty() && !a->removed && a->matches(appId)) return a.get();
    return nullptr;
}

std::vector<AppEntry*> AppRegistry::visible() const {
    std::vector<AppEntry*> v;
    for (auto& a : apps_)
        if (a->builtin != "launchpad" && !a->hidden && !a->removed) v.push_back(a.get());
    return v;
}

std::vector<AppEntry*> AppRegistry::search(const std::string& query, size_t limit) const {
    std::string q = toLower(trim(query));
    std::vector<std::pair<int, AppEntry*>> scored;
    if (q.empty()) return {};
    for (auto& a : apps_) {
        if (a->hidden || a->removed) continue;
        std::string n = toLower(a->name);
        int score = 0;
        if (n.rfind(q, 0) == 0) score = 100;
        else if (n.find(" " + q) != std::string::npos) score = 80;
        else if (n.find(q) != std::string::npos) score = 60;
        else if (toLower(a->genericName).find(q) != std::string::npos) score = 40;
        else if (toLower(a->keywords).find(q) != std::string::npos) score = 30;
        else if (toLower(a->comment).find(q) != std::string::npos) score = 20;
        if (score) scored.push_back({score, a.get()});
    }
    std::stable_sort(scored.begin(), scored.end(), [](auto& x, auto& y) { return x.first > y.first; });
    std::vector<AppEntry*> out;
    for (auto& [s, a] : scored) {
        if (out.size() >= limit) break;
        out.push_back(a);
    }
    return out;
}

// Double fork so children are re-parented to init and never become zombies.
void AppRegistry::spawn(const std::string& command) {
    if (command.empty()) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        setsid();
        sigset_t set;
        sigemptyset(&set);
        sigprocmask(SIG_SETMASK, &set, nullptr);
        signal(SIGPIPE, SIG_DFL);
        pid_t pid2 = fork();
        if (pid2 == 0) {
            if (const char* home = getenv("HOME")) (void)!chdir(home);
            execl("/bin/sh", "/bin/sh", "-c", command.c_str(), (char*)nullptr);
            _exit(127);
        }
        _exit(0);
    }
    waitpid(pid, nullptr, 0);
}

std::unique_ptr<AppEntry> AppRegistry::loadEntry(const std::string& path) {
    std::string name = path.substr(path.find_last_of('/') + 1);
    if (name.size() < 9 || name.compare(name.size() - 8, 8, ".desktop") != 0) return nullptr;
    auto a = parse(path, name.substr(0, name.size() - 8));
    if (!a) return nullptr;
    a->icon = themedIcon(a->id, a->iconName);
    if (!a->icon) a->icon = findIcon(a->iconName);
    if (!a->icon) fallbackIcon(a.get(), 0);
    return a;
}

void AppRegistry::launch(AppEntry* app) const {
    if (!app || !app->builtin.empty()) return;
    if (app->terminal) spawn(terminal + " -e " + app->exec);
    else spawn(app->exec);
}

}  // namespace ryu
