#!/bin/sh
# Sends one report from the "问题反馈" part of the settings: the kind of problem and, while the server
# still takes some that day, the logs of the last 30 minutes. Called by carplayd:
#
#   send-feedback.sh <connect|sound|call|picture|touch|other> <carplayd version> <wired|wireless|none>
#
# The last line of the output is the result: "ok <number> <sent|full|nolog>",
# "refused car" (one report per car and day), "refused full" or "failed".
set -u
PATH=$PATH:/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/bin; export PATH LC_ALL=C

URL="${FEEDBACK_URL:-https://carplay-fb.dooperj.top}"
STATE="${STATE:-/home/thirdparty/carplay/state}"
HERE="$(cd "$(dirname "$0")" && pwd)"
umask 077

DAY="$(TZ=CST-8 date +%Y-%m-%d)" # the server counts in Beijing time
[ "$(cat "$STATE/feedback_day" 2>/dev/null)" != "$DAY" ] || { echo "refused car"; exit 0; }

# Only so that one car sends one report a day: random, says nothing about the car.
CAR="$(cat "$STATE/feedback_id" 2>/dev/null)"
if [ "${#CAR}" != 16 ]; then
    CAR="$(od -An -N8 -tx1 /dev/urandom | tr -d ' \n')"
    echo "$CAR" > "$STATE/feedback_id"
fi

ANSWER="$(curl -sS -f --connect-timeout 10 -m 20 --data-urlencode "kind=$1" --data-urlencode "version=$2" \
    --data-urlencode "link=$3" --data-urlencode "firmware=$(head -1 /etc/customer-version 2>/dev/null)" \
    --data-urlencode "car=$CAR" "$URL/v1/reports")" || { echo failed; exit 1; }
value() { printf '%s\n' "$ANSWER" | sed -n "s/^$1=\([0-9A-Za-z]*\)\$/\1/p" | head -1; }
ID="$(value id)"; LOG="$(value log)"; TOKEN="$(value token)"
NO="$(value refused)"
[ "$NO" != car ] || echo "$DAY" > "$STATE/feedback_day"
[ -z "$NO" ] || { echo "refused $NO"; exit 0; }
[ -n "$ID" ] || { echo failed; exit 1; }
echo "$DAY" > "$STATE/feedback_day"

if [ "$LOG" = yes ]; then
    LOG=nolog
    TMP="$(mktemp -d)" || { echo "ok $ID nolog"; exit 0; }
    trap 'rm -rf "$TMP"' EXIT
    if MINUTES=30 OUT="$TMP/logs.tar.gz" timeout 40 nice -n 10 sh "$HERE/collect-logs.sh" >/dev/null &&
       curl -sS -f --connect-timeout 10 -m 100 -T "$TMP/logs.tar.gz" "$URL/v1/reports/$TOKEN/log" >/dev/null; then
        LOG=sent
    fi
fi
echo "ok $ID $LOG"
