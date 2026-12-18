#!/usr/bin/php
<?php
/* egsi_fetch.php - store the bare gas price per gas day (06:00-06:00) in
 * the table egsi, from several sources, for cron; and by hand from the
 * official EGSI of EEX (-i)
 *
 * Copyright (C) 2026  Rik Snel <rik@snel.it>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 * domoctopus can do what cron does (fetch.gas, gas.c: the same, without
 * -i and --report, and it takes the same lock); otherwise it is meant for
 * cron, every 6 minutes from 18:00 until midnight:
 *
 *   0-59/6 18-23 * * *  /usr/local/bin/egsi_fetch.php
 *
 * The sources (EnergyZero is often late with the price of tomorrow):
 *
 *   energyzero  https://public.api.energyzero.nl/public/v1/prices, the
 *               'base' series (EEX TTF, passed on one-to-one)
 *   frank       https://graphql.frankenergie.nl/ (no authentication),
 *               marketPrices.gasPrices.marketPrice
 *   manual      typed in with -i from the official EGSI of EEX
 *               (https://www.eex.com/en/market-data/natural-gas/indices,
 *               EUR/MWh, 1 m3 = 9.7694 kWh), it wins over the others
 *
 * Every price a source gives is kept in the table gas_quote (source, gas
 * day, price, when it was first seen): --report shows how early every
 * source is and whether they agree. The table egsi gets the price of the
 * best source that has it (manual, energyzero, frank, in that order); a
 * better source that comes later with another price replaces it. Sources
 * that differ more than MISMATCH: a warning (cron mails it).
 *
 * If egsi already has tomorrow's gas day and every source has quoted it,
 * it stops without contacting a server. Otherwise it waits a random time
 * (so not everyone asks at the same second) and asks the sources for
 * every price from the last one on (on Friday that is Saturday, Sunday
 * and Monday).
 *
 * The table egsi is a chain like the other price tables: a row lasts until
 * the start of the row that points to it with prev_egsi_id; the last row
 * is a sentinel with egsi_price NULL whose egsi_start is the end of the
 * last known price. A new price fills the sentinel and gets a new sentinel
 * after it. A missing day stays a row with price NULL (a gap).
 *
 * egsi_price: the bare market price in EUR/m3 excl. btw.
 *
 * The database credentials come from the "database" section of the
 * domoctopus configuration (-c), so the password stays in one place.
 *
 * Output only when something was stored, on a mismatch, or when after
 * 23:50 tomorrow's price is still missing, or on errors; so cron mails
 * only those.
 */

const ENERGYZERO = 'https://public.api.energyzero.nl/public/v1/prices';
const FRANK = 'https://graphql.frankenergie.nl/';
const EEX = 'https://www.eex.com/en/market-data/natural-gas/indices';
const TZ = 'Europe/Amsterdam';
const MAX_WAIT = 240;		// s, random wait before asking, < 6 min
// ask up to today + this many dates; the loop stops at the first future
// date without prices, so a large value costs one extra request at most;
// before holidays (Christmas on Monday and Tuesday) Friday's trading
// covers up to Wednesday: today + 5
const DAYS_AHEAD = 7;
const LOCK = '/tmp/egsi_fetch.lock';
const KWH_PER_M3 = 9.7694;	// upper calorific value, as domoctopus
const MISMATCH = 0.005;		// EUR/m3 (about 0.5 EUR/MWh): sources disagree
// the order of preference: the first one that has a price fills egsi
const SOURCES = [ 'manual', 'energyzero', 'frank' ];
const FETCHED = [ 'energyzero', 'frank' ];

