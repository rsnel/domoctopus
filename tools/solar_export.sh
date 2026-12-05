#!/bin/sh
# solar_export.sh - export the yield of the solar inverters per quarter
# from the stroom database, for the solar estimator
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.
#
# Usage:
#   tools/solar_export.sh /path/to/db.credentials [from [to [database]]]
#
# from, to: dates (local midnight; default 2025-10-01 and 2026-10-01),
# database: default stroom. The credentials as in battery_export.sh (in a
# temporary option file, not on the command line). The devices: SB40*
# and SB15* (SB15 Right, SB15 Left and the old "SB15 Left (old)" of
# before a re-creation), every aspect of them. The result: solar_export_<date>_<random>.tar.gz
# in the current directory, gzipped tab separated:
#   aspects   the aspects: id, device, quantity, unit, exponent, expiry
#             (no device uids)
#   energy    the counters (solar energy, Wh, only increasing) per aspect
#             and quarter (UTC): the highest value, the first and last
#             time seen (ms) and the number of rows; the yield of a quarter
#             is the difference of the readings at its start and end
#   power     the AC power (solar power total, W) per aspect and quarter:
#             min, average (of the rows), max, first/last ms, rows; for the
#             quarters the counter lacks, and to see curtailment
# The values table is read only for these aspects via its index (aspect,
# lastseen); per quarter on the server: a few MB for a year.

set -eu

if [ $# -lt 1 ]; then
	echo "usage: $0 db.credentials [from (YYYY-MM-DD, default 2025-10-01) [to (default 2026-10-01) [database]]]" >&2
	exit 1
fi
CRED=$1
FROM=${2:-2025-10-01}
TO=${3:-2026-10-01}
DB=${4:-stroom}

for x in "$FROM" "$TO"; do
	case "$x" in
		[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]) ;;
		*) echo "from and to must be YYYY-MM-DD" >&2; exit 1;;
	esac
done

# USERNAME and PASSWORD without running the file
getvar() {
	sed -n "s/^[[:space:]]*\(export[[:space:]]\+\)\?$1=//p" "$CRED" | tail -n 1 |
		sed "s/^'\(.*\)'\$/\1/; s/^\"\(.*\)\"\$/\1/"
}
USERNAME=$(getvar USERNAME)
PASSWORD=$(getvar PASSWORD)
if [ -z "$USERNAME" ]; then
	echo "no USERNAME in $CRED" >&2
	exit 1
fi

R=$(head -c3 /dev/urandom | od -An -tx1 | tr -d ' \n')
OUT=solar_export_$(date +%Y%m%d)_$R
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
umask 077
printf '[client]\nuser=%s\npassword=%s\n' "$USERNAME" "$PASSWORD" > "$TMP/my.cnf"
mkdir "$TMP/$OUT"

q() {	# name, query
	echo "  $1" >&2
	mariadb --defaults-extra-file="$TMP/my.cnf" --batch --quick "$DB" -e "$2" |
		gzip > "$TMP/$OUT/$1.tsv.gz"
}
ids() {	# the aspect ids of a quantity as a literal list
	mariadb --defaults-extra-file="$TMP/my.cnf" --batch --skip-column-names "$DB" -e "
		SELECT GROUP_CONCAT(a.aspect_id) FROM aspects a
		JOIN devices d ON d.device_id = a.device_id
		JOIN quantities q ON q.quantity_id = a.quantity_id
		WHERE ($DEV) AND q.quantity = '$1'"
}

# also the old devices of before a re-creation (e.g. "SB15 Left (old)")
DEV="d.device_name LIKE 'SB40%' OR d.device_name LIKE 'SB15%'"
# a day before and after: the readings at the edges
T0="(UNIX_TIMESTAMP('$FROM 00:00:00') - 86400)*1000"
T1="(UNIX_TIMESTAMP('$TO 00:00:00') + 86400)*1000"

echo "exporting $FROM .. $TO:" >&2
q aspects "SELECT a.aspect_id, d.device_name, q.quantity, u.unit, a.aspect_exponent, a.aspect_expiry_ms
	FROM aspects a JOIN devices d ON d.device_id = a.device_id
	JOIN quantities q ON q.quantity_id = a.quantity_id
	JOIN units u ON u.unit_id = q.unit_id
	WHERE ($DEV) AND q.quantity IN ('solar energy', 'solar power total')
	ORDER BY d.device_name, a.aspect_id"

E=$(ids 'solar energy')
P=$(ids 'solar power total')
case "$E" in ''|NULL) echo "no solar energy counters of SB40/SB15 found" >&2; exit 1;; esac
echo "  counters: aspects $E, power: aspects ${P:-none}" >&2

q energy "SELECT aspect_id, value_firstseen_ms DIV 900000 AS quarter, MAX(value) AS vmax,
	MIN(value_firstseen_ms) AS first_ms, MAX(value_lastseen_ms) AS last_ms, COUNT(*) AS n
	FROM \`values\` WHERE aspect_id IN ($E) AND value_lastseen_ms >= $T0 AND value_firstseen_ms < $T1
	GROUP BY aspect_id, quarter ORDER BY aspect_id, quarter"
case "$P" in
	''|NULL) echo "  (no power)" >&2; printf 'aspect_id\tquarter\n' | gzip > "$TMP/$OUT/power.tsv.gz";;
	*) q power "SELECT aspect_id, value_firstseen_ms DIV 900000 AS quarter, MIN(value) AS vmin,
		AVG(value) AS vavg, MAX(value) AS vmax, MIN(value_firstseen_ms) AS first_ms,
		MAX(value_lastseen_ms) AS last_ms, COUNT(*) AS n
		FROM \`values\` WHERE aspect_id IN ($P) AND value_lastseen_ms >= $T0 AND value_firstseen_ms < $T1
		GROUP BY aspect_id, quarter ORDER BY aspect_id, quarter";;
esac

q prices "SELECT epex_start, buy, sell FROM v_electricity_price
	WHERE epex_start >= UNIX_TIMESTAMP('$FROM 00:00:00') - 86400
	AND epex_start < UNIX_TIMESTAMP('$TO 00:00:00') + 86400 ORDER BY epex_start"

tar -C "$TMP" -czf "$OUT.tar.gz" "$OUT"
ls -l "$OUT.tar.gz" >&2
for f in "$TMP/$OUT"/*.tsv.gz; do
	printf '  %-8s %8s rows\n' "$(basename "$f" .tsv.gz)" "$(($(zcat "$f" | wc -l) - 1))" >&2
done
