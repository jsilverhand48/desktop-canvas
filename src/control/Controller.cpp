// Implementation of Controller declared in Controller.h. See the header for
// which live effect each change triggers.
#include "control/Controller.h"

#include <algorithm>
#include <set>

#include "audio/AudioPolicy.h"
#include "config/Config.h"
#include "core/EventLoop.h"
#include "core/Log.h"
#include "display/Platform.h"
#include "render/InstanceManager.h"
#include "render/Rotator.h"
#include "source/Playlist.h"
#include "source/SceneOptions.h"

namespace canvas {

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

const std::set<std::string> kScalings = {"fill", "fit", "stretch", "default"};
const std::set<std::string> kLayers = {"background", "bottom"};
const std::set<std::string> kActions = {"next",   "pause",  "resume",
                                        "mute",   "unmute", "reload",
                                        "restart"};

bool hasPreview(const WallpaperInfo& info) {
    if (info.preview.empty()) return false;
    std::error_code ec;
    return fs::is_regular_file(info.dir / info.preview, ec);
}

json itemJson(const WallpaperInfo& info, const Config& config,
              bool broken) {
    auto ws = config.wallpapers.find(info.id);
    bool enabled = ws != config.wallpapers.end() && ws->second.enabled;
    bool customized = ws != config.wallpapers.end() &&
                      (!ws->second.properties.empty() ||
                       !ws->second.allowed.empty());
    return {{"id", info.id},
            {"title", info.title},
            {"type", toString(info.type)},
            {"reason", info.unsupportedReason},
            {"preset", info.dependency},  // base wallpaper id, "" when not a preset
            {"rating", info.contentRating},
            {"tags", info.tags},
            {"preview", hasPreview(info)},
            {"enabled", enabled},
            {"customized", customized},
            {"broken", broken}};
}

// Reads a string list from j[key] when present; false on a wrong type.
bool stringList(const json& j, const char* key,
                std::vector<std::string>& out, std::string& error) {
    if (!j.contains(key)) return true;
    if (!j[key].is_array()) {
        error = std::string(key) + " must be a list";
        return false;
    }
    out.clear();
    for (const auto& v : j[key]) {
        if (!v.is_string()) {
            error = std::string(key) + " entries must be strings";
            return false;
        }
        out.push_back(v.get<std::string>());
    }
    return true;
}

// Property values arrive from the UI as strings, numbers or booleans; keep
// them as text, the form the scene helper takes.
bool valueText(const json& v, std::string& out) {
    if (v.is_string()) out = v.get<std::string>();
    else if (v.is_boolean()) out = v.get<bool>() ? "true" : "false";
    else if (v.is_number_integer()) out = std::to_string(v.get<long long>());
    else if (v.is_number()) out = v.dump();
    else return false;
    return true;
}

}  // namespace

Controller::Controller(EventLoop& loop, Platform* platform,
                       InstanceManager& manager, Rotator& rotator,
                       AudioPolicy& audio, Config& config)
    : loop_(loop),
      platform_(platform),
      manager_(manager),
      rotator_(rotator),
      audio_(audio),
      config_(config) {}

bool Controller::save(std::string& error) {
    if (config_.save(config_.sourcePath)) return true;
    error = "could not write " + config_.sourcePath.string();
    return false;
}

