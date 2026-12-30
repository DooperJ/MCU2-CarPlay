#!/usr/bin/env bash
# Deploy built native carplayd + Offline MFi 3.0 creds + polished tesla.carplay icon + scripts
# to Tesla MCU2 (/home/thirdparty/carplay/) over SSH (key login as root). Does not start anything.
#
# Usage: ./deploy/install-to-car.sh [user@]host     (or a Host from ~/.ssh/config)
#   BWLIMIT=40 ...       limit the upload to 40 KB/s, for a weak mobile link
#   WAIT_ONLINE=900 ...  keep trying this many seconds while the car is offline (default 60)
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

BIN="$REPO_DIR/build/carplayd"
SHELL_BIN="$REPO_DIR/build/carplay-shell"
MFI_DIR="$REPO_DIR/identity/offline-mfi"
# No shared connection: when the mobile link drops, a retry must get a new one.
SSH_OPTS="-o BatchMode=yes -o ConnectTimeout=40 -o ServerAliveInterval=10 -o ServerAliveCountMax=9 -o ControlPath=none"
HOST="${1:-${CAR_SSH_HOST:-}}"
if [ -z "$HOST" ]; then
    echo "Usage: $0 [user@]host" >&2
    exit 2
fi

if [ ! -x "$BIN" ] || [ ! -x "$SHELL_BIN" ]; then
    echo "ERROR: $BIN or $SHELL_BIN not built yet. Run cmake --build first." >&2
    exit 1
fi
if [ ! -f "$MFI_DIR/certificate.p7b" ] || [ ! -f "$MFI_DIR/identity.pk8" ]; then
    echo "ERROR: Offline MFi credentials missing in $MFI_DIR (certificate.p7b, identity.pk8); see README" >&2
    exit 1
fi

# Everything is staged here first, exactly as it will lie in /home/thirdparty/carplay/.
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/bin" "$WORK/mfi" "$WORK/scripts" "$WORK/webapp"
strip -o "$WORK/bin/carplayd" "$BIN"
strip -o "$WORK/bin/carplay-shell" "$SHELL_BIN"
cp "$MFI_DIR/certificate.p7b" "$MFI_DIR/identity.pk8" "$WORK/mfi/"
cp "$SCRIPT_DIR"/{mount-webapp,start-carplay,stop-carplay,collect-logs,send-feedback,update}.sh "$SCRIPT_DIR/update.conf" "$SCRIPT_DIR/bsa-kafel-overlay/bsa-dg-overlay.sh" "$WORK/scripts/"
[ ! -f "$SCRIPT_DIR/update-key.pem" ] || cp "$SCRIPT_DIR/update-key.pem" "$WORK/scripts/"
cp -r "$REPO_DIR"/webapp/tesla.carplay* "$WORK/webapp/"
(cd "$WORK" && find . -type f ! -name SHA256SUMS | LC_ALL=C sort | xargs sha256sum > SHA256SUMS)

DEST="/home/thirdparty/carplay"
STAGE="$DEST/incoming" # kept after a failure: the next try resumes there
# KB/s, 0 = no limit. An upload that fills a weak mobile link can starve the SSH keepalives and get cut off.
BWLIMIT="${BWLIMIT:-0}"
# While the car is offline nothing is lost by waiting: only broken transfers count as tries.
wait_online() {
    local end=$((SECONDS + ${WAIT_ONLINE:-60}))
    until timeout 60 ssh $SSH_OPTS "$HOST" true 2>/dev/null; do
        [ "$SECONDS" -lt "$end" ] || { echo "ERROR: $HOST is not reachable." >&2; exit 1; }
        sleep 10
    done
}
upload() {
    timeout 60 ssh $SSH_OPTS "$HOST" "umask 077; mkdir -p $STAGE" || return
    # Files that are the same as the installed ones are copied over there.
    timeout 900 rsync -rz --bwlimit="$BWLIMIT" --partial --checksum --delete --copy-dest="$DEST" \
        --chmod=D700,F600 --timeout=150 -e "ssh $SSH_OPTS" "$WORK/" "$HOST:$STAGE/"
}

echo "[deploy] Uploading $(du -sh "$WORK" | awk '{print $1}') to $HOST:$STAGE/ ..."
for try in 1 2 3 4 5 6 7 8 9 10; do
    wait_online
    if upload; then break; fi
    [ "$try" -lt 10 ] || { echo "ERROR: upload failed; the installed version was not touched. Run again to resume." >&2; exit 1; }
    echo "[deploy] Connection lost, resuming ($try)..."
done

echo "[deploy] Verifying on the car, then activating..."
wait_online
timeout 60 ssh $SSH_OPTS "$HOST" "DEST=$DEST STAGE=$STAGE sh -s" <<'REMOTE'
set -eu
cd "$STAGE"
sha256sum -c SHA256SUMS >/dev/null
mkdir -p "$DEST/bin" "$DEST/mfi" "$DEST/scripts" "$DEST/webapp/tesla.carplay" "$DEST/webapp/tesla.carplayfull" "$DEST/state/pairings"
chmod 700 "$DEST/mfi" "$DEST/state" "$DEST/state/pairings"
# One previous version for going back: bin/ and scripts/ belong together.
if [ -f "$DEST/bin/carplayd" ] && ! cmp -s bin/carplayd "$DEST/bin/carplayd"; then
    rm -rf "$DEST/previous.new"
    mkdir "$DEST/previous.new"
    cp -a "$DEST/bin" "$DEST/scripts" "$DEST/previous.new/"
    rm -rf "$DEST/previous"
    mv "$DEST/previous.new" "$DEST/previous"
fi
chmod 644 bin/* scripts/* webapp/*/* mfi/certificate.p7b
chmod 600 mfi/identity.pk8
for f in $(sed 's/^[0-9a-f]* *//' SHA256SUMS); do mv -f "$f" "$DEST/$f"; done
cd "$DEST"
sha256sum -c "$STAGE/SHA256SUMS" >/dev/null
rm -rf "$STAGE"
echo "[deploy] Installed; previous version kept in $DEST/previous/"
REMOTE

echo "[deploy] Done! Start on car with:"
echo "  ssh $HOST 'sh /home/thirdparty/carplay/scripts/start-carplay.sh'"
echo "Add --refresh-icon after a reboot or when the icon changed (restarts the centre screen)."
