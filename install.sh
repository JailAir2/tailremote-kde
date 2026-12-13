#!/usr/bin/env bash
# TailRemote KDE/SteamOS installer.
#
# Installs a self-contained copy under ~/Applications/TailRemote, installs the
# systemd user service, and adds the udev rule that lets the host open
# /dev/uinput without root. Run it again after a SteamOS update to restore the
# udev rule and the module load entry.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="${TAILREMOTE_PREFIX:-$HOME/Applications/TailRemote}"
SERVICE_NAME="tailremote-host.service"
UDEV_RULE="/etc/udev/rules.d/70-tailremote-uinput.rules"

say()  { printf '==> %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die()  { printf 'error: %s\n' "$*" >&2; exit 1; }

# ---------------------------------------------------------------- checks ----
[ "$(id -u)" -ne 0 ] || die "run install.sh as your desktop user, not with sudo"

if [ -x /opt/tailscale/tailscale ] || command -v tailscale >/dev/null 2>&1; then
    say "tailscale CLI found"
else
    warn "the 'tailscale' command was not found. Install deck-tailscale, or use --direct mode."
fi

RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
if [ -S "$RUNTIME_DIR/pipewire-0" ]; then
    say "PipeWire socket found"
else
    warn "no PipeWire socket at $RUNTIME_DIR/pipewire-0. Is the Plasma desktop running?"
fi

if ldconfig -p 2>/dev/null | grep -q 'libcairo.so.2'; then
    say "cairo found (needed by the TailRemote window)"
else
    warn "libcairo.so.2 was not found. The TailRemote window needs cairo and pango."
fi

if command -v busctl >/dev/null 2>&1; then
    if busctl --user introspect org.freedesktop.portal.Desktop \
            /org/freedesktop/portal/desktop org.freedesktop.portal.ScreenCast >/dev/null 2>&1; then
        say "desktop portal ScreenCast interface found"
    else
        warn "the desktop portal ScreenCast interface was not found. Install xdg-desktop-portal-kde."
    fi
fi

# ---------------------------------------------------------------- binary ----
BIN_SRC=""
if [ "${TAILREMOTE_BUILD:-0}" != "1" ]; then
    for candidate in \
        "$ROOT/prebuilt/tailremote-linux-x86_64" \
        "$ROOT/dist/tailremote-linux-x86_64" \
        "$ROOT/build/tailremote" \
        "$ROOT/linux/build/tailremote"; do
        if [ -x "$candidate" ]; then
            BIN_SRC="$candidate"
            break
        fi
    done
fi

if [ -z "$BIN_SRC" ]; then
    say "building from source (set TAILREMOTE_BUILD=1 to force this)"
    command -v cmake >/dev/null 2>&1 || die "cmake is missing. Install cmake, gcc, pkgconf, wayland and libpipewire headers, or use a release build."
    command -v pkg-config >/dev/null 2>&1 || die "pkg-config is missing"

    if [ ! -f "$ROOT/tailrtc/.deps/mbedtls-min/include/mbedtls/build_info.h" ] && \
       ! pkg-config --exists mbedtls 2>/dev/null; then
        say "building the bundled Mbed TLS (once, a few minutes)"
        bash "$ROOT/tailrtc/scripts/build_mbedtls_min.sh"
    fi

    cmake -S "$ROOT/linux" -B "$ROOT/build" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$ROOT/build" -j"$(nproc)"
    BIN_SRC="$ROOT/build/tailremote"
fi

[ -x "$BIN_SRC" ] || die "no usable tailremote binary"

say "installing into $PREFIX"
mkdir -p "$PREFIX/bin" "$PREFIX/web"
install -m 755 "$BIN_SRC" "$PREFIX/bin/tailremote"
if [ -d "$ROOT/web" ]; then
    cp -a "$ROOT/web/." "$PREFIX/web/"
fi
install -m 644 "$ROOT/linux/packaging/tailremote-host.service" "$PREFIX/tailremote-host.service"

mkdir -p "$HOME/.local/bin"
ln -sf "$PREFIX/bin/tailremote" "$HOME/.local/bin/tailremote"

# ------------------------------------------------------------- launcher ----
say "installing the TailRemote desktop entry"
APPS_DIR="$HOME/.local/share/applications"
ICON_DIR="$HOME/.local/share/icons/hicolor/scalable/apps"
mkdir -p "$APPS_DIR" "$ICON_DIR"
sed -e "s|@PREFIX@|$PREFIX|g" "$ROOT/linux/packaging/tailremote.desktop" \
    > "$APPS_DIR/tailremote.desktop"
chmod 644 "$APPS_DIR/tailremote.desktop"
if [ -f "$ROOT/web/icon.svg" ]; then
    cp -f "$ROOT/web/icon.svg" "$ICON_DIR/tailremote.svg"
fi
if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$APPS_DIR" >/dev/null 2>&1 || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -f -t "$HOME/.local/share/icons/hicolor" >/dev/null 2>&1 || true
fi

# ---------------------------------------------------------- udev / uinput ----
if [ -r /dev/uinput ] && [ -w /dev/uinput ]; then
    say "/dev/uinput is already writable, skipping the udev step"
else
    say "installing the uinput udev rule (one sudo step)"
    sudo install -Dm644 "$ROOT/linux/packaging/70-tailremote-uinput.rules" "$UDEV_RULE"
    printf 'uinput\n' | sudo tee /etc/modules-load.d/tailremote-uinput.conf >/dev/null
    sudo modprobe uinput || warn "modprobe uinput failed"
    sudo udevadm control --reload-rules
    sudo udevadm trigger --subsystem-match=misc
    sleep 1
    if [ -r /dev/uinput ] && [ -w /dev/uinput ]; then
        say "/dev/uinput is writable"
    else
        warn "/dev/uinput is still not writable. Log out and back in, then run install.sh again."
    fi
fi

# ------------------------------------------------------------- user unit ----
say "installing the systemd user service"
mkdir -p "$HOME/.config/systemd/user"
install -m 644 "$ROOT/linux/packaging/tailremote-host.service" \
    "$HOME/.config/systemd/user/$SERVICE_NAME"
systemctl --user daemon-reload
systemctl --user import-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP 2>/dev/null || true
systemctl --user enable "$SERVICE_NAME"
systemctl --user restart "$SERVICE_NAME"

sleep 2
systemctl --user --no-pager --lines=0 status "$SERVICE_NAME" || true
printf '\n'
"$PREFIX/bin/tailremote" status || true

cat <<EOF

Installed. The host now starts with every Plasma session.

Click "TailRemote" in the app menu (or run: tailremote panel) to open the
TailRemote window.

  Status:  tailremote status
  Logs:    journalctl --user -u $SERVICE_NAME -n 50 --no-pager
  Stop:    systemctl --user stop $SERVICE_NAME

The first viewer connection opens a KDE screen-sharing dialog. Allow the
screen once; the answer is saved in ~/.config/tailremote/portal-token.
EOF