json Controller::status() const {
    json outputs = json::array();
    auto running = manager_.running();
    if (platform_) {
        for (const auto& o : platform_->outputs()) {
            std::string id = running.count(o.name) ? running[o.name] : "";
            const WallpaperInfo* info = id.empty() ? nullptr : manager_.find(id);
            outputs.push_back({{"name", o.name},
                               {"width", o.width},
                               {"height", o.height},
                               {"x", o.x},
                               {"y", o.y},
                               {"id", id},
                               {"title", info ? info->title : ""},
                               {"assigned", config_.wallpaperFor(o.name)},
                               {"covered",
                                manager_.coveredOutputs().count(o.name) > 0}});
        }
    }
    return {{"outputs", outputs},
            {"running", running},
            {"muted", config_.audioMuted},
            {"paused", paused_},
            {"rotation",
             {{"active", rotator_.active()},
              {"interval", config_.rotationInterval()},
              {"outputs", config_.rotationOutputs()},
              {"enabled", config_.enabledIds().size()},
              {"playlist", config_.activePlaylist},
              {"pool", config_.rotationIds().size()},
              {"order", config_.rotationSequential() ? "sequential"
                                                     : "random"},
              {"current", rotator_.current()},
              {"next_in", rotator_.secondsRemaining()}}},
            {"library_revision", manager_.libraryRevision()},
            {"library_size", manager_.items().size()},
            {"ui", uiUrl_}};
}

json Controller::library() const {
    json items = json::array();
    for (const auto& info : manager_.items()) {
        bool broken = std::find(config_.broken.begin(), config_.broken.end(),
                                info.id) != config_.broken.end();
        items.push_back(itemJson(info, config_, broken));
    }
    return items;
}

json Controller::settings() const {
    json roots = json::array();
    for (const auto& r : config_.contentRoots) roots.push_back(r.string());
    return {{"fps", config_.fps},
            {"scaling", config_.scaling},
            {"layer", config_.layer},
            {"audio",
             {{"muted", config_.audioMuted}, {"volume", config_.audioVolume},
              {"processing", config_.audioProcessing}, {"auto_mute", config_.audioAutoMute},
              {"media", config_.audioMedia}}},
            {"scene",
             {{"native_available", !manager_.sceneHelperPath().empty()},
              {"assets_dir", config_.sceneAssetsDir},
              {"disable_mouse", config_.sceneDisableMouse},
              {"randomize_options", config_.sceneRandomizeOptions},
              {"include_nsfw_options", config_.sceneIncludeNsfwOptions}}},
            {"web", {{"enabled", config_.webEnabled}}},
            {"fullscreen_pause",
             {{"enabled", config_.fullscreenPauseEnabled},
              {"only_active", config_.fullscreenPauseOnlyActive},
              {"ignore_app_ids", config_.fullscreenIgnoreAppIds}}},
            {"kde_bridge", config_.kdeBridge},
            {"spans", config_.spans},
            {"content_roots", roots},
            {"assignments", config_.assignments},
            {"playlist",
             {{"interval", config_.playlistInterval},
              {"outputs", config_.playlistOutputs},
              {"recency_bias", config_.playlistRecencyBias}}},
            {"ui",
             {{"enabled", config_.uiEnabled},
              {"port", config_.uiPort},
              {"blur_mature", config_.uiBlurMature}}},
            {"broken", config_.broken}};
}

