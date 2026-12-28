#!/bin/sh
# Installs or updates MCU2-CarPlay from an unpacked release package. Runs on the car, as root:
#
#   sh install.sh
#
# certificate.p7b and identity.pk8 are taken from the folder next to the package. When updating they
# may be left out: the installed ones are kept. Starts nothing.
set -eu

SRC="$(cd "$(dirname "$0")" && pwd)"
UPLOAD="$(dirname "$SRC")"
DEST="${DEST:-/home/thirdparty/carplay}"
STAGE="$DEST/incoming"

die() { echo "ERROR: $*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "run this as root on the car."
[ "$(uname -m)" = x86_64 ] || die "this is not an Intel MCU2 (found $(uname -m))."
[ "$DEST" != /home/thirdparty/carplay ] || [ -d /usr/tesla/UI ] || die "run this on the car, not on your computer."

cd "$SRC"
sha256sum -c SHA256SUMS >/dev/null || die "the package is damaged; download and copy it again."

# Both files or none: a certificate only works with its own key.
CERT="$UPLOAD/certificate.p7b"
KEY="$UPLOAD/identity.pk8"
if [ -f "$CERT" ] && [ -f "$KEY" ]; then
    NEW_CREDS=1
elif [ -f "$CERT" ] || [ -f "$KEY" ]; then
    die "certificate.p7b and identity.pk8 must both be in $UPLOAD."
elif [ -f "$DEST/mfi/certificate.p7b" ] && [ -f "$DEST/mfi/identity.pk8" ]; then
    NEW_CREDS=0
else
    die "MFi credentials missing: put certificate.p7b and identity.pk8 into $UPLOAD (see README)."
fi

# Copied completely first; moving into place afterwards stays on the same file system.
umask 077
mkdir -p "$DEST"
rm -rf "$STAGE"
mkdir "$STAGE"
trap 'rm -rf "$STAGE"' EXIT
cp -R bin scripts webapp SHA256SUMS "$STAGE/"
mkdir "$STAGE/mfi"
if [ "$NEW_CREDS" = 1 ]; then cp "$CERT" "$KEY" "$STAGE/mfi/"; fi
cd "$STAGE"
sha256sum -c SHA256SUMS >/dev/null || die "copying to $DEST failed; is the disk full?"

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
chmod 644 bin/* scripts/* webapp/*/*
for f in bin/* scripts/* webapp/*/*; do mv -f "$f" "$DEST/$f"; done
if [ "$NEW_CREDS" = 1 ]; then
    chmod 644 mfi/certificate.p7b
    chmod 600 mfi/identity.pk8
    mv -f mfi/certificate.p7b mfi/identity.pk8 "$DEST/mfi/"
fi

echo "Installed to $DEST. Now start it (the centre screen may go black for about 10 seconds):"
echo "  sh $DEST/scripts/start-carplay.sh"
echo "The uploaded files, including the private key, are still in $UPLOAD; delete them when done."
