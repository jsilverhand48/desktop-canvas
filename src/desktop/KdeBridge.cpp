// Implementation of KdeBridge declared in KdeBridge.h.
//
// sd-bus runs on the EventLoop: its fd is watched with the events
// sd_bus_get_events() asks for, its absolute CLOCK_MONOTONIC timeout becomes
// an addTimerAt deadline, and process() drains sd_bus_process() and re-arms
// both after every wakeup.
#include "desktop/KdeBridge.h"

#include <poll.h>
#include <sys/epoll.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

#include <nlohmann/json.hpp>

#include "core/EventLoop.h"
#include "core/Log.h"
#include "process/HelperProtocol.h"

#ifndef CANVAS_APP_ID
#define CANVAS_APP_ID "io.github.jsilverhand48.DesktopCanvas"
#endif

namespace canvas {

namespace fs = std::filesystem;

namespace {

const std::string& objectPathString() {
    static const std::string path = [] {
        std::string p = std::string("/") + CANVAS_APP_ID;
        for (char& c : p)
            if (c == '.') c = '/';
        return p;
    }();
    return path;
}

const std::string& interfaceString() {
    static const std::string name = std::string(CANVAS_APP_ID) + ".Bridge";
    return name;
}

int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

const char* KdeBridge::busName() { return CANVAS_APP_ID; }
const char* KdeBridge::objectPath() { return objectPathString().c_str(); }
const char* KdeBridge::interfaceName() { return interfaceString().c_str(); }

KdeBridge::KdeBridge(EventLoop& loop, Handlers handlers)
    : loop_(loop), handlers_(std::move(handlers)) {}

KdeBridge::~KdeBridge() { stop(); }

std::string KdeBridge::findScript() {
    if (const char* forced = std::getenv("CANVAS_KWIN_SCRIPT"); forced && *forced)
        return fs::exists(forced) ? std::string(forced) : std::string();
    std::error_code ec;
    // A build tree keeps the generated script next to the daemon binary.
    auto self = fs::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        auto candidate = self.parent_path() / "kwin" / "desktop-canvas-bridge.js";
        if (fs::exists(candidate, ec)) return candidate.string();
    }
#ifdef CANVAS_KWIN_INSTALL_DIR
    fs::path installed = fs::path(CANVAS_KWIN_INSTALL_DIR) / "desktop-canvas-bridge.js";
    if (fs::exists(installed, ec)) return installed.string();
#endif
    return {};
}

std::vector<ToplevelInfo> KdeBridge::parseWindows(const std::string& json) {
    std::vector<ToplevelInfo> windows;
    if (json.size() > 65536 || helper::jsonDepth(json) > 4) return windows;
    auto list = nlohmann::json::parse(json, nullptr, false);
    if (!list.is_array()) return windows;
    for (const auto& entry : list) {
        if (!entry.is_object() || windows.size() >= 256) continue;
        ToplevelInfo info;
        info.fullscreen = true;
        if (auto app = entry.find("app"); app != entry.end() && app->is_string())
            info.appId = app->get<std::string>().substr(0, 256);
        if (auto out = entry.find("output"); out != entry.end() && out->is_string() &&
                                             !out->get<std::string>().empty())
            info.outputs.push_back(out->get<std::string>().substr(0, 64));
        if (auto active = entry.find("active");
            active != entry.end() && active->is_boolean())
            info.active = active->get<bool>();
        windows.push_back(std::move(info));
    }
    return windows;
}

bool KdeBridge::parseCursor(const std::string& text, double& x, double& y) {
    if (text.size() > 64) return false;
    char tail = 0;
    if (std::sscanf(text.c_str(), "%lf %lf %c", &x, &y, &tail) != 2) return false;
    return std::isfinite(x) && std::isfinite(y);
}

bool KdeBridge::parseInput(const std::string& text, PointerInput& out) {
    if (text.size() > 160) return false;
    char output[65] = {0};
    char kind[16] = {0};
    double x = 0, y = 0, a = 0, b = 0;
    char tail = 0;
    int n = std::sscanf(text.c_str(), "%64s %15s %lf %lf %lf %lf %c", output, kind,
                        &x, &y, &a, &b, &tail);
    if (n < 5 || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(a)) return false;
    // Output names are connector names: letters, digits, '-', '_', '.'.
    for (const char* c = output; *c; ++c)
        if (!std::isalnum(static_cast<unsigned char>(*c)) && *c != '-' && *c != '_' &&
            *c != '.')
            return false;
    PointerInput event;
    event.output = output;
    event.x = x;
    event.y = y;
    if (std::strcmp(kind, "press") == 0 || std::strcmp(kind, "release") == 0) {
        if (n != 5 || a != std::floor(a)) return false;
        int button = static_cast<int>(a);
        if (button != PointerInput::kLeft && button != PointerInput::kRight &&
            button != PointerInput::kMiddle && button != PointerInput::kBack &&
            button != PointerInput::kForward)
            return false;
        event.kind = kind[0] == 'p' ? PointerInput::Kind::Press : PointerInput::Kind::Release;
        event.button = button;
    } else if (std::strcmp(kind, "wheel") == 0) {
        if (n != 6 || !std::isfinite(b) || std::fabs(a) > 12000 || std::fabs(b) > 12000)
            return false;
        event.kind = PointerInput::Kind::Wheel;
        event.dx = a;
        event.dy = b;
    } else {
        return false;
    }
    out = std::move(event);
    return true;
}

bool KdeBridge::splitToken(const std::string& text, const std::string& token,
                           std::string& rest) {
    if (token.empty() || text.size() <= token.size() ||
        text.compare(0, token.size(), token) != 0 || text[token.size()] != ' ')
        return false;
    rest = text.substr(token.size() + 1);
    return true;
}

std::string KdeBridge::stampScript(std::string script, const std::string& token) {
    const std::string marker = kTokenMarker;
    for (size_t at = script.find(marker); at != std::string::npos;
         at = script.find(marker, at + token.size()))
        script.replace(at, marker.size(), token);
    return script;
}

const sd_bus_vtable* KdeBridge::vtable() {
    static const sd_bus_vtable table[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("Cursor", "s", "s", &KdeBridge::onCursor,
                      SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Windows", "s", "s", &KdeBridge::onWindows,
                      SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Input", "s", "", &KdeBridge::onInput,
                      SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_VTABLE_END,
    };
    return table;
}

bool KdeBridge::start(const std::string& scriptPath) {
    if (bus_) return true;
    script_path_ = scriptPath;
    int r = sd_bus_open_user(&bus_);
    if (r < 0) {
        log::warn() << "KDE bridge: no session bus (" << strerror(-r) << ")";
        bus_ = nullptr;
        return false;
    }
    r = sd_bus_add_object_vtable(bus_, &object_slot_, objectPath(),
                                 interfaceName(), vtable(), this);
    if (r >= 0) r = sd_bus_request_name(bus_, busName(), 0);
    if (r < 0) {
        log::warn() << "KDE bridge: cannot own " << busName() << " ("
                    << strerror(-r) << "); is another desktop-canvas running?";
        stop();
        return false;
    }
    // Reload the script when KWin restarts (it takes its scripts with it).
    sd_bus_match_signal(bus_, &match_slot_, "org.freedesktop.DBus",
                        "/org/freedesktop/DBus", "org.freedesktop.DBus",
                        "NameOwnerChanged", &KdeBridge::onKWinOwner, this);
    fd_ = sd_bus_get_fd(bus_);
    loop_.addFd(fd_, EPOLLIN, [this](uint32_t) { process(); });
    refreshKWinOwner();
    if (kwin_owner_.empty())
        log::warn() << "KDE bridge: KWin is not on the session bus yet";
    loadScript();
    process();
    return bus_ != nullptr;
}

void KdeBridge::stop() {
    if (!bus_) return;
    if (timer_) loop_.cancelTimer(timer_);
    timer_ = 0;
    if (verify_timer_) loop_.cancelTimer(verify_timer_);
    verify_timer_ = 0;
    if (fd_ >= 0) loop_.removeFd(fd_);
    fd_ = -1;
    // Best effort: do not leave the script running in KWin.
    sd_bus_set_method_call_timeout(bus_, 500000);
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_call_method(bus_, "org.kde.KWin", "/Scripting",
                       "org.kde.kwin.Scripting", "unloadScript", &error,
                       nullptr, "s", kScriptName);
    sd_bus_error_free(&error);
    match_slot_ = sd_bus_slot_unref(match_slot_);
    object_slot_ = sd_bus_slot_unref(object_slot_);
    sd_bus_release_name(bus_, busName());
    bus_ = sd_bus_flush_close_unref(bus_);
    if (!loaded_path_.empty()) {
        std::error_code ec;
        fs::remove(loaded_path_, ec);
        loaded_path_.clear();
    }
}

std::string KdeBridge::ownerOf(const char* name) {
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message* reply = nullptr;
    int r = sd_bus_call_method(bus_, "org.freedesktop.DBus",
                               "/org/freedesktop/DBus", "org.freedesktop.DBus",
                               "GetNameOwner", &error, &reply, "s", name);
    const char* owner = nullptr;
    std::string result;
    if (r >= 0 && sd_bus_message_read(reply, "s", &owner) >= 0 && owner) result = owner;
    sd_bus_error_free(&error);
    sd_bus_message_unref(reply);
    return result;
}

void KdeBridge::refreshKWinOwner() {
    owner_checked_ms_ = nowMs();
    kwin_owner_ = ownerOf("org.kde.KWin");
}

bool KdeBridge::fromKWin(sd_bus_message* m) {
    const char* sender = sd_bus_message_get_sender(m);
    if (!sender) return false;
    if (!kwin_owner_.empty() && kwin_owner_ == sender) return true;
    // KWin may have restarted; look again, at most once a second.
    if (nowMs() - owner_checked_ms_ >= 1000) refreshKWinOwner();
    return !kwin_owner_.empty() && kwin_owner_ == sender;
}

bool KdeBridge::fromPlasmaShell(sd_bus_message* m) {
    const char* sender = sd_bus_message_get_sender(m);
    if (!sender) return false;
    if (!plasma_owner_.empty() && plasma_owner_ == sender) return true;
    // plasmashell restarts more often than KWin; look again, at most once a
    // second, so a stranger cannot make every call a bus round trip.
    if (nowMs() - plasma_checked_ms_ >= 1000) {
        plasma_checked_ms_ = nowMs();
        plasma_owner_ = ownerOf("org.kde.plasmashell");
    }
    return !plasma_owner_.empty() && plasma_owner_ == sender;
}

int KdeBridge::onInput(sd_bus_message* m, void* data, sd_bus_error* error) {
    auto* self = static_cast<KdeBridge*>(data);
    if (!self->fromPlasmaShell(m))
        return sd_bus_error_set(error, SD_BUS_ERROR_ACCESS_DENIED,
                                "only plasmashell may report desktop input");
    const char* text = nullptr;
    int r = sd_bus_message_read(m, "s", &text);
    if (r < 0) return r;
    PointerInput event;
    if (text && parseInput(text, event) && self->handlers_.input) self->handlers_.input(event);
    return sd_bus_reply_method_return(m, "");
}

bool KdeBridge::currentPayload(const char* text, std::string& payload) {
    if (!text || !splitToken(text, token_, payload)) return false;
    if (!token_seen_) {
        token_seen_ = true;
        reloads_ = 0;
        if (verify_timer_) loop_.cancelTimer(verify_timer_);
        verify_timer_ = 0;
    }
    return true;
}

int KdeBridge::onCursor(sd_bus_message* m, void* data, sd_bus_error* error) {
    auto* self = static_cast<KdeBridge*>(data);
    if (!self->fromKWin(m))
        return sd_bus_error_set(error, SD_BUS_ERROR_ACCESS_DENIED,
                                "only KWin may report the cursor");
    const char* text = nullptr;
    int r = sd_bus_message_read(m, "s", &text);
    if (r < 0) return r;
    std::string payload;
    if (!self->currentPayload(text, payload)) return sd_bus_reply_method_return(m, "s", "stale");
    double x = 0, y = 0;
    if (parseCursor(payload, x, y) && self->handlers_.cursor) self->handlers_.cursor(x, y);
    return sd_bus_reply_method_return(m, "s", "ok");
}

int KdeBridge::onWindows(sd_bus_message* m, void* data, sd_bus_error* error) {
    auto* self = static_cast<KdeBridge*>(data);
    if (!self->fromKWin(m))
        return sd_bus_error_set(error, SD_BUS_ERROR_ACCESS_DENIED,
                                "only KWin may report windows");
    const char* text = nullptr;
    int r = sd_bus_message_read(m, "s", &text);
    if (r < 0) return r;
    std::string payload;
    if (!self->currentPayload(text, payload)) return sd_bus_reply_method_return(m, "s", "stale");
    if (self->handlers_.windows) self->handlers_.windows(parseWindows(payload));
    return sd_bus_reply_method_return(m, "s", "ok");
}

int KdeBridge::onKWinOwner(sd_bus_message* m, void* data, sd_bus_error*) {
    auto* self = static_cast<KdeBridge*>(data);
    const char *name = nullptr, *oldOwner = nullptr, *newOwner = nullptr;
    if (sd_bus_message_read(m, "sss", &name, &oldOwner, &newOwner) < 0 || !name)
        return 0;
    if (std::strcmp(name, "org.kde.plasmashell") == 0) {
        self->plasma_owner_ = newOwner ? newOwner : "";
        self->plasma_checked_ms_ = nowMs();
        return 0;
    }
    if (std::strcmp(name, "org.kde.KWin") != 0) return 0;
    self->kwin_owner_ = newOwner ? newOwner : "";
    if (!self->kwin_owner_.empty()) {
        log::info() << "KDE bridge: KWin (re)appeared, loading the script";
        self->loadScript();
    }
    return 0;
}

std::string KdeBridge::writeStampedScript() {
    std::ifstream in(script_path_, std::ios::binary);
    if (!in) {
        log::warn() << "KDE bridge: cannot read " << script_path_;
        return {};
    }
    std::string script((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (script.find(kTokenMarker) == std::string::npos) {
        log::warn() << "KDE bridge: " << script_path_
                    << " has no token marker (an old install?); not loading it";
        return {};
    }
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    fs::path dir = fs::path(runtime && *runtime ? runtime : fs::temp_directory_path().c_str()) /
                   "desktop-canvas";
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);
    fs::path out = dir / "kwin-bridge.js";
    fs::path tmp = dir / "kwin-bridge.js.tmp";
    {
        std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
        file << stampScript(std::move(script), token_);
        if (!file) {
            log::warn() << "KDE bridge: cannot write " << tmp.string();
            return {};
        }
    }
    fs::rename(tmp, out, ec);
    if (ec) {
        log::warn() << "KDE bridge: cannot write " << out.string() << ": " << ec.message();
        return {};
    }
    return out.string();
}

void KdeBridge::armVerify() {
    if (verify_timer_) loop_.cancelTimer(verify_timer_);
    verify_timer_ = loop_.addTimer(kVerifyMs, [this] {
        verify_timer_ = 0;
        if (token_seen_ || !bus_) return;
        if (reloads_ >= 1) {
            log::warn() << "KDE bridge: the KWin script still does not report; no cursor "
                           "or fullscreen windows from KWin";
            return;
        }
        reloads_++;
        log::warn() << "KDE bridge: the KWin script did not report within "
                    << kVerifyMs << " ms; loading it again";
        loadScript();
    });
}

void KdeBridge::loadScript() {
    if (!bus_ || script_path_.empty()) return;
    // A fresh token per load: every earlier copy still running in KWin is
    // answered "stale" from now on and silences itself.
    std::random_device random;
    char token[33];
    std::snprintf(token, sizeof token, "%08x%08x%08x%08x", random(), random(), random(), random());
    token_ = token;
    token_seen_ = false;
    loaded_path_ = writeStampedScript();
    if (loaded_path_.empty()) return;
    // Unload a copy a crashed daemon may have left, then load and run.
    sd_bus_call_method_async(bus_, nullptr, "org.kde.KWin", "/Scripting",
                             "org.kde.kwin.Scripting", "unloadScript",
                             &KdeBridge::onUnloaded, this, "s", kScriptName);
}

int KdeBridge::onUnloaded(sd_bus_message*, void* data, sd_bus_error*) {
    auto* self = static_cast<KdeBridge*>(data);
    sd_bus_call_method_async(self->bus_, nullptr, "org.kde.KWin", "/Scripting",
                             "org.kde.kwin.Scripting", "loadScript",
                             &KdeBridge::onLoaded, self, "ss",
                             self->loaded_path_.c_str(), kScriptName);
    return 0;
}

int KdeBridge::onLoaded(sd_bus_message* m, void* data, sd_bus_error*) {
    auto* self = static_cast<KdeBridge*>(data);
    if (sd_bus_message_is_method_error(m, nullptr)) {
        const sd_bus_error* e = sd_bus_message_get_error(m);
        log::warn() << "KDE bridge: KWin did not load the script: "
                    << (e && e->message ? e->message : "unknown error");
        return 0;
    }
    int32_t id = -1;
    if (sd_bus_message_read(m, "i", &id) < 0 || id < 0) {
        log::warn() << "KDE bridge: KWin refused " << self->script_path_;
        return 0;
    }
    // Scripting.start() runs every loaded script that is not running yet.
    // Calling run on /Scripting/Script<id> is not reliable: KWin can hand
    // out an id whose object path still belongs to an earlier, unloaded
    // script, and the call then reaches that dead object while the new
    // script stays loaded but never runs (seen on Plasma 6.8: no cursor
    // updates at all until a daemon restart happened to get a fresh id).
    sd_bus_call_method_async(self->bus_, nullptr, "org.kde.KWin", "/Scripting",
                             "org.kde.kwin.Scripting", "start", &KdeBridge::onRun,
                             self, "");
    return 0;
}

int KdeBridge::onRun(sd_bus_message* m, void* data, sd_bus_error*) {
    static_cast<KdeBridge*>(data)->armVerify();
    if (sd_bus_message_is_method_error(m, nullptr)) {
        const sd_bus_error* e = sd_bus_message_get_error(m);
        log::warn() << "KDE bridge: KWin could not run the script: "
                    << (e && e->message ? e->message : "unknown error");
    } else {
        log::info() << "KDE bridge: script running in KWin (cursor and "
                       "fullscreen windows)";
    }
    return 0;
}

void KdeBridge::process() {
    if (!bus_) return;
    for (;;) {
        int r = sd_bus_process(bus_, nullptr);
        if (r < 0) {
            log::warn() << "KDE bridge: bus connection lost (" << strerror(-r)
                        << ")";
            stop();
            return;
        }
        if (r == 0) break;
    }
    rearm();
}

void KdeBridge::rearm() {
    if (!bus_ || fd_ < 0) return;
    int events = sd_bus_get_events(bus_);
    uint32_t mask = EPOLLIN;
    if (events > 0 && (events & POLLOUT)) mask |= EPOLLOUT;
    loop_.modifyFd(fd_, mask);
    if (timer_) loop_.cancelTimer(timer_);
    timer_ = 0;
    uint64_t usec = 0;
    if (sd_bus_get_timeout(bus_, &usec) >= 0 && usec != UINT64_MAX) {
        auto deadline = std::chrono::steady_clock::time_point(
            std::chrono::microseconds(usec));
        timer_ = loop_.addTimerAt(deadline, [this] {
            timer_ = 0;
            process();
        });
    }
}

}  // namespace canvas
