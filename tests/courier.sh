#!/bin/sh
# Between machines: two roots, A (this machine) and B (the other host).
# V-100 to V-107, V-133, V-134.
MQ=$(cd "$(dirname "${MQ:-build/mqpost}")" && pwd)/$(basename "${MQ:-build/mqpost}")
FAKE=$(cd tests && pwd)/fake-transport
T=$(mktemp -d "${TMPDIR:-/tmp}/mqpost-courier-XXXXXX")
A=$T/a
B=$T/b
mkdir -p "$A" "$B"
n=0
failed=0

ok() {
    n=$((n + 1))
    if [ "$1" -eq 0 ]; then echo "ok $n - $2"; else echo "not ok $n - $2"; failed=1; fi
}
a() { MQPOST_ROOT=$A "$MQ" "$@"; }
b() { MQPOST_ROOT=$B "$MQ" "$@"; }
count() { ls "$1" 2>/dev/null | wc -l | tr -d ' '; }

# B is the host "far" for A; its hosts.conf says so.
echo "local = far" > "$B/hosts.conf"
# A is "near" for other hosts (both roots are on one machine here).
cat > "$A/hosts.conf" <<CONF
# the names of this machine, and the transports
local = near
far = env MQPOST_ROOT=$B $MQ receive --peer laptop
refuser = $FAKE 3
busy    = $FAKE 5
CONF

# V-100 outbox
echo hi | a send mq://far/notes --from mq://local/me > /dev/null
m=$A/out.far/new/$(ls "$A/out.far/new" 2>/dev/null | head -1)
[ "$(count "$A/out.far/new")" = 1 ] && [ "$(a header "$m" To)" = mq://far/notes ]
ok $? "V-100 outbox: the message is in out.far, with To mq://far/notes"
[ "$(a header "$m" From)" = "mq://near/me" ]
ok $? "V-100 outbox: the From of a message that leaves has the name of this host (hosts.conf local), not local"

# V-101, V-102
a courier far --once
[ "$(count "$A/out.far/done")" = 1 ] && [ "$(count "$A/out.far/new")" = 0 ]
ok $? "V-102 courier-done: the message is in done of the outbox"
m=$B/notes/new/$(ls "$B/notes/new" 2>/dev/null | head -1)
[ "$(count "$B/notes/new")" = 1 ] && [ "$(b body "$m")" = hi ]
ok $? "V-101 transport: the transport of hosts.conf got the message; it is in notes of the other root"

# V-103: the other host refuses; the local sender gets a bounce.
echo no | a send mq://refuser/x --from mq://local/me > /dev/null
a courier refuser --once
[ "$(count "$A/out.refuser/dead")" = 1 ]
ok $? "V-103 courier-refused: exit code 3 from the transport puts the message in dead"
m=$A/me/new/$(ls "$A/me/new" 2>/dev/null | head -1)
[ "$(count "$A/me/new")" = 1 ] && [ "$(a header "$m" Type)" = mqpost.bounce ]
ok $? "V-103 courier-refused: a bounce to the local sender"

# V-104: busy or away: the message waits for a later try.
echo later | a send mq://busy/x > /dev/null
a courier busy --once
f=$(ls "$A/out.busy/new" 2>/dev/null | head -1)
[ "$(count "$A/out.busy/new")" = 1 ] && case $f in *,T=1) true;; *) false;; esac
ok $? "V-104 courier-retry: exit code 5 returns the message, with a try count of 1"

# No transport: the message stays.
echo wait | a send mq://nowhere/x > /dev/null
a courier nowhere --once 2> /dev/null
[ "$(count "$A/out.nowhere/new")" = 1 ]
ok $? "courier: a host with no transport keeps its messages"

msg() {  # msg TO FROM BODY
    printf 'To: %s\nFrom: %s\n\n%s\n' "$1" "$2" "$3"
}

# V-105 receive
msg mq://local/notes mq://far2/x direct | b receive --peer p > /dev/null
[ $? = 0 ] && [ "$(count "$B/notes/new")" = 2 ]
ok $? "V-105 receive: exit code 0, and the message in new of notes"

# V-106 no relay
msg mq://elsewhere/notes mq://far2/x relay | b receive > /dev/null 2>&1
c1=$?
msg mq://local/out.elsewhere mq://far2/x relay | b receive > /dev/null 2>&1
c2=$?
[ "$c1" = 3 ] && [ "$c2" = 3 ] && [ ! -e "$B/out.elsewhere" ]
ok $? "V-106 no-relay: exit code 3 for another host and for an outbox, and no outbox (codes $c1, $c2)"

# V-107 no local From
msg mq://local/notes mq://local/victim forged | b receive > /dev/null 2>&1
[ $? = 3 ]
ok $? "V-107 no-local-from: exit code 3 for a From of this host"

# V-133 quota, by peer and by key id
b count q > /dev/null
echo quota=2 > "$B/q/box.conf"
codes=
for i in 1 2 3; do
    msg mq://local/q mq://far2/x "q$i" | b receive --peer laptop > /dev/null 2>&1
    codes="$codes$?"