bool Controller::updateSettings(const json& patch, std::string& error,
                                std::vector<std::string>& notes) {
    if (!patch.is_object()) {
        error = "settings must be an object";
        return false;
    }
    // Validate and stage into a copy first so a bad field changes nothing.
    Config next = config_;
    bool restart = false, rescan = false, rotation = false, rearm = false;
    bool volumeChanged = false;
    bool coverage = false;
    std::vector<std::string> unbroken;
    std::map<std::string, std::string> assignmentChanges;  // "" = remove
    try {
        if (patch.contains("fps")) {
            int fps = patch["fps"].get<int>();
            if (fps < 1 || fps > 240) {
                error = "fps must be 1..240";
                return false;
            }
            restart |= fps != next.fps;
            next.fps = fps;
        }
        if (patch.contains("scaling")) {
            auto s = patch["scaling"].get<std::string>();
            if (!kScalings.count(s)) {
                error = "scaling must be fill, fit, stretch or default";
                return false;
            }
            restart |= s != next.scaling;
            next.scaling = s;
        }
        if (patch.contains("layer")) {
            auto l = patch["layer"].get<std::string>();
            if (!kLayers.count(l)) {
                error = "layer must be background or bottom";
                return false;
            }
            restart |= l != next.layer;
            next.layer = l;
        }
        if (patch.contains("audio")) {
            const auto& a = patch["audio"];
            if (a.contains("volume")) {
                int v = a["volume"].get<int>();
                if (v < 0 || v > 100) {
                    error = "volume must be 0..100";
                    return false;
                }
                // Applied live after the commit (InstanceManager::setVolume
                // restarts only backends that cannot change it live).
                volumeChanged = v != next.audioVolume;
                next.audioVolume = v;
            }
            if (a.contains("muted")) next.audioMuted = a["muted"].get<bool>();
            if (a.contains("processing")) next.audioProcessing = a["processing"].get<bool>();
            if (a.contains("auto_mute")) next.audioAutoMute = a["auto_mute"].get<bool>();
            if (a.contains("media")) next.audioMedia = a["media"].get<bool>();
        }
        if (patch.contains("scene")) {
            const auto& s = patch["scene"];
            auto text = [&](const char* key, std::string& field) {
                if (!s.contains(key)) return;
                auto v = s[key].get<std::string>();
                restart |= v != field;
                field = v;
            };
            if (s.contains("assets_dir")) {
                auto v = s["assets_dir"].get<std::string>();
                rescan |= v != next.sceneAssetsDir;
                next.sceneAssetsDir = v;
            }
            if (s.contains("disable_mouse")) {
                bool v = s["disable_mouse"].get<bool>();
                restart |= v != next.sceneDisableMouse;
                next.sceneDisableMouse = v;
            }
            if (s.contains("randomize_options"))
                next.sceneRandomizeOptions = s["randomize_options"].get<bool>();
            if (s.contains("include_nsfw_options"))
                next.sceneIncludeNsfwOptions =
                    s["include_nsfw_options"].get<bool>();
        }
        if (patch.contains("fullscreen_pause")) {
            const auto& f = patch["fullscreen_pause"];
            if (!f.is_object()) {
                error = "fullscreen_pause must be an object";
                return false;
            }
            if (f.contains("enabled"))
                next.fullscreenPauseEnabled = f["enabled"].get<bool>();
            if (f.contains("only_active"))
                next.fullscreenPauseOnlyActive = f["only_active"].get<bool>();
            std::vector<std::string> ignore = next.fullscreenIgnoreAppIds;
            if (!stringList(f, "ignore_app_ids", ignore, error)) return false;
            std::erase(ignore, std::string());
            next.fullscreenIgnoreAppIds = ignore;
            coverage = true;
        }
        if (patch.contains("kde_bridge")) {
            bool v = patch["kde_bridge"].get<bool>();
            if (v != next.kdeBridge)
                notes.push_back("the KDE bridge setting takes effect after "
                                "the daemon restarts");
            next.kdeBridge = v;
        }
        if (patch.contains("spans")) {
            const auto& s = patch["spans"];
            if (!s.is_array()) {
                error = "spans must be a list of output lists";
                return false;
            }
            std::vector<std::vector<std::string>> spans;
            for (const auto& span : s) {
                if (!span.is_array()) {
                    error = "each span must be a list of output names";
                    return false;
                }
                std::vector<std::string> outputs;
                for (const auto& o : span) {
                    if (!o.is_string()) {
                        error = "span outputs must be strings";
                        return false;
                    }
                    outputs.push_back(o.get<std::string>());
                }
                spans.push_back(std::move(outputs));
            }
            if (!Config::validSpans(spans, &error)) return false;
            restart |= spans != next.spans;
            next.spans = std::move(spans);
        }
        if (patch.contains("web") && patch["web"].contains("enabled")) {
            bool v = patch["web"]["enabled"].get<bool>();
            restart |= v != next.webEnabled;
            next.webEnabled = v;
        }
        if (patch.contains("content_roots")) {
            std::vector<std::string> roots;
            if (!stringList(patch, "content_roots", roots, error)) return false;
            next.contentRoots.clear();
            for (const auto& r : roots)
                if (!r.empty()) next.contentRoots.push_back(Config::expandUser(r));
            rescan = true;
        }
        if (patch.contains("assignments")) {
            if (!patch["assignments"].is_object()) {
                error = "assignments must be an object";
                return false;
            }
            std::map<std::string, std::string> wanted;
            for (const auto& [output, id] : patch["assignments"].items())
                if (id.is_string() && !id.get<std::string>().empty())
                    wanted[output] = id.get<std::string>();
            for (const auto& [output, id] : wanted) {
                auto it = next.assignments.find(output);
                if (it == next.assignments.end() || it->second != id) {
                    const WallpaperInfo* info = manager_.find(id);
                    if (!info || info->type == WallpaperType::Unsupported) {
                        error = "wallpaper " + id + " is not usable";
                        return false;
                    }
                    assignmentChanges[output] = id;
                }
            }
            for (const auto& [output, id] : next.assignments)
                if (!wanted.count(output)) assignmentChanges[output] = "";
        }
        if (patch.contains("playlist")) {
            const auto& p = patch["playlist"];
            if (p.contains("interval")) {
                int i = p["interval"].get<int>();
                if (i < 0) {
                    error = "interval must be >= 0";
                    return false;
                }
                // Always refresh: "rotate 300" with an unchanged interval
                // must still (re)start an idle rotation.
                rotation = true;
                rearm = true;
                next.playlistInterval = i;
            }
            if (p.contains("outputs")) {
                if (!stringList(p, "outputs", next.playlistOutputs, error))
                    return false;
                rotation = true;
            }
            if (p.contains("recency_bias")) {
                // Read at each pick, so no rotation refresh is needed.
                double b = p["recency_bias"].get<double>();
                if (!(b >= 0.0 && b <= Config::kMaxRecencyBias)) {
                    error = "recency_bias must be 0..5";
                    return false;
                }
                next.playlistRecencyBias = b;
            }
        }
        if (patch.contains("ui")) {
            const auto& u = patch["ui"];
            if (u.contains("port")) {
                int port = u["port"].get<int>();
                if (port < 1024 || port > 65535) {
                    error = "port must be 1024..65535";
                    return false;
                }
                if (port != next.uiPort)
                    notes.push_back("the new UI port is used after the "
                                    "daemon restarts");
                next.uiPort = port;
            }
            if (u.contains("enabled")) {
                bool v = u["enabled"].get<bool>();
                if (v != next.uiEnabled)
                    notes.push_back("turning the UI on or off takes effect "
                                    "after the daemon restarts");
                next.uiEnabled = v;
            }
            if (u.contains("blur_mature"))
                next.uiBlurMature = u["blur_mature"].get<bool>();
        }
        if (patch.contains("broken")) {
            std::vector<std::string> keep;
            if (!stringList(patch, "broken", keep, error)) return false;
            for (const auto& id : next.broken)
                if (std::find(keep.begin(), keep.end(), id) == keep.end())
                    unbroken.push_back(id);
            // Only removal is supported; the daemon adds entries itself.
        }
    } catch (const json::exception&) {
        error = "a setting has the wrong type";
        return false;
    }

    // Commit. Mute, broken and assignments go through InstanceManager,
    // which persists them itself, so apply the rest first.
    bool mutedChanged = next.audioMuted != config_.audioMuted;
    bool newMuted = next.audioMuted;
    next.audioMuted = config_.audioMuted;
    next.broken = config_.broken;
    next.assignments = config_.assignments;
    config_ = next;
    if (!save(error)) return false;

    if (volumeChanged) manager_.setVolume(config_.audioVolume);
    manager_.setAudioProcessing(config_.audioProcessing);
    manager_.setAutoMute(config_.audioAutoMute);
    manager_.setMediaEnabled(config_.audioMedia);
    if (mutedChanged) manager_.setMuted(newMuted);
    if (coverage) manager_.refreshCoverage();
    for (const auto& id : unbroken) manager_.clearBroken(id);
    for (const auto& [output, id] : assignmentChanges) {
        std::string e;
        if (!manager_.setAssignment(output, id, e))
            log::warn() << "assignment " << output << ": " << e;
    }
    if (rescan) manager_.rescan();
    if (restart || rescan) manager_.restartAll();
    if (rotation) {
        if (config_.rotationInterval() <= 0) {
            rotator_.stop();
        } else {
            rotator_.refresh(rearm);
        }
    }
    return true;
}

