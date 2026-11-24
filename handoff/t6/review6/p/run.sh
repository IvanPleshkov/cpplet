#!/bin/bash
# usage: run.sh file.cpp triple...
f=$1; shift; b=${f%.cpp}
W=/home/user/cpplet/run/local/t6-review6/wt
for t in "$@"; do
 case $t in
  a64) aarch64-linux-gnu-g++ -O0 -std=c++23 -fext-numeric-literals $f -o $b.a64 -latomic && qemu-aarch64 -L /usr/aarch64-linux-gnu ./$b.a64 > $b.gxx.$t; echo "gxx rc=$?" >> $b.gxx.$t; tr=aarch64-unknown-linux-gnu;;
  x64) g++ -O0 -std=c++23 -fext-numeric-literals $f -o $b.x64 && ./$b.x64 > $b.gxx.$t; echo "gxx rc=$?" >> $b.gxx.$t; tr=x86_64-unknown-linux-gnu;;
  i386) i686-linux-gnu-g++ -O0 -std=c++23 -fext-numeric-literals $f -o $b.i386 && /usr/i686-linux-gnu/lib/ld-linux.so.2 --library-path /usr/i686-linux-gnu/lib ./$b.i386 > $b.gxx.$t; echo "gxx rc=$?" >> $b.gxx.$t; tr=i386-unknown-linux-gnu;;
 esac
 (cd $W && timeout 120 ./cpplet --target=$tr --execute -I std /home/user/cpplet/run/local/t6-review6/p/$f) > $b.cpl.$t 2>&1; echo "gxx rc=$?" >> $b.cpl.$t
 if diff $b.gxx.$t $b.cpl.$t > $b.diff.$t; then echo "$t SAME"; else echo "$t DIFF"; cat $b.diff.$t; fi
done
