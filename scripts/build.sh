#!/bin/sh
# Builds the library, the CLI and the tests without CMake.
#   scripts/build.sh [release|asan|tsan|debug] [target ...]   (targets: strataform tests bench fuzz)
# Output goes to $BUILD_DIR, default <repo>/build/<mode>.
set -eu
root=$(cd "$(dirname "$0")/.." && pwd)
mode=${1:-release}
[ $# -gt 0 ] && shift
targets=${*:-strataform tests bench}
out=${BUILD_DIR:-$root/build}/$mode
mkdir -p "$out"
CXX=${CXX:-clang++}
flags="-std=c++20 -Wall -Wextra ${WERROR:-} -pthread -I$root/src"
case $mode in
  release) flags="$flags -O2" ;;
  debug) flags="$flags -O0 -g" ;;
  asan) flags="$flags -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all" ;;
  tsan) flags="$flags -O1 -g -fsanitize=thread" ;;
  *) echo "unknown mode $mode" >&2; exit 2 ;;
esac
# Apple's linker signs ad hoc by default; naming it keeps older toolchains happy too.
[ "$(uname)" = Darwin ] && LDFLAGS="${LDFLAGS:-} -Wl,-adhoc_codesign"
jobs=${JOBS:-4}
objs=""
compile() { # source object
  if [ ! -f "$2" ] || [ -n "$(find "$root/src" "$root/tests" "$root/cli" "$1" -newer "$2" \( -name '*.hpp' -o -samefile "$1" \) -print 2>/dev/null | head -1)" ]; then
    echo "$1 $2"
  fi
}
list="$out/.compile"
: > "$list"
for s in "$root"/src/*.cpp; do
  o="$out/lib_$(basename "$s" .cpp).o"
  objs="$objs $o"
  compile "$s" "$o" >> "$list"
done
bins=""
for t in $targets; do
  case $t in
    strataform) srcs="$root/cli/*.cpp" ;;
    tests) srcs="$root/tests/test_*.cpp" ;;
    bench) srcs="$root/tests/bench.cpp" ;;
    *) srcs="$root/tests/$t.cpp" ;;
  esac
  tobjs=""
  for s in $srcs; do
    o="$out/${t}_$(basename "$s" .cpp).o"
    tobjs="$tobjs $o"
    compile "$s" "$o" >> "$list"
  done
  bins="$bins $t"
  eval "objs_$t=\"$tobjs\""
done
if [ -s "$list" ]; then
  xargs -n 2 -P "$jobs" sh -c "$CXX $flags -c \"\$0\" -o \"\$1\"" < "$list"
fi
for t in $bins; do
  eval "tobjs=\$objs_$t"
  # shellcheck disable=SC2086
  $CXX $flags $objs $tobjs ${LDFLAGS:-} -o "$out/$t"
done
rm -f "$list"
echo "built:$bins in $out"
