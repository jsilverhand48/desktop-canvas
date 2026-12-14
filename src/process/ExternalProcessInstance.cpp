// Implementation of ExternalProcessInstance declared in
// ExternalProcessInstance.h.
#include "process/ExternalProcessInstance.h"

#include <signal.h>

#include "core/ControlChannel.h"
#include "core/EventLoop.h"
#include "core/Log.h"
#include "process/ChildSupervisor.h"
#include "process/HelperProtocol.h"

namespace canvas {

ExternalProcessInstance::ExternalProcessInstance(EventLoop& loop,
                                                 ChildSupervisor& supervisor,
                                                 std::string tag,
                                                 std::string outputName,
                                                 std::string wallpaperId,
                                                 bool muted,
                                                 ArgvBuilder builder)
    : loop_(loop),
      supervisor_(supervisor),
      tag_(std::move(tag)),
      output_name_(std::move(outputName)),
      wallpaper_id_(std::move(wallpaperId)),
      muted_(muted),
      builder_(std::move(builder)) {}

ExternalProcessInstance::~ExternalProcessInstance() { stop(); }

void ExternalProcessInstance::launch() {
    ChildSpec spec;
    spec.argv = builder_(muted_);
    spec.controlChannel = true;
    spec.onSpawn = [this](pid_t pid, int fd) { onSpawn(pid, fd); };
    // A crashed child's channel reads as closed; drop it until the respawn.
    spec.onExit = [this](ExitKind, int) {
        cancelPointerTimer();
        channel_.reset();
    };
    supervisor_.start(tag_, std::move(spec));
}

void ExternalProcessInstance::start() {
    paused_ = false;
    launch();
    started_ = true;
}

void ExternalProcessInstance::stop() {
    if (!started_) return;
    cancelPointerTimer();
    channel_.reset();
    supervisor_.stop(tag_);
    started_ = false;
}

void ExternalProcessInstance::pause() {
    if (!started_) return;
    paused_ = true;
    supervisor_.signalChild(tag_, SIGSTOP);
}

void ExternalProcessInstance::resume() {
    if (!started_) return;
    paused_ = false;
    supervisor_.signalChild(tag_, SIGCONT);
}

void ExternalProcessInstance::setMuted(bool muted) {
    if (muted_ == muted) return;
    muted_ = muted;
    if (started_) {
        log::info() << tag_ << ": mute change requires restart";
        cancelPointerTimer();
        channel_.reset();
        paused_ = false;
        launch();  // supervisor start() replaces the running child
    }
}

void ExternalProcessInstance::onSpawn(pid_t /*pid*/, int fd) {
    // A respawned child starts running (not stopped), whatever we thought.
    paused_ = false;
    channel_ = std::make_unique<ControlChannel>(loop_, fd);
    channel_->setOnMessage([](std::string) {});  // the child says nothing we use
    channel_->setOnClosed([this] { channel_.reset(); });
}

void ExternalProcessInstance::send(const nlohmann::json& message) {
    if (channel_ && channel_->isOpen() && !paused_)
        channel_->send(helper::encode(message));
}

void ExternalProcessInstance::setPointer(const std::string& /*output*/, double x,
                                         double y) {
    if (!channel_ || paused_) return;
    pointer_ = std::make_pair(x, y);
    if (pointer_timer_) return;
    pointer_timer_ = loop_.addTimer(kPointerIntervalMs, [this] {
        pointer_timer_ = 0;
        flushPointer();
    });
}

void ExternalProcessInstance::flushPointer() {
    if (!pointer_) return;
    send({{"type", "pointer"}, {"x", pointer_->first}, {"y", pointer_->second}});
    pointer_.reset();
}

void ExternalProcessInstance::cancelPointerTimer() {
    if (pointer_timer_) loop_.cancelTimer(pointer_timer_);
    pointer_timer_ = 0;
    pointer_.reset();
}

void ExternalProcessInstance::pointerInput(const PointerInput& event) {
    if (!channel_ || paused_) return;
    // The position the click happened at wins over a stale pending move.
    if (pointer_timer_) loop_.cancelTimer(pointer_timer_);
    pointer_timer_ = 0;
    pointer_.reset();
    nlohmann::json message{{"type", "input"},
                           {"kind", toString(event.kind)},
                           {"x", event.x},
                           {"y", event.y}};
    if (event.kind == PointerInput::Kind::Wheel) {
        message["dx"] = event.dx;
        message["dy"] = event.dy;
    } else {
        message["button"] = event.button;
    }
    send(message);
}

}  // namespace canvas
