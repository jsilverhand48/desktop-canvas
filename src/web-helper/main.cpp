// desktop-canvas-web: helper process rendering one web wallpaper.
//
// Spawned and supervised by the desktop-canvas daemon (one per output that
// shows a web wallpaper). Uses Qt WebEngine through Qt Quick: the top level
// is a QQuickView, which is a QWindow subclass, so LayerShellQt can be
// attached BEFORE the platform window exists. That ordering is mandatory:
// once a platform window is created, LayerShellQt silently falls back to
// its defaults (top layer, above all windows), which is exactly the failure
// mode a widget based QWebEngineView forces (it creates its platform
// window eagerly).
//
// Placement:
//   Wayland: layer shell background surface on the requested output
//            (--output NAME), anchored to all edges, keyboard off.
//   X11:     frameless window at --geometry XxYxWxH; the daemon demotes it
//            to the desktop layer by pid (_NET_WM_PID).
//
// Audio is muted unless --unmuted is passed (product default is muted). A
// user script injected at document creation provides the Wallpaper Engine
// JS hooks (wallpaperRegisterAudioListener etc.) as inert stubs and fires
// applyUserProperties({}) after load.
//
// Pointer input (interactive wallpapers): where the surface itself gets
// pointer events (compositors with nothing above the background layer) Qt
// delivers them as usual. On Plasma the desktop surface with the icons sits
// above it and takes them, so the daemon forwards the pointer over the
// control channel given with --control-fd (a SOCK_SEQPACKET socket, one
// JSON object per datagram, see process/ExternalProcessInstance.h):
// "pointer" moves the cursor, "input" presses or releases a button or turns
// the wheel. ForwardedPointer replays them as QMouseEvent / QWheelEvent on
// the view, synthesizing the double click Qt would, so pages see ordinary
// hover, click, dblclick, drag and wheel events. End of file on the channel
// (the daemon went away) quits the helper.
//
// Usage:
//   desktop-canvas-web --url file:///path/index.html
//       [--output DP-1 | --geometry 0x0x1920x1080] [--unmuted]
//       [--project /path/project.json] [--control-fd 3]
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QPointingDevice>
#include <QQmlContext>
#include <QQuickView>
#include <QScreen>
#include <QSocketNotifier>
#include <QStyleHints>
#include <QTemporaryFile>
#include <QUrl>
#include <QWheelEvent>
#include <QtWebEngineQuick/qtwebenginequickglobal.h>

#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cmath>
#include <memory>

#ifdef HAVE_LAYER_SHELL_QT
#include <LayerShellQt/shell.h>
#include <LayerShellQt/window.h>
#endif

namespace {

// Root QML: one WebEngineView filling the window. The Wallpaper Engine
// shim script is built in C++ (it embeds the wallpaper's default
// properties) and handed in through the canvasShim context property.
// The context menu is suppressed: a wallpaper surface must never spawn
// popups over the desktop.
const char kQml[] = R"QML(
import QtQuick
import QtWebEngine

WebEngineView {
    anchors.fill: parent
    url: canvasUrl
    audioMuted: canvasMuted
    settings.playbackRequiresUserGesture: false
    settings.localContentCanAccessFileUrls: true
    settings.localContentCanAccessRemoteUrls: true
    onContextMenuRequested: function (request) { request.accepted = true; }
    userScripts.collection: [
        {
            name: "desktop-canvas-shim",
            sourceCode: canvasShim,
            injectionPoint: WebEngineScript.DocumentCreation,
            worldId: WebEngineScript.MainWorld
        }
    ]
}
)QML";

