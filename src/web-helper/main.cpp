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
// JS hooks: wallpaperRegisterAudioListener keeps its callbacks, which
// AudioFeed calls with the spectrum (--audio-fd, silence without), and
// applyUserProperties gets the properties after load.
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
//       [--project /path/project.json] [--preset /path/preset/project.json]
//       [--set-property NAME=VALUE]... [--control-fd 3] [--audio-fd 4]
//       [--screenshot out.png [--screenshot-delay 5000]]   (testing aid)
#include <QCommandLineParser>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QPointingDevice>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickView>
#include <QScreen>
#include <QSocketNotifier>
#include <QTimer>
#include <QStyleHints>
#include <QTemporaryFile>
#include <QUrl>
#include <QWheelEvent>
#include <QtWebEngineQuick/qtwebenginequickglobal.h>

#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <memory>

#include "core/AudioSpectrum.h"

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
    id: web
    anchors.fill: parent
    // True once the page answered that it has audio listeners (AudioFeed).
    property bool canvasAudioWanted: false
    function canvasPushAudio(samples) {
        web.runJavaScript("window.__canvasAudio ? window.__canvasAudio(" + samples + ") : false",
                          function (result) { web.canvasAudioWanted = result === true; });
    }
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
// directoriesJson: { name: {"mode": "fetchall"|"ondemand", "files": [...]} }
// for directory properties that name a folder (loadProperties); "fetchall"
// folders go to userDirectoryFilesAddedOrChanged before the properties,
// "ondemand" ones answer wallpaperRequestRandomFileForProperty. Paths are
// in the page's form (see loadProperties).
QString buildShim(const QString& propertiesJson, const QString& directoriesJson) {
    return QStringLiteral(R"JS(
(function () {
  var listeners = [];
  window.wallpaperRegisterAudioListener = function (cb) {
    if (typeof cb === 'function') listeners.push(cb);
  };
  // Called by the helper (AudioFeed) with 128 levels, 64 left then 64
  // right, low frequencies first; true while the page has listeners.
  window.__canvasAudio = function (samples) {
    for (var i = 0; i < listeners.length; i++) {
      try { listeners[i](samples); } catch (e) {}
    }
    return listeners.length > 0;
  };
})();
(function () {
  var dirs = %2;
  window.wallpaperRequestRandomFileForProperty = function (name, cb) {
    var d = dirs[name];
    if (!d || !d.files.length || typeof cb !== 'function') return;
    var file = d.files[Math.floor(Math.random() * d.files.length)];
    setTimeout(function () { try { cb(name, file); } catch (e) {} }, 0);
  };
  window.addEventListener('load', function () {
    var l = window.wallpaperPropertyListener;
    if (!l) return;
    // Folder contents first: pages show the first file when the
    // directory property itself arrives in applyUserProperties.
    if (typeof l.userDirectoryFilesAddedOrChanged === 'function') {
      for (var name in dirs) {
        if (dirs[name].mode !== 'fetchall' || !dirs[name].files.length) continue;
        try { l.userDirectoryFilesAddedOrChanged(name, dirs[name].files.slice()); } catch (e) {}
      }
    }
    if (typeof l.applyUserProperties === 'function') {
      try { l.applyUserProperties(%1); } catch (e) {}
    }
  });
})();
)JS")
        .arg(propertiesJson.isEmpty() ? QStringLiteral("{}") : propertiesJson,
             directoriesJson.isEmpty() ? QStringLiteral("{}") : directoriesJson);
}

// Reads general.properties from a project.json and converts it to the
// { name: {"value": ...} } object applyUserProperties expects. With a
// preset project.json (Wallpaper Engine preset: "dependency" plus a
// "preset" object), its values replace the defaults of properties the base
// declares; anything else in it (player settings, nulls) is ignored. A
// preset's file and directory values are relative to the preset's own
// folder (it ships files/ and directories/); they become absolute paths
// without the leading '/', the form Wallpaper Engine hands pages (they
// build "file:///" + value, like C:/... on Windows).
// A property value in the daemon's text form (booleans true/false, numbers
// in decimal, colours "r g b", strings as is) back to the JSON the page
// expects for the declared type: bool, number for sliders, the matching
// option's own value for combos (numbers stay numbers), a string otherwise.
QJsonValue fromText(const QJsonObject& declared, const QString& text) {
    const QString type = declared["type"].toString().toLower();
    if (type == QLatin1String("bool"))
        return text == QLatin1String("true") || text == QLatin1String("1");
    if (type == QLatin1String("slider")) {
        bool ok = false;
        const double number = text.toDouble(&ok);
        return ok ? QJsonValue(number) : QJsonValue(declared["value"]);
    }
    if (type == QLatin1String("combo")) {
        for (const auto& option : declared["options"].toArray()) {
            const QJsonValue value = option.toObject()["value"];
            const QString optionText =
                value.isDouble() ? QString::number(value.toDouble()) : value.toVariant().toString();
            if (optionText == text) return value;
        }
    }
    return text;
}