bool Controller::wallpaper(const std::string& id, json& out,
                           std::string& error) const {
    const WallpaperInfo* info = manager_.find(id);
    if (!info) {
        error = "unknown wallpaper id " + id;
        return false;
    }
    bool broken = std::find(config_.broken.begin(), config_.broken.end(),
                            id) != config_.broken.end();
    out = itemJson(*info, config_, broken);
    json props = json::array();
    auto ws = config_.wallpapers.find(id);
    // Scene and web wallpapers declare user properties the same way
    // (project.json general.properties).
    if (info->type == WallpaperType::Scene || info->type == WallpaperType::Web) {
        // A preset shows its base's properties, with the preset's values
        // as the defaults; the user's pins still win.
        std::map<std::string, std::string> pins = info->presetValues;
        if (ws != config_.wallpapers.end())
            for (const auto& [name, value] : ws->second.properties) pins[name] = value;
        auto declared = readUserProperties(info->payloadDir());
        for (auto& p : declared)
            if (auto v = info->presetValues.find(p.name); v != info->presetValues.end())
                p.value = v->second;
        for (const auto& p : declared) {
            json options = json::array();
            for (const auto& o : p.options)
                options.push_back({{"label", o.label},
                                   {"value", o.value},
                                   {"nsfw", isNsfwOption(o)}});
            // "shown": the property's display condition against the pinned
            // values (defaults otherwise); the UI hides it when false.
            json prop = {{"name", p.name},
                         {"type", p.type},
                         {"text", p.text},
                         {"value", p.value},
                         {"order", p.order},
                         {"options", options},
                         {"condition", p.condition},
                         {"shown", scene::evaluateCondition(p.condition, declared, pins)}};
            if (p.hasRange) {
                prop["min"] = p.min;
                prop["max"] = p.max;
                prop["step"] = p.step;
            }
            props.push_back(prop);
        }
    }
    out["properties"] = props;
    out["pinned"] = ws != config_.wallpapers.end()
                        ? json(ws->second.properties)
                        : json::object();
    out["allowed"] = ws != config_.wallpapers.end()
                         ? json(ws->second.allowed)
                         : json::object();
    std::vector<std::string> showingOn;
    for (const auto& [output, running] : manager_.running())
        if (running == id) showingOn.push_back(output);
    out["showing_on"] = showingOn;
    return true;
}

