// A list of wallpaper ids read from a plain text file.
//
// Format: one workshop id per line. Blank lines are skipped, "#" starts a
// comment (whole line or trailing), and surrounding whitespace is trimmed.
// A missing trailing newline on the last line is fine. Duplicate ids are
// collapsed so a repeated entry does not bias the random draw.
//
// The daemon's rotation pool now comes from config "wallpapers" (setIds);
// load() remains for importing a legacy ids file (Config::load, --playlist).
// A file is read, never written. Ids that
// are not present in the scanned library are kept here and filtered at pick
// time by the caller, so a typo in the file is visible as a skip rather
// than silently dropping the entry on load.
//
// Recency weighting: the playlist counts its picks and remembers, per id,
// the pick number at which it was last drawn. pick() weights each candidate
// by age^bias, where age is how many picks ago it was last shown (an id
// never drawn counts as older than every other), so a wallpaper that has
// not shown in a while is more likely than one that just did. bias 0 is a
// uniform draw; larger values favour long unseen wallpapers more strongly.
// The history survives restarts through loadHistory() / saveHistory().
//
// Sequential order: pickInOrder() walks the ids in list order instead,
// starting after `current` (or at the first id when current is not in the
// list) and wrapping, skipping ids the caller rejects. Used for playlists
// with "order": "sequential" (config/Config.h).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace canvas {

class Playlist {
public:
    // Replaces the contents with the ids parsed from path. Returns false if
    // the file cannot be opened; the previous contents are left untouched in
    // that case so a failed reload does not disarm a running rotation.
    bool load(const std::filesystem::path& path);

    void clear();
    // Replaces the contents with ids (duplicates collapsed, order kept);
    // used for the rotation pool built from config "wallpapers".
    void setIds(const std::vector<std::string>& ids);
    bool empty() const { return ids_.empty(); }
    size_t size() const { return ids_.size(); }
    const std::vector<std::string>& ids() const { return ids_; }
    const std::filesystem::path& path() const { return path_; }

    // Random id drawn from the entries accepted by `usable`, avoiding
    // `current` unless it is the only usable entry. Returns "" when nothing
    // is usable. `usable` lets the caller reject ids missing from the
    // library, unsupported types, and the broken blacklist. Each candidate
    // weighs age^bias (see the header comment); bias <= 0 is uniform. The
    // returned id is recorded as picked now.
    template <typename Predicate>
    std::string pick(const std::string& current, Predicate usable,
                     double bias = 0.0) {
        std::vector<const std::string*> pool;
        for (const auto& id : ids_)
            if (usable(id)) pool.push_back(&id);
        if (pool.empty()) return "";
        if (pool.size() > 1) {
            // Drop the running wallpaper so a rotation tick always visibly
            // changes something.
            std::erase_if(pool, [&](const std::string* p) {
                return *p == current;
            });
        }
        if (pool.empty()) return current;
        std::vector<double> weights;
        weights.reserve(pool.size());
        for (const auto* id : pool) weights.push_back(weight(*id, bias));
        std::discrete_distribution<size_t> dist(weights.begin(),
                                                weights.end());
        const std::string& chosen = *pool[dist(rng_)];
        markPicked(chosen);
        return chosen;
    }

    // Next usable id after `current` in list order, wrapping; `current`
    // itself only when it is the only usable id; "" when nothing is usable.
    // Recorded as picked like pick().
    template <typename Predicate>
    std::string pickInOrder(const std::string& current, Predicate usable) {
        if (ids_.empty()) return "";
        size_t start = 0;
        auto at = std::find(ids_.begin(), ids_.end(), current);
        if (at != ids_.end())
            start = static_cast<size_t>(at - ids_.begin()) + 1;
        for (size_t n = 0; n < ids_.size(); ++n) {
            const std::string& id = ids_[(start + n) % ids_.size()];
            if (usable(id)) {
                markPicked(id);
                return id;
            }
        }
        return "";
    }

    // Picks since the last time id was drawn (picks() + 1 when never).
    uint64_t age(const std::string& id) const;
    // Selection weight of id for a given bias: age^bias, 1 when bias <= 0.
    double weight(const std::string& id, double bias) const;
    // Records id as drawn by the current pick.
    void markPicked(const std::string& id);
    uint64_t picks() const { return picks_; }

    // Pick history as JSON ({"picks": n, "last": {"<id>": n}}). loadHistory
    // returns false and keeps the current history when the file is missing
    // or malformed; saveHistory writes atomically (temp file + rename).
    bool loadHistory(const std::filesystem::path& path);
    bool saveHistory(const std::filesystem::path& path) const;

private:
    std::vector<std::string> ids_;
    std::filesystem::path path_;
    uint64_t picks_ = 0;                        // picks made so far
    std::map<std::string, uint64_t> lastPicked_;  // id -> pick number
    std::mt19937 rng_{std::random_device{}()};
};

}  // namespace canvas
