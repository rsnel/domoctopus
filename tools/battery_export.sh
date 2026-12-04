#!/bin/sh
# battery_export.sh - export the battery data of the stroom database, for
# fitting the efficiency of the cluster versus power and temperature and
# the state of charge model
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
#   tools/battery_export.sh /path/to/db.credentials [from [database]]
#
# from: a date (default 2026-10-05), database: default stroom. The
# credentials are read as command_from_db does (USERNAME=, PASSWORD=)
# and handed to the mariadb client in a temporary option file, not on
# the command line. The result: battery_export_<date>_<random>.tar.gz in
# the current directory, with tab separated files (gzip):
#   batstats       every row from <from> on (voltage, current, Ah, command)
#   batconsts, batstate   the constants and the state of the SoC estimate
#   aspects        what is in values.tsv: only the aspects of the battery
#                  inverters (the devices with a battery temperature) that
#                  are needed: battery temperature, battery power total
#                  and the AC kWh counters (charge/discharge energy); the
#                  DC side is in batstats (no device uids)
#   values         those, thinned on the server: per aspect and minute the
#                  first and last time and the min, average and max (the
#                  values table can be huge; this reads only these aspects
#                  from <from> on via the index on aspect_id and lastseen)
#   netload        per quarter: grid, battery in/out, pv, stored, t_in
#   dayplan        per quarter: the command, the planned kWh and SoC
# Nothing else (no prices, no configuration, no passwords).

set -eu

if [ $# -lt 1 ]; then
	echo "usage: $0 db.credentials [from (YYYY-MM-DD, default 2026-10-05) [database]]" >&2
	exit 1
fi
CRED=$1
FROM=${2:-2026-10-05}
DB=${3:-stroom}

case "$FROM" in
	[0-9][0-9][0-9][0-9]-[0-9][0-9]-[0-9][0-9]) ;;
	*) echo "from must be YYYY-MM-DD" >&2; exit 1;;
esac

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
OUT=battery_export_$(date +%Y%m%d)_$R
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

T0="UNIX_TIMESTAMP('$FROM 00:00:00')"
QS="'battery temperature', 'battery power total', 'charge energy', 'discharge energy'"
SI="SELECT a.device_id FROM aspects a JOIN quantities q ON q.quantity_id = a.quantity_id
	WHERE q.quantity = 'battery temperature'"

echo "exporting from $FROM:" >&2
q batstats "SELECT * FROM batstats WHERE batstat_timestamp >= $T0 ORDER BY batstat_id"
q batconsts "SELECT * FROM batconsts"
q batstate "SELECT * FROM batstate"
q aspects "SELECT a.aspect_id, a.device_id, d.device_name, s.source_uid, q.quantity, u.unit,
	a.aspect_exponent, a.aspect_expiry_ms FROM aspects a
	JOIN devices d ON d.device_id = a.device_id
	JOIN sources s ON s.source_id = a.source_id
	JOIN quantities q ON q.quantity_id = a.quantity_id
	JOIN units u ON u.unit_id = q.unit_id
	WHERE a.device_id IN ($SI) AND q.quantity IN ($QS) ORDER BY a.aspect_id"
# the aspect ids as a literal list, so the values query uses the index
IDS=$(mariadb --defaults-extra-file="$TMP/my.cnf" --batch --skip-column-names "$DB" -e "
	SELECT GROUP_CONCAT(a.aspect_id) FROM aspects a JOIN quantities q ON q.quantity_id = a.quantity_id
	WHERE a.device_id IN ($SI) AND q.quantity IN ($QS)")
case "$IDS" in
	''|NULL) echo "no aspects of the battery inverters found" >&2; exit 1;;
esac
echo "  values of the aspects $IDS (per minute)" >&2
q values "SELECT aspect_id, value_firstseen_ms DIV 60000 AS minute,
	MIN(value_firstseen_ms) AS first_ms, MAX(value_lastseen_ms) AS last_ms,
	MIN(value) AS vmin, AVG(value) AS vavg, MAX(value) AS vmax, COUNT(*) AS n
	FROM \`values\` WHERE aspect_id IN ($IDS) AND value_lastseen_ms >= $T0*1000
	GROUP BY aspect_id, minute ORDER BY aspect_id, minute"
q netload "SELECT * FROM netload WHERE netload_start >= $T0 ORDER BY netload_start"
q dayplan "SELECT * FROM dayplan WHERE dayplan_start >= $T0 ORDER BY dayplan_start"

tar -C "$TMP" -czf "$OUT.tar.gz" "$OUT"
ls -l "$OUT.tar.gz" >&2
for f in "$TMP/$OUT"/*.tsv.gz; do
	printf '  %-12s %8s rows\n' "$(basename "$f" .tsv.gz)" "$(($(zcat "$f" | wc -l) - 1))" >&2
done
