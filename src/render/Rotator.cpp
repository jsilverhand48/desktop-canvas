// Implementation of Rotator declared in Rotator.h. See the header for the
// scoping, persistence and recency weighting rules.
#include "render/Rotator.h"

#include <chrono>

#include "config/Config.h"
#include "core/EventLoop.h"
#include "core/Log.h"
#include "render/InstanceManager.h"

namespace canvas {

namespace {

uint64_t nowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
            .count());
}

}  // namespace

Rotator::Rotator(EventLoop& loop, InstanceManager& manager, Config& config)
    : loop_(loop), manager_(manager), config_(config) {}

Rotator::~Rotator() {
    if (timer_) loop_.cancelTimer(timer_);
}

bool Rotator::start() {
    if (timer_) {
        loop_.cancelTimer(timer_);
        timer_ = 0;
    }
    dueAtMs_ = 0;
    loadHistory();
    playlist_.setIds(config_.rotationIds());
    if (config_.rotationInterval() <= 0) {
        log::info() << playlist_.size()
                    << " wallpaper(s) enabled; rotation is off (interval 0)";
        return true;
    }
    if (playlist_.empty()) {
        log::info() << (config_.active() ? "playlist \"" + config_.activePlaylist + "\" is empty"
                                         : std::string("no wallpapers enabled"))
                    << "; rotation not started";
        return true;
    }
    log::info() << "rotating " << playlist_.size() << " wallpaper(s)"
                << (config_.active() ? " from playlist \"" + config_.activePlaylist + "\""
                                     : std::string())
                << " every "
                << config_.rotationInterval() << "s across "
                << (config_.rotationOutputs().empty()
                        ? std::string("all outputs")
                        : std::to_string(config_.rotationOutputs().size()) +
                              " output(s)");
    // Apply a first pick immediately: waiting a whole interval before
    // anything changes makes a fresh --rotate look broken.
    tick();
    return true;
}

void Rotator::refresh(bool rearm) {
    loadHistory();
    playlist_.setIds(config_.rotationIds());
    if (config_.rotationInterval() <= 0 || playlist_.empty()) {
        if (timer_) {
            loop_.cancelTimer(timer_);
            timer_ = 0;
        }
        dueAtMs_ = 0;
        return;
    }
    if (!timer_ && current_.empty()) {
        tick();  // first pick of a rotation that was idle
    } else if (!timer_ || rearm) {
        arm();
    }
}

void Rotator::restart() {
    current_.clear();
    manager_.clearOverrides();
    start();
    if (current_.empty() && config_.active() && !playlist_.empty()) tick();
    if (current_.empty()) manager_.apply();
}

void Rotator::stop() {
    if (timer_) {
        loop_.cancelTimer(timer_);
        timer_ = 0;
    }
    dueAtMs_ = 0;
    current_.clear();
    manager_.clearOverrides();
    manager_.apply();
}

void Rotator::advance() {
    if (playlist_.empty()) return;
    tick();
}

void Rotator::arm() {
    // advance() can reach here with a timer still armed; dropping the id
    // without cancelling would leak the timerfd and fire a stray tick.
    if (timer_) {
        loop_.cancelTimer(timer_);
        timer_ = 0;
    }
    uint64_t ms = static_cast<uint64_t>(config_.rotationInterval()) * 1000;
    dueAtMs_ = nowMs() + ms;
    timer_ = loop_.addTimer(ms, [this] {
        timer_ = 0;  // one shot fired; tick re-arms
        tick();
    });
}

void Rotator::tick() {
    auto usable = [this](const std::string& c) { return manager_.usable(c); };
    std::string id =
        config_.rotationSequential()
            ? playlist_.pickInOrder(current_, usable)
            : playlist_.pick(current_, usable, config_.rotationRecencyBias());
    if (!id.empty()) {
        auto path = historyPath();
        if (!path.empty()) playlist_.saveHistory(path);
    }
    if (id.empty()) {
        log::warn() << "no usable wallpaper among " << playlist_.size()
                    << " rotation id(s) (checked against the library)";
    } else if (id != current_) {
        current_ = id;
        // Every rotating output shows the same pick. With no explicit output
        // list the override goes under "*" so hotplugged outputs join the
        // rotation without waiting for the next tick.
        if (config_.rotationOutputs().empty()) {
            manager_.setOverride("*", id);
        } else {
            for (const auto& name : config_.rotationOutputs())
                manager_.setOverride(name, id);
        }
        log::info() << "rotated to wallpaper " << id;
        manager_.apply();
    } else if (config_.randomizeOptions()) {
        // Only one usable wallpaper: relaunch it so a fresh random variant
        // (pose, mode) is drawn instead of the tick doing nothing.
        log::info() << "rotation relaunching " << id << " for a new variant";
        manager_.restartWallpaper(id);
    }
    // Re-arm even when the pick failed so a library that appears later (or a
    // reload that fixes the ids) resumes rotating on its own.
    if (config_.rotationInterval() > 0) arm();
}

std::filesystem::path Rotator::historyPath() const {
    if (config_.sourcePath.empty()) return {};
    return config_.sourcePath.parent_path() / "rotation-history.json";
}

void Rotator::loadHistory() {
    if (historyLoaded_) return;
    historyLoaded_ = true;
    auto path = historyPath();
    if (!path.empty() && playlist_.loadHistory(path))
        log::info() << "rotation history: " << playlist_.picks()
                    << " earlier pick(s)";
}

uint64_t Rotator::secondsRemaining() const {
    if (!timer_) return 0;
    uint64_t now = nowMs();
    return dueAtMs_ > now ? (dueAtMs_ - now + 999) / 1000 : 0;
}

}  // namespace canvas
