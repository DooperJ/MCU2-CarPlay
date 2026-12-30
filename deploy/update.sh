#!/bin/sh
# Updates an app from its GitHub releases. Runs on the car, called by the app itself (src/app/updater.cpp). The
# same for every app: what differs is in update.conf next to it.
#
#   update.sh check <installed version> [now]
#                                         asks GitHub, once a day at most, with "now" in any case. Prints "version=",
#                                         "size=", "note=" and as the last line "new", "none", "failed", "held" (there
#                                         is one, but it did not run here) or "off" (no key: nothing is offered)
#   update.sh fetch                       downloads and checks that version: "ready", "bad" or "failed"
#   update.sh parked                      "yes" or "no"
#   update.sh apply                       installs what was fetched, restarts the app and goes back to the version
#                                         before if the new one does not run. Leaves the outcome in update_result
#
# A release is only taken with a signature made by the key that belongs to update-key.pem. That key is not on
# GitHub, so neither the account nor the network can put anything else on the car.
set -u
PATH=$PATH:/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/bin; export PATH LC_ALL=C

HERE="$(cd "$(dirname "$0")" && pwd)"
KEY="$HERE/update-key.pem"
PROTO="=https" LV=/usr/local/bin/lv SETTLE=15 URL=""
. "$HERE/update.conf" || exit 2
URL="${URL:-https://github.com/$REPO/releases}"
WORK="$RUN/update"
FOUND="$STATE/update_found"   # the last manifest that was in order
umask 077

say() { echo "$*"; exit 0; }
get() { # url file most_bytes seconds
    curl -q -fsSL --proto "$PROTO" --proto-redir "$PROTO" --connect-timeout 10 -m "$4" --max-filesize "$3" -o "$2" "$1"
}
value() { sed -n "s/^$1=//p" "$FOUND" 2>/dev/null | head -n 1; }
# Only x.y.z, as it becomes part of an address and a path. One key signs for all apps: it has to be about this one.
version() { [ "$(value app)" = "$APP" ] && value version | grep -E '^[0-9]{1,4}(\.[0-9]{1,4}){2}$'; }
newer() { # than $2, which may be a candidate like 1.0.0-rc.1
    awk -v a="$1" -v b="$2" 'BEGIN {
        rc = sub(/-.*/, "", b); split(a, x, "."); split(b, y, ".")
        for (i = 1; i <= 3; i++) if (x[i] + 0 != y[i] + 0) exit !(x[i] + 0 > y[i] + 0)
        exit !rc }'
}

case "${1:-}" in
check)
    [ -f "$KEY" ] || say off
    [ "$#" -ge 2 ] || say failed
    NOW_ASKED="${3:-}"
    DAY="$(TZ=CST-8 date +%Y-%m-%d)" NOW="$(date +%s)" NOTHING=none
    ask() {
        # An attempt without an answer does not count, but it is not repeated at once.
        TRIED="$(cat "$STATE/update_tried" 2>/dev/null)"
        AGO="$((NOW - ${TRIED:-0}))"
        [ "$NOW_ASKED" = now ] || [ "$AGO" -ge 3600 ] || [ "$AGO" -lt 0 ] || return 1
        echo "$NOW" > "$STATE/update_tried"
        T="$(mktemp -d)" || return 1
        trap 'rm -rf "$T"' EXIT
        get "$URL/latest/download/update.txt" "$T/update.txt" 8192 30 &&
            get "$URL/latest/download/update.txt.sig" "$T/update.txt.sig" 1024 30 &&
            openssl dgst -sha256 -verify "$KEY" -signature "$T/update.txt.sig" "$T/update.txt" >&2 &&
            cp "$T/update.txt" "$FOUND.new" && mv -f "$FOUND.new" "$FOUND" || return 1
        echo "$DAY" > "$STATE/update_day"
        rm -f "$STATE/update_tried"
    }
    # Without an answer, what was found earlier is still offered.
    { [ "$NOW_ASKED" != now ] && [ "$(cat "$STATE/update_day" 2>/dev/null)" = "$DAY" ]; } || ask || NOTHING=failed
    V="$(version)"
    [ -n "$V" ] && newer "$V" "$2" || say "$NOTHING"
    # Did not run here: wait for the next one, unless the user asks.
    [ "$NOW_ASKED" = now ] || [ "$(cat "$STATE/update_failed" 2>/dev/null)" != "$V" ] || say held
    echo "version=$V"
    echo "size=$(value size)"
    sed -n 's/^note=/note=/p' "$FOUND" | head -n 3
    say new
    ;;
