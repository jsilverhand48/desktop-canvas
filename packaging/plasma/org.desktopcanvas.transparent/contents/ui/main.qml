// Transparent Plasma wallpaper. Paints nothing and clears the desktop
// containment window's fill color to fully transparent, so an external
// wallpaper surface (the desktop-canvas daemon) shows through while Folder
// View icons and desktop widgets render above it.
//
// The window color reset is required: plasmashell's desktop view clears to
// an opaque color, which would otherwise black out everything behind the
// containment even when the wallpaper itself paints nothing.
//
// Interactive wallpapers: the desktop window sits above the wallpaper and
// takes every click, so web wallpapers with buttons would never see them.
// This plugin therefore puts a transparent overlay on top of the whole
// desktop window carrying only passive pointer handlers: a PointHandler
// takes a passive grab, which never stops the event from reaching Folder
// View below it (icons, rubber band, context menu all keep working), and
// reports button presses and releases. A WheelHandler reports wheel turns.
// Presses on an icon or a desktop widget stay with Plasma; the release of a
// forwarded press is always forwarded. Events go to the daemon's KDE bridge
// over the session bus (method Input, see src/desktop/KdeBridge.h, which
// accepts them only from plasmashell) as
//   "<output> press|release <x> <y> <button>" or
//   "<output> wheel <x> <y> <dx> <dy>"
// in output local logical pixels. Hover needs nothing here: the bridge's
// KWin script already reports the cursor. When no daemon is running the
// calls fail silently.
pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Window
import org.kde.plasma.plasmoid
import org.kde.plasma.workspace.dbus as DBus

WallpaperItem {
    id: root
    anchors.fill: parent

    readonly property string busName: "io.github.jsilverhand48.DesktopCanvas"
    property Item inputOverlay: null

    function makeWindowTransparent() {
        if (root.Window.window)
            root.Window.window.color = Qt.rgba(0, 0, 0, 0);
    }

    function installInputOverlay() {
        const win = root.Window.window;
        if (!win || !win.contentItem) return;
        if (inputOverlay && inputOverlay.parent === win.contentItem) return;
        if (inputOverlay) inputOverlay.destroy();
        inputOverlay = inputOverlayComponent.createObject(win.contentItem);
    }

    function setUp() {
        makeWindowTransparent();
        installInputOverlay();
    }

    Component.onCompleted: setUp()
    Window.onWindowChanged: setUp()
    Component.onDestruction: if (inputOverlay) inputOverlay.destroy()

    // text starts with the output name; without one the daemon could not
    // route it (a screen Qt has not named yet), so nothing is sent.
    function send(text) {
        if (text.charAt(0) === " ") return;
        DBus.SessionBus.asyncCall({
            service: busName,
            path: "/" + busName.replace(/\./g, "/"),
            iface: busName + ".Bridge",
            member: "Input",
            arguments: [new DBus.string(text)],
            signature: "(s)"
        }, function () {}, function () {});
    }

    function className(item) {
        return item ? String(item) : "";
    }

    // The Folder View grid: the largest GridView in the desktop window.
    function findGrid(item) {
        let best = null;
        const stack = [item];
        while (stack.length) {
            const it = stack.pop();
            if (!it || it === inputOverlay) continue;
            if (className(it).indexOf("GridView") !== -1 && typeof it.indexAt === "function"
                    && (!best || it.width * it.height > best.width * best.height))
                best = it;
            const kids = it.children;
            for (let i = 0; i < kids.length; ++i) stack.push(kids[i]);
        }
        return best;
    }

    // True when (x, y) in overlay coordinates is on an icon or a widget,
    // where the click belongs to Plasma alone.
    function onPlasmaItem(overlay, x, y) {
        const grid = findGrid(overlay.parent);
        if (grid && grid.visible) {
            const p = grid.mapFromItem(overlay, x, y);
            if (p.x >= 0 && p.y >= 0 && p.x < grid.width && p.y < grid.height &&
                    grid.indexAt(p.x + grid.contentX, p.y + grid.contentY) !== -1)
                return true;
        }
        // Desktop widgets: walk down the topmost items under the point.
        let item = overlay.parent;
        while (item) {
            let next = null;
            const kids = item.children;
            for (let i = kids.length - 1; i >= 0; --i) {
                const kid = kids[i];
                if (kid === overlay || !kid.visible) continue;
                const p = kid.mapFromItem(overlay, x, y);
                if (kid.contains(p)) { next = kid; break; }
            }
            if (next && className(next).indexOf("AppletContainer") !== -1) return true;
            item = next;
        }
        return false;
    }

    Component {
        id: inputOverlayComponent
        Item {
            id: overlay
            anchors.fill: parent
            z: 1000000  // above the containment; handlers only, no input taken

            property int buttons: 0      // currently pressed, as reported
            property int forwarded: 0    // pressed buttons sent to the daemon
            property point lastPos: Qt.point(0, 0)

            function output() { return overlay.Screen.name; }

            PointHandler {
                acceptedButtons: Qt.AllButtons
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                grabPermissions: PointerHandler.ApprovesTakeOverByAnything
                onPointChanged: {
                    const now = point.pressedButtons;
                    if (active) overlay.lastPos = point.position;
                    if (now === overlay.buttons) return;
                    const pos = active ? point.position : overlay.lastPos;
                    const changed = now ^ overlay.buttons;
                    for (let bit = 1; bit <= 16; bit <<= 1) {
                        if (!(changed & bit)) continue;
                        if (now & bit) {
                            if (root.onPlasmaItem(overlay, pos.x, pos.y)) continue;
                            overlay.forwarded |= bit;
                            root.send(overlay.output() + " press " + pos.x + " " + pos.y + " " + bit);
                        } else if (overlay.forwarded & bit) {
                            overlay.forwarded &= ~bit;
                            root.send(overlay.output() + " release " + pos.x + " " + pos.y + " " + bit);
                        }
                    }
                    overlay.buttons = now;
                }
            }

            WheelHandler {
                target: null
                acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                onWheel: (event) => {
                    event.accepted = false;
                    if (root.onPlasmaItem(overlay, point.position.x, point.position.y)) return;
                    root.send(overlay.output() + " wheel " + point.position.x + " " + point.position.y
                              + " " + event.angleDelta.x + " " + event.angleDelta.y);
                }
            }
        }
    }
}
