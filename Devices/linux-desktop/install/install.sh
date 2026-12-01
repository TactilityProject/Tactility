#!/bin/sh

#
# Usage: install.sh [--autostart | --kiosk | --desktop] [--dpi N]
# Description: Adds Tactility to the application menu of the desktop.
#     --autostart  Tactility also starts when the user logs in to the desktop.
#     --kiosk      Tactility replaces the desktop: the computer boots to the console, and Tactility
#                  runs on it as the whole UI. Requires a reboot.
#     --desktop    Undoes --kiosk: the computer boots to the desktop again. Requires a reboot.
#     --dpi N      Lays out the UI for a screen of N dots per inch. Larger values make the UI larger.
#                  Without it, the DPI is chosen from the size of the screen.
#

set -e

action=""
extra_arguments=""
while [ $# -gt 0 ]; do
    case "$1" in
        --autostart|--kiosk|--desktop)
            action="$1"
            shift
            ;;
        --dpi)
            case "$2" in
                ''|*[!0-9]*)
                    echo "--dpi needs a number"
                    exit 1
                    ;;
            esac
            extra_arguments=" --dpi $2"
            shift 2
            ;;
        *)
            echo "Unknown option: $1"
            exit 1
            ;;
    esac
done

install_dir=$(cd "$(dirname "$0")" && pwd)
applications_dir="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
desktop_file="$applications_dir/tactility.desktop"
profile="$HOME/.profile"
kiosk_begin="# >>> Tactility kiosk >>>"
kiosk_end="# <<< Tactility kiosk <<<"

# The block of older versions, which started Tactility with --wm
legacy_begin="# >>> Tactility window manager >>>"
legacy_end="# <<< Tactility window manager <<<"

remove_kiosk_block() {
    if [ -f "$profile" ]; then
        sed -i "/^$kiosk_begin\$/,/^$kiosk_end\$/d; /^$legacy_begin\$/,/^$legacy_end\$/d" "$profile"
    fi
}

# Raspberry Pi OS only: other distributions set the boot target with systemctl set-default
set_boot_behaviour() {
    if command -v raspi-config > /dev/null; then
        sudo raspi-config nonint do_boot_behaviour "$1"
    else
        echo "raspi-config not found: set the boot target and the auto-login yourself"
    fi
}

case "$action" in
    --kiosk)
        remove_kiosk_block
        # Starts on the first console after the auto-login, as part of the login session (for audio and power off)
        cat >> "$profile" <<PROFILE
$kiosk_begin
if [ "\$(tty)" = "/dev/tty1" ] && [ -z "\$DISPLAY" ] && [ -z "\$WAYLAND_DISPLAY" ]; then
    "$install_dir/Tactility" --kiosk$extra_arguments
fi
$kiosk_end
PROFILE
        # B2: console with auto-login
        set_boot_behaviour B2
        echo "Tactility starts in kiosk mode after a reboot. Undo it with: $0 --desktop"
        exit 0
        ;;
    --desktop)
        remove_kiosk_block
        # B4: desktop with auto-login
        set_boot_behaviour B4
        echo "The desktop starts after a reboot"
        exit 0
        ;;
esac

mkdir -p "$applications_dir"
cat > "$desktop_file" <<DESKTOP
[Desktop Entry]
Type=Application
Name=Tactility
Comment=Tactility operating system
Exec="$install_dir/Tactility"$extra_arguments
Icon=$install_dir/icon.png
Terminal=false
Categories=System;
DESKTOP
echo "Installed $desktop_file"

if [ "$action" = "--autostart" ]; then
    autostart_dir="${XDG_CONFIG_HOME:-$HOME/.config}/autostart"
    mkdir -p "$autostart_dir"
    cp "$desktop_file" "$autostart_dir/"
    echo "Installed $autostart_dir/tactility.desktop"
fi