// Builds the injected script. propertiesJson is a JSON object shaped like
// Wallpaper Engine hands it to pages: { name: {"value": ...}, ... }.
QString buildShim(const QString& propertiesJson) {
    return QStringLiteral(R"JS(
window.wallpaperRegisterAudioListener = window.wallpaperRegisterAudioListener || function () {};
window.wallpaperRequestRandomFileForProperty = window.wallpaperRequestRandomFileForProperty || function () {};
window.addEventListener('load', function () {
  var l = window.wallpaperPropertyListener;
  if (l && typeof l.applyUserProperties === 'function') {
    try { l.applyUserProperties(%1); } catch (e) {}
  }
});
)JS")
        .arg(propertiesJson.isEmpty() ? QStringLiteral("{}") : propertiesJson);
}

// Reads general.properties from a project.json and converts it to the
// { name: {"value": ...} } object applyUserProperties expects.
QString loadProperties(const QString& projectPath) {
    QFile file(projectPath);
    if (!file.open(QIODevice::ReadOnly)) return {};
    const auto doc = QJsonDocument::fromJson(file.readAll());
    const auto props =
        doc.object()["general"].toObject()["properties"].toObject();
    QJsonObject out;
    for (auto it = props.begin(); it != props.end(); ++it) {
        const auto prop = it.value().toObject();
        if (prop.contains("value"))
            out[it.key()] = QJsonObject{{"value", prop["value"]}};
    }
    if (out.isEmpty()) return {};
    return QString::fromUtf8(
        QJsonDocument(out).toJson(QJsonDocument::Compact));
}

// Replays the pointer the daemon forwards over the control channel as Qt
// events on the view (see the file comment). Owns the channel fd.
class ForwardedPointer : public QObject {
public:
    ForwardedPointer(QQuickView& view, int fd) : view_(view), fd_(fd) {
        notifier_ = new QSocketNotifier(fd_, QSocketNotifier::Read, this);
        connect(notifier_, &QSocketNotifier::activated, this,
                [this] { readAll(); });
        clickTimer_.invalidate();
    }
    ~ForwardedPointer() override { ::close(fd_); }

private:
    static constexpr int kMaxMessage = 64 * 1024;

    void readAll() {
        QByteArray buffer(kMaxMessage, Qt::Uninitialized);
        for (;;) {
            ssize_t n = ::recv(fd_, buffer.data(), buffer.size(), MSG_DONTWAIT);
            if (n > 0) {
                handle(QByteArray::fromRawData(buffer.constData(), n));
                continue;
            }
            if (n < 0 && (errno == EINTR)) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
            // End of file or a hard error: the daemon is gone.
            notifier_->setEnabled(false);
            QCoreApplication::quit();
            return;
        }
    }

    void handle(const QByteArray& data) {
        const auto doc = QJsonDocument::fromJson(data);
        if (!doc.isObject()) return;
        const auto msg = doc.object();
        const QString type = msg["type"].toString();
        const double x = msg["x"].toDouble(NAN);
        const double y = msg["y"].toDouble(NAN);
        if (!std::isfinite(x) || !std::isfinite(y)) return;
        const QPointF pos(x, y);
        if (type == QLatin1String("pointer")) {
            move(pos);
        } else if (type == QLatin1String("input")) {
            const QString kind = msg["kind"].toString();
            if (kind == QLatin1String("press") || kind == QLatin1String("release")) {
                const int bit = msg["button"].toInt();
                if (bit != Qt::LeftButton && bit != Qt::RightButton &&
                    bit != Qt::MiddleButton && bit != Qt::BackButton &&
                    bit != Qt::ForwardButton)
                    return;
                const auto button = static_cast<Qt::MouseButton>(bit);
                if (kind == QLatin1String("press"))
                    press(pos, button);
                else
                    release(pos, button);
            } else if (kind == QLatin1String("wheel")) {
                wheel(pos, msg["dx"].toDouble(), msg["dy"].toDouble());
            }
        }
    }

    void sendMouse(QEvent::Type type, const QPointF& pos, Qt::MouseButton button) {
        QMouseEvent event(type, pos, pos, view_.mapToGlobal(pos), button, buttons_,
                          Qt::NoModifier, QPointingDevice::primaryPointingDevice());
        QCoreApplication::sendEvent(&view_, &event);
    }

