// Implementation of Playlist declared in Playlist.h. See the header for the
// file format and the recency weighting.
#include "source/Playlist.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>

#include <nlohmann/json.hpp>

#include "core/Log.h"

namespace canvas {

namespace fs = std::filesystem;

namespace {

std::string trim(const std::string& s) {
    auto isSpace = [](unsigned char c) { return std::isspace(c) != 0; };
    auto begin = std::find_if_not(s.begin(), s.end(), isSpace);
    auto end = std::find_if_not(s.rbegin(), s.rend(), isSpace).base();
    return begin < end ? std::string(begin, end) : std::string();
}

}  // namespace

bool Playlist::load(const fs::path& path) {
    std::ifstream in(path);
    if (!in) {
        log::warn() << "playlist " << path << " cannot be read";
        return false;
    }
    std::vector<std::string> ids;
    std::string line;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        std::string id = trim(line);
        if (id.empty()) continue;
        if (std::find(ids.begin(), ids.end(), id) == ids.end())
            ids.push_back(id);
    }
    ids_ = std::move(ids);
    path_ = path;
    log::info() << "playlist " << path << ": " << ids_.size() << " id(s)";
    return true;
}

void Playlist::clear() {
    ids_.clear();
    path_.clear();
}

void Playlist::setIds(const std::vector<std::string>& ids) {
    ids_.clear();
    path_.clear();
    for (const auto& id : ids)
        if (!id.empty() && std::find(ids_.begin(), ids_.end(), id) == ids_.end())
            ids_.push_back(id);
}

uint64_t Playlist::age(const std::string& id) const {
    auto it = lastPicked_.find(id);
    if (it == lastPicked_.end() || it->second > picks_) return picks_ + 1;
    return picks_ - it->second;
}

double Playlist::weight(const std::string& id, double bias) const {
    if (bias <= 0.0) return 1.0;
    // age is at least 1 for every candidate except the running wallpaper,
    // which pick() only returns when it is the sole usable entry.
    double a = static_cast<double>(std::max<uint64_t>(age(id), 1));
    double w = std::pow(a, bias);
    return std::isfinite(w) ? w : std::numeric_limits<double>::max();
}

void Playlist::markPicked(const std::string& id) {
    lastPicked_[id] = ++picks_;
}

bool Playlist::loadHistory(const fs::path& path) {
    std::ifstream in(path);
    if (!in) return false;
    auto j = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object() ||
        !j.value("picks", nlohmann::json()).is_number_unsigned()) {
        log::warn() << "rotation history " << path << " is malformed, ignored";
        return false;
    }
    std::map<std::string, uint64_t> last;
    uint64_t picks = j["picks"].get<uint64_t>();
    if (j.contains("last") && j["last"].is_object())
        for (const auto& [id, n] : j["last"].items())
            if (n.is_number_unsigned() && n.get<uint64_t>() <= picks)
                last[id] = n.get<uint64_t>();
    picks_ = picks;
    lastPicked_ = std::move(last);
    return true;
}

bool Playlist::saveHistory(const fs::path& path) const {
    nlohmann::json j = {{"picks", picks_}, {"last", lastPicked_}};
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    fs::path tmp = path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp);
        if (!out) return false;
        out << j.dump(2) << "\n";
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        log::warn() << "rotation history save failed: " << ec.message();
        return false;
    }
    return true;
}

}  // namespace canvas
