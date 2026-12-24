# Changelog

All notable changes to WindowTools are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and releases use [Semantic Versioning](https://semver.org/).

## [1.0.2] - 2026-12-24

### Fixed

- Rounded corners are now masked per pixel when a foreground window covers
  only part of a rear maximized window's corner. Previously the whole corner
  overlay was hidden on any overlap, exposing square pixels on the visible
  remainder of the rear window.
- Every visible full-screen window is now eligible for rounded corners,
  including borderless full-screen windows and maximized windows in the
  background. Eligibility no longer depends on a window being in the
  foreground.
- Stacked full-screen windows now use the wallpaper/deeper backdrop for
  their corners instead of sampling the square corner of the window below.
  Background full-screen windows keep their own corner overlays as well.
- Rounded corner overlays now stay in place through the system's window
  opening and closing animations. Recently captured desktop corner tiles are
  reused when a new full-screen window appears, avoiding a sampling delay.
- MyDockFinder's open and close animations temporarily cloak the real window
  while drawing the transition. Already-tracked corners now survive either
  cloak mode for the whole handoff, and the last rounded frame is retained
  while MyDockFinder finishes its close transition instead of retiring after
  the ordinary system-animation timeout.
- Exposed corners are raised above MyDockFinder's animation surface again on
  z-order events. While its open animation hands the real window back, the
  rounded pixels are held without a visibility-mask refresh and kept above the
  animation host on an 8 ms timer.
- The MyDockFinder open effect also has a non-cloaked path: it temporarily
  un-maximizes the window while drawing the transition, then maximizes it
  again at the end. The retired-corner grace clock now restarts while the
  animation host is visible, so the existing corner layers stay on top for
  the whole transition instead of disappearing about 400 ms before the final
  maximized frame returns.

## [1.0.1] - 2026-12-24

### Fixed

- Closing WindowTools now hides the settings window to the notification area without leaving a minimized taskbar button behind.
- Corrected the tray hint shown in the settings window.
- Neighboring displays keep their rounded corners when another display is activated; occlusion checks use each window's visible DWM frame instead of its invisible resize borders.
- Maximized windows that are only partially covered, including rear windows in a stack, retain rounded corners at every exposed corner.

## [1.0.0] - 2026-12-24

First public stable release.

### Added

- Configurable antialiased rounded corners for maximized Windows 10/11 windows.
- Per-monitor selection with independent enabled state and radius (0–48 logical pixels).
- Per-monitor DPI-aware scaling and live updates when the radius changes.
- Portable INI-based configuration stored beside the executable.
- System tray integration with restore, settings, presets and exit actions.
- Optional sign-in launch through a per-user Task Scheduler task.
- Single-file portable x64 build using C++17, Win32 and the static C runtime.

[1.0.2]: https://github.com/Yingbai233/WindowTools/releases/tag/v1.0.2
[1.0.1]: https://github.com/Yingbai233/WindowTools/releases/tag/v1.0.1
[1.0.0]: https://github.com/Yingbai233/WindowTools/releases/tag/v1.0.0
