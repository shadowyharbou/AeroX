#!/bin/bash
# language: bash, file: scripts/ci_build_deb.sh
# Builds AeroX (Mocktail fork) as a Debian package inside debian:trixie.
# Vendors only what trixie lacks: SDL3 3.4.10, SDL3_ttf 3.2.2, libplacebo 7.360.1.
set -euo pipefail

export DEBIAN_FRONTEND=noninteractive

apt-get update
apt-get install -y --no-install-recommends \
  build-essential cmake ninja-build meson pkg-config git curl ca-certificates \
  dpkg-dev file patchelf \
  libgtk-4-dev libadwaita-1-dev libwebkitgtk-6.0-dev libsoup-3.0-dev \
  libsecret-1-dev libcurl4-openssl-dev libssl-dev libelf-dev libfontconfig1-dev \
  libpng-dev libyaml-dev libminizip-dev libutf8proc-dev libcapstone-dev \
  libgl-dev libglx-dev libegl-dev libvulkan-dev libshaderc-dev libdrm-dev \
  libdecor-0-dev libxkbcommon-dev libwayland-dev wayland-protocols \
  libudev-dev libdbus-1-dev libsystemd-dev zlib1g-dev nlohmann-json3-dev \
  libfreetype-dev libharfbuzz-dev libsqlite3-dev

PREFIX=/opt/aerox-deps
mkdir -p "$PREFIX" /tmp/src
cd /tmp/src

fetch() { # url sha file
  curl -fsSL --retry 3 --output "$3" "$1"
  echo "$2  $3" | sha256sum --check --strict
}

fetch https://github.com/libsdl-org/SDL/releases/download/release-3.4.10/SDL3-3.4.10.tar.gz \
  12b34280415ec8418c864408b93d008a20a6530687ee613d60bfbd20411f2785 SDL3.tar.gz
fetch https://github.com/libsdl-org/SDL_ttf/releases/download/release-3.2.2/SDL3_ttf-3.2.2.tar.gz \
  63547d58d0185c833213885b635a2c0548201cc8f301e6587c0be1a67e1e045d SDL3_ttf.tar.gz
fetch https://github.com/haasn/libplacebo/archive/refs/tags/v7.360.1.tar.gz \
  d05fdf90bea2f629eaa2d115e909fd356388ac639e54f77b87a018a6d76224bd libplacebo.tar.gz

tar xf SDL3.tar.gz && tar xf SDL3_ttf.tar.gz && tar xf libplacebo.tar.gz

cmake -S SDL3-3.4.10 -B build-sdl3 -GNinja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DCMAKE_INSTALL_LIBDIR=lib -DSDL_SHARED=ON -DSDL_STATIC=OFF \
  -DSDL_TESTS=OFF -DSDL_EXAMPLES=OFF
cmake --build build-sdl3 --target install

cmake -S SDL3_ttf-3.2.2 -B build-sdl3ttf -GNinja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
  -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_PREFIX_PATH="$PREFIX" \
  -DSDLTTF_VENDORED=OFF -DSDLTTF_SAMPLES=OFF -DSDLTTF_PLUTOSVG=OFF
cmake --build build-sdl3ttf --target install

meson setup build-placebo libplacebo-7.360.1 --prefix="$PREFIX" --libdir=lib \
  --buildtype=release -Ddefault_library=shared \
  -Dvulkan=enabled -Dvk-proc-addr=enabled -Dshaderc=enabled -Dglslang=disabled \
  -Dopengl=disabled -Dd3d11=disabled -Dlcms=disabled -Ddovi=disabled \
  -Dlibdovi=disabled -Ddemos=false -Dtests=false -Dbench=false -Dfuzz=false \
  -Dunwind=disabled -Dxxhash=disabled
ninja -C build-placebo install
ldconfig || true

export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export LD_LIBRARY_PATH="$PREFIX/lib:${LD_LIBRARY_PATH:-}"

cd "$GITHUB_WORKSPACE"
cmake -S . -B build -GNinja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_PREFIX_PATH="$PREFIX" \
  -DCMAKE_INSTALL_PREFIX=/usr \
  -DCMAKE_INSTALL_RPATH=/usr/lib/aerox \
  -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON \
  -DMOCKTAIL_DEFAULT_COMPATIBILITY_MANIFEST=/usr/share/mocktail/metadata/roblox_compatibility.json \
  -DMOCKTAIL_DEFAULT_SIGNING_TRUST_MANIFEST=/usr/share/mocktail/metadata/roblox_signing_certificates.json \
  -DMOCKTAIL_BUILD_FREEBSD_SOCKET_HELPER=OFF \
  -DBUILD_TESTING=OFF
cmake --build build

rm -rf /tmp/stage
DESTDIR=/tmp/stage cmake --install build

mkdir -p /tmp/stage/usr/lib/aerox
cp -a "$PREFIX"/lib/libSDL3.so* "$PREFIX"/lib/libSDL3_ttf.so* "$PREFIX"/lib/libplacebo.so* \
  /tmp/stage/usr/lib/aerox/

mkdir -p /tmp/stage/DEBIAN
cat > /tmp/stage/DEBIAN/control <<'EOF'
Package: aerox
Version: 0.1.0~ci
Section: games
Priority: optional
Architecture: amd64
Maintainer: AeroX <aerox@users.noreply.github.com>
Depends: libc6, libstdc++6, libgcc-s1, libgtk-4-1, libadwaita-1-0, libwebkitgtk-6.0-4, libjavascriptcoregtk-6.0-1, libsoup-3.0-0, libsecret-1-0, libcurl4t64 | libcurl4, libssl3t64 | libssl3, libelf1t64 | libelf1, libfontconfig1, libpng16-16t64 | libpng16-16, libyaml-0-2, libminizip1t64 | libminizip1, libutf8proc3 | libutf8proc2, libcapstone5, zlib1g, libgl1, libvulkan1, libdecor-0-0, libxkbcommon0, libwayland-client0, libdbus-1-3
Description: AeroX - Roblox experience runtime for Linux
 AeroX runs the Android Roblox client on Linux and embeds the AeroX
 script agent inside the runtime.
EOF

mkdir -p dist
dpkg-deb --build --root-owner-group /tmp/stage "dist/aerox_0.1.0_amd64.deb"
ls -lh dist