done
msg mq://local/q mq://far2/x other | b receive --peer desktop > /dev/null 2>&1
codes="$codes$?"
[ "$codes" = 0050 ]
ok $? "V-133 quota: the third message of one peer gets exit code 5; another peer has its own quota ($codes)"
pub=$(b keygen "$T/key")
b count sq > /dev/null
printf 'signatures=yes\nkey=%s\nquota=10\n' "$pub" > "$B/sq/box.conf"
codes=
for i in 1 2 3 4 5 6 7 8 9 10 11; do
    printf 'From: mq://far2/x\n\n%s\n' "$i" | b sign "$T/key" | b send --raw mq://local/sq > /dev/null 2>&1
    codes="$codes$?"
done
[ "$codes" = 00000000005 ]
ok $? "V-133 quota: a quota of 10 a minute; the eleventh signed message gets exit code 5 ($codes)"

# V-141, V-140, V-142: an outbox checks signatures with its keys.
printf 'far3 = %s 0 %s\n' "$FAKE" "$T/ran" >> "$A/hosts.conf"
signed() { printf 'To: mq://far3/x\nFrom: mq://near/me\n\n%s\n' "$1" | a sign "$2"; }
signed "no key yet" "$T/key" | a send --raw mq://far3/x > /dev/null 2>&1
c1=$?
echo plain | a send mq://far3/x > /dev/null 2>&1
c2=$?
[ "$c1" = 3 ] && [ "$c2" = 0 ]
ok $? "V-141 outbox-no-key: a signed message is refused with no key (3); one with no signature is not (0) ($c1, $c2)"
rm -f "$A/out.far3/new/"*
echo "key = $pub" >> "$A/hosts.conf"
a keygen "$T/other" > /dev/null
signed good "$T/key" | a send --raw mq://far3/x > /dev/null 2>&1
c1=$?
signed tampered "$T/key" | sed 's/^tampered$/tamperex/' | a send --raw mq://far3/x > /dev/null 2>&1
c2=$?
signed "other key" "$T/other" | a send --raw mq://far3/x > /dev/null 2>&1
c3=$?
[ "$c1" = 0 ] && [ "$(count "$A/out.far3/new")" = 1 ]
ok $? "V-140 outbox-check: the message signed by the key of hosts.conf is in the outbox"
[ "$c2" = 3 ] && [ "$c3" = 3 ]
ok $? "V-140 outbox-check: exit code 3 for a bad signature and for another key ($c2, $c3)"
grep -v '^key = ' "$A/hosts.conf" > "$T/hc" && cat "$T/hc" > "$A/hosts.conf"
a courier far3 --once 2> /dev/null
[ ! -e "$T/ran" ] && [ "$(count "$A/out.far3/dead")" = 1 ] && [ "$(count "$A/out.far3/new")" = 0 ]
ok $? "V-142 outbox-revoke: with the key gone, no transport runs and the message is in dead"
echo "key = $pub" >> "$A/hosts.conf"
echo x | a send mq://key/x > /dev/null 2>&1
[ $? = 3 ]
ok $? "outbox: the host name key is refused (a word of hosts.conf)"

# V-118 envelope: a signed message and its signature, across hosts.
b count sbox > /dev/null
printf 'signatures=yes\nkey=%s\n' "$pub" > "$B/sbox/box.conf"
printf 'To: mq://far/sbox\nFrom: mq://near/me\n\nsigned and sent\n' | a sign "$T/key" | a send --raw mq://far/sbox > /dev/null
[ "$(count "$A/out.far/sig")" = 1 ]
ok $? "V-118 envelope: the outbox keeps the signature file of the message"
a courier far --once
[ "$(count "$B/sbox/new")" = 1 ] && [ "$(count "$B/sbox/sig")" = 1 ]
ok $? "V-118 envelope: the message in new and its signature file in sig of the other mailbox"
m=$(b take sbox)
[ -n "$m" ] && [ "$(b body "$m")" = "signed and sent" ]
ok $? "V-118 envelope: the other host takes it, with its signature checked again"

# V-134 no backscatter
b count short > /dev/null
printf 'try_limit=0\nbackoff=0\n' > "$B/short/box.conf"
cat > "$B/hosts.conf" <<CONF
local = far
faraway = $FAKE 0
CONF
msg mq://local/short mq://faraway/x unsigned | b receive > /dev/null
m=$(b take short) && b return "$m"
[ "$(count "$B/short/dead")" = 1 ] && [ ! -e "$B/out.faraway" ]
ok $? "V-134 no-backscatter: no bounce to another host for a message with no signature"
b count sdead > /dev/null
printf 'signatures=yes\nkey=%s\ntry_limit=0\nbackoff=0\n' "$pub" > "$B/sdead/box.conf"
printf 'To: mq://local/sdead\nFrom: mq://faraway/x\n\nsigned\n' | b sign "$T/key" | b receive > /dev/null
m=$(b take sdead) && b return "$m"
[ "$(count "$B/sdead/dead")" = 1 ] && [ "$(count "$B/out.faraway/new")" = 1 ]
ok $? "V-134 no-backscatter: a message with a good signature gets its bounce, in the outbox of its host"

rm -rf "$T"
echo "1..$n"
exit $failed
