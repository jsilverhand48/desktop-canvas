# data/ui/

The browser settings UI, served by the daemon (`src/http/`) at
http://127.0.0.1:8765/ and installed to `share/desktop-canvas/ui`. Plain
HTML, CSS and JavaScript: no framework, no build step.

- `index.html` page shell: header (now showing, rotation countdown, Next /
  Pause / Mute / Restart), Library and Settings tabs, wallpaper drawer.
- `app.js` all behaviour, talking to the JSON API documented in
  `src/http/WebApi.h`:
  - Library: preview grid with search and type / state / rating filters,
    per card and bulk enable for rotation. Presets are items of their own
    (own id, title, preview; badge "preset" naming the base). Previews of Mature and
    Questionable items are blurred until clicked (setting `ui.blur_mature`).
  - Wallpaper drawer: enable, show now on an output, clear the broken flag,
    and for scene and web wallpapers one editor per user property (a
    preset shows its base's properties with the preset's values as
    defaults): dropdowns can be pinned or limited to the options random
    picks may use (NSFW options marked; random picks apply to scene and
    web dropdowns alike);
    sliders, toggles, colours and text can be overridden. Properties whose
    display condition is false for the pinned values are hidden (their pins
    are kept) and appear after saving the values they depend on. Save can
    relaunch the wallpaper if it is showing.
  - Settings: every global setting grouped (display, audio, rotation
    (interval, outputs, and a "Favour unseen wallpapers" slider for
    `playlist.recency_bias`, 0 to 5),
    scenes (random options, mouse, assets folder), fullscreen apps (pause, only while
    focused, ignored app ids, KDE bridge), screen spans (one comma
    separated output list per line), assignments, library folders, web,
    UI, broken list).
  - The status line marks outputs a fullscreen app has paused.
  - Status refreshes every 5 seconds. When its `library_revision` changes
    (the daemon rescanned because wallpaper folders were added to or
    removed from the Steam library) the grid reloads by itself and a toast
    says how many wallpapers were added or removed.
- `style.css` dark theme.

Text that comes from wallpapers (titles, tags, property labels) is always
set with `textContent`; Wallpaper Engine labels that contain markup are
reduced to plain text with DOMParser and never inserted as HTML.