// What the page is handed: the properties and the directory listings
// (buildShim).
struct PageSetup {
    QString properties;
    QString directories;
};

constexpr int kMaxDirectoryFiles = 2000;

// A file or folder value in the page's form: absolute, without the leading
// '/' (pages build "file:///" + value, as with C:/... on Windows). Values
// already in that form, or relative ones, are returned unchanged.
QString pageForm(const QString& value) {
    return value.startsWith('/') ? value.mid(1) : value;
}

// The files of a directory property's folder (value in page form), sorted,
// at most kMaxDirectoryFiles, in page form; empty when it is no folder.
QJsonArray listDirectory(const QString& value) {
    QJsonArray files;
    if (value.isEmpty()) return files;
    const QDir dir('/' + value);
    if (!dir.exists()) return files;
    for (const QFileInfo& entry :
         dir.entryInfoList(QDir::Files | QDir::Readable, QDir::Name)) {
        if (files.size() >= kMaxDirectoryFiles) break;
        files.append(pageForm(entry.absoluteFilePath()));
    }
    return files;
}

PageSetup loadProperties(const QString& projectPath, const QString& presetPath,
                         const QStringList& overrides) {
    QFile file(projectPath);
    if (!file.open(QIODevice::ReadOnly)) return {};
    const auto doc = QJsonDocument::fromJson(file.readAll());
    const auto props =
        doc.object()["general"].toObject()["properties"].toObject();
    QJsonObject preset;
    const QDir presetDir = QFileInfo(presetPath).absoluteDir();
    if (!presetPath.isEmpty()) {
        QFile presetFile(presetPath);
        if (presetFile.open(QIODevice::ReadOnly))
            preset = QJsonDocument::fromJson(presetFile.readAll())
                         .object()["preset"].toObject();
    }
    QJsonObject out;
    for (auto it = props.begin(); it != props.end(); ++it) {
        const auto prop = it.value().toObject();
        auto value = preset.value(it.key());
        const QString type = prop["type"].toString().toLower();
        if ((type == QLatin1String("file") || type == QLatin1String("directory")) &&
            value.isString() && !value.toString().isEmpty() &&
            QDir::isRelativePath(value.toString())) {
            const QString path = QDir::cleanPath(presetDir.absoluteFilePath(value.toString()));
            // Stay inside the preset's folder.
            if (path.startsWith(presetDir.absolutePath() + '/') && QFileInfo::exists(path))
                value = path.mid(1);
        }
        if (!value.isUndefined() && !value.isNull())
            out[it.key()] = QJsonObject{{"value", value}};
        else if (prop.contains("value"))
            out[it.key()] = QJsonObject{{"value", prop["value"]}};
    }
    // The user's pinned values (--set-property NAME=VALUE) win over both,
    // for properties the wallpaper declares.
    for (const QString& entry : overrides) {
        const qsizetype eq = entry.indexOf('=');
        if (eq <= 0) continue;
        const QString name = entry.left(eq);
        if (!props.contains(name)) continue;
        const QJsonObject declared = props[name].toObject();
        QJsonValue value = fromText(declared, entry.mid(eq + 1));
        const QString type = declared["type"].toString().toLower();
        if ((type == QLatin1String("file") || type == QLatin1String("directory")) &&
            value.isString())
            value = pageForm(value.toString());
        out[name] = QJsonObject{{"value", value}};
    }
    // Directory properties naming a folder: its files for the shim.
    QJsonObject dirs;
    for (auto it = props.begin(); it != props.end(); ++it) {
        const auto prop = it.value().toObject();
        if (prop["type"].toString().toLower() != QLatin1String("directory")) continue;
        const QString value = out[it.key()].toObject()["value"].toString();
        // The listing works on absolute folders: '/' + page form.
        const QJsonArray files = listDirectory(value.isEmpty() || value.startsWith('/')
                                                   ? QString()
                                                   : value);
        if (files.isEmpty()) continue;
        const QString mode = prop["mode"].toString().toLower();
        dirs[it.key()] = QJsonObject{
            {"mode", mode == QLatin1String("ondemand") ? "ondemand" : "fetchall"},
            {"files", files}};
    }
    PageSetup setup;
    if (!out.isEmpty())
        setup.properties = QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Compact));
    if (!dirs.isEmpty())
        setup.directories = QString::fromUtf8(QJsonDocument(dirs).toJson(QJsonDocument::Compact));
    return setup;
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

    // One datagram to the daemon (AudioFeed's demand message); dropped
    // when the socket is full or gone.
    void sendToDaemon(const QByteArray& json) {
        (void)::send(fd_, json.constData(), size_t(json.size()), MSG_DONTWAIT | MSG_NOSIGNAL);
    }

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

