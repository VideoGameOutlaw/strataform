#!/bin/sh
# Black-box test of the command-line tool. Usage: scripts/cli-test.sh PATH_TO_STRATAFORM
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
bin=${1:-$root/build/release/strataform}
case $bin in /*) ;; *) bin=$(pwd)/$bin ;; esac
dir=$(mktemp -d "${TMPDIR:-/tmp}/strataform-cli.XXXXXX")
trap 'rm -rf "$dir"' EXIT
cd "$dir"
fail() { echo "FAILED: $*" >&2; exit 1; }
expect() { # description, pattern; reads stdin
  out=$(cat)
  printf '%s\n' "$out" | grep -q -- "$2" || fail "$1: expected '$2' in: $out"
}
mkdir host host/sub
cp "$root"/src/*.cpp host/sub
printf 'top\n' > host/file.txt
ln -s file.txt host/link

pool=a.img,b.img,c.img,d.img
"$bin" mkfs $pool --size 8M --parity 2 | expect mkfs 'created 4 images'
if "$bin" mkfs a.img --size 8M 2> err; then fail "mkfs overwrote an image"; fi
expect "mkfs refusal" force < err
"$bin" cp-in $pool host /in
"$bin" ls $pool /in | expect ls 'link -> file.txt'
"$bin" snapshot $pool main@one
"$bin" mv $pool /in/file.txt /in/renamed
"$bin" rm $pool /in/sub/rs.cpp
"$bin" snapshot $pool main@two
"$bin" corrupt b.img 40 1500 > /dev/null
"$bin" corrupt d.img 40 1500 > /dev/null
"$bin" scrub $pool | expect "scrub after losing two devices' data" 'unrecoverable 0'
"$bin" fsck $pool | expect fsck clean
"$bin" cp-out $pool main@one:/in out
diff -r host out || fail "copy differs"
"$bin" stat $pool main@two:/in/renamed | expect stat 'size 4'

"$bin" send $pool main@one > full
"$bin" send $pool main@two --from main@one > step
"$bin" mkfs solo.img --size 8M --passphrase pp > /dev/null
"$bin" receive solo.img copy --passphrase pp < full
"$bin" receive solo.img copy --passphrase pp < step
"$bin" dump $pool main@two > want
"$bin" dump solo.img copy@two --passphrase pp > got
cmp want got || fail "received snapshot differs"
if "$bin" ls solo.img / 2> err; then fail "encrypted pool opened without a key"; fi
expect "missing key" passphrase < err

"$bin" add $pool spare.img --spare | expect add 'slot 4'
"$bin" replace a.img,b.img,gone.img,d.img,spare.img 2 4 2> /dev/null | expect replace examined
"$bin" fsck a.img,b.img,d.img,spare.img | expect "fsck after replacement" clean
"$bin" clone a.img,b.img,d.img,spare.img main@one work
"$bin" destroy a.img,b.img,d.img,spare.img main@two
"$bin" datasets a.img,b.img,d.img,spare.img | expect clone work

"$bin" mkfs x.img,y.img --size 8M > /dev/null
"$bin" cp-in x.img,y.img host /in
"$bin" remove x.img,y.img 0
"$bin" grow y.img 1 16M | expect grow 4096
"$bin" defrag y.img | expect defrag moved
"$bin" trim y.img | expect trim trimmed
"$bin" fsck y.img | expect "fsck after removal" clean
"$bin" corrupt y.img 0 17 > /dev/null
if "$bin" fsck y.img 2> /dev/null; then fail "opened a pool without uberblocks"; fi
"$bin" salvage y.img rescued | expect salvage 'leaf scan'
diff -r host/sub rescued/in/sub || fail "salvaged files differ"

printf 'mkdir /q\ncreate /q/a\nrename /q /q/a 0\nls /\nfsck\nquit\n' | "$bin" shell solo.img --passphrase pp > log
expect "shell rename" EINVAL < log
expect "shell fsck" clean < log
"$bin" crash-test --seeds 3 | expect crash-test 'every one recovered correctly'
if "$bin" crash-test --seeds 60 --bug reuse-freed > log; then fail "planted bug was not found"; fi
expect "planted bug report" 'minimised workload' < log
# Mistakes must not cost data.
"$bin" mkfs z.img --size 8M > /dev/null
cp z.img z.before
if "$bin" grow z.img 0 4M 2> err; then fail "a device was shrunk"; fi
expect "shrinking" shrink < err
[ "$(wc -c < z.img)" -eq "$(wc -c < z.before)" ] || fail "a refused grow changed the image"
cp solo.img solo.before
if "$bin" mkfs solo.img --force --parity 9 2> /dev/null; then fail "impossible layout accepted"; fi
cmp solo.img solo.before || fail "a refused mkfs changed the image"
if "$bin" mkfs twice.img,twice.img --size 8M --force 2> err; then fail "one image used as two devices"; fi
expect "image used twice" "in use" < err
"$bin" mkfs busy.img --size 8M > /dev/null
(sleep 3; echo quit) | "$bin" shell busy.img > /dev/null &
sleep 1
if "$bin" rm busy.img /nothing 2> err; then fail "two writers at once"; fi
expect "second writer" "in use" < err
wait
echo "cli: all checks passed"
