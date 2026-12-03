#!/bin/sh
# test_egsi_fetch.sh - egsi_fetch.php on SQLite with fake answers of the
# sources: the chain, a late source, a better source that differs, the
# manual input, the report
#
# usage: tools/test_egsi_fetch.sh   (from the top of the repository)

set -e
R=$(head -c3 /dev/urandom | od -An -tx1 | tr -d ' \n')
T=/tmp/test_egsi_$R
mkdir -p $T/answers
DB=$T/egsi.db
P="php egsi_fetch.php --dsn sqlite:$DB --testdir $T/answers -n"
fails=0
check() {	# check "what" condition...
	what=$1; shift
	if "$@"; then echo "ok:   $what"; else echo "FAIL: $what"; fails=$((fails + 1)); fi
}
# a query on the database, a row per line (PDO: no sqlite3 needed)
q() { php -r '$p = new PDO("sqlite:".$argv[1]); foreach ($p->query($argv[2], PDO::FETCH_NUM) as $r) echo implode("|", $r), "\n";' $DB "$1"; }

q 'CREATE TABLE egsi (egsi_id INTEGER PRIMARY KEY AUTOINCREMENT, prev_egsi_id INTEGER, egsi_start BIGINT, egsi_price DOUBLE)'

# Wed 2 Dec 2026 19:00 local (18:00 UTC); gas days start 06:00 local = 05:00 UTC
NOW=1796234400
D2=1796187600	# 02-12 06:00
D3=1796274000	# 03-12 06:00
D4=1796360400	# 04-12 06:00

ez() {	# ez DD-MM-YYYY start end price
	echo "{\"base\":[{\"start\":\"$2\",\"end\":\"$3\",\"price\":{\"value\":$4}}]}" > $T/answers/$1.json
}
fr() {	# fr YYYY-MM-DD price: 24 hours of the gas day from 05:00 UTC
	d=$1
	n=$(date -u -d "$d 05:00" +%s)
	items=""
	for h in $(seq 0 23); do
		f=$(date -u -d "@$((n + 3600*h))" +%Y-%m-%dT%H:%M:%S.000Z)
		t=$(date -u -d "@$((n + 3600*(h + 1)))" +%Y-%m-%dT%H:%M:%S.000Z)
		items="$items${items:+,}{\"from\":\"$f\",\"till\":\"$t\",\"marketPrice\":$2,\"perUnit\":\"M3\"}"
	done
	echo "{\"data\":{\"marketPrices\":{\"gasPrices\":[$items]}}}" > $T/answers/frank-$d.json
}

# today (2 Dec) both sources; tomorrow only frank (energyzero is late)
ez 02-12-2026 2026-12-02T05:00:00Z 2026-12-03T05:00:00Z 0.35123
fr 2026-12-02 0.35123
fr 2026-12-03 0.36000
out=$($P --from 02-12-2026 --now $NOW)
echo "$out"
check "today and tomorrow stored, tomorrow from frank" \
	test "$(q 'SELECT egsi_start || ":" || COALESCE(egsi_price, "") FROM egsi ORDER BY egsi_start')" = "$D2:0.35123
$D3:0.36
$D4:"
check "the output says the source" sh -c "echo '$out' | grep -q '(frank)'"
check "quotes: energyzero 1, frank 2" test "$(q 'SELECT gas_quote_source || count(*) FROM gas_quote GROUP BY gas_quote_source ORDER BY 1')" = "energyzero1
frank2"

# energyzero comes later with the same price for tomorrow: nothing changes
ez 03-12-2026 2026-12-03T05:00:00Z 2026-12-04T05:00:00Z 0.36000
out=$($P --now $((NOW + 1800)))
check "the same price later: no output" test -z "$out"
check "first seen: energyzero half an hour later" test "$(q "SELECT gas_quote_first FROM gas_quote WHERE gas_quote_source = 'energyzero' AND gas_quote_start = $D3")" = $((NOW + 1800))

# now every source has tomorrow: no network at all (an answer that would fail is not read)
mv $T/answers $T/answers.away
out=$($P --now $((NOW + 3600)) 2>&1)
check "known and quoted by all: stops at once" test -z "$out"
mv $T/answers.away $T/answers

# a day where they differ: energyzero (better) replaces frank, and a warning
q "DELETE FROM gas_quote WHERE gas_quote_start = $D3 AND gas_quote_source = 'energyzero'"
ez 03-12-2026 2026-12-03T05:00:00Z 2026-12-04T05:00:00Z 0.37000
out=$($P -f --now $((NOW + 3700)))
echo "$out"
check "energyzero differs: replaces frank's price" test "$(q "SELECT egsi_price FROM egsi WHERE egsi_start = $D3")" = "0.37"
check "and the sources disagree" sh -c "echo '$out' | grep -q 'disagree'"

# by hand: the EGSI of EEX, 37.5 EUR/MWh = 0.36635 EUR/m3, wins
printf '03-12-2026\n37.5\ny\n\n' > $T/input
out=$($P -i --input $T/input --now $((NOW + 4000)))
echo "$out" | tail -4
check "manual: 37.5 EUR/MWh = 0.36635 EUR/m3 in egsi" test "$(q "SELECT egsi_price FROM egsi WHERE egsi_start = $D3")" = "0.36635"
check "manual shows the other sources" sh -c "echo '$out' | grep -q 'frank'"
check "the chain still has one end" test "$(q 'SELECT count(*) FROM egsi e LEFT JOIN egsi n ON n.prev_egsi_id = e.egsi_id WHERE n.egsi_id IS NULL')" = 1

# the report
out=$($P --report=30 --now $((NOW + 5000)))
echo "$out"
check "report: a line per source" sh -c "echo '$out' | grep -q '^energyzero' && echo '$out' | grep -q '^frank' && echo '$out' | grep -q '^manual'"

rm -rf $T
if [ $fails -eq 0 ]; then echo "test_egsi_fetch: OK"; else echo "test_egsi_fetch: $fails FAILURES"; exit 1; fi
