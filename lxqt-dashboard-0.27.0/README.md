# LXQt Application Dashboard 0.27.0

Native fullscreen LXQt Panel plugin for Qt 6, supporting X11 and Wayland.
Revision 027 is a licensing-only release derived from revision 026. It includes the menu fallback,
GlobalKeys header discovery and compatibility with older LayerShellQt APIs.

## Build

Requires a C++17 compiler, CMake, Qt 6, Qt6Xdg and LXQt Panel development
headers. LayerShellQt and LXQt GlobalKeys development files enable optional
integration. See the accompanying RPM kit for Fedora packaging.

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr
    cmake --build build -j"$(nproc)"

Install using the distribution package where possible. Add Dashboard via
LXQt Panel's Add Widgets dialog. Restart the panel as the normal user:

    pkill -x lxqt-panel
    lxqt-panel &

Wayland overlay support requires a compositor advertising zwlr_layer_shell_v1.
LXQt GlobalKeys integration is X11-only.

## Testing status

Revision 026 was built and tested on Slackware 15.0. An activation delay was
observed in a partial LXQt X11 environment. Earlier revisions were tested on
Fedora, openSUSE and Debian; this Fedora 027 build is not yet validated.

## Licensing

Dashboard is designated LGPL-2.1-or-later by the project maintainer for
code the project has the right to license. COPYING contains LGPL 2.1.
COPYING.LGPL-3 and COPYING.GPL-3 are included for use under version 3.
Qt 6 and LayerShellQt have their own licensing terms, including LGPL 3;
redistributors must comply with applicable dependency and combined-work terms.
Dashboard is inspired by KDE Application Dashboard and uses LXQt interfaces.
No claim is made to ownership of upstream code. Permission to relicense any
third-party material is not established by this notice; preserve all applicable
upstream notices. Full historical source provenance has not been established.
