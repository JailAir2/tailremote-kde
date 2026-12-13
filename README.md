# TailRemote KDE (unofficial fork)

**Unofficial KDE Plasma / SteamOS fork of [LewisOrton/tailremote](https://github.com/LewisOrton/tailremote) at tag `v2.0.0` (commit `c9796427cb481c4c8aa1a2fd4749a3a0a5b72941`).**

This fork replaces the Hyprland-only Linux host with a KDE Plasma Wayland host.
It targets SteamOS 3.9 on the Steam Deck in Desktop Mode, and it also runs on
any Arch-based KDE Plasma 6 desktop.

The viewer and the network layer are unchanged from upstream. Only the Linux
host, its build files and its packaging are different.

License: **AGPL-3.0-only**, the same license as upstream. See [LICENSE](LICENSE)
and [NOTICE.md](NOTICE.md). This fork is not affiliated with or supported by
the upstream author.

## What changed

| Area | Upstream v2.0.0 | This fork |
| :--- | :--- | :--- |
| Screen capture | `wlr-screencopy` (Hyprland) | `org.freedesktop.portal.ScreenCast` + PipeWire |
| Mouse and keyboard | `wlr-virtual-pointer`, `virtual-keyboard` | `/dev/uinput` virtual pointer and keyboard |
| Display list | `hyprctl -j monitors` | `wl_output` |
| Virtual displays | headless Hyprland outputs | not supported on KDE (clear error) |
| Drag and drop into apps | layer-shell overlay + `hyprctl` | not supported on KDE (clipboard + Ctrl+V fallback) |
| Hub panel | `wlr-layer-shell` overlay | upstream panel restored as a normal `xdg_toplevel` window (title bar, movable, closable) |
| Session service | `WantedBy=hyprland-session.target` | `WantedBy=plasma-workspace.target` |
| Copy and paste | `wl-clipboard` | unchanged |
| Audio | PipeWire | unchanged |

No Hyprland code, protocols or command calls remain in the tree.

## Install on a Steam Deck (SteamOS 3.9, Desktop Mode)

You need: KDE Plasma Desktop Mode, PipeWire (installed by SteamOS), Tailscale
installed natively (for example from `tailscale-dev/deck-tailscale`, in
`/opt/tailscale`), and `sudo` for the one udev step.

```bash
git clone https://github.com/JailAir2/tailremote-kde.git
cd tailremote-kde
./install.sh
```

`install.sh` is safe to run again. It does these steps:

1. Checks Tailscale, the PipeWire socket and the ScreenCast portal.
2. Copies the host into a self-contained folder at `~/Applications/TailRemote`.
   It uses `prebuilt/tailremote-linux-x86_64` when that file is present, and
   otherwise builds from source. Add `TAILREMOTE_BUILD=1` to force a build.
3. Installs `/etc/udev/rules.d/70-tailremote-uinput.rules` and loads `uinput`
   (the single `sudo` step).
4. Installs and starts the user service `tailremote-host.service`.

Your home folder survives SteamOS updates. `/etc` may not, so run `./install.sh`
again after a big SteamOS update.

Start and check it:

```bash
systemctl --user restart tailremote-host.service
tailremote status
journalctl --user -u tailremote-host.service -n 50 --no-pager
```

Open the **TailRemote** entry in the app menu to see the Hub window (host
status, share URL, QR code, peers, displays, sessions). The installer also puts
`tailremote panel` in `~/.local/share/applications/tailremote.desktop`.

Open the URL that `tailremote status` prints, or open
`https://<machine>.<tailnet>.ts.net:7443` from the viewer device.

## The portal permission dialog

The first time a viewer connects, KDE shows a screen-sharing dialog with a
monitor thumbnail. Select the Deck screen and allow it. The portal saves a
restore token in `~/.config/tailremote/portal-token` (mode 600), so later
sessions start without the dialog. Delete that file to force a new prompt.

If you press Cancel, the host logs `Screen sharing was cancelled in the portal
dialog` and the viewer gets no picture.

## About the prebuilt binary

`prebuilt/tailremote-linux-x86_64` was compiled with this tree on Ubuntu 24.04
(glibc 2.38 symbols or older) and stripped. It needs
`libwayland-client.so.0`, `libpipewire-0.3.so.0` and `libsystemd.so.0` at
runtime, which SteamOS ships. The Hub window also loads `libcairo.so.2` and
`libpango-1.0.so.0` at runtime with `dlopen`; Plasma needs cairo too, so both
are usually present. **It was not run on a Steam Deck or on any KDE
session before it was published.** If it does not start, run
`TAILREMOTE_BUILD=1 ./install.sh` on a machine with the build dependencies, or
copy a binary that you built yourself into `prebuilt/`.

## Known limits

- **Memory-buffer capture.** This version negotiates shared-memory frames from
  PipeWire, not DMA-BUF. That keeps the code simple and the format fixed. On a
  Steam Deck at 1280x800 it is fine; a 4K desktop pays for the extra copy.
- **One monitor per viewer.** The portal is asked for a single monitor
  (MONITOR type, `multiple=false`). With two viewers KDE may ask for the source
  twice, and it may refuse the second session.
- **Cursor is always embedded** in the capture. `show_cursor` cannot change it
  after the portal session starts.
- **No virtual displays.** KDE Plasma has no API to create a virtual output, so
  `POST /api/displays` returns HTTP 501 and `--headless` does nothing.
- **No in-app drag and drop.** Dropping a file on a window falls back to
  "copy the URI list, then send Ctrl+V".
- **`--direct` mode needs UDP exposure yourself.** Tailscale Serve is the
  default path, as upstream.

## Build from source

```bash
bash tailrtc/scripts/build_mbedtls_min.sh     # once
cmake -S linux -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
./build/tailremote --version
```

Build dependencies: `cmake`, `ninja` or `make`, `gcc`, `pkg-config`,
`wayland`, `wayland-protocols`, `libpipewire`, `systemd-libs` (sd-bus).
On Arch: `sudo pacman -S base-devel cmake ninja pkgconf wayland
wayland-protocols libpipewire systemd-libs`.

The host links against the system PipeWire, sd-bus and Wayland client
libraries. It does not bundle them.

## Repository layout

```
linux/src/tr_portal.c            portal ScreenCast session (sd-bus)
linux/src/tr_capture_portal.c    PipeWire consumer -> encoder frames
linux/src/tr_outputs.c           monitor list from wl_output
linux/src/tr_input_uinput.c      virtual pointer + keyboard on /dev/uinput
linux/src/tr_omarchy.c           notifications, wl-clipboard helpers (kept)
linux/packaging/                 user service, udev rule, PKGBUILD files
install.sh                       idempotent folder installer
```

Upstream documentation is still valuable for the viewer, the network layer and
the other platforms: <https://github.com/LewisOrton/tailremote>.
