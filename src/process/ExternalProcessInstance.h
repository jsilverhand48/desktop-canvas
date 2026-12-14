// WallpaperInstance backed by a supervised child process.
//
// Used for web wallpapers (desktop-canvas-web helper). The child creates its own surface: a layer
// shell surface on Wayland, or a window the daemon demotes to the desktop
// layer on X11 (X11Connection::demoteWindowsOf). The argv is produced by a
// builder function of the current mute state, because mute is a command
// line flag for these children; mute changes therefore restart the child.
//
// Pointer input: every spawn gets a control channel (SOCK_SEQPACKET, fd 3,
// the builder adds --control-fd), used daemon to child for the
// pointer the child's own surface cannot see because the Plasma desktop
// surface covers it:
//   {"type":"pointer","x":12.5,"y":40}
//       cursor position, output local logical px; coalesced, at most one
//       every kPointerIntervalMs
//   {"type":"input","kind":"press"|"release","x":..,"y":..,"button":1}
//   {"type":"input","kind":"wheel","x":..,"y":..,"dx":0,"dy":-120}
//       sent at once, after any pending pointer position
// Nothing is sent while the child is paused (SIGSTOP): it would only queue.
// Pause and resume stay signals; the child keeps its RespawnAlways exit
// policy.
//
// Audio: with setAudio(fd, cb) the child gets the audio spectrum memory as
// fd 4 (helper::kInheritFd; the builder adds --audio-fd). The one message
// read from the child is {"type":"audio","wanted":bool} (a page registered
// an audio listener); cb(true) is reported while it is wanted, the child
// runs unpaused and its channel is open, cb(false) otherwise (as
// SceneHelperInstance does). Other messages are ignored.
#pragma once

#include <sys/types.h>

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "render/WallpaperInstance.h"

namespace canvas {

class ChildSupervisor;
class ControlChannel;
class EventLoop;

class ExternalProcessInstance : public WallpaperInstance {
public:
    static constexpr int kPointerIntervalMs = 16;

    using ArgvBuilder = std::function<std::vector<std::string>(bool muted)>;

    // tag = "<kind>:<output>", e.g. "scene:DP-1", "web:HDMI-A-1"; the part
    // after ':' is used by InstanceManager to locate the slot on failure.
    // A scene merged across outputs is tagged with its first output.
    ExternalProcessInstance(EventLoop& loop, ChildSupervisor& supervisor,
                            std::string tag, std::string outputName,
                            std::string wallpaperId, bool muted,
                            ArgvBuilder builder);
    ~ExternalProcessInstance() override;

    void start() override;
    void stop() override;
    void pause() override;   // SIGSTOP the child
    void resume() override;  // SIGCONT the child
    void setMuted(bool muted) override;  // restarts the child
    bool mutesLive() const override { return false; }
    void setPointer(const std::string& output, double x, double y) override;
    // Before start(): the spectrum memory to hand the child (not owned) and
    // the demand callback (see header comment).
    void setAudio(int fd, std::function<void(bool)> onDemand) {
        audio_fd_ = fd;
        on_audio_demand_ = std::move(onDemand);
    }
    void pointerInput(const PointerInput& event) override;

    const std::string& wallpaperId() const override { return wallpaper_id_; }
    const std::string& outputName() const override { return output_name_; }
    const std::string& tag() const { return tag_; }

private:
    void launch();
    void onSpawn(pid_t pid, int fd);
    void send(const nlohmann::json& message);
    void flushPointer();
    void cancelPointerTimer();
    void reportAudioDemand();

    EventLoop& loop_;
    ChildSupervisor& supervisor_;
    std::string tag_;
    std::string output_name_;
    std::string wallpaper_id_;
    bool muted_;
    ArgvBuilder builder_;
    bool started_ = false;
    bool paused_ = false;
    std::unique_ptr<ControlChannel> channel_;
    std::optional<std::pair<double, double>> pointer_;  // pending position
    uint64_t pointer_timer_ = 0;
    int audio_fd_ = -1;
    std::function<void(bool)> on_audio_demand_;
    bool audio_wanted_ = false;  // the child asked for it
    bool audio_demand_ = false;  // last value reported
};

}  // namespace canvas
