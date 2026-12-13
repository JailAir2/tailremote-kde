# Notice

This repository is an unofficial fork of **TailRemote**.

- Upstream: <https://github.com/LewisOrton/tailremote>
- Upstream tag: `v2.0.0`
- Upstream commit: `c9796427cb481c4c8aa1a2fd4749a3a0a5b72941`
- Upstream author: Lewis Orton
- Upstream license: GNU Affero General Public License v3.0 only (AGPL-3.0-only)

This fork is published by JailAir2 as `tailremote-kde`. It is not affiliated
with, endorsed by, or supported by the upstream author.

## Changes from upstream v2.0.0

- The Linux host now targets KDE Plasma Wayland (and SteamOS Desktop Mode)
  instead of Hyprland.
- Screen capture uses `org.freedesktop.portal.ScreenCast` over sd-bus and a
  PipeWire consumer stream (`linux/src/tr_portal.c`,
  `linux/src/tr_capture_portal.c`).
- Monitor enumeration uses `wl_output` instead of `hyprctl`
  (`linux/src/tr_outputs.c`).
- Mouse and keyboard input uses two `/dev/uinput` devices instead of the
  wlr-virtual-pointer and virtual-keyboard protocols
  (`linux/src/tr_input_uinput.c`).
- Screen-saver inhibit and screen wake use `org.freedesktop.ScreenSaver` on
  D-Bus.
- Removed: the Hyprland capture backend, the wlr input backend, the Hyprland
  drop-target backend, the layer-shell drag-and-drop module, the native panel,
  all bundled wlr protocol XML files, and the waybar script.
- Virtual displays and in-app drag-and-drop are not available on KDE; the host
  reports this and falls back to the clipboard.
- New packaging: a self-contained folder installer (`install.sh`), a
  `plasma-workspace.target` user service, and a udev rule that grants the
  desktop user access to `/dev/uinput`.

Files that are unchanged in behaviour include the WebRTC stack (`tailrtc/`),
the browser viewer (`web/`), the audio path, the clipboard path, the transfer
path and the HTTP server.

## License

The whole tree remains under AGPL-3.0-only. See [LICENSE](LICENSE). If you run a
modified version of this software as a network service, the AGPL requires you to
offer its source to the users of that service.

Third-party components keep their own licenses. See
[THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md).
