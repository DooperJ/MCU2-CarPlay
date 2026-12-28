#!/bin/sh
# Packs everything needed to find out why wireless CarPlay does not connect or why a call has no sound.
# Runs on the car, as root, and only reads:
#
#   sh /home/thirdparty/carplay/scripts/collect-logs.sh [HOURS]      (default: the last 6 hours)
#
# MINUTES=30 instead of HOURS takes only the lines of that time; OUT=<file> names the package.
#
# Run it before restarting the car: carplayd's log lies in memory. Link keys, passwords, Wi-Fi names and
# most of each Bluetooth/Wi-Fi address are blanked out. Phone names stay: look through it before
# passing it on.
set -u
PATH=$PATH:/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/bin; export PATH LC_ALL=C

HOURS="${1:-6}"
RUN="/run/thirdparty/carplay"
STATE="/home/thirdparty/carplay/state"
STAMP="$(date '+%m%d-%H%M%S')"
D="$RUN/diag-$STAMP"
OUT="${OUT:-$RUN/carplay-logs-$STAMP.tar.gz}"
MIN="${MINUTES:-$((HOURS * 60))}"
SINCE=""
[ -z "${MINUTES:-}" ] || SINCE="$(date -d "@$(($(date +%s) - MINUTES * 60))" '+%m-%d_%H:%M:%S')"
umask 077
mkdir -p "$D" || exit 1
trap 'rm -rf "$D"' EXIT

mask() {
    sed -E -e 's/(([0-9a-fA-F]{2}[: ]){15}[0-9a-fA-F]{2})/<key>/g' -e 's/\b[0-9a-fA-F]{32}\b/<key>/g' \
        -e 's/([0-9a-fA-F]{2}:){4}([0-9a-fA-F]{2}:[0-9a-fA-F]{2})/xx:\2/g' \
        -e 's/\b[0-9a-fA-F]{8}([0-9a-fA-F]{4})\b/xx\1/g' -e 's/\+?[0-9]{11,15}\b/<number>/g' \
        -e "s/(ssid|SSID)( ?[=:]? ?)([\"'])[^\"']*[\"']/\1\2<hidden>/g" -e 's/SSID: .*/SSID: <hidden>/' \
        -e 's/(psk|passphrase|Passphrase)([^ ]?[=:] ?).*/\1\2<hidden>/'
}
# With MINUTES: lines start with [year-]month-day_time; those without a time belong to the one before.
recent() {
    if [ -z "$SINCE" ]; then cat; else
        awk -v since="$SINCE" '{ t = $0; sub(/^20[0-9][0-9]-/, "", t) }
            t ~ /^[0-9][0-9]-[0-9][0-9]_[0-9][0-9]:/ { on = substr(t, 1, 14) >= since } on'
    fi
}
# A car service's log of the last hours, current and rotated ones, only the lines that matter.
service_log() { # name, pattern
    [ -d "/var/log/$1" ] || return 0
    private='metadata|title|artist|album|caller|contact|phonebook|vcard|callerId|message|number'
    { find "/var/log/$1" -name '@*' -mmin "-$MIN" | sort | while read -r f; do
          case "$(head -c 2 "$f" | od -An -tx1 | tr -d ' ')" in 1f8b) zcat "$f" ;; *) cat "$f" ;; esac
      done; cat "/var/log/$1/current"; } 2>/dev/null | recent | grep -aE "$2" | grep -aviE "$private" | tail -n 30000 | mask > "$D/$1.txt"
}

for f in "$RUN"/carplayd.log*; do [ -f "$f" ] && recent < "$f" | mask > "$D/$(basename "$f")"; done

{
    echo "== time, version"; date; uptime; cat /etc/version 2>/dev/null | head -3
    sha256sum "$RUN/carplayd" 2>/dev/null | cut -c1-16
    tr '\0' ' ' < "/proc/$(pgrep -x carplayd | head -1)/cmdline" 2>/dev/null; echo
    echo "== settings"; cat "$STATE/settings.properties" 2>/dev/null
    echo "== wireless phones paired in CarPlay: $(grep -c '\.link_key=' "$STATE/wireless_bt.properties" 2>/dev/null)"
    echo "== phones the car's own Bluetooth knows"
    grep -oE '<(bd_addr|device_name|Link_key_present)>[^<]*' /var/lib/btd/bt_devices.xml 2>/dev/null
    echo "== processes"
    for p in connmand connmand-worker wpa_supplicant bsa_server btd carplayd; do echo "$p: $(pgrep -x $p | tr '\n' ' ')"; done
    echo "== Bluetooth overlay"; sh /home/thirdparty/carplay/scripts/bsa-dg-overlay.sh status
    echo "== the car's own hands-free call"; timeout 3 lv GUI_hfpCallActive
    echo "== Wi-Fi"; iw dev; iw dev wlan0 link; iw reg get
    timeout 4 dbus-send --system --print-reply --dest=net.connman /net/connman/technology/wifi net.connman.Technology.GetProperties |
        grep -A1 -E '"(Powered|Connected|Tethering)"' | grep -oE '"[A-Za-z]+"|true|false'
    echo "== network"; ip -br addr; ip route; iptables -S INPUT | grep -E 'p2p|vtap|7000'
    echo "== port 7000"; netstat -ltnp 2>/dev/null | grep 7000
    echo "== microphone devices in use"
    for f in /proc/asound/card*/pcm*c/sub*/status; do echo "$f $(head -1 "$f")"; done | grep -v closed
    echo "== crash reports"; ls -l /home/tesla/.crashlogs /home/tesla/.crashlogs_uploaded 2>/dev/null | grep -E 'connmand|btd|bsa|QtCar' | tail -30
} 2>&1 | mask > "$D/state.txt"

dmesg | tail -n 1500 | grep -avE 'flow_ring|audit' | mask > "$D/kernel.txt"
service_log wpa_supplicant '.'
service_log connman 'version|Adding interface|Remove interface|wlan0|p2p-|vtap|error|fail'
service_log btd 'BtLgit|BtRoot|INNOWARE|DM_ABNORMAL'
service_log bsa_server 'Reason :|Key Missing|MGT|pair|Pair|SDP - Rcvd|CreateChroot'
service_log audiod 'command|Pump error|voice|hfp|call'
service_log qtcar-audiod 'command: '
service_log syslog 'crashlog|crashloghelper|exited unexpectedly|hfpCallActive|phoneCallActive|AutoConnect|autoConnect|QtCarBluetooth.*(Transition|connect)'

tar -C "$RUN" -czf "$OUT" "$(basename "$D")" || exit 1
echo "$OUT ($(du -h "$OUT" | cut -f1))"
