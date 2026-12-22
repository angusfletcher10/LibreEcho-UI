#!/bin/sh
set -eu
work=$(mktemp -d "${TMPDIR:-/tmp}/agent-live.XXXXXX")
trap 'rm -rf "$work"' EXIT
cc -std=c99 -D_POSIX_C_SOURCE=200809L -Isrc -c src/json.c -o "$work/json.o"
c++ -D_DARWIN_C_SOURCE -std=c++17 -Wall -Wextra -Werror -Isrc -Isrc/adapter tests/test_agent_live.cpp \
    src/adapter/agent_live.cpp "$work/json.o" -o "$work/check"
(cd "$work" && ./check)
