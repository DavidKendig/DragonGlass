// RyuGlass — the Ryū OS compositor and desktop shell.
#include <cstdio>
#include <cstring>
#include <sstream>

#include "server.hpp"
#include "shell.hpp"

static void usage() {
    std::puts(
        "usage: ryuglass [-s command]\n"
        "       ryuglass --render-wallpaper out.png [WIDTHxHEIGHT]\n"
        "       ryuglass --version");
}

int main(int argc, char** argv) {
    std::string startup;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--render-wallpaper" && i + 1 < argc) {
            int w = 1920, h = 1080;
            if (i + 2 < argc) std::sscanf(argv[i + 2], "%dx%d", &w, &h);
            pixman_image_t* img = ryu::makeWallpaper(w, h);
            bool ok = ryu::savePng(img, argv[i + 1]);
            pixman_image_unref(img);
            return ok ? 0 : 1;
        }
        if (a == "--version" || a == "-v") {
            std::puts("RyuGlass 1.0");
            return 0;
        }
        if (a == "-s" && i + 1 < argc) {
            startup = argv[++i];
            continue;
        }
        usage();
        return a == "-h" || a == "--help" ? 0 : 1;
    }

    wlr_log_init(getenv("RYU_DEBUG") ? WLR_DEBUG : WLR_INFO, nullptr);
    ryu::Server srv;
    srv.cfg.load("/etc/ryuos/desktop.conf");
    if (const char* home = getenv("HOME")) srv.cfg.load(std::string(home) + "/.config/ryuos/desktop.conf");
    if (!srv.init()) {
        std::fprintf(stderr, "ryuglass: failed to start\n");
        return 1;
    }
    // Autostart: one shell command per line.
    std::istringstream as(ryu::readFile("/etc/ryuos/autostart"));
    std::string line;
    while (std::getline(as, line)) {
        line = ryu::trim(line);
        if (!line.empty() && line[0] != '#') srv.autostart.push_back(line);
    }
    if (!startup.empty()) srv.autostart.push_back(startup);
    if (!srv.locked()) srv.onUnlocked();  // otherwise autostart runs after login
    // Open an overlay at startup (used for screenshots/tests): about | launchpad | spotlight[:query]
    if (const char* show = getenv("RYU_SHOW")) srv.shell->demo(show);
    srv.run();
    return 0;
}