function usage() {
	fprintf(STDERR, "usage: egsi_fetch.php [-c domoctopus.jsonc] [-n] [-f] [-v] [--from DD-MM-YYYY]\n".
			"       egsi_fetch.php [-c ...] -i          type in the EGSI of EEX\n".
			"       egsi_fetch.php [-c ...] --report [DAYS]  which source is early, do they agree\n".
			"  -c  configuration with the database credentials (default /etc/domoctopus/domoctopus.jsonc)\n".
			"  -n  no random wait\n".
			"  -f  ask the servers even if tomorrow's price is known\n".
			"  -v  say what happens\n".
			"  --from  first date to get when the table is empty (default today)\n".
			"  --dsn, --testdir, --now, --input  for testing: PDO DSN, directory with\n".
			"      DD-MM-YYYY.json (energyzero) and frank-YYYY-MM-DD.json answers, the time,\n".
			"      a file with the answers to -i\n");
	exit(1);
}

function fatal($msg) {
	fprintf(STDERR, "egsi_fetch: %s\n", $msg);
	exit(1);
}

$verbose = false;
function verbose($msg) {
	global $verbose;
	if ($verbose) echo "$msg\n";
}

/* the time, --now for the tests */
function now() {
	global $opt;
	return isset($opt['now']) ? (int)$opt['now'] : time();
}

function today() {
	return (new DateTime('@'.now()))->setTimezone(new DateTimeZone(TZ))->setTime(0, 0);
}

/* JSON with // comments, as domoctopus reads it: comments outside strings */
function strip_comments($s) {
	$out = '';
	$in_string = false;
	for ($i = 0, $n = strlen($s); $i < $n; $i++) {
		$c = $s[$i];
		if ($in_string) {
			$out .= $c;
			if ($c == '\\' && $i + 1 < $n) $out .= $s[++$i];
			else if ($c == '"') $in_string = false;
		} else if ($c == '"') {
			$in_string = true;
			$out .= $c;
		} else if ($c == '/' && $i + 1 < $n && $s[$i + 1] == '/') {
			while ($i < $n && $s[$i] != "\n") $i++;
			$out .= "\n";
		} else $out .= $c;
	}
	return $out;
}

function connect($opt) {
	if (isset($opt['dsn'])) $pdo = new PDO($opt['dsn'], null, null,
			[ PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION ]);
	else {
		$text = @file_get_contents($opt['c']);
		if ($text === false) fatal("unable to read {$opt['c']}");
		$cfg = json_decode(strip_comments($text), true);
		if (!is_array($cfg) || !isset($cfg['database'])) fatal("no database section in {$opt['c']}");
		$db = $cfg['database'];
		foreach ([ 'user', 'password', 'database' ] as $k)
			if (!isset($db[$k])) fatal("database.$k missing in {$opt['c']}");

		$dsn = 'mysql:host='.($db['host'] ?? 'localhost').
			(isset($db['port']) && $db['port'] ? ';port='.$db['port'] : '').
			';dbname='.$db['database'].';charset=utf8mb4';
		$pdo = new PDO($dsn, $db['user'], $db['password'],
				[ PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION ]);
	}
	// every price of every source (see gas_quote.sql)
	$pdo->exec('CREATE TABLE IF NOT EXISTS gas_quote ('.
			'gas_quote_start BIGINT NOT NULL, '.
			'gas_quote_source VARCHAR(16) NOT NULL, '.
			'gas_quote_end BIGINT NOT NULL, '.
			'gas_quote_price DOUBLE NOT NULL, '.
			'gas_quote_first BIGINT NOT NULL, '.
			'gas_quote_last BIGINT NOT NULL, '.
			'PRIMARY KEY (gas_quote_start, gas_quote_source))');
	return $pdo;
}

/* the last row of the chain (no row points to it), null if the table is
 * empty; more than one means the chain is broken */
function tail($pdo) {
	$rows = $pdo->query('SELECT e.egsi_id, e.egsi_start, e.egsi_price FROM egsi AS e '.
			'LEFT JOIN egsi AS n ON n.prev_egsi_id = e.egsi_id '.
			'WHERE n.egsi_id IS NULL')->fetchAll(PDO::FETCH_ASSOC);
	if (count($rows) > 1) fatal('the chain in egsi has '.count($rows).' ends, fix the table first');
	return $rows ? $rows[0] : null;
}

