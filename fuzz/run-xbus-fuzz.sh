#!/bin/sh
# Run xbus_fuzz for a while, surviving its findings. In the sandbox a
# sanitizer report can deadlock after its first line (README.md), so this
# watches the output: on a report it stops the fuzzer, keeps the input that
# caused it (as finding-N), replays it outside the sandbox for the stack
# (finding-N.txt), and starts the fuzzer again. (No corpus folder: libFuzzer
# writes one by path, which the sandbox refuses; coverage is regained in
# minutes.)
#   sh core/xserver/fuzz/run-xbus-fuzz.sh DIR SECONDS [libFuzzer args]
# DIR: a scratch folder (made if missing; HOME is set to DIR/home).
set -u
# Stop at the first UBSan report too, so the saved input is the one that did it.
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
F=$(cd "$(dirname "$0")" && pwd)
BIN=${XBUS_FUZZ:-$F/../../../build-fuzz/xbus_fuzz}
D=$1; T=$2; shift 2
mkdir -p "$D/home" "$D/rhome"
cd "$D" || exit 1
end=$(( $(date +%s) + T )); n=$(ls finding-*.txt 2>/dev/null | wc -l | tr -d ' ')
while [ "$(date +%s)" -lt "$end" ]; do
	left=$(( end - $(date +%s) ))
	: > run.log
	HOME="$D/home" "$BIN" -dict="$F/xbus.dict" -max_len=300 -timeout=10 -print_funcs=0 \
	    -rss_limit_mb=4096 -max_total_time="$left" "$@" >> run.log 2>&1 &
	pid=$!
	while kill -0 $pid 2>/dev/null; do
		if grep -aqE '^==[0-9]+==ERROR|runtime error:|uncaught exception|CHECK failed' run.log; then
			sleep 2; kill -9 $pid 2>/dev/null; break
		fi
		sleep 5
	done
	wait $pid 2>/dev/null
	if grep -aqE '^==[0-9]+==ERROR|runtime error:|uncaught exception|CHECK failed|deadly signal' run.log; then
		n=$((n + 1))
		cp xbus-fuzz-last-input "finding-$n"
		cp run.log "finding-$n.log"
		HOME="$D/rhome" FBX_FUZZ_NO_SANDBOX=1 FBX_FUZZ_LAST="$D/replay-last" \
		    timeout 60 "$BIN" "finding-$n" > "finding-$n.txt" 2>&1
		echo "finding-$n: $(grep -aE 'ERROR|runtime error|uncaught' "finding-$n.txt" "finding-$n.log" | head -1)"
	fi
	grep -aE '^#[0-9]+' run.log | tail -1
done
