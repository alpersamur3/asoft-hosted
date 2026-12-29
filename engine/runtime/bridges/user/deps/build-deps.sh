#!/bin/bash
# Static libslirp + glib for xnuhost (wifi=user), built with the NDK from the release tarballs below. xnuhost is a static
# aarch64-linux-android binary, so the libraries are .a files in one prefix; nothing of Termux's is used.
#   bash build-deps.sh [PREFIX]        PREFIX default /root/asoft-rootless/slirp-deps/prefix
# NDK=...  default /root/android-build/ndk (r29).  JOBS=...  default 6.
# Steps: libffi (glib's gobject asks for it), pcre2 (glib's gregex), glib (meson, static), libslirp (meson, static) with
# patches/0001: the resolver file libslirp reads becomes settable (the phone has no /etc/resolv.conf; xnuhost writes one
# from the DNS servers the app gives and names it).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
NDK=${NDK:-/root/android-build/ndk}
JOBS=${JOBS:-6}
PREFIX=${1:-/root/asoft-rootless/slirp-deps/prefix}
WORK=$(dirname "$PREFIX")
SRC=$WORK/src
BUILD=$WORK/build
TOOLS=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
API=30
TRIPLE=aarch64-linux-android
CC=$TOOLS/${TRIPLE}${API}-clang
CXX=$TOOLS/${TRIPLE}${API}-clang++
mkdir -p "$SRC" "$BUILD" "$PREFIX/lib/pkgconfig"

# name, url, sha256 (checked after the download when one is given; a changed file stops the build)
fetch() {
  local name=$1 url=$2 sum=$3
  local file=$SRC/$name
  if [ ! -f "$file" ]; then curl -fL --retry 3 -o "$file.part" "$url" && mv "$file.part" "$file"; fi
  if [ -n "$sum" ] && [ "$(sha256sum "$file" | cut -d' ' -f1)" != "$sum" ]; then echo "build-deps: $name: sha256 is $(sha256sum "$file" | cut -d' ' -f1), expected $sum" >&2; exit 1; fi
}
GLIB=glib-2.80.5
FFI=libffi-3.4.6
PCRE=pcre2-10.44
SLIRP=libslirp-v4.8.0
fetch $GLIB.tar.xz https://download.gnome.org/sources/glib/2.80/$GLIB.tar.xz "${GLIB_SHA256:-}"
fetch $FFI.tar.gz https://github.com/libffi/libffi/releases/download/v3.4.6/$FFI.tar.gz "${FFI_SHA256:-}"
fetch $PCRE.tar.bz2 https://github.com/PCRE2Project/pcre2/releases/download/$PCRE/$PCRE.tar.bz2 "${PCRE_SHA256:-}"
fetch $SLIRP.tar.gz https://gitlab.freedesktop.org/slirp/libslirp/-/archive/v4.8.0/$SLIRP.tar.gz "${SLIRP_SHA256:-}"
( cd "$SRC" && sha256sum $GLIB.tar.xz $FFI.tar.gz $PCRE.tar.bz2 $SLIRP.tar.gz > "$WORK/sources.sha256" )
echo "sources:"; cat "$WORK/sources.sha256"

unpack() { local archive=$1 dir=$2; [ -d "$SRC/$dir" ] || tar -C "$SRC" -xf "$SRC/$archive"; }
unpack $GLIB.tar.xz $GLIB
unpack $FFI.tar.gz $FFI
unpack $PCRE.tar.bz2 $PCRE
unpack $SLIRP.tar.gz $SLIRP

# ---- libffi ----
if [ ! -f "$PREFIX/lib/libffi.a" ]; then
  rm -rf "$BUILD/ffi" && mkdir -p "$BUILD/ffi" && cd "$BUILD/ffi"
  "$SRC/$FFI/configure" --host=${TRIPLE} --prefix="$PREFIX" --enable-static --disable-shared --disable-docs \
    CC="$CC" AR="$TOOLS/llvm-ar" RANLIB="$TOOLS/llvm-ranlib" CFLAGS="-O2 -fPIC" > configure.log 2>&1
  make -j$JOBS > make.log 2>&1
  make install > install.log 2>&1