bool Controller::updateWallpaper(const std::string& id, const json& patch,
                                 std::string& error) {
    if (!manager_.find(id)) {
        error = "unknown wallpaper id " + id;
        return false;
    }
    if (!patch.is_object()) {
        error = "wallpaper settings must be an object";
        return false;
    }
    Config::WallpaperSettings next = config_.wallpapers[id];
    bool enabledChanged = false;
    try {
        if (patch.contains("enabled")) {
            bool v = patch["enabled"].get<bool>();
            enabledChanged = v != next.enabled;
            next.enabled = v;
        }
        if (patch.contains("properties")) {
            if (!patch["properties"].is_object()) {
                error = "properties must be an object";
                return false;
            }
            next.properties.clear();
            for (const auto& [name, v] : patch["properties"].items()) {
                std::string text;
                if (!valueText(v, text)) {
                    error = "property " + name + " has an unsupported value";
                    return false;
                }
                next.properties[name] = text;
            }
        }
        if (patch.contains("allowed")) {
            if (!patch["allowed"].is_object()) {
                error = "allowed must be an object";
                return false;
            }
            next.allowed.clear();
            for (const auto& [name, values] : patch["allowed"].items()) {
                std::vector<std::string> list;
                if (!values.is_array()) {
                    error = "allowed." + name + " must be a list";
                    return false;
                }
                for (const auto& v : values) {
                    std::string text;
                    if (valueText(v, text)) list.push_back(text);
                }
                if (!list.empty()) next.allowed[name] = list;
            }
        }
    } catch (const json::exception&) {
        error = "a wallpaper setting has the wrong type";
        return false;
    }
    config_.wallpapers[id] = next;
    if (!save(error)) return false;
    if (enabledChanged) rotator_.refresh();
    if (patch.value("apply", false)) manager_.restartWallpaper(id);
    return true;
}