/* a gas day: from 06:00 local of a date to 06:00 of the next */
function gas_day($date) {
	$s = (clone $date)->setTime(6, 0);
	return [ $s->getTimestamp(), (clone $s)->modify('+1 day')->getTimestamp() ];
}

/* the start of the gas day that contains t */
function gas_day_of($t) {
	$d = (new DateTime("@$t"))->setTimezone(new DateTimeZone(TZ));
	if ((int)$d->format('G') < 6) $d->modify('-1 day');
	return gas_day($d->setTime(0, 0));
}

function check_day($what, $start, $end) {
	// a gas day lasts 23, 24 or 25 hours
	if ($end - $start < 23*3600 || $end - $start > 25*3600)
		fatal("$what: ".local($start).' - '.local($end).' is not one gas day');
}

function http($url, $post, $what) {
	$ch = curl_init($url);
	$o = [ CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 30,
		CURLOPT_HTTPHEADER => [ 'Accept: application/json', 'Content-Type: application/json' ] ];
	if ($post !== null) $o += [ CURLOPT_POST => true, CURLOPT_POSTFIELDS => $post ];
	curl_setopt_array($ch, $o);
	$text = curl_exec($ch);
	$code = curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
	if ($text === false) {
		fprintf(STDERR, "egsi_fetch: %s: %s\n", $what, curl_error($ch));
		return null;
	}
	curl_close($ch);
	if ($code == 404) return '';
	if ($code != 200) {
		fprintf(STDERR, "egsi_fetch: %s: HTTP %d\n", $what, $code);
		return null;
	}
	return $text;
}

/* energyzero: gas days (start => [start, end, price]) of one date, [] if
 * not (yet) known, null on an error (the other sources still count) */
function fetch_energyzero($date, $opt) {
	$d = $date->format('d-m-Y');
	if (isset($opt['testdir'])) {
		$text = @file_get_contents("{$opt['testdir']}/$d.json");
		if ($text === false) return [];
	} else {
		$text = http(ENERGYZERO.'?'.http_build_query([ 'energyType' => 'ENERGY_TYPE_GAS',
				'date' => $d, 'interval' => 'INTERVAL_DAY' ]), null, "energyzero $d");
		if ($text === null) return null;
		if ($text === '') return [];
	}

	$data = json_decode($text, true);
	if (!is_array($data) || !isset($data['base'])) {
		fprintf(STDERR, "egsi_fetch: energyzero %s: no 'base' in the answer\n", $d);
		return null;
	}

	$days = [];
	foreach ($data['base'] as $item) {
		$start = strtotime($item['start'] ?? '');
		$end = strtotime($item['end'] ?? '');
		$price = $item['price']['value'] ?? null;
		if (!$start || !$end || !is_numeric($price)) fatal("energyzero $d: unexpected item ".json_encode($item));
		check_day("energyzero $d", $start, $end);
		$days[$start] = [ 'start' => $start, 'end' => $end, 'price' => round((float)$price, 5) ];
	}
	return $days;
}

/* frank: the gas prices of a date (marketPrices, no authentication); per
 * hour or per day, one price per gas day */
