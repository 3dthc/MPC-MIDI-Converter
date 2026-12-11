# MIDIMouse 1.0.1

## Fixed
- Removed the background device-scan churn. The hot-plug monitor used to wake every 2 seconds and re-open all
  /dev/input/event* nodes (including the touchscreen MPC is using) plus reload the config. It now blocks on
  inotify and acts only when a device is actually plugged in or the config file is actually written - zero
  background input-device opening once running. This addresses needless contention with MPC's input handling.

## Changed
- Installer and uninstaller updated to the current Open MPC addin template (safer install/uninstall of the
  shared `LD_PRELOAD` list).
- The MIT licence text now ships inside each zip.
- Both the armv7 (Gen1) and aarch64 (Gen2) builds are now made by `addin/build.sh`.