bool Controller::setEnabled(const std::vector<std::string>& ids,
                            bool enabled, std::string& error) {
    for (const auto& id : ids)
        if (!id.empty()) config_.wallpapers[id].enabled = enabled;
    if (!save(error)) return false;
    rotator_.refresh();
    return true;
}

json Controller::playlists() const {
    json items = json::array();
    for (const auto& [name, p] : config_.playlists) {
        json item = {{"name", name},
                     {"ids", p.ids},
                     {"count", p.ids.size()},
                     {"order", p.order},
                     {"interval", nullptr},
                     {"outputs", nullptr},
                     {"recency_bias", nullptr},
                     {"randomize_options", nullptr}};
        if (p.interval) item["interval"] = *p.interval;
        if (p.outputs) item["outputs"] = *p.outputs;
        if (p.recencyBias) item["recency_bias"] = *p.recencyBias;
        if (p.randomizeOptions) item["randomize_options"] = *p.randomizeOptions;
        items.push_back(std::move(item));
    }
    return {{"active", config_.activePlaylist}, {"items", items}};
}

bool Controller::applyPlaylistPatch(const json& patch, Config& cfg,
                                    const std::string& name,
                                    std::string& newName,
                                    std::string& error) const {
    auto& pl = cfg.playlists[name];
    try {
        if (patch.contains("name")) {
            newName = patch["name"].get<std::string>();
            if (!Config::validPlaylistName(newName)) {
                error = "playlist names are 1..64 visible characters";
                return false;
            }
            if (newName != name && cfg.playlists.count(newName)) {
                error = "a playlist named " + newName + " already exists";
                return false;
            }
        }
        auto addIds = [&](const std::vector<std::string>& ids) {
            for (const auto& id : ids)
                if (!id.empty() &&
                    std::find(pl.ids.begin(), pl.ids.end(), id) == pl.ids.end())
                    pl.ids.push_back(id);
        };
        std::vector<std::string> list;
        if (patch.contains("ids")) {
            if (!stringList(patch, "ids", list, error)) return false;
            pl.ids.clear();
            addIds(list);
        }
        if (patch.contains("add")) {
            if (!stringList(patch, "add", list, error)) return false;
            addIds(list);
        }
        if (patch.contains("remove")) {
            if (!stringList(patch, "remove", list, error)) return false;
            std::erase_if(pl.ids, [&](const std::string& id) {
                return std::find(list.begin(), list.end(), id) != list.end();
            });
        }
        if (patch.contains("order")) {
            std::string order = patch["order"].get<std::string>();
            if (order != "random" && order != "sequential") {
                error = "order must be random or sequential";
                return false;
            }
            pl.order = order;
        }
        if (patch.contains("interval")) {
            if (patch["interval"].is_null()) {
                pl.interval.reset();
            } else {
                int i = patch["interval"].get<int>();
                if (i < 0) {
                    error = "interval must be >= 0";
                    return false;
                }
                pl.interval = i;
            }
        }
        if (patch.contains("outputs")) {
            if (patch["outputs"].is_null()) {
                pl.outputs.reset();
            } else {
                std::vector<std::string> outs;
                if (!stringList(patch, "outputs", outs, error)) return false;
                pl.outputs = outs;
            }
        }
        if (patch.contains("recency_bias")) {
            if (patch["recency_bias"].is_null()) {
                pl.recencyBias.reset();
            } else {
                double b = patch["recency_bias"].get<double>();
                if (!(b >= 0.0 && b <= Config::kMaxRecencyBias)) {
                    error = "recency_bias must be 0..5";
                    return false;
                }
                pl.recencyBias = b;
            }
        }
        if (patch.contains("randomize_options")) {
            if (patch["randomize_options"].is_null())
                pl.randomizeOptions.reset();
            else
                pl.randomizeOptions = patch["randomize_options"].get<bool>();
        }
    } catch (const json::exception&) {
        error = "a playlist setting has the wrong type";
        return false;
    }
    return true;
}

