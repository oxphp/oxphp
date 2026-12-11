#!/usr/bin/env bash
# Assembles the oxphp/stubs Composer package for one release tag: stubs/ plus
# oxphp.stub.php. The stub's @link paths are relative to this repository and
# lead nowhere from vendor/, so they are pointed at the tag on GitHub.
#
#   scripts/stubs-package.sh v1.2.3 <out-dir>
set -euo pipefail

if [ $# -ne 2 ]; then
  echo "usage: $0 <tag> <out-dir>" >&2
  exit 2
fi
tag=$1
out=$2
cd "$(dirname "$0")/.."

if ! [[ $tag =~ ^v[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "stubs-package: the tag must look like v1.2.3, got '$tag'" >&2
  exit 1
fi
version=$(grep -m1 '@version' oxphp.stub.php | awk '{print $3}')
if [ "$version" != "${tag#v}" ]; then
  echo "stubs-package: oxphp.stub.php says @version $version, the tag is $tag" >&2
  exit 1
fi
if ! php -l oxphp.stub.php >/dev/null; then
  echo "stubs-package: oxphp.stub.php is not valid PHP" >&2
  exit 1
fi

mkdir -p "$out"
cp -R stubs/. "$out/"
sed "s#@link docs/#@link https://github.com/oxphp/oxphp/blob/$tag/docs/#g" oxphp.stub.php > "$out/oxphp.stub.php"
echo "stubs-package: $tag assembled in $out"
