#!/bin/sh
# V-152 hardened-build: the command mqpost has the hardening of the build.
MQ=${MQ:-build/mqpost}
n=0
failed=0
ok() {
    n=$((n + 1))
    if [ "$1" -eq 0 ]; then echo "ok $n - $2"; else echo "not ok $n - $2"; failed=1; fi
}
skip() {
    n=$((n + 1))
    echo "ok $n - $2 # SKIP $1"
}
if ! command -v readelf > /dev/null 2>&1 || ! readelf -h "$MQ" > /dev/null 2>&1; then
    for t in "a stack protector" "FORTIFY_SOURCE" "full RELRO" "a position-independent executable"; do
        skip "not ELF, or no readelf" "V-152 hardened-build: $t"
    done
    echo "1..$n"
    exit 0
fi
syms=$(readelf --dyn-syms -W "$MQ")
echo "$syms" | grep -q '__stack_chk_fail'
ok $? "V-152 hardened-build: a stack protector in the command"
echo "$syms" | grep -qE '__[a-z]+_chk'
ok $? "V-152 hardened-build: FORTIFY_SOURCE in the command"
readelf -l -W "$MQ" | grep -q GNU_RELRO && readelf -d -W "$MQ" | grep -qE 'BIND_NOW|FLAGS.*NOW'
ok $? "V-152 hardened-build: full RELRO in the command"
readelf -h -W "$MQ" | grep -q 'Type: *DYN'
ok $? "V-152 hardened-build: a position-independent executable"
echo "1..$n"
exit $failed
