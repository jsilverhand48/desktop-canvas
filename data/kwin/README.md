# data/kwin/

`desktop-canvas-bridge.js.in` the KWin script behind the KDE bridge
(`src/desktop/KdeBridge.h`). CMake fills in the bus name, object path and
interface from `CANVAS_APP_ID` and writes `build/kwin/desktop-canvas-bridge.js`,
which a development build uses from next to the daemon binary; installs put
it in `share/desktop-canvas/kwin/`.

The daemon loads it into the running KWin over D-Bus while it runs and
unloads it on exit; it is never registered as a permanent KWin script. It
uses the Plasma 6 scripting API (`workspace.cursorPos`, `cursorPosChanged`,
`windowList()`, `windowAdded/Removed/Activated`, window `fullScreen`,
`output.name`, `desktopFileName`, `resourceClass`, `normalWindow`) and
`callDBus` (with a reply callback). Cursor updates are throttled to one per
8 ms by timestamp, and a move inside the interval is sent when it ends
through a `QTimer` that stops itself (KWin ignores `singleShot` set from a
script), so the resting position always arrives; arguments are strings so
JavaScript number types cannot break the D-Bus signatures.

The file holds the marker `__CANVAS_TOKEN__`. The daemon never loads the
installed file directly: each load writes a copy with the marker replaced by
a fresh random token, every call sends `"TOKEN payload"`, and a copy whose
token is no longer current gets the reply "stale" and disconnects all its
handlers (see `src/desktop/README.md`). The daemon refuses a script without
the marker.
