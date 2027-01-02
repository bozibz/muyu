#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -euo pipefail
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/emit.m" <<'OBJC'
#import "MuyuExecutionStats.h"
#include <stdio.h>
#include <assert.h>
int main(void) {
    @autoreleasepool {
        MuyuExecutionStats s = {.epoch=0x123};
        for (unsigned i=0; i<=23; ++i) {
            if (i) MuyuRememberFrame(&s, (MuyuFrameReceipt){.sequence=9+i, .kind="graph",
                .products=18, .write=MuyuWriteGranted, .staged=18, .submitted=18,
                .rpcs=1, .loadSequence=9});
            NSString *text = MuyuExecutionSnapshot(&s,101,i,18*i,i,i,0,0,0,0,1,0);
            NSString *name = [NSString stringWithFormat:@"%u",i];
            assert([text writeToFile:name atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
        }
    }
}
OBJC
xcrun clang -Wall -Wextra -Werror -fobjc-arc -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I. -framework Foundation "$tmp/emit.m" -o "$tmp/emit"
(cd "$tmp" && ./emit)
python3 - "$tmp" <<'PY'
from pathlib import Path
import subprocess
import sys
d = Path(sys.argv[1])
def check(a, b, good=False, kind="graph", want="18/1"):
    (d/"a").write_text(a)
    (d/"b").write_text(b)
    p = subprocess.run(["awk","-v","kind="+kind,"-v","want="+want,"-f","check-execution.awk",d/"a",d/"b"],
                       capture_output=True, text=True)
    if p.returncode != (0 if good else 18):
        raise AssertionError((a, b, p.returncode, p.stdout, p.stderr))

def change(s, line, column, value):
    rows = [v.split() for v in s.splitlines()]
    assert rows[line][column-1] != str(value)
    rows[line][column-1] = str(value)
    return "".join(" ".join(v)+"\n" for v in rows)

empty, one, two, older, full = [(d/str(i)).read_text() for i in (0,1,2,20,23)]
check(empty,one,True)
check(one,two,True)
check(older,full,True,want="18/1 18/1 18/1")
check(one,two[:two.rfind("r ")])
check(one,empty)
check(one,one)
check(empty,two)
check(empty,change(empty,0,14,2))
check(empty,full)
check(one,change(two,1,5,2))
for col, value in [(2,102),(3,"1000000000000123"),(4,1),(5,1),(6,1),(7,37),(8,3),
                   (9,1),(10,1),(11,1),(12,9),(13,80),(14,0),(15,1)]:
    check(one,change(two,0,col,value))
for col, value in [(2,1),(3,10),(4,"image"),(5,1),(6,3),(7,1),(7,3),(8,0),
                   (9,0),(10,0),(11,0),(12,"e00002c0"),(13,0),(13,11)]:
    check(one,change(two,2,col,value))
check(empty,one,want="18/2")
check(empty,one,want="19/1")
check(empty,one,want="18/1 18/1")
mix = "v1 101 0000000000000123 2 3 3 60 5 3 0 0 0 0 3 0\n" \
      "r 1 10 image 0 0 2 20 20 20 2 00000000 9\n" \
      "r 2 12 orientation 5 1 2 10 10 10 1 00000000 11\n" \
      "r 3 14 cj 60 2 2 30 30 30 2 00000000 13\n"
check(empty,mix,True,"cj")
check(empty,mix,False,"latin")
check(empty,change(mix,3,5,61),False,"cj")
check(empty,mix.replace("cj 60", "latin 21"),True,"latin")
check(empty,mix.replace("orientation", "image"),False,"cj")
check(empty,mix.replace("cj", "unknown"),False,"cj")
check(empty,mix.replace("cj 60", "graph 0").replace("image","graph").replace("orientation 5","graph 0"),
      True, want="30/2 10/1 20/2")
print("Execution snapshots, ring rollover, projection counts, Vision stages and rejection controls passed")
PY
