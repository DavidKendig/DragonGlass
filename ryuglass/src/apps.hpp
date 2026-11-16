// Application registry: .desktop entries, icons and launching.
#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "util.hpp"

namespace ryu {

class Fonts;

struct AppEntry {
    std::string id;  // desktop-file id without ".desktop"
    std::string name, genericName, comment, exec, iconName, wmClass, keywords, categories;
    bool terminal = false;
    bool hidden = false;  // NoDisplay: names windows, but not listed in Launchpad/Spotlight
    bool removed = false; // uninstalled while running; entries are never freed (the shell keeps pointers)
    std::string builtin;  // non-empty for shell actions: "launchpad", "about"
    pixman_image_t* icon = nullptr;  // best source icon
    std::map<int, pixman_image_t*> scaled;

    ~AppEntry();
    pixman_image_t* iconAt(int size);
    bool matches(const std::string& appId) const;
};

class AppRegistry {
public:
    explicit AppRegistry(Fonts& fonts) : fonts_(fonts) {}
    void load();
    // Re-reads the application directories after apps were installed or removed. Existing
    // entries are updated in place, so AppEntry pointers stay valid. Returns true if
    // anything visible changed.
    bool reload();
    std::string signature() const;  // modification times of the application directories
    const std::vector<std::unique_ptr<AppEntry>>& all() const { return apps_; }
    AppEntry* byId(const std::string& id) const;
    AppEntry* forWindow(const std::string& appId) const;
    std::vector<AppEntry*> search(const std::string& query, size_t limit) const;
    std::vector<AppEntry*> visible() const;  // sorted for Launchpad

    static void spawn(const std::string& command);
    void launch(AppEntry* app) const;
    // A .desktop file outside the application directories (desktop icons), with its icon.
    std::unique_ptr<AppEntry> loadEntry(const std::string& path);
    std::string terminal = "foot";
    bool themed = true;  // prefer the Ryū icon theme (/usr/share/icons/ryu)

private:
    Fonts& fonts_;
    std::vector<std::unique_ptr<AppEntry>> apps_;
    std::vector<std::string> dirs() const;
    std::unique_ptr<AppEntry> parse(const std::string& path, const std::string& id);
    void scan(std::vector<std::unique_ptr<AppEntry>>& out);
    void addBuiltins();
    void fallbackIcon(AppEntry* a, size_t k);
    pixman_image_t* findIcon(const std::string& name);
    pixman_image_t* themedIcon(const std::string& id, const std::string& iconName);
    pixman_image_t* drawIcon(const std::string& kind, const std::string& label, uint32_t c1, uint32_t c2);
};

}  // namespace ryu