fi
# ---- pcre2 ----
if [ ! -f "$PREFIX/lib/libpcre2-8.a" ]; then
  rm -rf "$BUILD/pcre2" && mkdir -p "$BUILD/pcre2" && cd "$BUILD/pcre2"
  "$SRC/$PCRE/configure" --host=${TRIPLE} --prefix="$PREFIX" --enable-static --disable-shared --disable-pcre2grep-libz --disable-pcre2grep-libbz2 \
    --disable-pcre2test-libreadline CC="$CC" AR="$TOOLS/llvm-ar" RANLIB="$TOOLS/llvm-ranlib" CFLAGS="-O2 -fPIC" > configure.log 2>&1
  make -j$JOBS libpcre2-8.la > make.log 2>&1
  make install-libLTLIBRARIES install-includeHEADERS install-nodist_includeHEADERS install-pkgconfigDATA > install.log 2>&1
fi

cat > "$WORK/cross.ini" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$TOOLS/llvm-ar'
strip = '$TOOLS/llvm-strip'
ranlib = '$TOOLS/llvm-ranlib'
pkg-config = 'pkg-config'

[built-in options]
c_args = ['-O2', '-fPIC', '-I$PREFIX/include']
c_link_args = ['-L$PREFIX/lib']
cpp_args = ['-O2', '-fPIC', '-I$PREFIX/include']
cpp_link_args = ['-L$PREFIX/lib']

[properties]
needs_exe_wrapper = true
pkg_config_libdir = '$PREFIX/lib/pkgconfig'

[host_machine]
system = 'android'
cpu_family = 'aarch64'
cpu = 'armv8-a'
endian = 'little'
EOF

# ---- glib ----
if [ ! -f "$PREFIX/lib/libglib-2.0.a" ]; then
  rm -rf "$BUILD/glib"
  meson setup "$BUILD/glib" "$SRC/$GLIB" --cross-file "$WORK/cross.ini" --prefix="$PREFIX" --default-library=static --buildtype=release \
    -Dtests=false -Dnls=disabled -Dlibmount=disabled -Dselinux=disabled -Dxattr=false -Dsysprof=disabled -Dman-pages=disabled \
    -Dintrospection=disabled -Dglib_debug=disabled -Ddtrace=false -Dsystemtap=false -Dlibelf=disabled -Dglib_assert=false \
    -Dglib_checks=false > "$BUILD/glib-setup.log" 2>&1
  ninja -C "$BUILD/glib" -j$JOBS > "$BUILD/glib-build.log" 2>&1
  ninja -C "$BUILD/glib" install > "$BUILD/glib-install.log" 2>&1
fi

# ---- libslirp ----
if [ ! -f "$PREFIX/lib/libslirp.a" ]; then
  rm -rf "$BUILD/slirp" "$WORK/slirp-patched"
  cp -a "$SRC/$SLIRP" "$WORK/slirp-patched"
  for p in "$HERE"/patches/*.patch; do if [ -e "$p" ]; then patch -p1 -d "$WORK/slirp-patched" < "$p"; fi; done
  meson setup "$BUILD/slirp" "$WORK/slirp-patched" --cross-file "$WORK/cross.ini" --prefix="$PREFIX" --default-library=static --buildtype=release > "$BUILD/slirp-setup.log" 2>&1
  ninja -C "$BUILD/slirp" -j$JOBS > "$BUILD/slirp-build.log" 2>&1
  ninja -C "$BUILD/slirp" install > "$BUILD/slirp-install.log" 2>&1
fi
ls -l "$PREFIX/lib/"*.a
echo "build-deps: done: $PREFIX"
