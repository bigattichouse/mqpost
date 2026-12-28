#!/bin/sh
# The command: V-001 V-004 V-013 V-014 V-060 V-070 V-084 V-085 V-090 V-092.
MQ=${MQ:-build/mqmail}
TAKE=${TAKE:-build/tests/take_body}
ROOT=$(mktemp -d "${TMPDIR:-/tmp}/mqmail-cli-XXXXXX")
MQMAIL_ROOT=$ROOT/root
export MQMAIL_ROOT
n=0
failed=0

ok() {   # ok CONDITION-EXIT-CODE NAME
    n=$((n + 1))
    if [ "$1" -eq 0 ]; then echo "ok $n - $2"; else echo "not ok $n - $2"; failed=1; fi
}
skip() {
    n=$((n + 1))
    echo "ok $n - $2 # SKIP $1"
}
code() {  # the exit code of a command, with stdin from $IN
    "$@" < "$IN" > /dev/null 2>&1
    echo $?
}
IN=$ROOT/in

# V-001 create-on-send
echo hello > "$IN"
c=$(code "$MQ" send mq://local/notes)
[ "$c" = 0 ] && [ -d "$ROOT/root/notes/tmp" ] && [ -d "$ROOT/root/notes/cur" ] &&
    [ -d "$ROOT/root/notes/done" ] && [ "$(ls "$ROOT/root/notes/new" | wc -l)" -eq 1 ]
ok $? "V-001 create-on-send: mqmail send makes the mailbox and puts one message in new"

# V-013 size-limit
"$MQ" count small > /dev/null
echo size_limit=65536 > "$ROOT/root/small/box.conf"
head -c 65537 /dev/zero | tr '\0' x > "$IN"
c=$(code "$MQ" send mq://local/small)
[ "$c" = 3 ] && [ "$(ls "$ROOT/root/small/new" | wc -l)" -eq 0 ]
ok $? "V-013 size-limit: exit code 3 for 65537 bytes, and no new message"

# V-014 closed-headers
printf 'Type: t\nX-Extra: 1\n\nbody\n' > "$IN"
[ "$(code "$MQ" send --raw mq://local/notes)" = 3 ]
ok $? "V-014 closed-headers: exit code 3 for a message with X-Extra"

# V-084 long-header
{ printf 'Type: '; head -c 993 /dev/zero | tr '\0' x; printf '\n\nbody\n'; } > "$IN"
[ "$(code "$MQ" send --raw mq://local/notes)" = 3 ]
ok $? "V-084 long-header: exit code 3 for a header line of 999 bytes"

# V-085 header-count
{ i=0; while [ $i -lt 33 ]; do echo "Type: t"; i=$((i + 1)); done; printf '\nbody\n'; } > "$IN"
[ "$(code "$MQ" send --raw mq://local/notes)" = 3 ]
ok $? "V-085 header-count: exit code 3 for 33 header lines"

# V-042 at the command: an unsafe address
echo x > "$IN"
[ "$(code "$MQ" send 'mq://local/../etc')" = 3 ]
ok $? "V-042 address-safety: exit code 3 for mq://local/../etc"

# V-060 no-symlinks
"$MQ" count linked > /dev/null
mkdir "$ROOT/elsewhere"
rmdir "$ROOT/root/linked/new" && ln -s "$ROOT/elsewhere" "$ROOT/root/linked/new"
echo x > "$IN"
[ "$(code "$MQ" send mq://local/linked)" = 4 ] && [ -z "$(ls "$ROOT/elsewhere")" ]
ok $? "V-060 no-symlinks: exit code 4 when the folder new is a link"

# V-070 cli-and-lib: the command sends, a C program takes with the library.
printf 'the same body\n' > "$IN"
"$MQ" send mq://local/shared < "$IN" > /dev/null
got=$("$TAKE" "$ROOT/root" shared)
[ "$got" = "the same body" ]
ok $? "V-070 cli-and-lib: the C program gets the body that the command sent"

# The README flow: take, body, finish; and return.
echo flow > "$IN"
"$MQ" count flow > /dev/null
echo backoff=0 > "$ROOT/root/flow/box.conf"
"$MQ" send mq://local/flow < "$IN" > /dev/null
m=$("$MQ" take flow) && [ "$("$MQ" body "$m")" = flow ] && [ "$("$MQ" header "$m" To)" = mq://local/flow ] &&
    "$MQ" return "$m" && m=$("$MQ" take flow) && case $m in *,T=1) true;; *) false;; esac &&
    "$MQ" finish "$m" && [ "$("$MQ" count flow)" = 0 ] && [ -z "$("$MQ" take flow)" ]
ok $? "command: take, body, header, return, finish, count, and an empty take"

# V-090 clock-step, after a restart: a message 60 s after the clock is in
# new (the clock went back); the next send must sort after it.
"$MQ" count stepped > /dev/null
future=$(( $(date +%s) + 60 ))
printf 'Type: t\n\nfirst\n' > "$ROOT/root/stepped/new/$(printf '%010d' $future).000000.000001.1.h,T=0"
echo second > "$IN"
"$MQ" send mq://local/stepped < "$IN" > /dev/null
m1=$("$MQ" take stepped); b1=$("$MQ" body "$m1"); "$MQ" finish "$m1"
m2=$("$MQ" take stepped); b2=$("$MQ" body "$m2")
[ "$b1" = first ] && [ "$b2" = second ]
ok $? "V-090 clock-step: a send after a clock step sorts after the newest message"

# V-092 ephemeral-owner, at the command
T=$ROOT/tmpdir
mkdir -p "$T/mqmail-$(id -u)" && chmod 0777 "$T/mqmail-$(id -u)"
echo x > "$IN"
TMPDIR=$T "$MQ" send --ephemeral mq://local/scratch < "$IN" > /dev/null 2>&1
[ $? = 4 ]
ok $? "V-092 ephemeral-owner: exit code 4 when the ephemeral root has the mode 0777"

# V-130 busy, at the command
"$MQ" count full > /dev/null
echo message_limit=1 > "$ROOT/root/full/box.conf"
echo x > "$IN"
c1=$(code "$MQ" send mq://local/full); c2=$(code "$MQ" send mq://local/full)
[ "$c1" = 0 ] && [ "$c2" = 5 ]
ok $? "V-130 busy: exit code 5 for a full mailbox (exit codes $c1, $c2)"

# V-041 arity-check, at the command
printf '1\n2\n3\n' > "$IN"
[ "$(code "$MQ" send mq://local/notes/add/2)" = 3 ] && [ ! -e "$ROOT/root/notes.add.2/new/"* ]
ok $? "V-041 arity-check: exit code 3 for three arguments to mq://local/notes/add/2"
printf '2\n3\n' > "$IN"
[ "$(code "$MQ" send mq://local/notes/add/2)" = 0 ]
ok $? "V-041 arity-check: exit code 0 for two arguments"

# watch: wakes on a send, prints the path in new, and does not claim it.
( sleep 0.3; echo w | "$MQ" send mq://local/w > /dev/null ) &
p=$("$MQ" watch w --timeout 5)
wait
case $p in */w/new/*) [ -f "$p" ] && [ "$("$MQ" count w)" = 1 ];; *) false;; esac
ok $? "command: watch prints the path of the new message"
"$MQ" take w > /dev/null
[ -z "$("$MQ" watch w --timeout 0)" ]
ok $? "command: watch with a timeout prints nothing for an empty mailbox"

# clean
m=$(echo c | "$MQ" send mq://local/c > /dev/null; "$MQ" take c) && "$MQ" finish "$m" &&
    [ "$("$MQ" clean c --older-than 3600)" = 0 ] &&
    touch -d '2 hours ago' "$ROOT/root/c/done/"* && [ "$("$MQ" clean c --older-than 3600)" = 1 ]
ok $? "command: clean removes the files in done that are older than the limit"

# V-061 signatures, V-094 replay, at the command
pub=$("$MQ" keygen "$ROOT/key") && [ "$(stat -c %a "$ROOT/key" 2>/dev/null || echo 600)" = 600 ] &&
    [ "$("$MQ" pubkey "$ROOT/key")" = "$pub" ]
ok $? "command: keygen makes a secret key of mode 0600; pubkey gives the same public key"
"$MQ" count sbox > /dev/null
printf 'signatures=yes\nkey=%s\n' "$pub" > "$ROOT/root/sbox/box.conf"
printf 'Type: t\n\nsigned\n' | "$MQ" sign "$ROOT/key" > "$ROOT/signed"
echo plain > "$IN"
c1=$(code "$MQ" send mq://local/sbox)
IN=$ROOT/signed
c2=$(code "$MQ" send --raw mq://local/sbox)
c3=$(code "$MQ" send --raw mq://local/sbox)
IN=$ROOT/in
[ "$c1" = 3 ] && [ "$c2" = 0 ] && [ "$(ls "$ROOT/root/sbox/new" | wc -l)" -eq 1 ]
ok $? "V-061 signatures: only the signed message is in new (exit codes $c1, $c2)"
[ "$c3" = 3 ]
ok $? "V-094 replay: exit code 3 for the same signed message again"
chmod 0644 "$ROOT/key"
[ "$(code "$MQ" sign "$ROOT/key")" = 4 ]
ok $? "command: sign refuses a secret key that others can read (exit code 4)"

# V-096 reserved-names, V-097 arity-by-name, at the command
mkdir -p "$ROOT/root/functions" "$ROOT/root/data"
echo x > "$IN"
[ "$(code "$MQ" send mq://local/functions)" = 3 ] && [ "$(code "$MQ" send mq://local/data)" = 3 ] &&
    [ ! -e "$ROOT/root/functions/new" ] && [ ! -e "$ROOT/root/data/new" ]
ok $? "V-096 reserved-names: exit code 3 for mq://local/functions and mq://local/data"
printf '1\n2\n3\n' > "$IN"
[ "$(code "$MQ" send --raw notes.add.2)" = 3 ] && [ "$(code "$MQ" send notes.add.2)" = 3 ]
ok $? "V-097 arity-by-name: exit code 3 for three arguments to notes.add.2"

# finish and return on a path that is not a message make no mailbox.
[ "$(code "$MQ" finish "$ROOT/nobox/cur/x")" = 1 ] && [ ! -e "$ROOT/nobox" ] &&
    [ "$(code "$MQ" return "$ROOT/nobox/cur/x")" = 1 ] && [ ! -e "$ROOT/nobox" ]
ok $? "command: finish and return on a wrong path exit 1 and make no mailbox"

# V-127 resume, at the command
mkdir -p "$ROOT/root/fn.f.0"
echo "until=9999999999" > "$ROOT/root/fn.f.0/.breaker"
[ "$(code "$MQ" resume mq://local/fn/f/0)" = 0 ] && [ ! -e "$ROOT/root/fn.f.0/.breaker" ] &&
    [ "$(code "$MQ" resume mq://local/fn/f/0)" = 1 ]
ok $? "V-127 resume: mqmail resume closes the breaker; exit 1 when it is not open"

# V-117 signature-first, V-119 envelope-lengths, at the command
if command -v strace > /dev/null 2>&1; then
    "$MQ" count sfirst > /dev/null
    printf 'signatures=yes\nkey=%s\n' "$pub" > "$ROOT/root/sfirst/box.conf"
    chmod 0600 "$ROOT/key"
    printf 'Type: t\n\nfirst\n' | "$MQ" sign "$ROOT/key" > "$ROOT/signed2"
    strace -f -y -e trace=rename,renameat,renameat2 -o "$ROOT/trace3" \
        "$MQ" send --raw mq://local/sfirst < "$ROOT/signed2" > /dev/null 2>&1
    order=$(awk '/rename/ && /\/sig>/ { printf "S" } /rename/ && /\/new>/ { printf "N" }' "$ROOT/trace3")
    [ "$order" = SN ]
    ok $? "V-117 signature-first: the signature file is in sig before the message is in new (trace: $order)"
else
    skip "no strace" "V-117 signature-first"
fi
{ head -c 0 /dev/null; awk 'NR==1 { $3 = $3 + 1; print; next } { print }' "$ROOT/signed"; } > "$ROOT/badenv"
IN=$ROOT/badenv
[ "$(code "$MQ" send --raw mq://local/sbox)" = 3 ]
ok $? "V-119 envelope-lengths: exit code 3 for a message length one byte more"
IN=$ROOT/in

# ls and --version
"$MQ" count lsbox > /dev/null
echo backoff=0 > "$ROOT/root/lsbox/box.conf"
for b in one two three; do echo $b | "$MQ" send mq://local/lsbox > /dev/null; done
m=$("$MQ" take lsbox)
out=$("$MQ" ls lsbox)
first=$(echo "$out" | sed -n 1p); last=$(echo "$out" | sed -n 3p)
[ "$(echo "$out" | wc -l)" -eq 3 ] && case $first in "new "*) true;; *) false;; esac &&
    [ "$("$MQ" body "${first#new }")" = two ] && [ "$last" = "cur $m" ]
ok $? "command: ls lists new (oldest first) and then cur, as FOLDER PATH"
[ "$("$MQ" --version)" = "mqmail 0.1.0" ]
ok $? "command: --version"

# V-004 durable-sync: fsync of the file, the rename, then fsync of new/.
if command -v strace > /dev/null 2>&1; then
    echo synced > "$IN"
    strace -f -y -e trace=fsync,fdatasync,rename,renameat,renameat2 -o "$ROOT/trace" \
        "$MQ" send mq://local/durable < "$IN" > /dev/null 2>&1
    # The order of the calls, as one word each: F (fsync), R (a rename into new).
    order=$(awk '/fsync\(/ { printf "F" } /rename/ && /\/new>/ { printf "R" }' "$ROOT/trace")
    [ "$order" = FRF ]
    ok $? "V-004 durable-sync: fsync of the file, rename into new, fsync of new (trace: $order)"
    echo eph > "$IN"
    mkdir "$ROOT/tmp2"
    TMPDIR=$ROOT/tmp2 strace -f -e trace=fsync,fdatasync -o "$ROOT/trace2" \
        "$MQ" send --ephemeral mq://local/eph < "$IN" > /dev/null 2>&1
    [ -d "$ROOT/tmp2/mqmail-$(id -u)/eph/new" ] && ! grep -q fsync "$ROOT/trace2"
    ok $? "V-004 durable-sync: an ephemeral send has no fsync"
else
    skip "no strace" "V-004 durable-sync"
fi

rm -rf "$ROOT"
echo "1..$n"
exit $failed