function fetch_frank($date, $opt) {
	$d = $date->format('Y-m-d');
	if (isset($opt['testdir'])) {
		$text = @file_get_contents("{$opt['testdir']}/frank-$d.json");
		if ($text === false) return [];
	} else {
		$query = 'query MarketPrices { marketPrices(date: "'.$d.'") { gasPrices { from till marketPrice perUnit } } }';
		$text = http(FRANK, json_encode([ 'query' => $query ]), "frank $d");
		if ($text === null) return null;
		if ($text === '') return [];
	}

	$data = json_decode($text, true);
	$list = $data['data']['marketPrices']['gasPrices'] ?? null;
	if (!is_array($data) || ($list === null && !empty($data['errors']))) {
		// no prices for that date (yet) is an error in GraphQL
		$msg = $data['errors'][0]['message'] ?? 'no gasPrices in the answer';
		verbose("frank $d: $msg");
		return [];
	}
	if (!is_array($list)) return [];

	$days = [];
	foreach ($list as $item) {
		$from = strtotime($item['from'] ?? '');
		$price = $item['marketPrice'] ?? null;
		if (!$from || !is_numeric($price)) fatal("frank $d: unexpected item ".json_encode($item));
		[ $start, $end ] = gas_day_of($from);
		$p = round((float)$price, 5);
		if (isset($days[$start]) && abs($days[$start]['price'] - $p) > 0.00001) {
			fprintf(STDERR, "egsi_fetch: frank %s: two prices in the gas day of %s: %.5f %.5f\n",
					$d, local($start), $days[$start]['price'], $p);
			continue;
		}
		$days[$start] = [ 'start' => $start, 'end' => $end, 'price' => $p ];
	}
	return $days;
}

function local($t) {
	return (new DateTime("@$t"))->setTimezone(new DateTimeZone(TZ))->format('D d-m-Y H:i');
}

/* keep a price of a source; a changed price is reported */
function quote($pdo, $source, $day) {
	$q = $pdo->prepare('SELECT gas_quote_price FROM gas_quote WHERE gas_quote_start = ? AND gas_quote_source = ?');
	$q->execute([ $day['start'], $source ]);
	$old = $q->fetchColumn();
	if ($old === false) {
		$pdo->prepare('INSERT INTO gas_quote (gas_quote_start, gas_quote_source, gas_quote_end, '.
				'gas_quote_price, gas_quote_first, gas_quote_last) VALUES (?, ?, ?, ?, ?, ?)')
			->execute([ $day['start'], $source, $day['end'], $day['price'], now(), now() ]);
		return true;
	}
	if (abs($old - $day['price']) > 0.000005)
		echo "egsi: $source changed its price of ".local($day['start']).": $old -> {$day['price']} EUR/m3\n";
	$pdo->prepare('UPDATE gas_quote SET gas_quote_price = ?, gas_quote_last = ? '.
			'WHERE gas_quote_start = ? AND gas_quote_source = ?')
		->execute([ $day['price'], now(), $day['start'], $source ]);
	return false;
}

/* the quotes of the gas days from start on: start => [source => row] */
function quotes($pdo, $from) {
	$q = $pdo->prepare('SELECT * FROM gas_quote WHERE gas_quote_start >= ? ORDER BY gas_quote_start');
	$q->execute([ $from ]);
	$out = [];
	foreach ($q->fetchAll(PDO::FETCH_ASSOC) as $r) $out[$r['gas_quote_start']][$r['gas_quote_source']] = $r;
	return $out;
}

/* the best quote of a gas day (the order of SOURCES) */
function best($by_source) {
	foreach (SOURCES as $s) if (isset($by_source[$s])) return [ $s, $by_source[$s] ];
	return [ null, null ];
}

/* sources that disagree about a gas day, a line or null */
function mismatch($start, $by_source) {
	$p = array_map(fn($r) => (float)$r['gas_quote_price'], $by_source);
	if (count($p) < 2 || max($p) - min($p) <= MISMATCH) return null;
	$list = [];
	foreach ($p as $s => $v) $list[] = sprintf('%s %.5f', $s, $v);
	return 'egsi: the sources disagree about '.local($start).': '.implode(', ', $list).' EUR/m3';
}

/* the gas days of the quotes into the chain, in one transaction: a new
 * day after the end, or a better source with another price for a day
 * that is there */