fetch)
    V="$(version)"; SUM="$(value sha256)"; SIZE="$(value size)"
    [ -n "$V" ] && [ "${#SUM}" = 64 ] || say failed
    rm -rf "$WORK"; mkdir -p "$WORK/up" || say failed
    P="$WORK/package.tar.gz"
    for try in 1 2 3; do
        get "$URL/download/v$V/$APP-$V.tar.gz" "$P" "${SIZE:-1}" 300 && break
        [ "$try" != 3 ] || say failed
        sleep 3
    done
    [ "$(sha256sum < "$P" | cut -c1-64)" = "$SUM" ] || { rm -rf "$WORK"; say bad; }
    tar -xzf "$P" -C "$WORK/up" && [ -f "$WORK/up/$APP/install.sh" ] || say failed
    rm -f "$P"
    # Does it start with the libraries of this car at all?
    chmod 755 "$WORK/up/$APP/$PROGRAM" &&
        timeout 10 "$WORK/up/$APP/$PROGRAM" --help >/dev/null || { echo "$V" > "$STATE/update_failed"; say bad; }
    say ready
    ;;
parked)
    lv_() { timeout 2 "$LV" "$1" 2>/dev/null | head -n 1 | tr -d '" '; }
    # The gear is unknown while the car sleeps with its screen on; then the parking brake tells.
    case "$(lv_ VAPI_shiftState)" in
        P) say yes ;;
        D | R | N) say no ;;
        *) [ "$(lv_ VAPI_parkBrakeApplied)" = true ] && say yes || say no ;;
    esac
    ;;
apply)
    V="$(version)"
    [ -n "$V" ] && [ -f "$WORK/up/$APP/install.sh" ] || exit 1
    # Once started, this script is read from its own copy: installing replaces the file.
    if [ "$HERE" != "$WORK" ]; then
        cp "$HERE/update.sh" "$HERE/update.conf" "$WORK/" && exec sh "$WORK/update.sh" apply
        exit 1
    fi
    runs() { # still the same process after a while, and past its start
        PID="$(cat "$PIDFILE" 2>/dev/null)"
        [ -n "$PID" ] || return 1
        n=0
        while [ "$n" -lt "$SETTLE" ]; do
            kill -0 "$PID" 2>/dev/null || return 1
            n=$((n + 1)); sleep 1
        done
        kill -0 "$PID" 2>/dev/null && grep -qF "$RUNNING" "$LOG"
    }
    start() { sh "$DEST/$START" && runs; }
    rm -f "$STATE/update_result"
    echo "== $(date) installing $V"
    rm -rf "$WORK/before"; mkdir "$WORK/before" || exit 1
    for d in $KEEP; do cp -a "$DEST/$d" "$WORK/before/" || exit 1; done
    if sh "$WORK/up/$APP/install.sh" && start; then
        echo "ok $V" > "$STATE/update_result"
        echo "== $V runs"
    else
        echo "== $V does not run, going back"
        echo "$V" > "$STATE/update_failed"
        # File by file, each at once, also where a folder is mounted somewhere.
        (cd "$WORK/before" && find . -type f) | while read -r f; do
            mkdir -p "$DEST/${f%/*}" && cp -a "$WORK/before/$f" "$DEST/$f.back" && mv -f "$DEST/$f.back" "$DEST/$f"
        done
        start && echo "== back" || echo "== the version before does not run either"
        echo "back $V" > "$STATE/update_result"
    fi
    rm -rf "$WORK"
    ;;
*) sed -n '2,18s/^# \{0,1\}//p' "$0"; exit 2 ;;
esac
