#!/bin/sh
# CarPlay Native Menu Icon Bind-Mount Helper
# Persists static manifest/icon under /home/thirdparty/carplay/webapp/
# Stages combined web-apps into /run/thirdparty/carplay/web-apps/ (tmpfs) and bind-mounts.
# Zero writes to read-only SquashFS rootfs; cold reboot reverts cleanly to stock.

set -eu

PERSIST_ROOT="/home/thirdparty/carplay/webapp"
APPS="tesla.carplay tesla.carplayfull" # the card with the menu icon, and the hidden full screen window
STAGE_ROOT="/run/thirdparty/carplay"
STAGE_DIR="$STAGE_ROOT/web-apps"
TARGET="/usr/tesla/UI/assets/web-apps"

is_mounted() {
    grep -q " $TARGET " /proc/mounts 2>/dev/null
}

restart_qtcar_safely() {
    echo "[carplay-webapp] Restarting /service/qtcar..."
    sv restart /service/qtcar
    sleep 10
    NEW_PID=$(pidof QtCar 2>/dev/null || true)
    if [ -z "$NEW_PID" ]; then
        echo "[carplay-webapp] ERROR: QtCar did not come up; rolling back mount!" >&2
        if is_mounted; then umount "$TARGET" || true; fi
        sv restart /service/qtcar || true
        exit 1
    fi
    echo "[carplay-webapp] QtCar healthy (PID=$NEW_PID)"
}

do_mount() {
    NO_RESTART=0
    if [ "${1:-}" = "--no-restart" ]; then NO_RESTART=1; fi

    for app in $APPS; do
        if [ ! -f "$PERSIST_ROOT/$app/webapp.json" ] || [ ! -f "$PERSIST_ROOT/$app/config" ]; then
            echo "[carplay-webapp] ERROR: Missing assets in $PERSIST_ROOT/$app" >&2
            exit 1
        fi
    done

    if is_mounted; then
        echo "[carplay-webapp] Updating $APPS in-place on existing bind-mount at $TARGET (preserving siblings)..."
        for app in $APPS; do
            rm -rf "$TARGET/$app.new"
            cp -a "$PERSIST_ROOT/$app" "$TARGET/$app.new"
            chmod -R a+rX "$TARGET/$app.new"
            rm -rf "$TARGET/$app"
            mv "$TARGET/$app.new" "$TARGET/$app"
        done
    else
        rm -rf "$STAGE_DIR"
        mkdir -p "$STAGE_DIR"
        cp -a "$TARGET/." "$STAGE_DIR/"
        for app in $APPS; do cp -a "$PERSIST_ROOT/$app" "$STAGE_DIR/$app"; done
        chmod -R a+rX "$STAGE_DIR"

        mount --bind "$STAGE_DIR" "$TARGET"
        echo "[carplay-webapp] Bind-mounted $STAGE_DIR -> $TARGET"
    fi

    if [ "$NO_RESTART" -eq 0 ]; then
        restart_qtcar_safely
    fi
}

do_umount() {
    if is_mounted; then
        umount "$TARGET"
        echo "[carplay-webapp] Unmounted $TARGET"
    fi
    rm -rf "$STAGE_DIR"
    restart_qtcar_safely
}

do_status() {
    if is_mounted; then
        echo "MOUNTED: yes"
        grep " $TARGET " /proc/mounts
    else
        echo "MOUNTED: no"
    fi
    ls -la "$TARGET"/tesla.carplay* 2>/dev/null || true
    ls -la /opt/games/run/i2v/*carplay* 2>/dev/null || true
}

case "${1:-status}" in
    mount)  do_mount "${2:-}" ;;
    umount) do_umount ;;
    status) do_status ;;
    *)
        echo "Usage: $0 {mount [--no-restart]|umount|status}" >&2
        exit 2
        ;;
esac
