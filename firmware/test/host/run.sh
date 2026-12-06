#!/usr/bin/env bash
#
# run.sh — build and run the host unit tests (no ESP-IDF, no hardware):
#   server_core  registry, eviction, history buckets, online rule, NVS record,
#             POST /report parsing, every JSON document (main/server_core.c)
#   mt_rules  the MT control rule language incl. the mqtt directives
#             (main/mt_rules.c)
#   mt_config network settings keys, value checks, `config get` JSON
#             (main/mt_config.c)
#   mqtt_codec  the broker's MQTT 3.1.1 framing, parsing, builders and
#             topic filters (main/mqtt_codec.c)
#   mqtt_broker the real broker (main/mqtt_broker.c) on loopback TCP, with
#             FreeRTOS/lwIP/esp_log replaced by POSIX shims (test/host/shim),
#             and the `mqtt payload` directives end to end (mt_rules.c)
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

"$CC" "${CFLAGS[@]}" -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/mqtt_codec.c" test_mqtt_codec.c \
    -o "$OUT/test_mqtt_codec"

"$CC" "${CFLAGS[@]}" -D_DEFAULT_SOURCE -pthread -I"$PWD/shim" -I"$REPO_ROOT/main" \
    "$REPO_ROOT/main/mqtt_broker.c" "$REPO_ROOT/main/mqtt_codec.c" \
    "$REPO_ROOT/main/mt_rules.c" test_mqtt_broker.c \
    -o "$OUT/test_mqtt_broker"

"$OUT/test_server_core"
"$OUT/test_mt_rules"
"$OUT/test_mt_config"
"$OUT/test_mqtt_codec"
"$OUT/test_mqtt_broker"
