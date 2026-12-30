#!/bin/sh
# deploy/update.sh and sign-release.sh against made up releases in a folder. Needs no network and no root.
set -u
SRC="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"
trap 'kill $(cat "$T/run/pid" 2>/dev/null) 2>/dev/null; rm -rf "$T"' EXIT
A="$T/app" S="$T/app/scripts" ST="$T/state" R="$T/releases"
fail() { echo "FAILED: $*" >&2; exit 1; }
is() { [ "$2" = "$3" ] || fail "$1: got '$2', not '$3'"; }
up() { sh "$S/update.sh" "$@" 2>>"$T/log" | tail -n 1; }

mkdir -p "$A/bin" "$S" "$ST" "$T/run" "$R/latest/download"
cp "$SRC/deploy/update.sh" "$S/"
cat > "$S/update.conf" <<CONF
APP=Test-App
URL=file://$R PROTO==file
DEST=$A STATE=$ST RUN=$T/run
PROGRAM=bin/prog START=scripts/start.sh
PIDFILE=$T/run/pid LOG=$T/run/log RUNNING="it runs"
KEEP="bin scripts" SETTLE=2 LV=$T/lv
CONF
cat > "$S/start.sh" <<START
kill \$(cat $T/run/pid 2>/dev/null) 2>/dev/null
cp $A/bin/prog $T/run/prog; chmod 755 $T/run/prog
$T/run/prog > $T/run/log 2>&1 &
echo \$! > $T/run/pid
START
program() { printf '#!/bin/sh\n[ "${1:-}" != --help ] || exit %s\necho %s; echo it runs\n%s\n' "$2" "$1" "$3"; }
program old 0 'exec sleep 60' > "$A/bin/prog"

# The key, and releases made with the real tool
echo secret > "$T/pass"
sign() { # changelog is next to dist/
    UPDATE_PRIVATE_KEY="$T/private.pem" UPDATE_PUBLIC_KEY="$T/public.pem" UPDATE_PASS_FILE="$T/pass" \
        bash "$SRC/deploy/sign-release.sh" "$@" >>"$T/log" 2>&1
}
sign new-key || fail "new-key"
grep -q ENCRYPTED "$T/private.pem" || fail "the private key has no password"
! sign new-key || fail "a key must not be replaced"
printf '## 9.9.9 - x\n- **no**\n## 1.0.1 - x\n\n- **第一点**：a\n- plain\n- **第二点**\n## 1.0.0\n- **no**\n' > "$T/CHANGELOG.md"
release() { # version, app, program text on stdin
    P="$T/pack/$2"; rm -rf "$T/pack"; mkdir -p "$P/bin" "$T/dist" "$R/download/v$1"
    cat > "$P/bin/prog"
    echo "cp \"\$(dirname \"\$0\")/bin/prog\" $A/bin/prog.new && mv -f $A/bin/prog.new $A/bin/prog; echo $1 > $A/scripts/start-note" > "$P/install.sh"
    tar -C "$T/pack" -czf "$T/dist/$2-$1.tar.gz" "$2"
    sign sign "$T/dist/$2-$1.tar.gz" || fail "sign $1"
    cp "$T/dist/$2-$1.tar.gz" "$R/download/v$1/"
    cp "$T/dist/update.txt" "$T/dist/update.txt.sig" "$R/latest/download/"
}
fresh() { rm -f "$ST"/update_*; }

is "without a key" "$(up check 1.0.0)" off
cp "$T/public.pem" "$S/update-key.pem"
is "no release yet" "$(up check 1.0.0)" failed
[ ! -f "$ST/update_day" ] || fail "an attempt without an answer counts as the check of the day"
program new 0 'exec sleep 60' | release 1.0.1 Test-App
is "not again at once" "$(up check 1.0.0)" failed
echo $(($(date +%s) - 3700)) > "$ST/update_tried"
OUT="$(sh "$S/update.sh" check 1.0.0 2>/dev/null)"
is "new version" "$OUT" "version=1.0.1
size=$(wc -c < "$T/dist/Test-App-1.0.1.tar.gz")
note=第一点
note=第二点
new"
# Once a day: today nobody looks any more, tomorrow again.
mv "$R/latest" "$R/away"
is "same day" "$(up check 1.0.0)" new
echo 2000-01-01 > "$ST/update_day"
is "next day without network, still known" "$(up check 1.0.0)" new
is "asked by the user without network" "$(up check 1.0.1 now)" failed
is "next day without network, up to date" "$(up check 1.0.1)" failed
mv "$R/away" "$R/latest"
is "still too early after that attempt" "$(up check 1.0.1)" failed
is "the user need not wait" "$(up check 1.0.1 now)" none
fresh # or the failed attempt just now would hold back the next one
for v in 1.0.1:none 1.0.2:none 1.1.0:none 2.0.0:none 1.0.1-rc.1:new 1.0.0-rc.3:new 0.9.10:new 1.0.10:none; do
    is "installed ${v%:*}" "$(up check "${v%:*}")" "${v#*:}"
