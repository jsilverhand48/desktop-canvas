// Implementation of Config declared in Config.h. See the header for the
// JSON schema and precedence rules.
#include "config/Config.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>

#include <nlohmann/json.hpp>

#include "core/Log.h"
#include "source/Playlist.h"

namespace canvas {

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

// Property values are kept as text (the scene helper takes text);
// accept numbers and booleans written by hand too.
std::string scalarText(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_boolean()) return v.get<bool>() ? "true" : "false";
    if (v.is_number_integer()) return std::to_string(v.get<long long>());
    if (v.is_number()) return v.dump();
    return "";
}

}  // namespace

fs::path Config::expandUser(const std::string& raw) {
    if (raw.empty()) return {};
    if (raw[0] != '~') return raw;
    if (raw.size() > 1 && raw[1] != '/') return raw;  // ~user is not supported
    const char* home = std::getenv("HOME");
    if (!home || !*home) return raw;
    return fs::path(home) / (raw.size() > 1 ? raw.substr(2) : "");
}

fs::path Config::defaultPath() {
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    fs::path base;
    if (xdg && *xdg) {
        base = xdg;
    } else {
        const char* home = std::getenv("HOME");
        base = fs::path(home ? home : ".") / ".config";
    }
    return base / "desktop-canvas" / "config.json";
}