    void move(const QPointF& pos) {
        if (hasPos_ && pos == pos_) return;
        pos_ = pos;
        hasPos_ = true;
        sendMouse(QEvent::MouseMove, pos, Qt::NoButton);
    }

    void press(const QPointF& pos, Qt::MouseButton button) {
        move(pos);
        if (buttons_ & button) return;  // already down: a lost release
        buttons_ |= button;
        sendMouse(QEvent::MouseButtonPress, pos, button);
        // Qt's sequence for a double click: press, release, press,
        // double click, release. The second press qualifies when it is the
        // same button, soon enough and close enough to the first.
        auto* hints = QGuiApplication::styleHints();
        const bool doubleClick =
            clickTimer_.isValid() && button == clickButton_ &&
            clickTimer_.elapsed() < hints->mouseDoubleClickInterval() &&
            (pos - clickPos_).manhattanLength() <= hints->mouseDoubleClickDistance();
        if (doubleClick) {
            sendMouse(QEvent::MouseButtonDblClick, pos, button);
            clickTimer_.invalidate();  // a third press starts over
        } else {
            clickTimer_.start();
            clickButton_ = button;
            clickPos_ = pos;
        }
    }

    void release(const QPointF& pos, Qt::MouseButton button) {
        move(pos);
        if (!(buttons_ & button)) return;  // never pressed here
        buttons_ &= ~button;
        sendMouse(QEvent::MouseButtonRelease, pos, button);
    }

    void wheel(const QPointF& pos, double dx, double dy) {
        if (!std::isfinite(dx) || !std::isfinite(dy)) return;
        move(pos);
        QWheelEvent event(pos, view_.mapToGlobal(pos), QPoint(),
                          QPoint(qRound(dx), qRound(dy)), buttons_, Qt::NoModifier,
                          Qt::NoScrollPhase, false, Qt::MouseEventNotSynthesized,
                          QPointingDevice::primaryPointingDevice());
        QCoreApplication::sendEvent(&view_, &event);
    }

    QQuickView& view_;
    int fd_;
    QSocketNotifier* notifier_ = nullptr;
    Qt::MouseButtons buttons_ = Qt::NoButton;
    QPointF pos_;
    bool hasPos_ = false;
    QElapsedTimer clickTimer_;
    Qt::MouseButton clickButton_ = Qt::NoButton;
    QPointF clickPos_;
};

}  // namespace

