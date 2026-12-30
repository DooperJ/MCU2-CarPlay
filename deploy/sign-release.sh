#!/usr/bin/env bash
# Offers a published release of an app to the cars: makes update.txt and its signature (see update.sh). Runs on
# the computer that has the private key, never on GitHub. One key for all apps.
#
#   sign-release.sh new-key            makes the key pair, once. Asks for a password. The private key goes to
#                                      $UPDATE_PRIVATE_KEY, the public one to deploy/update-key.pem (to be committed)
#   sign-release.sh sign <package>     <app>/dist/<name>-<version>.tar.gz, as published -> update.txt, update.txt.sig
#                                      next to it. Upload both to the release: then the cars see it.
#
# Without the private key no installed version can be updated any more: keep a copy elsewhere.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
PRIVATE="${UPDATE_PRIVATE_KEY:-$HERE/../../identity/update/private.pem}"
PUBLIC="${UPDATE_PUBLIC_KEY:-$HERE/update-key.pem}"
PASS=(); [ -z "${UPDATE_PASS_FILE:-}" ] || PASS=(-pass "file:$UPDATE_PASS_FILE")
umask 077

case "${1:-}" in
new-key)
    [ ! -e "$PRIVATE" ] && [ ! -e "$PUBLIC" ] || { echo "there is a key already; cars that have it accept no other one" >&2; exit 1; }
    mkdir -p "$(dirname "$PRIVATE")"
    openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -aes-256-cbc "${PASS[@]}" -out "$PRIVATE"
    openssl pkey -in "$PRIVATE" "${PASS[@]/#-pass/-passin}" -pubout -out "$PUBLIC"
    chmod 644 "$PUBLIC"
    ;;
sign)
    FILE="$2"; OUT="$(dirname "$FILE")"
    CHANGES="${CHANGES:-$OUT/../CHANGELOG.md}"
    read -r APP VERSION < <(basename "$FILE" | sed -nE 's/^([A-Za-z0-9-]+)-([0-9]+\.[0-9]+\.[0-9]+)\.tar\.gz$/\1 \2/p') || true
    [ -n "${VERSION:-}" ] || { echo "not the package of a final version: $FILE" >&2; exit 1; }
    {
        echo "app=$APP"
        echo "version=$VERSION"
        echo "size=$(stat -c %s "$FILE")"
        echo "sha256=$(sha256sum "$FILE" | cut -d' ' -f1)"
        # What the car shows: the bold beginnings of the first points of the changelog, or lines from NOTES.
        if [ -n "${NOTES:-}" ]; then printf '%s\n' "$NOTES"; else
            awk -v v="$VERSION" '/^## /{on = ($2 == v); next} on' "$CHANGES" | sed -nE 's/^- \*\*([^*]+)\*\*.*/\1/p'
        fi | head -n 3 | sed 's/^/note=/'
    } > "$OUT/update.txt"
    openssl dgst -sha256 -sign "$PRIVATE" "${PASS[@]/#-pass/-passin}" -out "$OUT/update.txt.sig" "$OUT/update.txt"
    openssl dgst -sha256 -verify "$PUBLIC" -signature "$OUT/update.txt.sig" "$OUT/update.txt"
    chmod 644 "$OUT/update.txt" "$OUT/update.txt.sig"
    cat "$OUT/update.txt"
    ;;
*) sed -n '2,13s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