Config Config::load(const fs::path& path) {
    Config cfg;
    cfg.sourcePath = path;
    std::ifstream in(path);
    if (!in) return cfg;

    json j = json::parse(in, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded() || !j.is_object()) {
        log::warn() << "config " << path << " is malformed, using defaults";
        return cfg;
    }
    for (const auto& r : j.value("content_roots", json::array()))
        if (r.is_string()) cfg.contentRoots.emplace_back(r.get<std::string>());
    if (j.contains("assignments") && j["assignments"].is_object())
        for (const auto& [k, v] : j["assignments"].items())
            if (v.is_string()) cfg.assignments[k] = v.get<std::string>();
    cfg.fps = j.value("fps", cfg.fps);
    cfg.scaling = j.value("scaling", cfg.scaling);
    cfg.layer = j.value("layer", cfg.layer);
    if (j.contains("audio") && j["audio"].is_object()) {
        cfg.audioMuted = j["audio"].value("muted", cfg.audioMuted);
        cfg.audioVolume = j["audio"].value("volume", cfg.audioVolume);
        cfg.audioProcessing = j["audio"].value("processing", cfg.audioProcessing);
        cfg.audioAutoMute = j["audio"].value("auto_mute", cfg.audioAutoMute);
        cfg.audioMedia = j["audio"].value("media", cfg.audioMedia);
    }
    if (j.contains("scene") && j["scene"].is_object()) {
        // Removed with linux-wallpaperengine (plan phase P9).
        if (j["scene"].value("engine", "") == "lwe")
            cfg.migrationNotes.push_back("scene.engine \"lwe\" is gone: scenes use the native renderer");
        if (!j["scene"].value("engine_path", "").empty())
            cfg.migrationNotes.push_back("scene.engine_path is no longer used (linux-wallpaperengine was removed)");
        cfg.sceneAssetsDir = j["scene"].value("assets_dir", "");
        cfg.sceneDisableMouse =
            j["scene"].value("disable_mouse", cfg.sceneDisableMouse);
        cfg.sceneRandomizeOptions = j["scene"].value(
            "randomize_options", cfg.sceneRandomizeOptions);
        cfg.sceneIncludeNsfwOptions = j["scene"].value(
            "include_nsfw_options", cfg.sceneIncludeNsfwOptions);
    }
    if (j.contains("web") && j["web"].is_object())
        cfg.webEnabled = j["web"].value("enabled", cfg.webEnabled);
    if (j.contains("fullscreen_pause") && j["fullscreen_pause"].is_object()) {
        const auto& f = j["fullscreen_pause"];
        cfg.fullscreenPauseEnabled = f.value("enabled", cfg.fullscreenPauseEnabled);
        cfg.fullscreenPauseOnlyActive =
            f.value("only_active", cfg.fullscreenPauseOnlyActive);
        for (const auto& id : f.value("ignore_app_ids", json::array()))
            if (id.is_string() && !id.get<std::string>().empty())
                cfg.fullscreenIgnoreAppIds.push_back(id.get<std::string>());
    }
    if (j.contains("kde_bridge") && j["kde_bridge"].is_boolean())
        cfg.kdeBridge = j["kde_bridge"].get<bool>();
    if (j.contains("spans") && j["spans"].is_array()) {
        std::vector<std::vector<std::string>> spans;
        for (const auto& span : j["spans"]) {
            if (!span.is_array()) continue;
            std::vector<std::string> outputs;
            for (const auto& o : span)
                if (o.is_string()) outputs.push_back(o.get<std::string>());
            spans.push_back(std::move(outputs));
        }
        // Keep the valid prefix of entries: drop any entry that would make
        // the set invalid.
        for (auto& span : spans) {
            auto candidate = cfg.spans;
            candidate.push_back(span);
            if (validSpans(candidate)) cfg.spans = std::move(candidate);
        }
    }
    for (const auto& b : j.value("broken", json::array()))
        if (b.is_string()) cfg.broken.push_back(b.get<std::string>());
    fs::path legacyPlaylist;
    if (j.contains("playlist") && j["playlist"].is_object()) {
        const auto& p = j["playlist"];
        legacyPlaylist = expandUser(p.value("file", std::string()));
        cfg.playlistInterval = p.value("interval", cfg.playlistInterval);
        for (const auto& o : p.value("outputs", json::array()))
            if (o.is_string()) cfg.playlistOutputs.push_back(o.get<std::string>());
        if (p.contains("recency_bias") && p["recency_bias"].is_number())
            cfg.playlistRecencyBias = std::clamp(
                p["recency_bias"].get<double>(), 0.0, kMaxRecencyBias);
    }
    if (j.contains("wallpapers") && j["wallpapers"].is_object()) {
        for (const auto& [id, w] : j["wallpapers"].items()) {
            if (!w.is_object()) continue;
            WallpaperSettings s;
            s.enabled = w.value("enabled", false);
            if (w.contains("properties") && w["properties"].is_object())
                for (const auto& [name, v] : w["properties"].items())
                    s.properties[name] = scalarText(v);
            if (w.contains("allowed") && w["allowed"].is_object())
                for (const auto& [name, values] : w["allowed"].items()) {
                    if (!values.is_array()) continue;
                    auto& list = s.allowed[name];
                    for (const auto& v : values) list.push_back(scalarText(v));
                }
            if (w.value("engine", "") == "lwe")
                cfg.migrationNotes.push_back("wallpaper " + id + ": engine \"lwe\" is gone, it uses the native renderer");
            cfg.wallpapers[id] = std::move(s);
        }
    }
    if (j.contains("playlists") && j["playlists"].is_object()) {
        for (const auto& [name, pj] : j["playlists"].items()) {
            if (!pj.is_object() || !validPlaylistName(name)) continue;
            PlaylistSettings pl;
            std::set<std::string> seen;
            if (pj.contains("ids") && pj["ids"].is_array())
                for (const auto& id : pj["ids"])
                    if (id.is_string() && seen.insert(id.get<std::string>()).second)
                        pl.ids.push_back(id.get<std::string>());
            if (pj.value("order", "") == "sequential") pl.order = "sequential";
            if (pj.contains("interval") && pj["interval"].is_number_integer())
                pl.interval = std::max(0, pj["interval"].get<int>());
            if (pj.contains("outputs") && pj["outputs"].is_array()) {
                pl.outputs.emplace();
                for (const auto& o : pj["outputs"])
                    if (o.is_string()) pl.outputs->push_back(o.get<std::string>());
            }
            if (pj.contains("recency_bias") && pj["recency_bias"].is_number())
                pl.recencyBias = std::clamp(pj["recency_bias"].get<double>(),
                                            0.0, kMaxRecencyBias);
            if (pj.contains("randomize_options") &&
                pj["randomize_options"].is_boolean())
                pl.randomizeOptions = pj["randomize_options"].get<bool>();
            cfg.playlists[name] = std::move(pl);
        }
    }
    cfg.activePlaylist = j.value("active_playlist", std::string());
    if (!cfg.playlists.count(cfg.activePlaylist)) cfg.activePlaylist.clear();
    if (j.contains("ui") && j["ui"].is_object()) {
        cfg.uiEnabled = j["ui"].value("enabled", cfg.uiEnabled);
        cfg.uiPort = j["ui"].value("port", cfg.uiPort);
        cfg.uiBlurMature = j["ui"].value("blur_mature", cfg.uiBlurMature);
    }

    // One time import of the legacy external ids list. Only when nothing is
    // enabled yet, so a later save (which drops "file") cannot re-import.
    if (!legacyPlaylist.empty() && cfg.enabledIds().empty()) {
        Playlist legacy;
        if (legacy.load(legacyPlaylist)) {
            for (const auto& id : legacy.ids())
                cfg.wallpapers[id].enabled = true;
            cfg.importedPlaylistFrom = legacyPlaylist;
            log::info() << "imported " << legacy.size() << " id(s) from "
                        << legacyPlaylist << " into config wallpapers";
        }
    }
    return cfg;
}

