#!/bin/bash
# one.sh cXXXX.cpp -> prints "file gxx64 gxxa64 clang cpl64 cpla64 base64 basea64"
f=$1; b=${f%.cpp}; R=/home/user/cpplet/run/local/t6-review7
o=$(mktemp -d)
v(){ if [ -f $1 ]; then :; fi; }
if g++ -std=c++23 -w $f -o $o/x 2>/dev/null; then $o/x; g=$?; else g=E; fi
if aarch64-linux-gnu-g++ -std=c++23 -w $f -o $o/a 2>/dev/null; then qemu-aarch64 -L /usr/aarch64-linux-gnu $o/a; ga=$?; else ga=E; fi
if clang++ -std=c++23 -w -fsyntax-only $f 2>/dev/null; then c=ok; else c=E; fi
run(){ out=$(timeout 30 $1 --target=$2 --execute $f 2>&1); r=$?; if echo "$out" | grep -q "is ambiguous"; then echo E; elif [ $r = 1 ]; then echo "X$r:$(echo "$out"|head -1|tr ' ' _|cut -c1-60)"; else echo $r; fi; }
h64=$(run $R/wt/cpplet x86_64-unknown-linux-gnu); ha=$(run $R/wt/cpplet aarch64-unknown-linux-gnu)
b64=$(run $R/base/cpplet x86_64-unknown-linux-gnu); ba=$(run $R/base/cpplet aarch64-unknown-linux-gnu)
echo "$b g=$g ga=$ga c=$c h64=$h64 ha=$ha b64=$b64 ba=$ba"
rm -rf $o
