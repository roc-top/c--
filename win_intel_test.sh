#!/bin/bash
set -euo pipefail
export MSYSTEM=UCRT64
export PATH="/ucrt64/bin:/usr/bin:/bin:$PATH"
OUT=/c/Users/Public/cminus-intel-run.log
exec > >(tee "$OUT") 2>&1
echo "=== START $(date) ==="
echo "uname: $(uname -a)"
echo "which: $(which cmake g++ ninja python3 ctest || true)"
command -v ninja >/dev/null || { echo 'MISSING ninja'; pacman -S --noconfirm mingw-w64-ucrt-x86_64-ninja || true; }
SRC_SHARE="//vmware-host/Shared Folders/cminus"
STAMP=$(date +%Y%m%d-%H%M%S)
DST=/c/Users/Public/cminus-intel-src-$STAMP
BUILD=/c/Users/Public/cminus-intel-build-$STAMP
TESTBUILD=/c/Users/Public/cminus-intel-test-$STAMP
mkdir -p "$DST"
echo "=== sync sources to $DST ==="
tar -C "$SRC_SHARE" \
  --exclude='.git' \
  --exclude='./build' --exclude='./build-*' --exclude='./build_*' \
  --exclude='./artifacts' --exclude='./cmake-build*' \
  --exclude='./reports' --exclude='./.idea' \
  --exclude='./win_intel_test.sh' --exclude='./win_intel_launch.cmd' \
  -cf - . | tar -C "$DST" -xf -
test -f "$DST/src/build/Project.h"
test -f "$DST/src/backend/MC/ELFWriter.cpp"
test -f "$DST/src/backend/MC/COFFWriter.cpp"
ls "$DST" | head
echo "=== configure compiler ==="
cmake -S "$DST" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release
echo "=== build compiler ==="
cmake --build "$BUILD" -j$(nproc)
ls -la "$BUILD/c--.exe"
echo "=== smoke native obj+exe ==="
mkdir -p /c/Users/Public/cminus-intel-smoke
"$BUILD/c--.exe" --type=cli "$DST/test/e2e/arith.c--" -o /c/Users/Public/cminus-intel-smoke/arith.exe
/c/Users/Public/cminus-intel-smoke/arith.exe | head -5
echo ARITH_EXIT:$?
echo "=== configure+build tests ==="
cmake -S "$DST/test" -B "$TESTBUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$TESTBUILD" -j$(nproc)
cp -f "$BUILD/c--.exe" "$TESTBUILD/c--.exe" || true
cp -f "$BUILD/libcminus_rt.a" "$TESTBUILD/libcminus_rt.a" || true
echo "=== e2e ==="
set +e
ctest --test-dir "$TESTBUILD" -L e2e --output-on-failure -j4 | tee /c/Users/Public/cminus-intel-e2e.txt
echo "E2E_EXIT:${PIPESTATUS[0]}"
set -e
echo "=== http ==="
mkdir -p /c/Users/Public/cminus-intel-http
"$BUILD/c--.exe" --type=cli "$DST/document/examples/http_server.c--" -o /c/Users/Public/cminus-intel-http/http_server.exe
python3 "$DST/test/http/run.py" --server /c/Users/Public/cminus-intel-http/http_server.exe --port 8080 --out /c/Users/Public/cminus-intel-http/results
echo "HTTP_EXIT:$?"
python3 - <<'PY'
import json
p=r'/c/Users/Public/cminus-intel-http/results/results.json'
d=json.load(open(p))
rs=d.get('results',[])
print('http_passed',sum(1 for r in rs if r.get('passed')),'/',len(rs))
for r in rs:
    if not r.get('passed'):
        print('FAIL', r['name'], r.get('error'))
PY
echo "=== DONE $(date) ==="
echo "DST=$DST"
echo "BUILD=$BUILD"
echo "TESTBUILD=$TESTBUILD"
