#!/bin/sh
# Runs the real bolide-syncd against fake_watch_bus.py with phone_sim.py as
# the phone, without a watch or Bluetooth:
#
#   test_syncd.sh /path/to/bolide-syncd
#   test_syncd.sh qemu-arm -L <sysroot> -E LD_LIBRARY_PATH=... /path/to/bolide-syncd
#
# Needs dbus-run-session, python-gobject and sqlite3.
set -eu

if [ -z "${SYNCD_TEST_BUS:-}" ]; then
    [ "$#" -gt 0 ] || { sed -n '2,9s/^# \{0,1\}//p' "$0"; exit 2; }
    SYNCD_TEST_BUS=1 exec dbus-run-session -- sh "$0" "$@"
fi

HERE=$(cd "$(dirname "$0")" && pwd)
TMP=$(mktemp -d)
trap 'kill $(jobs -p) 2>/dev/null || true; rm -rf "$TMP"' EXIT
export DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS"
export HOME="$TMP" XDG_DATA_HOME="$TMP/data" SQLITESTORAGEDB="$TMP/calendar.db"
export TZ=Pacific/Apia SYNCD_TEST_REASON=scheduled
NOW=$(($(date +%s) * 1000))

fail()
{
    echo "FAIL: $*" >&2
    cat "$TMP/syncd.log" >&2
    exit 1
}

# sync <name> <phone_sim arguments>, then the program under test
sync_once()
{
    name=$1
    arguments=$2
    shift 2
    : > "$TMP/syncd.log"
    python3 "$HERE/fake_watch_bus.py" > "$TMP/$name.json" 2> "$TMP/ready" &
    fake=$!
    while ! grep -q ready "$TMP/ready"; do
        kill -0 "$fake" 2>/dev/null || fail "$(cat "$TMP/ready")"
        sleep 0.1
    done
    "$@" > "$TMP/syncd.log" 2>&1 &
    syncd=$!
    # shellcheck disable=SC2086
    python3 "$HERE/phone_sim.py" --now-ms "$NOW" $arguments \
        > "$TMP/$name.log" 2>&1 || fail "$name: $(cat "$TMP/$name.log")"
    [ "$SYNCD_TEST_REASON" != instant ] || kill -TERM "$syncd"
    wait "$syncd" || fail "$name: bolide-syncd ended with an error"
    wait "$fake"
    echo "--- $name"
    cat "$TMP/$name.log"
}

# expect <name> <python expression on the log>
expect()
{
    python3 - "$TMP/$1.json" "$2" <<'PY' || fail "$1: $2"
import json, sys
log = json.load(open(sys.argv[1]))
sys.exit(0 if eval(sys.argv[2]) else str(log))
PY
}

events()
{
    sqlite3 "$SQLITESTORAGEDB" "select count(*) from Components c
        join Calendars k on c.Notebook = k.CalendarId
        where k.Name = 'Phone' and c.DateDeleted = 0"
}

# A phone syncs only after it has paired in the time for that, which is powerd's
# to open and close.
SYNCD_TEST_REASON=pairing
sync_once paired "--set empty --only link" "$@"
expect paired 'log["finished"] == ["synced", ["link"]]'
expect paired 'log["set"] == []'
expect paired 'sorted(log["advertised"]) == ["a001", "b001"]'
SYNCD_TEST_REASON=scheduled

sync_once first "--set full" "$@"
expect first 'log["finished"][0] == "synced"'
expect first 'sorted(log["finished"][1]) == ["link", "microcore"]'
expect first 'log["shown"] == 50 and log["vibrations"] == 1'
expect first 'log["advertised"] == ["a001"]'
expect first 'all("encrypt" in f for flags in log["flags"].values()
    for f in flags)'
# A new phone cannot pair in a scheduled sync.
expect first 'log["set"] == [["Pairable", False], ["Pairable", True]]'
[ "$(events)" = 201 ] || fail "events: $(events)"
[ "$(stat -c %a "$XDG_DATA_HOME/bolide-syncd/contacts.json")" = 600 ] ||
    fail "contacts are readable by others"

# The program runs in another time zone than the phone.
expect first 'len(log["clock"]) == 1 and "/" in log["clock"][0]'

# The same again: every digest is known.
sync_once again "--set full" "$@"
[ "$(grep -c unchanged "$TMP/again.log")" = 3 ] || fail "sent again"

sync_once smaller "--only link" "$@"
[ "$(events)" = 3 ] || fail "events: $(events)"
sync_once empty "--set empty --only link" "$@"
[ "$(events)" = 0 ] || fail "events: $(events)"

# An instant sync goes on until powerd stops it, and lets go of the phone.
SYNCD_TEST_REASON=instant
sync_once live "--set full --stay" "$@"
expect live 'log["finished"][0] == "synced" and log["set"] == []'
expect live 'log["searches"] == [False]'
expect live 'log["holds"][0] == 30000 and log["disconnects"] == 1'

# No message text or names in the log.
for name in "Test " "Not bold" +1000; do
    ! grep -q -- "$name" "$TMP/syncd.log" || fail "the log shows data"
done
echo "PASS: bolide-syncd"
