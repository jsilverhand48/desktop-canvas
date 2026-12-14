// Value type describing one workshop wallpaper item, produced by
// WorkshopScanner from a <workshop id>/project.json directory.
//
// Presets: a Wallpaper Engine preset is an item whose project.json names a
// "dependency" (the base wallpaper's id) and a "preset" object of property
// values, with no payload of its own. The scanner resolves it to the base:
// id, title, preview, rating and tags stay the preset's, type, file and
// contentDir come from the base, and presetValues holds the preset's values
// for the properties the base declares (in --set-property text form).
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace canvas {

enum class WallpaperType {
    Scene,        // compiled scene.pkg, rendered by desktop-canvas-scene
    Video,        // video file, rendered in process via libmpv
    Web,          // HTML/JS, rendered by the optional web backend
    Unsupported,  // presets without their base, malformed items, unknown types
};

inline const char* toString(WallpaperType t) {
    switch (t) {
        case WallpaperType::Scene: return "scene";
        case WallpaperType::Video: return "video";
        case WallpaperType::Web: return "web";
        case WallpaperType::Unsupported: return "unsupported";
    }
    return "unsupported";
}

struct WallpaperInfo {
    std::string id;               // workshop directory name, e.g. "1049326028"
    std::filesystem::path dir;    // absolute directory of the item
    WallpaperType type = WallpaperType::Unsupported;
    std::string title;
    std::string file;             // "file" from project.json, relative to dir
    std::string preview;          // preview image name, may be empty
    std::string contentRating;    // "Everyone" | "Questionable" | "Mature"
                                  // (project.json "contentrating"), may be ""
    std::vector<std::string> tags;  // project.json "tags"
    std::string unsupportedReason;  // set when type == Unsupported

    // Where the payload and its project.json (declared properties) live:
    // the base wallpaper's directory for a preset, else empty (= dir).
    std::filesystem::path contentDir;
    std::string dependency;  // base wallpaper id for a preset, else empty
    // A preset's property values (name -> text form), only for properties
    // the base declares; applied like pinned values, below the user's own.
    std::map<std::string, std::string> presetValues;

    bool isPreset() const { return !dependency.empty(); }
    // The directory holding the payload and the declared properties.
    const std::filesystem::path& payloadDir() const {
        return contentDir.empty() ? dir : contentDir;
    }
    // Absolute path of the payload file (scene.pkg, mp4, index.html).
    std::filesystem::path filePath() const { return payloadDir() / file; }
};

}  // namespace canvas