bool Controller::createPlaylist(const std::string& name, const json& patch,
                                std::string& error) {
    if (!Config::validPlaylistName(name)) {
        error = "playlist names are 1..64 visible characters";
        return false;
    }
    if (config_.playlists.count(name)) {
        error = "a playlist named " + name + " already exists";
        return false;
    }
    Config next = config_;
    std::string newName = name;
    json body = patch;
    body.erase("name");  // the name is the argument
    if (!applyPlaylistPatch(body, next, name, newName, error)) return false;
    config_ = std::move(next);
    return save(error);
}

bool Controller::updatePlaylist(const std::string& name, const json& patch,
                                std::string& error) {
    auto old = config_.playlists.find(name);
    if (old == config_.playlists.end()) {
        error = "no playlist named " + name;
        return false;
    }
    const Config::PlaylistSettings before = old->second;
    Config next = config_;
    std::string newName = name;
    if (!applyPlaylistPatch(patch, next, name, newName, error)) return false;
    bool isActive = next.activePlaylist == name;
    if (newName != name) {
        next.playlists[newName] = std::move(next.playlists[name]);
        next.playlists.erase(name);
        if (isActive) next.activePlaylist = newName;
    }
    config_ = std::move(next);
    if (!save(error)) return false;
    if (!isActive) return true;

    // Live effect on the rotation running from this playlist.
    const auto& after = config_.playlists[newName];
    if (after.outputs != before.outputs) {
        rotator_.restart();
    } else if (after.interval != before.interval) {
        if (config_.rotationInterval() <= 0) rotator_.refresh();
        else rotator_.refresh(true);
    } else if (after.ids != before.ids) {
        rotator_.refresh();
    }
    const std::string& cur = rotator_.current();
    if (after.ids != before.ids && !after.ids.empty() && !cur.empty() &&
        std::find(after.ids.begin(), after.ids.end(), cur) == after.ids.end())
        rotator_.advance();  // the wallpaper on screen left the playlist
    return true;
}

bool Controller::deletePlaylist(const std::string& name,
                                std::string& error) {
    if (!config_.playlists.count(name)) {
        error = "no playlist named " + name;
        return false;
    }
    bool wasActive = config_.activePlaylist == name;
    config_.playlists.erase(name);
    if (wasActive) config_.activePlaylist.clear();
    if (!save(error)) return false;
    if (wasActive) rotator_.restart();
    return true;
}

bool Controller::setActivePlaylist(const std::string& name,
                                   std::string& error) {
    if (!name.empty() && !config_.playlists.count(name)) {
        error = "no playlist named " + name;
        return false;
    }
    if (name == config_.activePlaylist) return true;
    config_.activePlaylist = name;
    if (!save(error)) return false;
    rotator_.restart();
    return true;
}

bool Controller::show(const std::string& id, const std::string& output,
                      std::string& error) {
    if (!manager_.usable(id)) {
        error = "wallpaper " + id + " is not usable";
        return false;
    }
    manager_.setOverride(output.empty() ? "*" : output, id);
    manager_.apply();
    return true;
}