bool Config::validSpans(const std::vector<std::vector<std::string>>& spans,
                        std::string* error) {
    std::set<std::string> seen;
    for (const auto& span : spans) {
        std::set<std::string> mine;
        for (const auto& output : span) {
            if (output.empty()) {
                if (error) *error = "span outputs must be non empty names";
                return false;
            }
            if (!mine.insert(output).second) {
                if (error) *error = "output " + output + " repeats in a span";
                return false;
            }
            if (!seen.insert(output).second) {
                if (error) *error = "output " + output + " is in two spans";
                return false;
            }
        }
        if (mine.size() < 2) {
            if (error) *error = "a span needs at least two outputs";
            return false;
        }
    }
    return true;
}

std::vector<std::string> Config::enabledIds() const {
    std::vector<std::string> ids;
    for (const auto& [id, w] : wallpapers)  // map order: sorted
        if (w.enabled) ids.push_back(id);
    return ids;
}

bool Config::validPlaylistName(const std::string& name) {
    if (name.empty() || name.size() > kMaxPlaylistName) return false;
    bool visible = false;
    for (unsigned char c : name) {
        if (c < 0x20 || c == 0x7f) return false;
        if (c != ' ') visible = true;
    }
    return visible;
}

const Config::PlaylistSettings* Config::active() const {
    if (activePlaylist.empty()) return nullptr;
    auto it = playlists.find(activePlaylist);
    return it == playlists.end() ? nullptr : &it->second;
}

std::vector<std::string> Config::rotationIds() const {
    if (const auto* p = active()) return p->ids;
    return enabledIds();
}

int Config::rotationInterval() const {
    const auto* p = active();
    return p && p->interval ? *p->interval : playlistInterval;
}

const std::vector<std::string>& Config::rotationOutputs() const {
    const auto* p = active();
    return p && p->outputs ? *p->outputs : playlistOutputs;
}

double Config::rotationRecencyBias() const {
    const auto* p = active();
    return p && p->recencyBias ? *p->recencyBias : playlistRecencyBias;
}

bool Config::rotationSequential() const {
    const auto* p = active();
    return p && p->order == "sequential";
}

bool Config::randomizeOptions() const {
    const auto* p = active();
    return p && p->randomizeOptions ? *p->randomizeOptions
                                    : sceneRandomizeOptions;
}

bool Config::save(const fs::path& path) const {
    json j;
    j["content_roots"] = json::array();
    for (const auto& r : contentRoots) j["content_roots"].push_back(r.string());
    j["assignments"] = assignments;
    j["fps"] = fps;
    j["scaling"] = scaling;
    j["layer"] = layer;
    j["audio"] = {{"muted", audioMuted}, {"volume", audioVolume}, {"processing", audioProcessing},
                  {"auto_mute", audioAutoMute}, {"media", audioMedia}};
    j["scene"] = {{"assets_dir", sceneAssetsDir},
                  {"disable_mouse", sceneDisableMouse},
                  {"randomize_options", sceneRandomizeOptions},
                  {"include_nsfw_options", sceneIncludeNsfwOptions}};
    j["web"] = {{"enabled", webEnabled}};
    j["fullscreen_pause"] = {{"enabled", fullscreenPauseEnabled},
                             {"only_active", fullscreenPauseOnlyActive},
                             {"ignore_app_ids", fullscreenIgnoreAppIds}};
    j["kde_bridge"] = kdeBridge;
    j["spans"] = spans;
    j["broken"] = broken;
    j["playlist"] = {{"interval", playlistInterval},
                     {"outputs", playlistOutputs},
                     {"recency_bias", playlistRecencyBias}};
    j["wallpapers"] = json::object();
    for (const auto& [id, w] : wallpapers) {
        // Untouched entries (not enabled, nothing pinned or restricted) are
        // not worth persisting; dropping them keeps the file readable.
        if (!w.enabled && w.properties.empty() && w.allowed.empty()) continue;
        j["wallpapers"][id] = {{"enabled", w.enabled},
                               {"properties", w.properties},
                               {"allowed", w.allowed}};
    }
    j["playlists"] = json::object();
    for (const auto& [name, p] : playlists) {
        json pj = {{"ids", p.ids}, {"order", p.order}};
        if (p.interval) pj["interval"] = *p.interval;
        if (p.outputs) pj["outputs"] = *p.outputs;
        if (p.recencyBias) pj["recency_bias"] = *p.recencyBias;
        if (p.randomizeOptions) pj["randomize_options"] = *p.randomizeOptions;
        j["playlists"][name] = std::move(pj);
    }
    j["active_playlist"] = activePlaylist;
    j["ui"] = {{"enabled", uiEnabled},
               {"port", uiPort},
               {"blur_mature", uiBlurMature}};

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
        log::warn() << "config save failed: " << ec.message();
        return false;
    }
    return true;
}

std::string Config::wallpaperFor(const std::string& output) const {
    auto it = assignments.find(output);
    if (it != assignments.end()) return it->second;
    it = assignments.find("*");
    if (it != assignments.end()) return it->second;
    return "";
}

}  // namespace canvas