int main(int argc, char** argv) {
    bool wayland = qEnvironmentVariableIsSet("WAYLAND_DISPLAY");
#ifdef HAVE_LAYER_SHELL_QT
    if (wayland) LayerShellQt::Shell::useLayerShell();
#else
    if (wayland) {
        // Without LayerShellQt a Wayland window cannot be layered behind
        // the desktop; bail out instead of covering the user's screen.
        qWarning("desktop-canvas-web was built without LayerShellQt; "
                 "refusing to create an unlayered Wayland window");
        return 1;
    }
#endif
    // Wallpaper pages load their assets from file:// and autoplay media;
    // both need Chromium switches, appended to any user provided flags.
    QByteArray chromiumFlags = qgetenv("QTWEBENGINE_CHROMIUM_FLAGS");
    chromiumFlags +=
        " --allow-file-access-from-files "
        "--autoplay-policy=no-user-gesture-required";
    qputenv("QTWEBENGINE_CHROMIUM_FLAGS", chromiumFlags);

    QtWebEngineQuick::initialize();
    QGuiApplication app(argc, argv);
    QGuiApplication::setApplicationName("desktop-canvas-web");

    QCommandLineParser parser;
    parser.addHelpOption();
    QCommandLineOption urlOpt("url", "Wallpaper index.html URL", "url");
    QCommandLineOption outputOpt("output", "Output connector name", "name");
    QCommandLineOption geoOpt("geometry", "XxYxWxH window geometry", "geo");
    QCommandLineOption unmutedOpt("unmuted", "Play wallpaper audio");
    QCommandLineOption projectOpt("project",
                                  "project.json to read default properties",
                                  "path");
    parser.addOption(urlOpt);
    parser.addOption(outputOpt);
    parser.addOption(geoOpt);
    parser.addOption(unmutedOpt);
    QCommandLineOption controlOpt(
        "control-fd", "Daemon control channel (forwarded pointer input)", "fd");
    parser.addOption(projectOpt);
    parser.addOption(controlOpt);
    parser.process(app);
    if (!parser.isSet(urlOpt)) parser.showHelp(2);

    QScreen* target = nullptr;
    if (parser.isSet(outputOpt)) {
        for (QScreen* s : QGuiApplication::screens())
            if (s->name() == parser.value(outputOpt)) target = s;
    }
    if (!target) target = QGuiApplication::primaryScreen();

    QQuickView view;
    view.setColor(Qt::black);
    view.setResizeMode(QQuickView::SizeRootObjectToView);
    view.setFlag(Qt::FramelessWindowHint);
    view.rootContext()->setContextProperty(
        "canvasUrl", QUrl(parser.value(urlOpt)));
    view.rootContext()->setContextProperty("canvasMuted",
                                           !parser.isSet(unmutedOpt));
    view.rootContext()->setContextProperty(
        "canvasShim", buildShim(loadProperties(parser.value(projectOpt))));

#ifdef HAVE_LAYER_SHELL_QT
    if (wayland) {
        // Must run before the platform window exists (before show()).
        auto* layer = LayerShellQt::Window::get(&view);
        layer->setLayer(LayerShellQt::Window::LayerBackground);
        layer->setAnchors(LayerShellQt::Window::Anchors(
            LayerShellQt::Window::AnchorTop | LayerShellQt::Window::AnchorBottom |
            LayerShellQt::Window::AnchorLeft | LayerShellQt::Window::AnchorRight));
        layer->setExclusiveZone(-1);
        layer->setKeyboardInteractivity(
            LayerShellQt::Window::KeyboardInteractivityNone);
        layer->setScope(QStringLiteral("desktop-canvas"));
        layer->setScreen(target);
    }
#endif
    if (!wayland) {
        if (parser.isSet(geoOpt)) {
            QStringList parts = parser.value(geoOpt).split('x');
            if (parts.size() == 4)
                view.setGeometry(parts[0].toInt(), parts[1].toInt(),
                                 parts[2].toInt(), parts[3].toInt());
        } else {
            view.setGeometry(target->geometry());
        }
    }

    // QQuickView::setSource needs a URL; write the embedded QML out to a
    // temporary file. The template is anchored to QDir::tempPath() because a
    // bare relative template resolves against the current working directory,
    // which litters wherever the daemon happened to be launched from (and
    // fails outright if that directory is read-only). The file auto-removes on
    // destruction, so only a hard kill of this process leaves one behind.
    QTemporaryFile qml(QDir::tempPath()
                       + QStringLiteral("/desktop-canvas-web-XXXXXX.qml"));
    if (!qml.open()) {
        qWarning("cannot create temporary QML file");
        return 1;
    }
    qml.write(kQml);
    qml.flush();
    view.setSource(QUrl::fromLocalFile(qml.fileName()));
    if (view.status() == QQuickView::Error) {
        for (const auto& err : view.errors())
            qWarning("%s", qPrintable(err.toString()));
        return 1;
    }
    view.show();

    std::unique_ptr<ForwardedPointer> pointer;
    if (parser.isSet(controlOpt)) {
        bool ok = false;
        const int fd = parser.value(controlOpt).toInt(&ok);
        if (ok && fd >= 0) pointer = std::make_unique<ForwardedPointer>(view, fd);
    }
    return app.exec();
}
