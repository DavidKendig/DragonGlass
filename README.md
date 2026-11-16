# DragonGlass

The desktop environment of **Ryū OS**: a "liquid glass" Wayland desktop with a menu bar, a magnifying dock, Launchpad, Spotlight, glass title bars, and login and lock screens. Created by **David Kendig**.

For now, DragonGlass is built for Ryū OS only. It is a project of its own so that it can later be ported to other Linux distributions.

## What's in it

| Folder | What it is |
|---|---|
| `ryuglass/` | **RyūGlass**, the Wayland compositor and shell (C++20, wlroots 0.19). It draws the menu bar, the dock, Launchpad, Spotlight, window title bars, desktop icons, the wallpaper slideshow, and the login and lock screens. It renders the frosted glass on the CPU with pixman, so no GPU stack is loaded, and it runs X11 apps through XWayland. |
| `ryu-picker/` | **ryu-picker**, a file chooser and dialog tool that understands zenity's command line. It is drawn in the same glass, with RyūGlass's renderer and text engine. |
| `common/` | The Wayland window (glass frame, title bar, input) shared by ryu-picker and Ryū Software. |
| `rootfs/` | The desktop session's files, laid over the system:<ul><li>`ryu-session` starts the session.</li><li>`session-bus` starts the user's D-Bus session bus.</li><li>`/etc/ryuos/desktop.conf`, `session.env` and `autostart` hold the settings.</li><li>ryu-picker's desktop entry.</li></ul> |

## Building

On Void Linux, the base of Ryū OS, install the build dependencies:

```sh
xbps-install -S cmake ninja pkg-config gcc wayland-devel wayland-protocols wlroots0.19-devel \
    pixman-devel libxkbcommon-devel libinput-devel freetype-devel libpng-devel libjpeg-turbo-devel \
    libxcb-devel xcb-util-wm-devel libdrm-devel eudev-libudev-devel
```

Each program is its own CMake project:

```sh
cmake -S ryuglass -B build/ryuglass -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build/ryuglass
cmake -S ryu-picker -B build/ryu-picker -G Ninja -DCMAKE_BUILD_TYPE=Release
ninja -C build/ryu-picker
```

The binaries are compiled for x86-64-v2 (SSE4.2), which every VirtualBox host CPU supports.

At run time the desktop needs these Void packages:
* seatd, wlroots0.19 and xorg-server-xwayland;
* foot, the default terminal;
* the Inter and DejaVu fonts;
* sudo, and unix_chkpwd from PAM for the lock screen.

## How Ryū OS uses it

The Ryū OS build (`core/build/build.sh`, `desktop` stage) does three things with this folder:
* It builds `ryuglass` and `ryu-picker`, installs them to `/usr/bin`, and links `zenity` to ryu-picker. The Craft Apps fall back to zenity for file dialogs.
* It lays `rootfs/` over the image, after Ryū OS's own core files.
* It builds Ryū Software (in the Ryū OS folder, `package-manager/`) against `ryuglass/src/render.cpp`, `text.cpp`, `util.cpp` and `common/window.cpp`. A change there affects Ryū Software too.

Ryū OS finds DragonGlass through `DRAGONGLASS_SRC` in its `core/config/build.conf`. The default is this folder, next to the Ryū OS folder. After changing the desktop, rebuild from the Ryū OS folder:

```powershell
.\build.ps1 -Stage desktop,configure,initramfs,iso
```

## Configuration

`/etc/ryuos/desktop.conf` sets the following. Each user can override it in `~/.config/ryuos/desktop.conf`.
* the dock's apps;
* the display mode and the terminal;
* which windows get a frosted background;
* the wallpaper or slideshow;
* the login screen and the idle lock time;
* the icon theme.

`/etc/ryuos/session.env` sets the session's environment, and `/etc/ryuos/autostart` lists commands to start with the desktop.

## What ties it to Ryū OS today

These are the parts a port to another distribution would need to change:
* **Paths:** settings live under `/etc/ryuos` and `~/.config/ryuos`. The first-login account setup uses `/usr/libexec/ryuos/account-setup` and `/etc/ryuos/firstboot`. The live session is marked by `/run/ryu/live`.
* **Artwork:** the Ryū icon theme (`/usr/share/icons/ryu`) and the wallpapers (`/usr/share/backgrounds/ryu`) are made by the Ryū OS build.
* **Session start:** the session starts from a tty1 autologin (runit's agetty), with no display manager. `XDG_CURRENT_DESKTOP` is `Ryu`.
* **Defaults:** `session.env` and the dock list are set up for the apps Ryū OS ships, such as the Craft Apps, Verso and Brave.

## License

DragonGlass is © 2026 David Kendig and released under the [MIT License](LICENSE).

The built programs contain code that wayland-scanner generates from wayland-protocols, which is also under the MIT license.
