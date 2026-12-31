#!/bin/bash
# Feeds damaged data to what reads disks, answers and typed text. Needs Clang of MSYS2 (UCRT64).
# bash tests/fuzz/run.sh [seconds] [seed]        Whatever crashes is left in build/fuzz/<target>.now, after its length in 4 bytes
# Undefined behaviour stops the program at once, and every allocation of the C code lies against a page that cannot be touched (guard.c).
cd "$(dirname "$0")/../.."; here=tests/fuzz; to=build/fuzz; mkdir -p $to/samples-{mft,typed,json}
strict="-g -O1 -fms-extensions -fsanitize=undefined,float-cast-overflow -fsanitize-trap=all -Iinclude -Isrc -D_CRT_SECURE_NO_WARNINGS -Wno-everything"
cover=-fsanitize-coverage=trace-pc
c="-std=c17 -include $here/guard.h -DPCRE2_CODE_UNIT_WIDTH=8 -DPCRE2_STATIC"
pids=(); build() { clang $strict "$@" & pids+=($!); }
for f in crawler index search query trigram; do build $c $cover -c src/$f.c -o $to/$f.o; done
for t in mft typed; do build $c $cover -c $here/$t.c -o $to/fuzz-$t.o; done
build -std=c++23 $cover -c $here/json.cpp -o $to/fuzz-json.o; build -std=c++23 $cover -c src/app/json.cpp -o $to/json.o
build -std=gnu17 -c $here/driver.c -o $to/driver.o; build -c $here/guard.c -o $to/guard.o; build -c src/asm_x64.S -o $to/asm.o
for p in ${pids[@]}; do wait $p || exit 1; done
for t in mft typed; do clang $to/fuzz-$t.o $to/{crawler,index,search,query,trigram,asm,driver,guard}.o -static -lpcre2-8 -o $to/$t.exe || exit 1; done
clang++ $to/fuzz-json.o $to/json.o $to/driver.o -static -o $to/json.exe || exit 1
printf '{"choices":[{"message":{"content":"{\\"1\\": \\"Caf\\u00e9 \\ud83d\\ude00\\", \\"2\\": [true,false,null,-1.5e3]}"}}]}' > $to/samples-json/a; printf '"a\\n\\t\\"b"' > $to/samples-json/b
i=0; for s in '10 MB' '>1.5gb' '3-7 kb' '2024' '2024-02..2024-03-31' 'last week' 'today' '3 days ago' '>2023-12-31' 'this year' 'Jan 2024'; do i=$((i+1)); printf '%s' "$s" > $to/samples-typed/$i; done
python - $to/samples-mft/a <<'P'
import struct, sys
def attr(kind, value): n = (0x18 + len(value) + 7) & ~7; return struct.pack('<IIBBHHHIHBB', kind, n, 0, 0, 0x18, 0, 0, len(value), 0x18, 0, 0).ljust(0x18, b'\0') + value.ljust(n - 0x18, b'\0')
name = struct.pack('<Q', 5) + bytes(0x38) + bytes([4, 1]) + 'a.tx'.encode('utf-16le')
entry = lambda k, w: struct.pack('<IHBBQQH', k, 0x20, 0, 0x1a, 0, w, 0).ljust(0x20, b'\0')
body = attr(0x10, bytes(0x48)) + attr(0x20, entry(0x30, 77) + entry(0x80, 78)) + attr(0x30, name) * 2 + attr(0x80, b'hello') + b'\xff' * 8
open(sys.argv[1], 'wb').write(b'FILE' + bytes(12) + struct.pack('<HHHHI', 1, 2, 0x38, 1, 0x38 + len(body)) + bytes(0x38 - 0x1c) + body)
P
bad=0
for t in mft typed json; do ( $to/$t.exe $to/samples-$t ${1:-30} ${2:-1} $to/$t.now > $to/$t.log 2>&1; echo $? > $to/$t.exit ) & done; wait
for t in mft typed json; do echo "$t: $(cat $to/$t.log)"; [ "$(cat $to/$t.exit)" = 0 ] || { bad=1; echo "   CRASHED ($(cat $to/$t.exit))"; }; done
exit $bad