function store($pdo, $quotes) {
	$stored = [];

	$pdo->beginTransaction();
	$tail = tail($pdo);
	$fill = $pdo->prepare('UPDATE egsi SET egsi_price = ? WHERE egsi_id = ?');
	$add = $pdo->prepare('INSERT INTO egsi (prev_egsi_id, egsi_start, egsi_price) VALUES (?, ?, ?)');
	$find = $pdo->prepare('SELECT egsi_id, egsi_price FROM egsi WHERE egsi_start = ?');

	foreach ($quotes as $start => $by_source) {
		[ $source, $best ] = best($by_source);
		$price = sprintf('%.5f', $best['gas_quote_price']);
		$end = (int)$best['gas_quote_end'];

		if ($tail && $start < $tail['egsi_start']) {
			// known: a better source may correct it
			$find->execute([ $start ]);
			$row = $find->fetch(PDO::FETCH_ASSOC);
			if (!$row || $row['egsi_price'] === null) continue;
			if (abs($row['egsi_price'] - $price) <= 0.000005) continue;
			$fill->execute([ $price, $row['egsi_id'] ]);
			$stored[] = [ 'start' => $start, 'end' => $end, 'price' => $price, 'source' => $source,
				'old' => $row['egsi_price'] ];
			continue;
		}

		if ($tail && $start == $tail['egsi_start']) {
			if ($tail['egsi_price'] !== null) continue;
			// the sentinel gets the price
			$fill->execute([ $price, $tail['egsi_id'] ]);
			$id = $tail['egsi_id'];
		} else {
			// empty table, or a gap after the sentinel (which then
			// stays NULL: unknown)
			if ($tail && $tail['egsi_price'] !== null)
				fprintf(STDERR, "egsi_fetch: warning: last row (%s) has no sentinel, ".
						"it now lasts until %s\n", local($tail['egsi_start']), local($start));
			$add->execute([ $tail ? $tail['egsi_id'] : null, $start, $price ]);
			$id = $pdo->lastInsertId();
		}

		// new sentinel: the end of this price
		$add->execute([ $id, $end, null ]);
		$tail = [ 'egsi_id' => $pdo->lastInsertId(), 'egsi_start' => $end, 'egsi_price' => null ];
		$stored[] = [ 'start' => $start, 'end' => $end, 'price' => $price, 'source' => $source ];
	}

	$pdo->commit();
	return $stored;
}

function report_stored($stored) {
	foreach ($stored as $day)
		echo 'egsi '.local($day['start']).' - '.local($day['end']).": {$day['price']} EUR/m3 ({$day['source']}".
			(isset($day['old']) ? ", was {$day['old']}" : '').")\n";
}

/* ask every source for the prices of the dates from first on */
function fetch_all($pdo, $first, $opt, &$mismatches) {
	$last = today()->modify('+'.DAYS_AHEAD.' days');
	$new = [];
	foreach (FETCHED as $source) {
		for ($date = clone $first; $date <= $last; $date->modify('+1 day')) {
			$got = $source == 'frank' ? fetch_frank($date, $opt) : fetch_energyzero($date, $opt);
			if ($got === null) break;	// an error: the other source
			verbose("$source ".$date->format('d-m-Y').': '.count($got).' gas day(s)');
			foreach ($got as $day) if (quote($pdo, $source, $day)) $new[$day['start']] = 1;
			// a future date without prices: later dates don't have any either
			if (!$got && $date > today()) break;
		}
	}
	// a new quote that disagrees: once, when it comes
	$q = quotes($pdo, $first->getTimestamp() - 86400);
	foreach ($new as $start => $_)
		if (isset($q[$start]) && ($m = mismatch($start, $q[$start]))) $mismatches[] = $m;
	return $q;
}

