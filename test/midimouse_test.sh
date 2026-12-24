#!/bin/sh
# MIDIMouse's offline checks: test/midimouse_test.sh (no device or Docker needed)
set -e
cd "$(dirname "$0")/.."
${CC:-gcc} -std=gnu11 -g -O1 -Wall -Wextra -fsanitize=address,undefined test/midimouse_test.c -o /tmp/midimouse_test -lpthread -ldl
/tmp/midimouse_test
