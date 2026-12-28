#!/bin/sh
# hwreport's part of the log: errors counted once each, and nothing in it that's the person's own.
#   sh tests/hwreport_log_test.sh path/to/hwreport
set -u
R=${1:?hwreport}
got=$(sh "$R" --log-part <<'LOG'
10:00:00.123 [page error] CORS: refused (https://s.example/?q=mysecret)
10:00:01.000 [xfetch] failed: https://a.example/find?q=mysecret
10:00:02.000 [xfetch] failed: https://a.example/find?q=mysecret2
10:00:03.000 [WM] Surface 4 title: mysecret, an error diary
10:00:04.000 [files] can't open "/home/mysecret/My letters/x y.txt": failed
10:00:05.000 [mount] connect 192.168.0.12 failed
10:00:06.000 [bt] warn aa:bb:cc:dd:ee:ff
10:00:07.000 [ok] all is well
10:00:08.000 [drv] error -5 in version 25.1.2
LOG
)
bad=0
want() { printf '%s\n' "$got" | grep -qE "$1" || { echo "missing: $1"; bad=1; }; }
want '^ *2 \[xfetch\] failed: <address>$'
want "can't open \"<a file>\": failed\$"
want 'connect <ip> failed$'
want 'warn <mac>$'
want '^ *1 \[drv\] error -5 in version 25\.1\.2$'
printf '%s\n' "$got" | grep -nE 'mysecret|192\.168|aa:bb|10:00|all is well|\[page' && { echo "that's in it, and mustn't be"; bad=1; }
[ $(printf '%s\n' "$got" | wc -l) -eq 5 ] || { echo "not 5 lines:"; printf '%s\n' "$got"; bad=1; }
exit $bad
