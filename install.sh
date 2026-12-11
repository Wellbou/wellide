#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Wellide installer for Linux.
#   curl -fsSL https://raw.githubusercontent.com/Wellbou/wellide/main/install.sh | sh
# Options: --no-tun (skip TUN permissions)  --uninstall
# Env:     WELLIDE_REF=main|v0.2.0   PREFIX=/usr/local   SINGBOX_VERSION=1.14.2
set -eu

c() { printf '\033[35m%s\033[0m\n' "$*"; }
die() { printf '\033[31merror:\033[0m %s\n' "$*" >&2; exit 1; }

REPO=Wellbou/wellide
REF=${WELLIDE_REF:-main}
PREFIX=${PREFIX:-/usr/local}
SB_VER=${SINGBOX_VERSION:-1.14.2}
TUN=1
UNINSTALL=0
for a in "$@"; do
    case $a in
        --no-tun) TUN=0 ;;
        --uninstall) UNINSTALL=1 ;;
        -h|--help)
            printf '%s\n' "Wellide installer: [--no-tun] [--uninstall]"
            exit 0 ;;
        *) die "unknown option: $a" ;;
    esac
done

if [ "$(id -u)" = 0 ]; then SUDO=""; else
    command -v sudo >/dev/null 2>&1 && SUDO=sudo || { command -v doas >/dev/null 2>&1 && SUDO=doas || die "need sudo or doas"; }
fi
USER_NAME=${SUDO_USER:-${DOAS_USER:-}}
if [ -z "$USER_NAME" ] && [ -n "${PKEXEC_UID:-}" ]; then
    USER_NAME=$(id -nu "$PKEXEC_UID" 2>/dev/null || true)
fi
[ -n "$USER_NAME" ] || USER_NAME=$(id -un)

if [ $UNINSTALL = 1 ]; then
    c "removing wellide"
    for f in bin/wellide share/applications/wellide.desktop share/icons/hicolor/scalable/apps/wellide.svg \
             share/icons/hicolor/scalable/apps/wellide-on.svg share/metainfo/io.github.wellbou.wellide.metainfo.xml; do
        $SUDO rm -f "$PREFIX/$f"
    done
    for s in 16 32 48 64 128 256; do $SUDO rm -f "$PREFIX/share/icons/hicolor/${s}x${s}/apps/wellide.png"; done
    $SUDO rm -rf /usr/local/lib/wellide
    $SUDO rm -f /etc/polkit-1/rules.d/49-wellide.rules /etc/polkit-1/rules.d/49-wellide-user-*.rules \
                 /etc/polkit-1/localauthority/50-local.d/49-wellide.pkla
    command -v gtk-update-icon-cache >/dev/null 2>&1 && $SUDO gtk-update-icon-cache -q -t "$PREFIX/share/icons/hicolor" 2>/dev/null || true
    command -v update-desktop-database >/dev/null 2>&1 && $SUDO update-desktop-database -q "$PREFIX/share/applications" 2>/dev/null || true
    c "done (settings kept in ~/.config/wellide)"
    exit 0
fi

# ---------- dependencies ----------
. /etc/os-release 2>/dev/null || true
ID_ALL="${ID:-} ${ID_LIKE:-}"
c "installing build dependencies ($ID_ALL)"
case $ID_ALL in
    *arch*|*manjaro*|*endeavouros*)
        $SUDO pacman -Sy --needed --noconfirm base-devel pkgconf gtk3 json-glib libsoup3 glib-networking ca-certificates libcap curl polkit
        $SUDO pacman -S --needed --noconfirm libayatana-appindicator 2>/dev/null || true
        command -v sing-box >/dev/null 2>&1 || $SUDO pacman -S --needed --noconfirm sing-box 2>/dev/null || true ;;
    *debian*|*ubuntu*|*mint*|*pop*)
        $SUDO apt-get update -qq
        $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq build-essential pkg-config libgtk-3-dev \
            libjson-glib-dev glib-networking libcap2-bin curl ca-certificates tar
        $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq libsoup-3.0-dev \
            || die "libsoup-3.0 is not available on this release (Debian 12+ / Ubuntu 22.04+ needed)"
        $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq pkexec 2>/dev/null || \
            $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq policykit-1 2>/dev/null || true
        $SUDO env DEBIAN_FRONTEND=noninteractive apt-get install -y -qq libayatana-appindicator3-dev 2>/dev/null || true ;;
    *fedora*|*rhel*|*centos*)
        $SUDO dnf install -y gcc make pkgconf-pkg-config gtk3-devel json-glib-devel libsoup3-devel glib-networking ca-certificates libcap polkit curl tar
        $SUDO dnf install -y libayatana-appindicator-gtk3-devel 2>/dev/null || true ;;
    *suse*)
        $SUDO zypper -n install gcc make pkgconf gtk3-devel json-glib-devel libsoup-devel glib-networking ca-certificates libcap-progs polkit curl tar
        $SUDO zypper -n install libayatana-appindicator3-devel 2>/dev/null || true ;;
    *alpine*)
        $SUDO apk add --no-cache build-base pkgconf gtk+3.0-dev json-glib-dev libsoup3-dev glib-networking ca-certificates libcap polkit curl tar
        $SUDO apk add --no-cache libayatana-appindicator-dev 2>/dev/null || true ;;
    *)
        c "unknown distro: make sure gtk3, json-glib, libsoup3, glib-networking, ca-certificates, polkit are installed" ;;