done
# What is not signed with our key is not even stored.
fresh
sed -i 's/^version=.*/version=6.6.6/' "$R/latest/download/update.txt"
is "changed manifest" "$(up check 1.0.0)" failed
[ ! -f "$ST/update_found" ] || fail "a bad manifest was stored"
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$T/other.pem" 2>/dev/null
openssl dgst -sha256 -sign "$T/other.pem" -out "$R/latest/download/update.txt.sig" "$R/latest/download/update.txt"
fresh; is "signed by somebody else" "$(up check 1.0.0)" failed
program x 0 '' | release 1.0.1 Other-App
fresh; is "another app of ours" "$(up check 1.0.0)" none

# Downloading
program new 0 'exec sleep 60' | release 1.0.1 Test-App
fresh; is "check" "$(up check 1.0.0)" new
cp "$R/download/v1.0.1/Test-App-1.0.1.tar.gz" "$T/good"
printf 'x' | dd of="$R/download/v1.0.1/Test-App-1.0.1.tar.gz" bs=1 seek=60 conv=notrunc 2>/dev/null
is "changed package" "$(up fetch)" bad
cp "$T/good" "$R/download/v1.0.1/Test-App-1.0.1.tar.gz"
is "fetch" "$(up fetch)" ready

# Gear
for g in '"P" false yes' '"D" true no' '"R" false no' '"N" true no' '"<invalid>" true yes' '"<invalid>" false no' 'gone gone no'; do
    set -- $g
    printf 'case $1 in VAPI_shiftState) echo '"'%s'"';; *) echo %s;; esac\n' "$1" "\"$2\"" > "$T/lv"; sed -i '1i #!/bin/sh' "$T/lv"; chmod 755 "$T/lv"
    is "gear $1 brake $2" "$(up parked)" "$3"
done

# Installing
sh "$S/start.sh"
sh "$S/update.sh" apply >>"$T/log" 2>&1
is "result" "$(cat "$ST/update_result")" "ok 1.0.1"
grep -q new "$T/run/log" && kill -0 "$(cat "$T/run/pid")" || fail "the new version does not run"
[ ! -e "$T/run/update" ] || fail "something is left over"

# One that dies after its start: back to what was there, and not offered again.
program broken 0 'exit 1' | release 1.0.2 Test-App
echo 2000-01-01 > "$ST/update_day"
is "check" "$(up check 1.0.1)" new
is "fetch" "$(up fetch)" ready
sh "$S/update.sh" apply >>"$T/log" 2>&1
is "result" "$(cat "$ST/update_result")" "back 1.0.2"
grep -q new "$T/run/log" && kill -0 "$(cat "$T/run/pid")" || fail "the version before does not run again"
is "scripts are back" "$(cat "$S/start-note")" 1.0.1
[ -z "$(find "$A" -name '*.back')" ] || fail "something is left over"
is "not offered again" "$(up check 1.0.1)" held
is "but the user may try" "$(up check 1.0.1 now)" new
# One that does not even start with these libraries is never installed.
program worse 127 '' | release 1.0.3 Test-App
echo 2000-01-01 > "$ST/update_day"
is "the next one is offered" "$(up check 1.0.1)" new
is "cannot start" "$(up fetch)" bad
is "not offered again" "$(up check 1.0.1)" held
program fine 0 '' | release 1.0.4 Test-App
echo 2000-01-01 > "$ST/update_day"
is "the one after that" "$(up check 1.0.1)" new
echo "[PASS] test_update"
