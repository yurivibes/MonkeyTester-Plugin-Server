#!/usr/bin/env bash
#
# run.sh — build and run the host unit tests (no ESP-IDF, no hardware):
#   server_core  registry, eviction, history buckets, online rule, NVS record,
#             POST /report parsing, every JSON document (main/server_core.c)
#   mt_rules  the MT control rule language (main/mt_rules.c)
#   mt_config network settings keys, value checks, `config get` JSON
#             (main/mt_config.c)
#
#   test/host/run.sh          (also: nix flake check / nix build .#host-tests)
#
# Exits non-zero on any failure.

set -euo pipefail
cd "$(dirname "$0")"

REPO_ROOT="$(cd ../.. && pwd)"
OUT="${HOST_TEST_OUT:-.}"
CC="${CC:-cc}"
CFLAGS=(-std=c11 -Wall -Wextra -Werror -O2 -fsanitize=address,undefined)
if [ "${HOST_TEST_NO_SANITIZE:-}" = 1 ]; then
    CFLAGS=(-std=c11 -Wall -Wextra -Werror -O2)
fi

"$CC" "${CFLAGS[@]}" -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/server_core.c" test_server_core.c -lm \
    -o "$OUT/test_server_core"

"$CC" "${CFLAGS[@]}" -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/mt_rules.c" test_mt_rules.c \
    -o "$OUT/test_mt_rules"

"$CC" "${CFLAGS[@]}" -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/mt_config.c" test_mt_config.c \
    -o "$OUT/test_mt_config"

"$OUT/test_server_core"
"$OUT/test_mt_rules"
"$OUT/test_mt_config"