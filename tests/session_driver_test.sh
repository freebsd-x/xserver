#!/bin/sh
# freebsdx-session and the computer's Vulkan driver: who gets it, and how a desktop goes
# on without it. The desktop is a stand-in that notes the driver it was given and then
# does what the test says; no card is opened.
# usage: session_driver_test.sh FREEBSDX-SESSION
set -u
SESSION="$1"
T="$(mktemp -d)" || exit 1
trap 'rm -rf "$T"' EXIT
BIN="$T/bin"
mkdir -p "$BIN"

# Each start takes the next word of $T/plan: up:N makes the socket, then ends with N;
# N ends with N at once; hang never comes up.
cat > "$BIN/freebsdx" <<'EOS'
#!/bin/sh
echo "icd=${VK_ICD_FILENAMES:-none} files=${VK_DRIVER_FILES:-none} only=${VK_LOADER_DRIVERS_SELECT:-any}" >> "$T/starts"
read -r now rest < "$T/plan"
echo "$rest" > "$T/plan"
case "$now" in
up:*) rm -f "$XBUS_SOCKET"
      python3 -c 'import socket,sys; socket.socket(socket.AF_UNIX).bind(sys.argv[1])' "$XBUS_SOCKET"
      sleep 1.5; exit "${now#up:}" ;;
hang) i=0; while [ $i -lt 100 ]; do sleep 0.2; i=$((i + 1)); done ;;
*) exit "$now" ;;
esac
EOS
chmod +x "$BIN/freebsdx"

# expect NAME STATUS PLAN ARGS [-BREAK] LINES...: each in a folder of its own, all at once.
# LINES: what each start was given. BREAK: what's wrong with the driver or its setting.
n=0
expect() {
    n=$((n + 1))
    one "$T/$n" "$@" > "$T/$n.out" 2>&1 &
}
one() {
    T="$1" name="$2" status="$3" args="$5"
    mkdir -p "$T/drv" "$T/home"
    icd="$T/drv/card.json"
    : > "$T/drv/libcard.so"
    : > "$T/card128"
    echo '{ "ICD": { "library_path": "'"$T/drv/libcard.so"'" } }' > "$icd"
    echo "$icd" > "$T/setting"
    echo "$4" > "$T/plan"
    shift 5
    case "$1" in
    -card) rm "$T/card128"; shift ;;
    -library) rm "$T/drv/libcard.so"; shift ;;
    -name) echo '{}' > "$icd"; shift ;;
    -manifest) rm "$icd"; shift ;;
    -empty) : > "$T/setting"; shift ;;
    -setting) rm "$T/setting"; shift ;;
    esac
    : > "$T/starts"
    for l in "$@"; do
        case "$l" in
        with) echo "icd=$icd files=$icd only=any" ;;
        without) echo "icd=none files=none only=any" ;;
        soft) echo "icd=none files=none only=lvp_icd*" ;;
        esac
    done > "$T/want"
    # shellcheck disable=SC2086  # args: words
    env -u VK_ICD_FILENAMES -u VK_DRIVER_FILES -u VK_LOADER_DRIVERS_SELECT T="$T" HOME="$T/home" \
        XDG_STATE_HOME="$T/state" XBUS_SOCKET="$T/sock" FBX_TEST_VULKAN_DRIVER="$T/setting" \
        FBX_TEST_CARDS="$T/card" FBX_TEST_START_SECONDS=5 FBX_TEST_SOON="${SOON:-60}" \
        sh "$SESSION" "$BIN/freebsdx" $args > "$T/said" 2>&1
    got=$?
    if [ "$got" -ne "$status" ] || ! cmp -s "$T/starts" "$T/want"; then
        echo "FAIL: $name: status $got (wanted $status); started:"; cat "$T/starts"
        echo "wanted:"; cat "$T/want"; echo "said:"; cat "$T/said"
        return 1
    fi
    echo "ok: $name"
}

D="--session --headless"
expect "a desktop gets the driver" 0 "up:0" "$D" with
expect "the sign-in screen doesn't" 0 "0" "--sign-in-only --headless" without
expect "the sign-in screen doesn't, asked the other way round" 0 "0" "--headless --sign-in-only" without
expect "restarted, it keeps the driver" 0 "up:75 up:0" "$D" with with
expect "the GPU stopped: in software, with no driver named" 0 "up:76 0" "$D" with soft
expect "it never came up: once more without" 0 "1 up:0" "$D" with without; failed=$n
expect "nor without it: ended, not tried for ever" 3 "1 3 0" "$D" with without
expect "it hangs: ended, and once more without" 0 "hang 0" "$D" with without
expect "an error after it came up ends the session" 5 "up:5 0" "$D" with
expect "a signal soon after it came up: once more without" 0 "up:139 0" "$D" with without
SOON=1; expect "a signal later on ends the session" 139 "up:139 0" "$D" with; SOON=60
expect "and in software too" 139 "up:139 up:139 0" "$D" with without
expect "signed out at once: not started again" 0 "0 0" "$D" with
expect "no card" 0 "0" "$D" -card without
expect "no library" 0 "0" "$D" -library without
expect "a manifest that names none" 0 "0" "$D" -name without
expect "no manifest" 0 "0" "$D" -manifest without
expect "an empty setting" 0 "0" "$D" -empty without
expect "no setting" 4 "4 0" "$D" -setting without; quiet=$n
wait

i=0
while [ "$i" -lt "$n" ]; do i=$((i + 1)); cat "$T/$i.out"; done
bad=0
[ "$(cat "$T"/*.out | grep -c '^ok: ')" -eq "$n" ] || bad=1
[ -f "$T/$failed/state/freebsdx/freebsdx.log.gpu" ] || { echo "FAIL: the failed start's log wasn't kept"; bad=1; }
[ -s "$T/$quiet/said" ] && { echo "FAIL: with no setting it said:"; cat "$T/$quiet/said"; bad=1; }
exit $bad
