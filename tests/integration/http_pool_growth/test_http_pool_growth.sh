#!/bin/sh
set -eu
cd "$(dirname "$0")/../../.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
libs=-pthread
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) libs=-lws2_32 ;;
esac
"${CC:-cc}" -std=gnu11 -Iruntime -Iruntime/utils -Iruntime/actors -Iruntime/scheduler \
    -Iruntime/memory -Iruntime/config -Istd -Istd/net -Istd/string \
    tests/integration/http_pool_growth/growth.c -o "$tmp/growth" "$libs"
"$tmp/growth"
