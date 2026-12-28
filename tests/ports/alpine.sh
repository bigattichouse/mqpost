#!/bin/sh
# Build and test mqmail on Alpine (musl libc, busybox sh) as a user.
set -e
apk add --no-cache build-base clang strace >/dev/null
adduser -D tester
cp -r /src /home/tester/mqmail
chown -R tester /home/tester/mqmail
cd /home/tester/mqmail
su tester -c 'make clean >/dev/null; make test 2>&1' > /tmp/gcc.log || true
su tester -c 'make clean >/dev/null; make CC=clang test 2>&1' > /tmp/clang.log || true
for f in gcc clang; do
    echo "== $f: $(grep -c '^ok' /tmp/$f.log) ok, $(grep -c 'not ok' /tmp/$f.log) not ok, $(grep -c SKIP /tmp/$f.log) skip"
    grep -E 'not ok|error:|Error [0-9]' /tmp/$f.log | head -20
done