bool Controller::action(const std::string& name, std::string& error) {
    if (!kActions.count(name)) {
        error = "unknown action " + name;
        return false;
    }
    if (name == "next") {
        if (config_.rotationIds().empty()) {
            error = config_.active() ? "the active playlist is empty"
                                     : "no wallpapers are enabled for rotation";
            return false;
        }
        rotator_.advance();
    } else if (name == "pause") {
        manager_.pauseAll();
        paused_ = true;
    } else if (name == "resume") {
        manager_.resumeAll();
        paused_ = false;
    } else if (name == "mute" || name == "unmute") {
        manager_.setMuted(name == "mute");
    } else if (name == "reload") {
        manager_.rescan();
        manager_.apply();
    } else if (name == "restart") {
        manager_.restartAll();
    }
    return true;
}

std::string Controller::handleIpc(const std::string& line) {
    json req = json::parse(line, nullptr, false);
    if (req.is_discarded() || !req.is_object())
        return R"({"ok": false, "error": "malformed request"})";
    std::string cmd = req.value("cmd", "");
    json reply = {{"ok", true}};
    std::string error;
    auto fail = [&] { reply = {{"ok", false}, {"error", error}}; };

    if (cmd == "status") {
        json s = status();
        reply["running"] = s["running"];
        reply["enabled"] = s["rotation"]["enabled"];
        reply["interval"] = config_.rotationInterval();
        reply["rotating"] = rotator_.active();
        reply["next_in"] = rotator_.secondsRemaining();
        reply["rotate_outputs"] = config_.rotationOutputs();
        reply["playlist"] = config_.activePlaylist;
        reply["ui"] = uiUrl_;
    } else if (cmd == "list") {
        reply["items"] = library();
    } else if (cmd == "set") {
        if (!manager_.setAssignment(req.value("output", "*"),
                                    req.value("id", ""), error))
            fail();
    } else if (cmd == "enable" || cmd == "disable") {
        std::vector<std::string> ids;
        if (!stringList(req, "ids", ids, error) ||
            !setEnabled(ids, cmd == "enable", error))
            fail();
    } else if (cmd == "playlist") {
        // Legacy: "file" imports an ids list into the enabled wallpapers
        // (additive); "" disables every wallpaper.
        std::string file = req.value("file", "");
        if (file.empty()) {
            if (!setEnabled(config_.enabledIds(), false, error)) fail();
        } else {
            Playlist list;
            if (!list.load(Config::expandUser(file))) {
                error = "cannot read " + file;
                fail();
            } else if (!setEnabled(list.ids(), true, error)) {
                fail();
            } else {
                reply["imported"] = list.size();
            }
        }
    } else if (cmd == "playlists") {
        reply["playlists"] = playlists();
    } else if (cmd == "use_playlist") {
        if (!setActivePlaylist(req.value("name", ""), error)) fail();
    } else if (cmd == "rotate") {
        json patch = {{"playlist",
                       {{"interval",
                         req.value("interval", config_.playlistInterval)}}}};
        if (req.contains("outputs")) patch["playlist"]["outputs"] = req["outputs"];
        std::vector<std::string> notes;
        if (!updateSettings(patch, error, notes)) {
            fail();
        } else if (config_.rotationInterval() > 0 &&
                   config_.rotationIds().empty()) {
            error = config_.active() ? "the active playlist is empty"
                                     : "no wallpapers are enabled for rotation";
            fail();
        }
    } else if (cmd == "next") {
        if (!action("next", error)) {
            fail();
        } else {
            reply["id"] = rotator_.current();
        }
    } else if (kActions.count(cmd)) {
        if (!action(cmd, error)) fail();
    } else if (cmd == "quit") {
        loop_.quit(0);
    } else {
        error = "unknown command " + cmd;
        fail();
    }
    return reply.dump();
}

}  // namespace canvas
