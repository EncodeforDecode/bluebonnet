#!/bin/sh
# Builds tools/imbe/libimbe.dylib (libimbe.so elsewhere): mbelib's IMBE decoder plus imbe_shim.c.
# tools/p25voice.py runs this by itself the first time it needs the vocoder. Needs only a C compiler.
set -e
cd "$(dirname "$0")"
case "$(uname -s)" in
  Darwin) out=libimbe.dylib; shared="-dynamiclib" ;;
  *)      out=libimbe.so;    shared="-shared" ;;
esac
# mbelib is built unmodified; -w because its 2010 sources warn a lot under current compilers
${CC:-cc} -O2 -fPIC -w $shared -o "$out.tmp" \
    imbe_shim.c mbelib/ecc.c mbelib/imbe7200x4400.c mbelib/mbelib.c -lm
mv "$out.tmp" "$out"
echo "built $(pwd)/$out"
