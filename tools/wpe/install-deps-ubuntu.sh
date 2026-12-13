#!/usr/bin/env bash
# Install the packages build-wpe.sh needs on Ubuntu 24.04. Run as root or with sudo.
set -euo pipefail
if [ "$(id -u)" -ne 0 ]; then exec sudo "$0" "$@"; fi
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends \
  ca-certificates curl xz-utils patch patchelf binutils gdb \
  clang lld cmake ninja-build ccache pkg-config gperf ruby python3 unifdef \
  perl libfile-copy-recursive-perl gettext bison flex \
  libglib2.0-dev libsoup-3.0-dev libicu-dev libxml2-dev libxslt1-dev \
  libsqlite3-dev libharfbuzz-dev libfreetype-dev libfontconfig-dev \
  libjpeg-dev libpng-dev libwebp-dev \
  libepoxy-dev libxkbcommon-dev libgcrypt20-dev libtasn1-6-dev libhyphen-dev \
  libsecret-1-dev libexpat1-dev zlib1g-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev libgstreamer-plugins-bad1.0-dev
