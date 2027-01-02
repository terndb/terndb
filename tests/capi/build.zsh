#!/bin/zsh
# Builds libterndb and its header into tests/capi/out/<mode>/ (mode: release, debug, asan or tsan).
#
# asan and tsan are release builds whose every sysl function is instrumented, the standard library's and
# the packages' among them: sysl marks the code for the sanitizer SYSL_EXTRA_CFLAGS names. A library that
# came out without the sanitizer's checks in it fails the build.
set -u
root=${0:A:h:h:h}
mode=${1:-release}
out=$root/tests/capi/out/$mode
mkdir -p $out
flag=--release
instrumented=
case $mode in
  release) ;;
  debug) flag=--debug ;;
  asan) instrumented=__asan_report; export SYSL_EXTRA_CFLAGS="-fsanitize=address -fno-omit-frame-pointer" ;;
  tsan) instrumented=__tsan_func_entry; export SYSL_EXTRA_CFLAGS="-fsanitize=thread -fno-omit-frame-pointer" ;;
  *) echo "no such mode: $mode (release, debug, asan, tsan)" >&2; exit 2 ;;
esac
sysl build-c $root/capi $flag --shared -o $out/libterndb.dylib --header $out/terndb.h --header-guard TERNDB_H \
  --install-name libterndb.1.dylib --compatibility-version 1.0.0 --current-version 1.0.0 || exit 1
ln -sf libterndb.dylib $out/libterndb.1.dylib
if [[ -n $instrumented ]] && ! nm -u $out/libterndb.dylib | grep -q $instrumented; then
  echo "libterndb ($mode) is not instrumented: it never calls $instrumented" >&2
  exit 1
fi
