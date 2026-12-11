#!/usr/bin/env bash
# Checks oxphp.stub.php against what the server registers: the runtime as
# `oxphp run` sees it, and the plugins' own definitions, which keep the
# parameter types the runtime does not show. Runs inside a php:*-zts-alpine
# image with autoconf, once the bridge is installed and oxphp is built;
# scripts/test-php-feature.sh calls it last.
set -euo pipefail

cd "$(dirname "$0")/.."
export LD_LIBRARY_PATH=/usr/local/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# `oxphp run` started as root drops to www-data before it loads the extension.
chmod 755 "$tmp"

php -n scripts/stub-check/tests/run.php
bash scripts/stub-check/tests/package.sh

# Every function and class reaches PHP through the extension, so without it
# `oxphp run` registers none. Its configure reads the version from
# ../Cargo.toml, hence the copy one level up.
mkdir -p "$tmp/ext/bridge"
cp ext/config.m4 ext/php_oxphp_sapi.h ext/oxphp_sapi.c ext/oxphp_fiber.h ext/oxphp_fiber.c "$tmp/ext/"
cp ext/bridge/oxphp_bridge.h "$tmp/ext/bridge/"
cp Cargo.toml "$tmp/"
(cd "$tmp/ext" && phpize >/dev/null && CPPFLAGS=-DOXPHP_WITH_PROFILER=1 ./configure --enable-oxphp-sapi >/dev/null && make >/dev/null)

# The profiler registers its attributes only when it is enabled, and the stub
# declares them.
export PROFILER_ENABLED=true
cargo run -q --locked --example dump_php_definitions > "$tmp/definitions.json"
"${CARGO_TARGET_DIR:-target}/debug/oxphp" run -d "extension=$tmp/ext/modules/oxphp_sapi.so" \
  scripts/stub-check/runtime-dump.php > "$tmp/runtime.json"

if ! php -n scripts/stub-check/compare.php oxphp.stub.php \
    "$tmp/runtime.json" "$tmp/definitions.json" scripts/stub-check/exceptions.txt; then
  echo "check-stub: oxphp.stub.php and the server disagree on the lines above." \
    "Fix the stub or the registration, or copy the line into" \
    "scripts/stub-check/exceptions.txt with \" -- <reason>\" appended." >&2
  exit 1
fi
echo "check-stub: oxphp.stub.php matches the server"