/* how early every source was, and how well they agree */
function report($pdo, $days) {
	$q = quotes($pdo, now() - $days*86400);
	$stat = [];
	foreach ($q as $start => $by_source) {
		$ref = $by_source['manual'] ?? null;
		foreach ($by_source as $s => $r) {
			$st = &$stat[$s];
			$st['n'] = ($st['n'] ?? 0) + 1;
			$st['ahead'][] = ($start - $r['gas_quote_first'])/3600;
			$other = $ref && $s != 'manual' ? $ref : null;
			if (!$other) foreach ($by_source as $s2 => $r2) if ($s2 != $s) { $other = $r2; break; }
			if ($other) {
				$diff = abs($r['gas_quote_price'] - $other['gas_quote_price']);
				$st['compared'] = ($st['compared'] ?? 0) + 1;
				$st['diff'] = max($st['diff'] ?? 0, $diff);
				if ($diff > MISMATCH) $st['mismatch'] = ($st['mismatch'] ?? 0) + 1;
			}
			unset($st);
		}
	}
	printf("gas days since %s: %d\n", local(now() - $days*86400), count($q));
	printf("%-11s %5s %18s %18s %9s %10s\n", 'source', 'days', 'hours before (med)', 'hours before (min)',
			'compared', 'mismatches');
	foreach (SOURCES as $s) {
		if (!isset($stat[$s])) continue;
		$a = $stat[$s]['ahead'];
		sort($a);
		printf("%-11s %5d %18.1f %18.1f %9d %10s\n", $s, $stat[$s]['n'], $a[intdiv(count($a), 2)], $a[0],
				$stat[$s]['compared'] ?? 0, isset($stat[$s]['compared']) ?
				sprintf('%d (max %.4f)', $stat[$s]['mismatch'] ?? 0, $stat[$s]['diff']) : '-');
	}
	echo "hours before: when the source first had the price, before the gas day starts (06:00)\n";
}

/* type in the EGSI of EEX for a gas day */
function interactive($pdo, $opt) {
	$in = isset($opt['input']) ? fopen($opt['input'], 'r') : STDIN;
	$ask = function ($prompt, $default) use ($in) {
		echo $prompt.($default !== '' ? " [$default]" : '').': ';
		$line = fgets($in);
		if ($line === false) {
			echo "\n";
			exit(0);
		}
		$line = trim($line);
		return $line === '' ? $default : $line;
	};

	echo "The EGSI (EUR/MWh) of a gas day from ".EEX."\n";
	echo "(EGSI: European Gas Spot Index, TTF, the day-ahead price of the gas day 06:00-06:00)\n\n";
	$tail = tail($pdo);
	$tomorrow = today()->modify('+1 day');
	$default = $tail && $tail['egsi_price'] === null && $tail['egsi_start'] < gas_day($tomorrow)[1] ?
		(new DateTime('@'.$tail['egsi_start']))->setTimezone(new DateTimeZone(TZ))->setTime(0, 0) : $tomorrow;

	for (;;) {
		$d = $ask('gas day (DD-MM-YYYY, empty: done)', $default ? $default->format('d-m-Y') : '');
		if ($d === '') return;
		$date = DateTime::createFromFormat('!d-m-Y', $d, new DateTimeZone(TZ));
		if (!$date) {
			echo "not a date: $d\n";
			continue;
		}
		[ $start, $end ] = gas_day($date);
		check_day('manual', $start, $end);
		$q = quotes($pdo, $start)[$start] ?? [];
		echo 'gas day '.local($start).' - '.local($end)."\n";
		foreach (SOURCES as $s)
			if (isset($q[$s])) printf("  %-10s %.5f EUR/m3 = %.3f EUR/MWh (since %s)\n", $s,
					$q[$s]['gas_quote_price'], 1000*$q[$s]['gas_quote_price']/KWH_PER_M3,
					local($q[$s]['gas_quote_first']));
		if (!$q) echo "  no source has it yet\n";

		$v = $ask('EGSI in EUR/MWh (empty: skip)', '');
		if ($v === '') {
			$default = null;
			continue;
		}
		$v = str_replace(',', '.', $v);
		if (!is_numeric($v) || $v < -100 || $v > 1000) {
			echo "not a price in EUR/MWh: $v\n";
			continue;
		}
		$price = round($v*KWH_PER_M3/1000, 5);
		printf("%.3f EUR/MWh = %.5f EUR/m3\n", $v, $price);
		$others = array_filter($q, fn($r, $s) => $s != 'manual', ARRAY_FILTER_USE_BOTH);
		foreach ($others as $s => $r)
			if (abs($r['gas_quote_price'] - $price) > MISMATCH)
				printf("  differs from %s by %.5f EUR/m3: a typo?\n", $s, $price - $r['gas_quote_price']);
		$ok = $ask('store it (y/n)', 'y');
		if (strtolower($ok[0] ?? 'n') != 'y') continue;

		$pdo->beginTransaction();
		quote($pdo, 'manual', [ 'start' => $start, 'end' => $end, 'price' => $price ]);
		$pdo->commit();
		report_stored(store($pdo, quotes($pdo, $start)));
		$default = null;	// an empty line: done
	}
}

