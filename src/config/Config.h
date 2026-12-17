// Daemon configuration, persisted as JSON at
// $XDG_CONFIG_HOME/desktop-canvas/config.json (default ~/.config/...).
//
// Precedence: built in defaults < config file < command line flags. The
// daemon rewrites the file when assignments change through IPC so state
// survives restarts.
//
// Schema (all keys optional):
// {
//   "content_roots": ["/path/to/431960", ...],   // empty = autodetect
//   "assignments": {"DP-1": "1049326028", "*": "1093126365"},
//   "fps": 30,
//   "scaling": "fill",                            // fill | fit | stretch
//   "layer": "background",                        // background | bottom
//   "audio": {"muted": true, "volume": 15,
//             "processing": true,            // audio capture for scenes
//             "auto_mute": true,             // mute while other apps play
//             "media": true},                // media info for scene scripts
//   "scene": {"assets_dir": "", "disable_mouse": false,
//             "randomize_options": false,     // random dropdown values
//             "include_nsfw_options": false}, // ...including NSFW ones
//   "web": {"enabled": false},
//   "fullscreen_pause": {"enabled": true,         // pause under fullscreen apps
//                        "only_active": false,    // ...only while focused
//                        "ignore_app_ids": []},   // app id substrings to ignore
//   "kde_bridge": true,                           // KWin script on Plasma
//   "spans": [["DP-5", "DP-6"]],                  // outputs sharing one canvas
//   "broken": ["<wallpaper id>", ...],            // auto blacklist
//   "playlist": {
//     "interval": 900,                              // seconds, 0 = no rotation
//     "outputs": ["DP-5"],                          // [] = every output
//     "recency_bias": 1.0                           // 0 = uniform, max 5
//   },
//   "playlists": {                                // named rotation pools
//     "Chill": {
//       "ids": ["3826693905", "1049326028"],      // ordered, no duplicates
//       "order": "random",                        // random | sequential
//       "interval": 300,                          // optional, else global
//       "outputs": ["DP-6"],                      // optional, else global
//       "recency_bias": 2.0,                      // optional, else global
//       "randomize_options": true                 // optional, else scene's
//     }
//   },
//   "active_playlist": "Chill",                   // "" = enabled wallpapers
//   "wallpapers": {                               // per wallpaper choices
//     "3826693905": {
//       "enabled": true,                          // in the rotation pool
//       "properties": {"mode_combo": "dual"},     // pinned --set-property
//       "allowed": {"style_left": ["valueA", "valueB"]} // random pool
//     }
//   },
//   "ui": {"enabled": true, "port": 8765,         // http://127.0.0.1:port
//          "blur_mature": true}                   // blur rated previews
// }
//
// The rotation pool is every wallpaper with "enabled": true, unless
// "active_playlist" names an entry of "playlists": then rotation cycles only
// through that playlist's ids, and each optional setting the playlist
// carries (interval, outputs, recency_bias, randomize_options) replaces the
// global one while it is active. The rotation*() accessors resolve this, so
// Rotator and InstanceManager never look at the raw fields directly. An
// "active_playlist" naming a missing playlist is cleared on load. Order
// "sequential" walks the ids in list order (wrapping) instead of drawing at
// random. Older configs
// pointed "playlist.file" at an external ids list; load() imports it once
// into "wallpapers" (see importedPlaylistFrom) and the key is not written
// back.
//
// Scenes always render with desktop-canvas-scene. Configs from before the
// cutover (plan phase P9) may hold "scene.engine", "scene.engine_path" and
// per wallpaper "engine" (linux-wallpaperengine choices): load() reads
// them once into migrationNotes, which the daemon logs, and save() no
// longer writes them.
//
// Fullscreen pause: wallpapers on outputs a fullscreen application covers
// pause (desktop/FullscreenPolicy.h). Windows come from the platform (EWMH on
// X11, wlr-foreign-toplevel on wlroots) or, on Plasma, from the KDE bridge:
// a KWin script the daemon loads at runtime when "kde_bridge" is true, which
// also reports the cursor so scene parallax works under the desktop icons.
// "kde_bridge" changes apply at the next daemon start.
//
// Spans: each entry lists two or more outputs that show one wallpaper as a
// single canvas stretched over them, when every listed output resolves to
// the same scene wallpaper. An output belongs to at most one span; invalid
// entries are dropped on load.
//
// recency_bias: how strongly a rotation pick favours wallpapers that have
// not shown in a while (weight = picks since last shown ^ bias, see
// source/Playlist.h). The pick history itself lives beside the config file
// in rotation-history.json, written by Rotator, not in config.json.
//
// The playlist block holds rotation *settings* only. The wallpaper a
// rotation tick picks is deliberately not written here: it lives in
// InstanceManager's runtime override map, so "assignments" keeps meaning the
// user's own choice and the config file is not rewritten every interval.
#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace canvas {

