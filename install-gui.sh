#!/bin/sh
# Instaluje kamera-gui w katalogu domowym użytkownika (bez sudo).
set -eu

src_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
bin_dir="$HOME/.local/bin"
app_dir="$HOME/.local/share/applications"
icon_dir="$HOME/.local/share/icons/hicolor/scalable/apps"

desktop_dir=""
if [ -f "$HOME/.config/user-dirs.dirs" ]; then
    desktop_dir=$(sed -n 's/^XDG_DESKTOP_DIR="\(.*\)"/\1/p' \
        "$HOME/.config/user-dirs.dirs" | head -n 1)
    case "$desktop_dir" in
        '$HOME'*) desktop_dir="$HOME${desktop_dir#\$HOME}" ;;
    esac
fi
if [ -z "$desktop_dir" ]; then
    desktop_dir="$HOME/Desktop"
fi

mkdir -p "$bin_dir" "$app_dir" "$icon_dir"
install -m 0755 "$src_dir/kamera-gui" "$bin_dir/kamera-gui"

icon_path="$icon_dir/kamera-nvr-c.svg"
if [ -f "$src_dir/kamera-nvr-c.svg" ]; then
    install -m 0644 "$src_dir/kamera-nvr-c.svg" "$icon_path"
else
    icon_path="video-display"
fi

if command -v ldd >/dev/null 2>&1; then
    missing=$(ldd "$bin_dir/kamera-gui" 2>/dev/null | grep 'not found' || true)
    if [ -n "$missing" ]; then
        echo "UWAGA: brakuje bibliotek:" >&2
        echo "$missing" >&2
    fi
fi

desktop_file="$app_dir/kamera-nvr-c.desktop"
printf '%s\n' \
    '[Desktop Entry]' \
    'Type=Application' \
    'Name=Kamery NVR (C)' \
    'Comment=Podgląd 8 kamer Hikvision' \
    "Exec=$bin_dir/kamera-gui" \
    "Icon=$icon_path" \
    'Terminal=false' \
    'Categories=AudioVideo;Video;' \
    'StartupNotify=false' > "$desktop_file"
chmod 0644 "$desktop_file"

ask_file="$app_dir/kamera-nvr-c-ask.desktop"
printf '%s\n' \
    '[Desktop Entry]' \
    'Type=Application' \
    'Name=Kamery NVR (C) — adres i logowanie' \
    'Comment=Podgląd 8 kamer Hikvision z oknem adresu i logowania' \
    "Exec=$bin_dir/kamera-gui --ask" \
    "Icon=$icon_path" \
    'Terminal=false' \
    'Categories=AudioVideo;Video;' \
    'StartupNotify=false' > "$ask_file"
chmod 0644 "$ask_file"

desktop_shortcut="$desktop_dir/kamera-nvr-c.desktop"
mkdir -p "$desktop_dir"
printf '%s\n' \
    '[Desktop Entry]' \
    'Type=Application' \
    'Name=Kamery NVR' \
    'Comment=Podgląd 8 kamer Hikvision (adres i logowanie)' \
    "Exec=$bin_dir/kamera-gui --ask" \
    "Icon=$icon_path" \
    'Terminal=false' \
    'Categories=AudioVideo;Video;' \
    'StartupNotify=false' > "$desktop_shortcut"
chmod 0755 "$desktop_shortcut"
if command -v gio >/dev/null 2>&1; then
    gio set "$desktop_shortcut" metadata::trusted true >/dev/null 2>&1 || true
fi

if command -v update-icon-caches >/dev/null 2>&1; then
    update-icon-caches "$HOME/.local/share/icons/hicolor" >/dev/null 2>&1 || true
fi

if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database "$app_dir" >/dev/null 2>&1 || true
fi

echo "Zainstalowano: $bin_dir/kamera-gui"
echo "Skrót w menu: $desktop_file"
echo "Skrót z logowaniem: $ask_file"
echo "Ikona: $icon_path"
echo "Skrót na pulpicie: $desktop_shortcut"
echo "Uruchomienie: $bin_dir/kamera-gui"
echo "Z oknem adresu/logowania: $bin_dir/kamera-gui --ask"
