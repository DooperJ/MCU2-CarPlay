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

# The only files that are accepted, as in the README; the program checks them again (src/app/self_check.h).
CERT_MD5=1c086dbd6461cf7852e1491d85df1bfe
KEY_MD5=8686bc96c046f7c1cea589d99cb1f225

die() { echo "ERROR: $*" >&2; exit 1; }
# Names the files in a folder that are not the right ones.
wrong_creds() {
    [ "$(md5sum < "$1/certificate.p7b" | cut -c1-32)" = "$CERT_MD5" ] || printf ' certificate.p7b'
    [ "$(md5sum < "$1/identity.pk8" | cut -c1-32)" = "$KEY_MD5" ] || printf ' identity.pk8'
}

[ "$(id -u)" = 0 ] || die "run this as root on the car."
# The AMD successor is x86_64 as well: only the processor's name tells.
CPU="$(sed -n 's/^model name[^:]*: *//p' "${CPUINFO:-/proc/cpuinfo}" | head -n 1)"
case "$(uname -m) $CPU" in
    x86_64*Atom*) ;;
    *) die "this car computer is not supported, only MCU2 with an Intel Atom is. Found: ${CPU:-$(uname -m)}. Nothing was installed (不支持这台车机，本程序只支持 Intel Atom 车机)." ;;
esac
[ "$DEST" != /home/thirdparty/carplay ] || [ -d /usr/tesla/UI ] || die "run this on the car, not on your computer."

cd "$SRC"
sha256sum -c SHA256SUMS >/dev/null || die "the package is damaged; download and copy it again."

# Both files or none: a certificate only works with its own key.
CERT="$UPLOAD/certificate.p7b"
KEY="$UPLOAD/identity.pk8"
if [ -f "$CERT" ] && [ -f "$KEY" ]; then
    NEW_CREDS=1
    WRONG="$(wrong_creds "$UPLOAD")"
    [ -z "$WRONG" ] || die "wrong MD5:$WRONG. Nothing was installed. Check both files against the README, section MFi (证书校验未通过，请按 README 的“MFi 证书”一节重新核对 MD5)."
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

WRONG="$(wrong_creds "$DEST/mfi")"
[ -z "$WRONG" ] || echo "WARNING: wrong MD5 of the installed$WRONG: CarPlay will not connect. Put the right files into $UPLOAD and run this again (证书校验未通过，请按 README 的“MFi 证书”一节重新核对 MD5)."
echo "Installed to $DEST. Now start it (the centre screen may go black for about 10 seconds):"
echo "  sh $DEST/scripts/start-carplay.sh"
echo "The uploaded files, including the private key, are still in $UPLOAD; delete them when done."