struct Config {
    std::vector<std::filesystem::path> contentRoots;  // empty = autodetect
    std::map<std::string, std::string> assignments;   // output name -> id
    int fps = 30;
    std::string scaling = "fill";
    std::string layer = "background";
    bool audioMuted = true;   // requirement: audio defaults to muted
    int audioVolume = 15;
    // Capture what the system plays for audio responsive scenes
    // (src/scene/audio/README.md section 3).
    bool audioProcessing = true;
    // Mute wallpapers while another application plays.
    bool audioAutoMute = true;
    // Media player information (MPRIS) for scene scripts.
    bool audioMedia = true;
    std::string sceneAssetsDir;   // empty = autodetect from content roots
    bool sceneDisableMouse = false;
    // Pick a random value for every dropdown (combo) property of a scene at
    // each launch (poses, outfits, layout modes). See source/SceneOptions.h.
    bool sceneRandomizeOptions = false;
    // Let those random picks include options labelled NSFW / nude.
    bool sceneIncludeNsfwOptions = false;
    bool webEnabled = false;
    bool fullscreenPauseEnabled = true;
    bool fullscreenPauseOnlyActive = false;
    std::vector<std::string> fullscreenIgnoreAppIds;
    bool kdeBridge = true;
    std::vector<std::vector<std::string>> spans;
    // True when spans is well formed: every entry has two or more distinct
    // non empty outputs and no output appears in two entries.
    static bool validSpans(const std::vector<std::vector<std::string>>& spans,
                           std::string* error = nullptr);
    std::vector<std::string> broken;  // wallpaper ids marked broken

    // Per wallpaper choices made in the settings UI (or by hand).
    struct WallpaperSettings {
        // In the rotation pool. Replaces the old external ids.txt.
        bool enabled = false;
        // Pinned user property values, always passed to the scene helper
        // (they win over random picks).
        std::map<std::string, std::string> properties;
        // Per dropdown, the option values random picks may use. A dropdown
        // missing here uses every option (minus NSFW unless allowed).
        std::map<std::string, std::vector<std::string>> allowed;
    };

    // What load() found of the removed linux-wallpaperengine settings
    // (logged by the daemon; empty for current configs).
    std::vector<std::string> migrationNotes;
    std::map<std::string, WallpaperSettings> wallpapers;  // key: workshop id

    // Ids with enabled == true, sorted: the rotation pool.
    std::vector<std::string> enabledIds() const;

    // Rotation: draw a random enabled wallpaper every playlistInterval
    // seconds. All rotating outputs show the same pick; playlistOutputs
    // narrows which outputs rotate at all (empty = all of them).
    int playlistInterval = 0;  // seconds; <= 0 disables rotation
    std::vector<std::string> playlistOutputs;
    // Favour wallpapers not shown in a while: each candidate weighs
    // (picks since it last showed) ^ bias. 0 = uniform, clamped 0..5.
    double playlistRecencyBias = 1.0;
    static constexpr double kMaxRecencyBias = 5.0;

    // Named rotation pools (see the header comment). Unset optionals fall
    // back to the global playlist / scene settings.
    struct PlaylistSettings {
        std::vector<std::string> ids;  // ordered, duplicates dropped
        std::string order = "random";  // random | sequential
        std::optional<int> interval;   // seconds; 0 = no rotation
        std::optional<std::vector<std::string>> outputs;
        std::optional<double> recencyBias;
        std::optional<bool> randomizeOptions;
    };
    std::map<std::string, PlaylistSettings> playlists;  // key: name
    std::string activePlaylist;  // "" = the enabled wallpapers
    static constexpr size_t kMaxPlaylistName = 64;
    // Playlist names: 1..64 chars, no control characters, not only spaces.
    static bool validPlaylistName(const std::string& name);

    // The active playlist, or null when none is (or it does not exist).
    const PlaylistSettings* active() const;
    // What rotation uses right now: the active playlist's ids and settings,
    // each falling back to the global value.
    std::vector<std::string> rotationIds() const;
    int rotationInterval() const;
    const std::vector<std::string>& rotationOutputs() const;
    double rotationRecencyBias() const;
    bool rotationSequential() const;
    // scene.randomize_options, unless the active playlist overrides it.
    bool randomizeOptions() const;

    // Browser settings UI served by the daemon on 127.0.0.1:uiPort.
    bool uiEnabled = true;
    int uiPort = 8765;
    // Blur previews of Mature / Questionable items until clicked.
    bool uiBlurMature = true;

    // Set by load() when it imported a legacy "playlist.file" ids list into
    // `wallpapers` (enabled = true). The caller saves so the import happens
    // once; the old file itself is left alone.
    std::filesystem::path importedPlaylistFrom;

    // Where this config was loaded from; runtime saves go back here so a
    // daemon started with --config never writes the default location.
    std::filesystem::path sourcePath;

    // Path of the config file honoring XDG_CONFIG_HOME.
    static std::filesystem::path defaultPath();

    // Expands a leading "~/" against $HOME so hand written config paths and
    // CLI arguments behave the way a shell would. "~user" is not expanded.
    static std::filesystem::path expandUser(const std::string& raw);

    // Loads from path if it exists; missing file returns defaults. Malformed
    // JSON logs a warning and returns defaults rather than aborting.
    static Config load(const std::filesystem::path& path);

    // Serializes and writes atomically (temp file + rename).
    bool save(const std::filesystem::path& path) const;

    // Wallpaper id assigned to an output: exact match, else "*", else empty.
    std::string wallpaperFor(const std::string& output) const;
};

}  // namespace canvas
