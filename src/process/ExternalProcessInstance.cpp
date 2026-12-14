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
    spec.inheritFd = audio_fd_;
    spec.onSpawn = [this](pid_t pid, int fd) { onSpawn(pid, fd); };
    // A crashed child's channel reads as closed; drop it until the respawn.
    spec.onExit = [this](ExitKind, int) {
        cancelPointerTimer();
        channel_.reset();
        audio_wanted_ = false;
        reportAudioDemand();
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
    audio_wanted_ = false;
    reportAudioDemand();
}

void ExternalProcessInstance::reportAudioDemand() {
    const bool demand = audio_wanted_ && !paused_ && channel_ != nullptr;
    if (demand == audio_demand_) return;
    audio_demand_ = demand;
    if (on_audio_demand_) on_audio_demand_(demand);
}

void ExternalProcessInstance::pause() {
    if (!started_) return;
    paused_ = true;
    supervisor_.signalChild(tag_, SIGSTOP);
    reportAudioDemand();
}

void ExternalProcessInstance::resume() {
    if (!started_) return;
    paused_ = false;
    supervisor_.signalChild(tag_, SIGCONT);
    reportAudioDemand();
}

void ExternalProcessInstance::setMuted(bool muted) {
    if (muted_ == muted) return;
    muted_ = muted;
    if (started_) {
        log::info() << tag_ << ": mute change requires restart";
        cancelPointerTimer();
        channel_.reset();
        audio_wanted_ = false;
        reportAudioDemand();
        paused_ = false;
        launch();  // supervisor start() replaces the running child
    }
}

void ExternalProcessInstance::onSpawn(pid_t /*pid*/, int fd) {
    // A respawned child starts running (not stopped), whatever we thought.
    paused_ = false;
    channel_ = std::make_unique<ControlChannel>(loop_, fd);
    audio_wanted_ = false;
    channel_->setOnMessage([this](std::string text) {
        auto message = helper::decode(text);
        if (!message || !message->is_object() || message->value("type", "") != "audio") return;
        const auto wanted = message->find("wanted");
        if (wanted == message->end() || !wanted->is_boolean()) return;
        audio_wanted_ = wanted->get<bool>();
        reportAudioDemand();
    });
    channel_->setOnClosed([this] {
        channel_.reset();
        reportAudioDemand();
    });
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
