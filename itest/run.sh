#!/bin/sh
# run.sh - build and run integration tests (make itest), from the top of
# the source tree: every test is built in ITEST_DIR, run with the example
# config, its output goes to ITEST_DIR/<test>.log and its last line is
# printed; exit status 1 if one failed (its last line doesn't say "ALL OK",
# "passed" or "0 failures")
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.

: "${CC:=cc}"
: "${ITEST_DIR:=/tmp/domoctopus-itest}"
: "${ITEST_TIMEOUT:=300}"
mkdir -p "$ITEST_DIR" || exit 1
failed=0
for t in "$@"; do
	t=$(basename "$t" .c)
	log="$ITEST_DIR/$t.log"
	if ! $CC $CFLAGS -w -I. -o "$ITEST_DIR/$t" "itest/$t.c" itest/fakes.c $ITEST_MODULES \
			$LDFLAGS -ljansson -lm -lpthread > "$log" 2>&1; then
		echo "== $t: does not build (see $log)"
		failed=1
		continue
	fi
	timeout "$ITEST_TIMEOUT" "$ITEST_DIR/$t" domoctopus.jsonc > "$log" 2>&1
	last=$(tail -n 1 "$log")
	echo "== $t: $last"
	case "$last" in
	*"ALL OK"*|*passed*|*": 0 failures"*|"0 failures"*) ;;
	*) failed=1 ;;
	esac
done
exit $failed
