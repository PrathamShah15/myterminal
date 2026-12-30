#!/bin/bash
# Compare MyTerminal's shell with bash: same stdout and same exit status.
# usage: run.sh /path/to/myterminal
export LC_ALL=C.UTF-8
BIN=$(realpath "$1"); HERE=$(cd "$(dirname "$0")" && pwd)
WORK=$(mktemp -d); trap 'rm -rf "$WORK"' EXIT
pass=0; fail=0
check() {   # $1 = label, $2 = script file
    for who in bash mine; do
        rm -rf "$WORK/$who"; mkdir "$WORK/$who"; cp "$2" "$WORK/script"
        ( cd "$WORK/$who" || exit
          if [ $who = bash ]; then exec timeout 10 bash ../script; else exec timeout 10 "$BIN" ../script; fi
        ) >"$WORK/$who.out" 2>"$WORK/$who.err" </dev/null
        echo "status $?" >>"$WORK/$who.out"
    done
    if cmp -s "$WORK/bash.out" "$WORK/mine.out"; then pass=$((pass+1)); else
        fail=$((fail+1)); echo "FAIL: $1"; diff "$WORK/bash.out" "$WORK/mine.out" | head -12 | sed 's/^/    /'
        head -2 "$WORK/mine.err" | sed 's/^/    stderr: /'
    fi
    if grep -qE 'AddressSanitizer|runtime error|LeakSanitizer|ThreadSanitizer' "$WORK/mine.err"; then
        fail=$((fail+1)); echo "SANITIZER: $1"; head -20 "$WORK/mine.err"
    fi
}
n=0
while IFS= read -r line; do
    n=$((n+1)); case $line in '#'*|'') continue;; esac
    printf '%s\n' "$line" >"$WORK/case"; check "oneline.txt:$n: $line" "$WORK/case"
done <"$HERE/oneline.txt"
for f in "$HERE"/scripts/*.sh; do [ -e "$f" ] && check "scripts/${f##*/}" "$f"; done
echo "bash comparison: $pass passed, $fail failed"
[ $fail = 0 ]
