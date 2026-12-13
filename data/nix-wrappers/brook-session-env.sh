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

# Desktop apps start in HOME, as on other desktops: GTK's Save As opens at the
# working directory. Launches that inherited / or the boot volume (older
# kernels, D-Bus activation) move to HOME; a deliberate directory is kept.
case "$PWD" in
    / | /boot | /BOOT)
        if [[ -n "${HOME:-}" && -d "$HOME" ]]; then cd -- "$HOME" || :; fi ;;
esac

if [[ -z "${SESSION_MANAGER:-}" && -f /etc/brook-xsmp && -x /nix/profile/bin/brook-xsmp ]]; then
    if brook_xsmp_address=$(/nix/profile/bin/brook-xsmp --print-address); then
        export SESSION_MANAGER="$brook_xsmp_address"
    fi
    unset brook_xsmp_address
fi


export XDG_DATA_DIRS="${XDG_DATA_DIRS:-/usr/share}"
case ":$XDG_DATA_DIRS:" in
    *":/nix/profile/share:"*) ;;
    *) XDG_DATA_DIRS="/nix/profile/share:$XDG_DATA_DIRS" ;;
esac
brook_exports=(/var/lib/flatpak/exports/share)
if (( EUID != 0 )); then
    brook_flatpak_data="${FLATPAK_USER_DIR:-${XDG_DATA_HOME:-${HOME:-/data/home}/.local/share}/flatpak}"
    brook_exports+=("$brook_flatpak_data/exports/share")
fi
for brook_export in "${brook_exports[@]}"; do
    case ":$XDG_DATA_DIRS:" in
        *":$brook_export:"*) ;;
        *) XDG_DATA_DIRS="$XDG_DATA_DIRS:$brook_export" ;;
    esac
done
unset brook_export brook_exports brook_flatpak_data

export XDG_CONFIG_DIRS="${XDG_CONFIG_DIRS:-/nix/profile/etc/xdg:/etc/xdg}"
export GSETTINGS_SCHEMA_DIR="${GSETTINGS_SCHEMA_DIR:-/nix/profile/share/brook/gsettings}"

# Qt's built-in KDE platform theme reads the user's kdeglobals and defaults
# to Breeze. Select it without setting a desktop identity for other toolkits.
if [[ -z "${QT_QPA_PLATFORMTHEME:-}" ]]; then
    export QT_QPA_PLATFORMTHEME=kde KDE_SESSION_VERSION="${KDE_SESSION_VERSION:-6}"
fi
