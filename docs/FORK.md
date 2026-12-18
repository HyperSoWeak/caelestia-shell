# Personal fork guide

This fork tracks [caelestia-dots/shell](https://github.com/caelestia-dots/shell).
This document describes the current custom behavior, rather than every intermediate
commit. Git history contains earlier lock designs that were subsequently removed.

## Custom behavior

### Bar and workspaces

- Each monitor's active-window label and popout use that monitor's window rather
  than the globally focused window.
- Named workspaces can appear alongside special workspaces.
- Special workspaces containing only ignored windows are hidden. Workspace
  occupancy and window lists respect the configured ignored tags.
- Workspace lookup supports Hyprland 0.57 workspace addresses.
- Oversized equibop and Fcitx tray icons are inset; the background visualiser is
  half the upstream height.

Sources: `modules/bar/`, `services/Hypr.qml`, `modules/background/Visualiser.qml`.

### Launcher window switcher

Enter `>window ` with the default action prefix, or run:

```sh
caelestia shell launcher windows
```

The switcher searches window titles and application classes. Recently focused
windows come first, with the current window last. Unmapped helper windows without
workspaces are excluded, and disappearing windows are guarded during lookup.
The prefix follows `launcher.actionPrefix` if customized.

Sources: `modules/launcher/services/Windows.qml`,
`modules/launcher/items/WindowItem.qml`, `daemons/Shortcuts.qml`.

### Displays settings

Imported from [upstream PR #1629](https://github.com/caelestia-dots/shell/pull/1629),
with local compatibility and confirmation-bar fixes. Integration does not imply
that upstream has accepted the PR.

Open Nexus and select Displays to identify outputs, arrange them, change modes,
refresh rates, scale and rotation, mirror outputs, or disable an output.
Arrangement changes have an explicit apply step. Applied changes have a 15-second
keep/revert confirmation; expiration restores the previous snapshot. The detail
page also exposes the confirmation bar.

Changes are sent to Hyprland at runtime. This service does not write a permanent
Hyprland monitor configuration. Remembered positions survive shell hot reloads
through `PersistentProperties`; this is not a replacement for boot-time config.

Sources: `services/Monitors.qml`, `services/Hyprctl.qml`,
`modules/MonitorIdentifier.qml`, `modules/dashboard/Monitors.qml`,
`modules/nexus/pages/monitors/` and the Nexus registries.

### Lock screen, idle and fingerprint authentication

The lock screen is simplified: the former fetch, media, notification and weather
panes have been removed, together with unused lock tokens.

- Explicit shell locking schedules display power-off after one second, allowing
  the lock surface to capture the screen first.
- While locked, 30 seconds without input turns displays off regardless of idle
  inhibitors, including keep awake.
- Unlock cancels pending power-off and wakes the displays. Resume while locked
  also wakes them.
- Ordinary idle timeouts respect keep awake; it does not override the locked
  screen's separate 30-second rule.
- Fingerprint verification restarts after resume, avoids starting during suspend,
  and retries transient sensor/claim failures without repeatedly flashing errors.
- The bundled fingerprint PAM config uses one attempt and a long timeout to avoid
  repeatedly releasing and reclaiming the sensor every 30 seconds.

Requires working system fingerprint enrollment and `pam_fprintd`. The shell reads
its bundled PAM config from `assets/pam.d/`; changing global sudo PAM configuration
is not part of this fork.

Sources: `modules/lock/`, `daemons/IdleMonitors.qml`, `assets/pam.d/fprint`.

### Lyrics

- Falls back to plain, unsynced lyrics when timed lyrics are unavailable.
- Adds lrclib search and OpenCC Traditional/Simplified metadata matching.
- Adds a YouTube Music backend for official timed lyrics when playing in Pear
  Desktop. Enable Pear's API Server plugin (hostname `127.0.0.1`) and allow
  `caelestia-shell` once; the token is stored in
  `~/.local/state/caelestia/lyrics/pear-token`. Auto order: local, YouTube Music,
  the saved per-track choice, lrclib, NetEase.
- Uses Pear's original-language title and tags (e.g. 彼岸花 / うぴ子 for
  "UPIKO - Red Spider Lily") to match romanized metadata in other backends.
- Provides a floating lyrics panel, with dragging, resizing, and optional
  romanization and translation for Japanese tracks. Auxiliary lines are aligned
  with the primary lyrics using fuzzy matching.
- Uses the active player from `services/Players.qml`.

```sh
caelestia shell lyrics toggle
```

Panel visibility, screen, position, size and language toggles are stored in
`$XDG_STATE_HOME/caelestia/lyrics.json` (default
`~/.local/state/caelestia/lyrics.json`). Availability of auxiliary text depends on
returned lyrics data. Building the plugin requires OpenCC.

Sources: `modules/lyrics/FloatingLyrics.qml`, `modules/dashboard/media/`,
`plugin/src/Caelestia/Services/lyrics.*`, `services/Players.qml`.

### Screenshot capture menu

```sh
caelestia shell picker openFreezeMenu
```

Freezes the screen and offers full-screen, window and region capture. Existing
`picker open`, `openFreeze`, `openClip` and `openFreezeClip` remain available.
The menu is opt-in: existing region-capture shortcuts do not automatically change.

Sources: `modules/areapicker/`.

### Notifications

File-based application icons and notification images are copied into the shell's
notification image cache on arrival, reducing reliance on temporary source files.
Image grabs that overlap a configuration reload are retaken instead of leaving a
failed or stale cached image.

Cache: `$XDG_CACHE_HOME/caelestia/imagecache/notifs` (default
`~/.cache/caelestia/imagecache/notifs`). Source: `services/NotifData.qml`.

### Battery and Bluetooth

Battery time-to-empty reads a positive `seconds` value from
`$XDG_RUNTIME_DIR/battery-estimate.json` every 30 seconds. Missing, invalid or
non-positive estimates fall back to UPower.

The producer, `~/.local/bin/battery-estimate`, is external to this repository.
Its current local integration uses a 15-minute average draw and is started by
Hyprland. Copying this fork alone does not install that producer.

Unnamed Bluetooth devices are hidden from the bar popout and pairing list.

Sources: `services/BatteryEstimate.qml`, battery widgets,
`modules/bar/popouts/Bluetooth.qml`, `modules/nexus/pages/bluetooth/BluetoothPairing.qml`.

## Local integration outside this repository

The following are machine setup, not files distributed by this fork:

- `~/.config/hypr/hyprland.lua` starts the battery estimator and binds the window
  switcher and floating lyrics commands. Its region screenshot binding still
  invokes `picker open` unless changed separately.
- `~/.config/caelestia/shell.json` contains personal shell settings.
- The user T3 Code desktop entry has `Categories=Development;`, allowing category
  icon lookup to select `code`. This is unrelated to the launcher application list.
- Quickshell is a separately installed system package. Rebuilding this shell's
  plugin does not rebuild Quickshell.

## Build and apply

The shell finds the plugin through `QML_IMPORT_PATH`, which the Hyprland config
sets to `$HOME/.local/share/caelestia/lyrics-qml:/usr/lib/qt6/qml`. Launch the
shell from that session (or export the same value) so the plugin is found.

From the repository root:

```sh
cmake -S . -B ~/.cache/caelestia-build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DENABLE_MODULES=plugin \
  -DCMAKE_INSTALL_PREFIX=/ \
  -DINSTALL_QMLDIR="$HOME/.local/share/caelestia/lyrics-qml"
cmake --build ~/.cache/caelestia-build
cmake --install ~/.cache/caelestia-build
caelestia shell -r -d
```

Plugin installation uses the user directory and does not require sudo. QML edits
normally hot reload; use a full restart after replacing compiled plugins.

### Quickshell after a Qt update

If Quickshell reports that its build-time Qt version differs from the installed
version, install a matching distribution rebuild or rebuild the package locally.
Reinstalling an unchanged binary package does not recompile it.

For the current Arch stable package, use its official PKGBUILD in a new build
checkout. Review the PKGBUILD before building:

```sh
sudo pacman -S --needed base-devel devtools git
mkdir -p ~/.cache/builds
cd ~/.cache/builds
pkgctl repo clone quickshell
cd quickshell
CMAKE_BUILD_PARALLEL_LEVEL=2 makepkg -Cfsi
caelestia shell -r -d
```

If that directory already exists, update and inspect it instead of cloning over
it. Limiting parallelism avoids excessive memory use. This maintains the stable
package; it does not switch to `quickshell-git`.

## Sync with upstream

Start with a clean working directory and inspect incoming changes:

```sh
git fetch upstream
git log --oneline HEAD..upstream/main
git diff HEAD...upstream/main --stat
git merge upstream/main
```

Resolve conflicts by checking current APIs and behavior. Pay particular attention
to lock/authentication, lyrics services, Nexus registries, monitor integration,
and workspace identity. Rebuild if compiled plugin sources or their dependencies
change, then verify before pushing `main`.

Do not open an upstream PR directly from this personal `main`: it includes all
customizations and imported PR history. Prepare a clean branch from current
`upstream/main` for each independent fix. Check existing upstream work first,
especially Displays PR #1629. Keep personal visual preferences separate from
bug fixes.

## Verification checklist

Run the repository's QML convention checker:

```sh
python3 scripts/qml-lint-conventions.py
git diff --check
```

Follow `.github/workflows/check-format.yml` and `.github/workflows/lint.yml` for
full formatting, QML lint and C++ lint commands. Build compiled changes. For docs
only, inspect links and commands; runtime tests are unnecessary.

After restarting, inspect the new instance rather than relying on old reload logs:

```sh
qs -c caelestia ipc show
qs -c caelestia log --no-color
```

Exercise the affected features manually:

- Bar: focus windows on different monitors; check named and ignored workspaces.
- Launcher: search, switch, and close a listed window during a search.
- Displays: apply a reversible change, test both keep and timed revert, including
  the monitor detail page. Verify disabled outputs can be restored.
- Lock: lock/unlock, keep awake, lid suspend/resume, and fingerprint retry.
- Lyrics: timed/plain lyrics, player changes, auxiliary text, drag and resize.
- Notifications: receive, dismiss and expire notifications; check image survival
  and behavior around reloads.
- Capture: full-screen, window and region modes.

Successful startup is a smoke check, not proof that these flows all work. Past
notification null-property, tray DBus and cross-engine JSValue warnings need
reproduction against a fresh instance before attributing them to a current bug.
