# src/input/

Pointer forwarding to wallpapers that support mouse interaction.

- `X11PointerPoller` polls XQueryPointer on the root window (default 30 Hz),
  maps global coordinates to the containing output, and reports output
  local positions. Works regardless of stacking/occlusion.
- Wayland pointer events are handled inside
  display/wayland/WaylandConnection (surface enter/motion on our layer
  surfaces); they only arrive where no other surface covers the wallpaper.

Both paths deliver through Platform::setOnPointer to InstanceManager, which
routes to the instance on that output (WallpaperInstance::setPointer).
Scene helpers get the pointer this way too, unless config
scene.disable_mouse is on.

- `PointerInput.h` the button press / release and wheel events positions
  cannot express (kind, output, output local position, one Qt style button
  bit or angle deltas). On Plasma Wayland the desktop surface takes every
  click, so the `org.desktopcanvas.transparent` wallpaper plugin reports
  clicks on the empty desktop over the KDE bridge (desktop/KdeBridge
  `Input`); InstanceManager::pointerInput hands them to
  WallpaperInstance::pointerInput. The web helper replays them as Qt mouse
  events; scene helpers turn left clicks into BTN_LEFT presses for script
  cursor events (other buttons and the wheel are ignored there).