$opt = getopt('c:nfvhi', [ 'from:', 'dsn:', 'testdir:', 'now:', 'input:', 'report::' ]);
if (isset($opt['h'])) usage();
$opt['c'] = $opt['c'] ?? '/etc/domoctopus/domoctopus.jsonc';
$verbose = isset($opt['v']);
date_default_timezone_set(TZ);

try {
	$pdo = connect($opt);

	if (isset($opt['report'])) {
		report($pdo, $opt['report'] !== false && $opt['report'] !== '' ? (int)$opt['report'] : 30);
		exit(0);
	}
	if (isset($opt['i'])) {
		interactive($pdo, $opt);
		exit(0);
	}

	// cron: not twice at the same time
	$lock = fopen(LOCK, 'c');
	if (!$lock || !flock($lock, LOCK_EX|LOCK_NB)) {
		verbose('another one is running');
		exit(0);
	}

	$tail = tail($pdo);

	// tomorrow's gas day ends the day after tomorrow at 06:00 (local,
	// so 23 or 25 hours on a DST change)
	[ $tomorrow, $needed ] = gas_day(today()->modify('+1 day'));
	// known until the sentinel; without one (empty table, or a last row
	// with a price) the end is not known
	$known = $tail && $tail['egsi_price'] === null ? $tail['egsi_start'] : 0;
	// every source has quoted tomorrow (so we know how early it was)
	$quoted = quotes($pdo, $tomorrow)[$tomorrow] ?? [];
	$all = !array_diff(FETCHED, array_keys($quoted));

	if ($known >= $needed && $all && !isset($opt['f'])) {
		verbose('known until '.local($tail['egsi_start']).' and quoted by every source, nothing to do');
		exit(0);
	}

	if (!isset($opt['n'])) {
		$wait = random_int(0, MAX_WAIT);
		verbose("waiting $wait s");
		sleep($wait);
	}

	// from the date of the last known end (or --from, or today) on; when
	// egsi is known, only tomorrow (for the sources still missing)
	if ($known >= $needed) $first = today()->modify('+1 day');
	else if ($tail) $first = (new DateTime("@{$tail['egsi_start']}"))->setTimezone(new DateTimeZone(TZ));
	else if (isset($opt['from'])) $first = DateTime::createFromFormat('!d-m-Y', $opt['from'], new DateTimeZone(TZ));
	else $first = today();
	if (!$first) usage();
	$first->setTime(0, 0);

	$mismatches = [];
	$q = fetch_all($pdo, $first, $opt, $mismatches);
	report_stored(store($pdo, $q));
	foreach ($mismatches as $m) echo "$m\n";

	// the last run of the evening: say it if tomorrow is still missing
	$tail = tail($pdo);
	if ((!$tail || $tail['egsi_start'] < $needed) &&
			(int)(new DateTime('@'.now()))->setTimezone(new DateTimeZone(TZ))->format('Hi') >= 2350)
		echo "egsi: the gas price of tomorrow is still not known (egsi_fetch.php -i: type it in)\n";
} catch (PDOException $e) {
	fatal('database: '.$e->getMessage());
}
