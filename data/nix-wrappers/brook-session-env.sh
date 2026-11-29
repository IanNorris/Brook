# Sourced by brook-run after PATH is set. The boot-provisioned directory
# contains the session socket. Keep older kernels usable until they update.
export XDG_RUNTIME_DIR="${2:-/run/user}/$EUID" WAYLAND_DISPLAY=wayland-0
if [[ ! -e "$XDG_RUNTIME_DIR" && ! -L "$XDG_RUNTIME_DIR" ]]; then
    export XDG_RUNTIME_DIR="$1/brook-$EUID" WAYLAND_DISPLAY="$1/wayland-0"
    mkdir -p -m 700 -- "$XDG_RUNTIME_DIR" || return 1
fi
if ! [[ -d "$XDG_RUNTIME_DIR" && ! -L "$XDG_RUNTIME_DIR" && -O "$XDG_RUNTIME_DIR" ]] ||
   ! chmod 00700 -- "$XDG_RUNTIME_DIR"; then
    printf 'brook-run: cannot prepare private runtime directory %s\n' "$XDG_RUNTIME_DIR" >&2
    return 1
fi

export XDG_SESSION_TYPE=wayland

export XDG_CONFIG_DIRS="${XDG_CONFIG_DIRS:-/nix/profile/etc/xdg:/etc/xdg}"
export GSETTINGS_SCHEMA_DIR="${GSETTINGS_SCHEMA_DIR:-/nix/profile/share/brook/gsettings}"

# Qt's built-in KDE platform theme reads the user's kdeglobals and defaults
# to Breeze. Select it without setting a desktop identity for other toolkits.
if [[ -z "${QT_QPA_PLATFORMTHEME:-}" ]]; then
    export QT_QPA_PLATFORMTHEME=kde KDE_SESSION_VERSION="${KDE_SESSION_VERSION:-6}"
fi