esac

# ---------- sing-box (1.12+ required) ----------
NEED_SB=1
if command -v sing-box >/dev/null 2>&1; then
    SB_CUR=$(sing-box version 2>/dev/null | sed -n 's/^sing-box version \([0-9]*\.[0-9]*\).*/\1/p' | head -n1 || true)
    if [ -n "$SB_CUR" ]; then
        SB_MAJ=${SB_CUR%%.*}; SB_MIN=${SB_CUR#*.}
        if [ "$SB_MAJ" -gt 1 ] || { [ "$SB_MAJ" -eq 1 ] && [ "$SB_MIN" -ge 12 ]; }; then
            NEED_SB=0
        fi
    fi
fi
if [ "$NEED_SB" = 1 ]; then
    case $(uname -m) in
        x86_64) ARCH=amd64 ;; aarch64|arm64) ARCH=arm64 ;; armv7*) ARCH=armv7 ;; i?86) ARCH=386 ;;
        *) die "no sing-box build for $(uname -m); install it manually" ;;
    esac
    c "installing sing-box $SB_VER"
    T=$(mktemp -d)
    curl -fsSL -o "$T/sb.tar.gz" "https://github.com/SagerNet/sing-box/releases/download/v$SB_VER/sing-box-$SB_VER-linux-$ARCH.tar.gz"
    tar -xzf "$T/sb.tar.gz" -C "$T"
    $SUDO install -Dm755 "$T"/sing-box-*/sing-box "$PREFIX/bin/sing-box"
    rm -rf "$T"
    SB="$PREFIX/bin/sing-box"
else
    SB=$(command -v sing-box)
fi

# ---------- build ----------
CLEAN_SRC=""
cleanup() { [ -n "$CLEAN_SRC" ] && rm -rf "$CLEAN_SRC"; }
trap cleanup EXIT
if [ -f Makefile ] && [ -f src/wellide.h ]; then SRC=$(pwd); else
    SRC=$(mktemp -d)
    CLEAN_SRC="$SRC"
    c "downloading wellide ($REF)"
    case $REF in v*) URL="https://github.com/$REPO/archive/refs/tags/$REF.tar.gz" ;;
                 *)  URL="https://github.com/$REPO/archive/refs/heads/$REF.tar.gz" ;; esac
    curl -fsSL "$URL" | tar -xz -C "$SRC" --strip-components=1
fi
c "building"
make -C "$SRC" -j"$(nproc 2>/dev/null || echo 2)"
$SUDO make -C "$SRC" install PREFIX="$PREFIX"
command -v gtk-update-icon-cache >/dev/null 2>&1 && $SUDO gtk-update-icon-cache -q -t "$PREFIX/share/icons/hicolor" 2>/dev/null || true
command -v update-desktop-database >/dev/null 2>&1 && $SUDO update-desktop-database -q "$PREFIX/share/applications" 2>/dev/null || true

# ---------- TUN permissions (same as the in-app button) ----------
if [ $TUN = 1 ]; then
    [ "$USER_NAME" != "root" ] || die "run install.sh via sudo/doas as a normal user (or use --no-tun)"
    case $USER_NAME in *[!a-zA-Z0-9_.-]*) die "unsupported username: $USER_NAME" ;; esac
    c "granting TUN permissions (sing-box copy with CAP_NET_ADMIN)"
    if ! getent group wellide >/dev/null 2>&1; then
        command -v groupadd >/dev/null 2>&1 && $SUDO groupadd -r wellide || $SUDO addgroup -S wellide
    fi
    if command -v usermod >/dev/null 2>&1; then
        $SUDO usermod -aG wellide "$USER_NAME"
    else
        $SUDO adduser "$USER_NAME" wellide
    fi
    $SUDO install -D -o root -g wellide -m 0750 "$SB" /usr/local/lib/wellide/sing-box
    $SUDO setcap cap_net_admin,cap_net_bind_service+ep /usr/local/lib/wellide/sing-box
    if [ -d /etc/polkit-1/rules.d ]; then
        $SUDO install -Dm644 "$SRC/data/49-wellide.rules" /etc/polkit-1/rules.d/49-wellide.rules
        # polkit sees the groups of the running session; this one works before re-login
        T_RULE=$(mktemp)
        sed "s/@USER@/$USER_NAME/g" "$SRC/data/49-wellide-user.rules.in" > "$T_RULE"
        $SUDO install -Dm644 "$T_RULE" "/etc/polkit-1/rules.d/49-wellide-user-$USER_NAME.rules"
        rm -f "$T_RULE"
    fi
    if [ -d /etc/polkit-1/localauthority/50-local.d ]; then
        T_PKLA=$(mktemp)
        cat > "$T_PKLA" <<PKLA
[Wellide TUN systemd-resolved]
Identity=unix-group:wellide;unix-user:$USER_NAME
Action=org.freedesktop.resolve1.set-dns-servers;org.freedesktop.resolve1.set-domains;org.freedesktop.resolve1.set-default-route;org.freedesktop.resolve1.set-dnssec;org.freedesktop.resolve1.set-dns-over-tls;org.freedesktop.resolve1.revert
ResultAny=no
ResultInactive=no
ResultActive=yes
PKLA
        $SUDO install -Dm644 "$T_PKLA" /etc/polkit-1/localauthority/50-local.d/49-wellide.pkla
        rm -f "$T_PKLA"
    fi
fi

c "Wellide installed. Launch it from the menu or run: wellide"
