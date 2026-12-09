#!/usr/bin/env bash
# Build the pinned PHP runtime and its matching suhosin-ng module.
set -euo pipefail

if [[ $# != 5 ]]; then
    echo "Usage: $0 PHP_TARBALL STOCK_RUNNER extension|engine nts|zts OUTPUT_DIR" >&2
    exit 2
fi
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
repo=$(cd -- "$root/../.." && pwd -P)
tarball=$(realpath -- "$1")
runner=$(realpath -- "$2")
profile=$3
threading=$4
out=$(realpath -m -- "$5")
[[ $profile == engine || $profile == extension ]]
[[ $threading == nts || $threading == zts ]]
arch=$(uname -m)
[[ $(uname -s) == Linux && ( $arch == aarch64 || $arch == x86_64 ) ]]
php_sha=5f84beaa3d763aee1e4feed99bf54ec692c383b322e25626807b589238c3a087
printf '%s  %s\n' "$php_sha" "$tarball" | sha256sum --strict --check -
jobs=${SUHOSIN_NG_JOBS:-$(nproc)}
[[ $jobs =~ ^[1-9][0-9]*$ && $jobs != 1 ]]
# The build paths are generated locally and mapped in compiled output.
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=${SOURCE_DATE_EPOCH:-1796774400}
export PHP_INI_SCAN_DIR=
export PHP_BUILD_SYSTEM="Linux $arch"
unset PHPRC
export CC=${CC:-cc}
export CFLAGS="${CFLAGS:--O2 -g0} -ffile-prefix-map=$work=/usr/src/suhosin-ng"
export CXXFLAGS="${CXXFLAGS:--O2 -g0} -ffile-prefix-map=$work=/usr/src/suhosin-ng"
export CONFIG_SITE=/dev/null
umask 022
mkdir -p -- "$out"
tar -xJf "$tarball" -C "$work"
prefix=/opt/suhosin-ng/php
source="$work/php-8.6.0"
patchdir="$repo/patches/php-8.6"
cd -- "$source"
if [[ $profile == engine ]]; then
    for patch in "$patchdir"/000[1-5]-*.patch; do
        git apply --check --whitespace=error "$patch"
        git apply --whitespace=error "$patch"
    done
    "$runner" -n Zend/zend_vm_gen.php
    "${RE2C:-re2c}" --no-generation-date -W --case-inverted -cbdFt Zend/zend_language_scanner_defs.h \
        -oZend/zend_language_scanner.c Zend/zend_language_scanner.l
    "${RE2C:-re2c}" --no-generation-date -W -b -o ext/standard/var_unserializer.c ext/standard/var_unserializer.re
fi
options=(--disable-all --enable-cli --enable-fpm --enable-session --enable-pcntl --with-ffi
    --disable-cgi --disable-phpdbg --without-pear "--prefix=$prefix")
if [[ $threading == zts ]]; then
    options+=(--enable-zts)
fi
./configure "${options[@]}"
make -j"$jobs"
make -j"$jobs" install "INSTALL_ROOT=$work/stage"
sdk="$work/stage$prefix"
# The installed tools keep the fixed configuration prefix. Relocate a
# private copy for phpize, without writing into the configured prefix.
for tool in phpize php-config; do
    sed "s|$prefix|$sdk|g" "$sdk/bin/$tool" > "$work/$tool"
    chmod 0755 "$work/$tool"
done
extension="$work/extension"
mkdir -- "$extension"
# An in-tree build can leave objects in these directories. Stage sources only.
(
    cd -- "$root"
    shopt -s nullglob
    cp --parents -- config.m4 suhosin_ng.c suhosin_ng.h {adapters,events,policy,zend}/*.{c,h} "$extension/"
)
cd -- "$extension"
"$work/phpize"
./configure "--with-php-config=$work/php-config" --enable-suhosin-ng
make -j"$jobs"

package="$work/suhosin-ng"
mkdir -p -- "$package"/{bin,php/bin,php/sbin,php/lib,examples,docs}
install -m 0755 "$sdk/bin/php" "$package/php/bin/php"
install -m 0755 "$sdk/sbin/php-fpm" "$package/php/sbin/php-fpm"
install -m 0755 "$root/release/launch.py" "$package/bin/suhosin-ng"
install -m 0644 "$extension/modules/suhosin-ng.so" "$package/php/lib/suhosin-ng.so"
install -m 0644 "$source/LICENSE" "$package/LICENSE"
install -m 0644 "$root/docs/handbook.md" "$package/docs/handbook.md"
install -m 0644 "$root/release/suhosin-ng.service" "$package/examples/"
install -m 0644 "$root"/examples/* "$package/examples/"
install -m 0644 "$root/example-extension.json" "$package/examples/extension-policy.json"
if [[ $profile == engine ]]; then
    mkdir -p -- "$package/patches/php-8.6"
    install -m 0644 "$patchdir"/*.patch "$patchdir"/README.md "$package/patches/php-8.6/"
fi
python3 "$root/release/manifest.py" "$package" "$profile" "$threading" "$arch" "$php_sha"
artifact="$out/suhosin-ng-php-8.6.0-$profile-linux-$arch-$threading.tar.xz"
# Archive ownership, ordering, timestamps and compression are independent of
# output directory, umask and invocation time for the same build inputs.
tar -C "$work" --sort=name --mtime="@$SOURCE_DATE_EPOCH" --owner=0 --group=0 --numeric-owner \
    --format=gnu -c suhosin-ng | xz --threads=1 > "$work/package.tar.xz"
install -m 0644 "$work/package.tar.xz" "$artifact"
(cd -- "$out" && sha256sum "${artifact##*/}" > "${artifact##*/}.sha256")
printf '%s\n' "$artifact"
