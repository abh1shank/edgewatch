#!/bin/sh

set -eu

ROOT="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"

DTBO="$ROOT/dts/edgewatch.dtbo"

if [ -d /boot/firmware/overlays ]; then

    OVERLAY_DIR="/boot/firmware/overlays"
    CONFIG="/boot/firmware/config.txt"

elif [ -d /boot/overlays ]; then

    OVERLAY_DIR="/boot/overlays"
    CONFIG="/boot/config.txt"

else

    echo "Could not locate Raspberry Pi overlay directory."
    exit 1
fi

if [ "$(id -u)" -eq 0 ]; then
    SUDO=""
else
    SUDO="sudo"
fi

echo "Building Device Tree overlay..."

make -C "$ROOT" overlay

echo "Installing edgewatch.dtbo..."

$SUDO cp \
    "$DTBO" \
    "$OVERLAY_DIR/edgewatch.dtbo"

if grep -qxF \
    "dtoverlay=edgewatch" \
    "$CONFIG"; then

    echo "dtoverlay=edgewatch already present."

else

    echo "Backing up $CONFIG..."

    $SUDO cp \
        "$CONFIG" \
        "$CONFIG.edgewatch-backup"

    echo "Adding dtoverlay=edgewatch..."

    printf '%s\n' \
        "dtoverlay=edgewatch" |
        $SUDO tee -a "$CONFIG" \
        >/dev/null
fi

echo
echo "Overlay installed."
echo "Reboot the Raspberry Pi before loading the driver."