// Feeds the page's Wallpaper Engine audio listeners. Every tick it hands
// window.__canvasAudio (the shim) 128 levels from the daemon's spectrum
// memory (--audio-fd; silence without one or while nothing is captured):
// left 64 bands then right 64, as Wallpaper Engine does. Pages built around
// a visualizer throw on every frame when they never get data, so the feed
// runs even in silence. Until the page reports a listener it ticks slowly;
// then about 30 times a second. Whether one is registered is sent to the
// daemon ({"type":"audio","wanted":bool}) so it captures only while some
// helper listens.
class AudioFeed : public QObject {
public:
    static constexpr int kIdleMs = 100;
    static constexpr int kActiveMs = 33;

    AudioFeed(QQuickView& view, int audioFd, ForwardedPointer* channel)
        : view_(view), channel_(channel) {
        if (audioFd >= 0) {
            std::string error;
            if (!reader_.open(audioFd, error))
                qWarning("audio spectrum unavailable: %s", error.c_str());
        }
        timer_.setInterval(kIdleMs);
        connect(&timer_, &QTimer::timeout, this, [this] { tick(); });
        timer_.start();
    }

private:
    void tick() {
        QObject* root = view_.rootObject();
        if (!root) return;
        const bool wanted = root->property("canvasAudioWanted").toBool();
        if (wanted != reported_) {
            reported_ = wanted;
            timer_.setInterval(wanted ? kActiveMs : kIdleMs);
            if (channel_)
                channel_->sendToDaemon(wanted ? R"({"type":"audio","wanted":true})"
                                              : R"({"type":"audio","wanted":false})");
        }
        const canvas::AudioSpectrum s =
            reader_.ready() ? reader_.read() : canvas::AudioSpectrum{};
        QString samples;
        samples.reserve(128 * 6 + 2);
        samples += '[';
        auto append = [&](const auto& bands) {
            for (float v : bands) {
                if (samples.size() > 1) samples += ',';
                samples += QString::number(std::isfinite(v) ? std::clamp(v, 0.0f, 10.0f) : 0.0f,
                                           'g', 4);
            }
        };
        append(s.left64);
        append(s.right64);
        samples += ']';
        QMetaObject::invokeMethod(root, "canvasPushAudio", Q_ARG(QVariant, QVariant(samples)));
    }

    QQuickView& view_;
    ForwardedPointer* channel_;
    canvas::SpectrumReader reader_;
    QTimer timer_;
    bool reported_ = false;
};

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
    QCommandLineOption setPropertyOpt(
        "set-property", "NAME=VALUE user property in text form (repeatable)", "pair");
    parser.addOption(setPropertyOpt);
    QCommandLineOption presetOpt(
        "preset", "Preset project.json whose values override the defaults", "path");
    parser.addOption(presetOpt);
    QCommandLineOption screenshotOpt(
        "screenshot", "Save the view as an image after --screenshot-delay ms and exit", "path");
    parser.addOption(screenshotOpt);
    QCommandLineOption screenshotDelayOpt(
        "screenshot-delay", "Milliseconds before --screenshot (default 5000)", "ms", "5000");
    parser.addOption(screenshotDelayOpt);
    QCommandLineOption audioOpt(
        "audio-fd", "Audio spectrum memory from the daemon (feeds audio listeners)", "fd");
    parser.addOption(audioOpt);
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
        "canvasShim", [&] {
            const PageSetup setup = loadProperties(parser.value(projectOpt),
                                                   parser.value(presetOpt),
                                                   parser.values(setPropertyOpt));
            return buildShim(setup.properties, setup.directories);
        }());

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
    int audioFd = -1;
    if (parser.isSet(audioOpt)) {
        bool ok = false;
        audioFd = parser.value(audioOpt).toInt(&ok);
        if (!ok) audioFd = -1;
    }
    AudioFeed audio(view, audioFd, pointer.get());
    // Testing aid (like desktop-canvas-scene --screenshot): grab what the
    // page shows, save it and quit; exit code 1 when it cannot be saved.
    if (parser.isSet(screenshotOpt)) {
        const QString path = parser.value(screenshotOpt);
        QTimer::singleShot(std::max(0, parser.value(screenshotDelayOpt).toInt()), &app,
                           [&view, path] {
                               const bool ok = view.grabWindow().save(path);
                               QCoreApplication::exit(ok ? 0 : 1);
                           });
    }
    return app.exec();
}
