#!/usr/bin/env bash
# Build PHP 8.6.0 with ASan and UBSan, with or without the suhosin-ng patches.
set -euo pipefail

if [[ $# != 4 && $# != 5 ]]; then
    echo "Usage: $0 PHP_TARBALL STOCK_RUNNER engine|stock NEW_BUILD_DIRECTORY [nts|zts]" >&2
    exit 2
fi
root=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../../.." && pwd -P)
repo=$(cd -- "$root/../.." && pwd -P)
tarball=$(realpath -- "$1")
runner=$(realpath -- "$2")
profile=$3
work=$(realpath -m -- "$4")
abi=${5:-nts}
[[ $profile == engine || $profile == stock ]]
[[ $abi == nts || $abi == zts ]]
jobs=${SUHOSIN_NG_JOBS:-$(nproc)}
[[ $jobs =~ ^[1-9][0-9]*$ && $jobs != 1 ]]
php_sha=5f84beaa3d763aee1e4feed99bf54ec692c383b322e25626807b589238c3a087
printf '%s  %s\n' "$php_sha" "$tarball" | sha256sum --strict --check -
mkdir -- "$work"
unset PHPRC PHP_INI_SCAN_DIR
export CC=${CC:-clang}
export CFLAGS="-O1 -g1 -fno-omit-frame-pointer"
tar -xJf "$tarball" -C "$work"
cd -- "$work/php-8.6.0"
if [[ $profile == engine ]]; then
    for patch in "$repo"/patches/php-8.6/000[1-5]-*.patch; do
        git apply --check --whitespace=error "$patch"
        git apply --whitespace=error "$patch"
    done
    "$runner" -n Zend/zend_vm_gen.php
    "${RE2C:-re2c}" --no-generation-date -W --case-inverted -cbdFt Zend/zend_language_scanner_defs.h \
        -oZend/zend_language_scanner.c Zend/zend_language_scanner.l
    "${RE2C:-re2c}" --no-generation-date -W -b -o ext/standard/var_unserializer.c ext/standard/var_unserializer.re
fi
abi_options=()
if [[ $abi == zts ]]; then
    abi_options+=(--enable-zts)
fi
./configure --disable-all --enable-cli --enable-fpm --enable-session --enable-pcntl --with-ffi \
    --enable-address-sanitizer --enable-undefined-sanitizer --disable-opcache-jit \
    --disable-cgi --disable-phpdbg --without-pear "--prefix=$work/install" "${abi_options[@]}"
make -j"$jobs"
make -j"$jobs" install

if [[ $profile == engine ]]; then
    extension="$work/extension"
    mkdir -- "$extension"
    # Do not reuse objects left by an in-tree or unsanitized build.
    (
        cd -- "$root"
        shopt -s nullglob
        cp --parents -- config.m4 suhosin_ng.c suhosin_ng.h {adapters,events,policy,zend}/*.{c,h} "$extension/"
    )
    cd -- "$work/extension"
    "$work/install/bin/phpize"
    export CFLAGS="$CFLAGS -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-sanitize=object-size,function"
    ./configure "--with-php-config=$work/install/bin/php-config" --enable-suhosin-ng
    make -j"$jobs"
fi
