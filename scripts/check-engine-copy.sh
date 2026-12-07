#!/bin/sh
# scripts/check-engine-copy.sh
#
# Fail when the PHP release of this image changed an engine function that
# ext/bridge/oxphp_bridge.c runs a copy of. Images are built on floating
# php:<minor> tags, so a patch release that fixes such a function reaches them
# without a commit here, and the copy would go on running the old code.
#
# Runs inside an official PHP image, which carries its own source:
#
#   docker run --rm -v "$PWD":/src:ro -w /src \
#       php:8.5-zts-alpine3.24 scripts/check-engine-copy.sh

set -eu

if [ ! -f /usr/src/php.tar.xz ] || ! command -v php-config >/dev/null 2>&1; then
    echo "error: run this inside an official PHP image (needs /usr/src/php.tar.xz and php-config)" >&2
    exit 1
fi

version=$(php-config --version)

# sha256 of the two functions as the copy was last compared with them.
case "$version" in
    8.4.*|8.5.*) recorded=d936aaafe26916bceec002e46a1040d0ae1b7c57a710bb17852c6b30c876fa7d ;;
    8.6.*) recorded=21a6c3e2c806e2d66c69cb2ddb401e96c6fab2951e232cc020e508b6ede59946 ;;
    *) recorded="" ;;
esac

# Prints a function from its definition line to the closing brace in column 0.
engine_function() {
    tar -xJOf /usr/src/php.tar.xz "php-$version/$1" | awk -v start="$2" '
        index($0, start) == 1 { found = 1 }
        found { print }
        found && /^}/ { closed = 1; exit }
        END { if (!closed) exit 1 }
    '
}

main=$(engine_function main/main.c 'PHPAPI bool php_execute_script_ex(') || {
    echo "error: PHP $version: php_execute_script_ex() not found in main/main.c" >&2
    exit 1
}
zend=$(engine_function Zend/zend.c 'ZEND_API zend_result zend_execute_script(') || {
    echo "error: PHP $version: zend_execute_script() not found in Zend/zend.c" >&2
    exit 1
}

actual=$(printf '%s\n%s\n' "$main" "$zend" | sha256sum | cut -d' ' -f1)
if [ "$actual" = "$recorded" ]; then
    echo "PHP $version: the copied engine functions are the recorded ones"
    exit 0
fi

printf '%s\n\n%s\n\n' "$main" "$zend"
cat >&2 <<MSG
error: PHP $version: the functions above are not the ones recorded for this minor.
Compare them with oxphp_run_scripts() and oxphp_run_script() in
ext/bridge/oxphp_bridge.c, carry over what changed, name $version in the comment
above the copy, and record in scripts/check-engine-copy.sh:
  $actual
MSG
exit 1
