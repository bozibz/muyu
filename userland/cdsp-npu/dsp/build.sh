#!/bin/sh
set -eu
cd "$(dirname "$0")"
build_v73_module() {
    clang --target=hexagon -mv73 -mhvx -mhvx-length=128b -O2 -fno-unroll-loops -mhvx-qfloat \
        -fPIC -ffreestanding -nostdlib -shared -fuse-ld=lld -Wl,--hash-style=sysv -T module.ld ${3:+"$3"} "$1" -o "$2"
}
if [ -n "${4:-}" ]; then
    [ -n "${3:-}" ] && [ "$1" != "$4" ] && [ "$2" != "$4" ] && [ "$3" != "$4" ] || exit 64
fi
if [ -n "${3:-}" ]; then
    [ -n "${2:-}" ] && [ "$1" != "$3" ] && [ "$2" != "$3" ] || exit 64
fi
build_v73_module vector.c "${1:?output file required}"
if [ -n "${2:-}" ]; then
    [ "$1" != "$2" ] || exit 64
    build_v73_module dense3.c "$2"
fi
if [ -n "${3:-}" ]; then
    build_v73_module dense3.c "$3" -DMUYU_DENSE3_ORDERED
fi
if [ -n "${4:-}" ]; then
    build_v73_module dense3.c "$4" -DMUYU_DENSE3_COMPACT
fi
