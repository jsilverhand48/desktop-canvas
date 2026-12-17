// Timed wallpaper rotation over the enabled wallpapers in config, or over
// the active playlist when one is selected.
//
// Every `interval` seconds an id is drawn from the rotation pool
// (Config::rotationIds: the active playlist's ids, else the "wallpapers"
// entries with enabled == true) and pushed
// into InstanceManager as a runtime override, which reconciles instances the
// same way an IPC "set" would. Config is never rewritten by a tick: the
// picks live only in the override map (see InstanceManager::setOverride), so
// stopping rotation restores whatever the user had assigned.
//
// Interval, outputs, recency bias and order come from the Config::rotation*()
// accessors, so an active playlist's own settings win over the global ones.
// Order "sequential" steps through the playlist in list order; otherwise
// the pick is random with recency weighting.
//
// Scope: all rotating outputs show the SAME pick. Config::rotationOutputs()
// narrows which outputs rotate at all; when it is empty the override is
// installed under "*" so every output, including ones hotplugged between
// ticks, follows the rotation.
//
// Enabled ids that are missing from the library, unsupported, or on the
// broken blacklist are skipped at pick time, so a stale entry costs one
// skipped candidate rather than a blank screen.
//
// Picks are weighted by recency (Config::rotationRecencyBias(), see
// source/Playlist.h): a wallpaper that has not shown in a while is more
// likely than one that just did. The pick history is kept in
// rotation-history.json next to the config file (Config::sourcePath), loaded
// on the first start()/refresh() and rewritten after every pick, so the
// weighting carries over daemon restarts. With no sourcePath it stays in
// memory only. When only one usable
// wallpaper is enabled and Config::randomizeOptions() is on, a tick relaunches
// it (InstanceManager::restartWallpaper) so a new random variant shows.
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

#include "source/Playlist.h"

namespace canvas {

class Config;
class EventLoop;
class InstanceManager;

class Rotator {
public:
    Rotator(EventLoop& loop, InstanceManager& manager, Config& config);
    ~Rotator();

    // Rebuilds the pool from config.rotationIds() and arms the timer when it
    // is non empty and config.rotationInterval() > 0. Call after the active
    // playlist changes: it picks from the new pool at once. Safe to call repeatedly
    // (after any change to enabled wallpapers, interval or outputs); each
    // call re-arms from now. Always returns true (kept for callers).
    bool start();

    // Rebuilds the pool after enabled wallpapers changed without forcing a
    // pick: a running rotation keeps its schedule (re-armed from now when
    // rearm is true, e.g. after an interval change); an idle one starts,
    // picking at once only if nothing has been picked yet; an empty pool or
    // interval 0 cancels the timer but leaves the current wallpaper up.
    void refresh(bool rearm = false);

    // Starts over after the pool's identity changed (the active playlist
    // was switched or cleared): drops the overrides and the current pick,
    // then start()s, so the screens move to the new pool at once and a
    // sequential playlist begins at its first id. A selected playlist with
    // interval 0 still shows one pick from it (no timer). When nothing is
    // picked the outputs fall back to their assignments.
    void restart();

    // Cancels the timer and drops the overrides, so outputs fall back to
    // their config assignments on the next apply().
    void stop();

    // Picks and applies immediately, then restarts the interval so a manual
    // advance does not land right before a scheduled tick.
    void advance();

    bool active() const { return timer_ != 0; }
    size_t size() const { return playlist_.size(); }
    const std::string& current() const { return current_; }
    // Seconds until the next tick; 0 when inactive.
    uint64_t secondsRemaining() const;

private:
    void arm();
    void tick();
    // Loads the pick history once, from historyPath().
    void loadHistory();
    std::filesystem::path historyPath() const;

    EventLoop& loop_;
    InstanceManager& manager_;
    Config& config_;
    Playlist playlist_;
    std::string current_;   // id most recently applied by a tick
    uint64_t timer_ = 0;    // EventLoop timer id, 0 = not armed
    uint64_t dueAtMs_ = 0;  // monotonic ms when the armed timer fires
    bool historyLoaded_ = false;
};

}  // namespace canvas
