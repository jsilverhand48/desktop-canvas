# src/web-helper/

desktop-canvas-web: standalone Qt WebEngine process rendering one web
wallpaper, spawned per output and supervised by the daemon like a scene
child (crash respawn, SIGSTOP pause, mute via restart).

Architecture: the top level is a QQuickView hosting a QML WebEngineView.
QQuickView is used deliberately instead of the widget based QWebEngineView:
LayerShellQt configuration must be attached to the QWindow BEFORE its
platform window exists, and QWebEngineView creates its platform window
eagerly, which silently leaves the surface on LayerShellQt's default layer
(top, above all windows). QQuickView is a QWindow, so the layer settings
(background layer, all edge anchors, exclusive zone -1, keyboard off,
scope "desktop-canvas", target screen) are applied before show().

The QML document is compiled into the binary and written to a QTemporaryFile
under QDir::tempPath() at startup, because QQuickView::setSource takes a URL.
The temp path is explicit: a bare relative QTemporaryFile template resolves
against the current working directory, so the helper used to leave stray
desktop-canvas-web-XXXXXX.qml files wherever the daemon was launched from.
The file auto-removes on exit; a hard kill of the helper still leaves one.

Placement: layer shell background surface on Wayland (--output NAME); on
X11 a frameless window at --geometry that the daemon demotes to the desktop
layer by pid. Audio muted unless --unmuted.

Wallpaper Engine integration: a script injected at document creation
provides wallpaperRegisterAudioListener (AudioFeed calls the listeners with
128 levels, 64 left then 64 right, from the daemon's spectrum memory given
with --audio-fd, about 30 times a second once one is registered, silence
without capture: visualizer pages throw on every frame when they never get
data; whether a listener exists goes to the daemon as {"type":"audio",
"wanted":bool} so it captures only when needed), directory properties
(the files of each folder a directory property names, at most 2000, go to
userDirectoryFilesAddedOrChanged before the properties for "fetchall"
folders, and answer wallpaperRequestRandomFileForProperty for "ondemand"
ones; file and folder paths are absolute without the leading '/', the form
pages prefix with file:///), and calls applyUserProperties with the wallpaper's default properties
parsed from --project project.json (shape: { name: {"value": ...} }),
overlaid by a preset's values (--preset preset/project.json; its file and
directory values resolved inside the preset folder) and then by the user's
pinned values (--set-property NAME=VALUE, repeatable, in the daemon's text
form, turned back into bool, number or the matching dropdown value for the
declared type; undeclared names are ignored).

Testing aid: --screenshot out.png [--screenshot-delay ms, default 5000]
grabs the view after the delay, saves it and exits (1 when it cannot be
saved); with QT_QPA_PLATFORM=offscreen it needs no display.
Chromium runs with --allow-file-access-from-files and autoplay enabled so
file:// wallpapers load their assets and media. The context menu is
suppressed (a wallpaper must never spawn popups over the desktop).

Pointer input: where nothing covers the background layer the surface gets
real pointer events. On Plasma the desktop surface with the icons sits
above it and takes them, so the daemon forwards them over a control channel
(`--control-fd`, SOCK_SEQPACKET, one JSON object per datagram, messages in
process/ExternalProcessInstance.h): the cursor from the KDE bridge's KWin
script as "pointer", clicks and wheel turns on the empty desktop (from the
packaging/plasma wallpaper plugin) as "input". `ForwardedPointer` replays
them as QMouseEvent / QWheelEvent on the view, adding the double click
Qt's own input path would synthesize, so pages see normal hover, mousedown,
mouseup, click, dblclick, contextmenu and wheel events. Malformed messages,
unknown buttons and releases without a press are ignored; end of file on
the channel quits the helper. Keyboard input is not forwarded (the
surface never takes keyboard focus). `claude_tests/web_input_check.py`
exercises this path offscreen.

Limitation: no audio spectrum data is fed to wallpapers yet, so purely
audio reactive wallpapers (visualizers) render their static state.

Built only with -DDESKTOP_CANVAS_WEB=ON (Qt6 Gui + Quick + WebEngineQuick;
LayerShellQt required for Wayland, otherwise the helper refuses to start on
Wayland rather than covering the screen with an unlayered window).
