#!/usr/bin/php
<?php
/* egsi_fetch.php - store the bare gas price per gas day (06:00-06:00) from
 * EnergyZero in the table egsi, for cron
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
 * Meant for cron, every 6 minutes from 18:00 until midnight:
 *
 *   0-59/6 18-23 * * *  /usr/local/bin/egsi_fetch.php
 *
 * If the table already has the price of tomorrow's gas day, it stops
 * without contacting the server. Otherwise it waits a random time (so not
 * everyone asks at the same second) and gets every price that is known
 * from the last one it has on (on Friday that is Saturday, Sunday and
 * Monday).
 *
 * The table is a chain like the other price tables: a row lasts until the
 * start of the row that points to it with prev_egsi_id; the last row is a
 * sentinel with egsi_price NULL whose egsi_start is the end of the last
 * known price. A new price fills the sentinel and gets a new sentinel
 * after it. A missing day stays a row with price NULL (a gap).
 *
 * egsi_price: the bare market price in EUR/m3 excl. btw, the 'base' series
 * of https://public.api.energyzero.nl/public/v1/prices (EEX TTF, passed on
 * one-to-one by EnergyZero).
 *
 * The database credentials come from the "database" section of the
 * domoctopus configuration (-c), so the password stays in one place.
 *
 * Output only when something was stored, or when after 23:50 tomorrow's
 * price is still missing, or on errors; so cron mails only those.
 */

const API = 'https://public.api.energyzero.nl/public/v1/prices';
const TZ = 'Europe/Amsterdam';
const MAX_WAIT = 240;		// s, random wait before asking, < 6 min
// ask up to today + this many dates; the loop stops at the first future
// date without prices, so a large value costs one extra request at most;
// before holidays (Christmas on Monday and Tuesday) Friday's trading
// covers up to Wednesday: today + 5
const DAYS_AHEAD = 7;
const LOCK = '/tmp/egsi_fetch.lock';

function usage() {
	fprintf(STDERR, "usage: egsi_fetch.php [-c domoctopus.jsonc] [-n] [-f] [-v] [--from DD-MM-YYYY]\n".
			"  -c  configuration with the database credentials (default /etc/domoctopus/domoctopus.jsonc)\n".
			"  -n  no random wait\n".
			"  -f  ask the server even if tomorrow's price is known\n".
			"  -v  say what happens\n".
			"  --from  first date to get when the table is empty (default today)\n".
			"  --dsn, --testdir  for testing: PDO DSN, directory with DD-MM-YYYY.json answers\n");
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
	if (isset($opt['dsn'])) return new PDO($opt['dsn'], null, null,
			[ PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION ]);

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
	return new PDO($dsn, $db['user'], $db['password'],
			[ PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION ]);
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

/* gas days (start, end, price) of one date, [] if not (yet) known */
function fetch($date, $opt) {
	$d = $date->format('d-m-Y');
	if (isset($opt['testdir'])) {
		$text = @file_get_contents("{$opt['testdir']}/$d.json");
		if ($text === false) return [];
	} else {
		$url = API.'?'.http_build_query([ 'energyType' => 'ENERGY_TYPE_GAS',
				'date' => $d, 'interval' => 'INTERVAL_DAY' ]);
		$ch = curl_init($url);
		curl_setopt_array($ch, [ CURLOPT_RETURNTRANSFER => true, CURLOPT_TIMEOUT => 30,
				CURLOPT_HTTPHEADER => [ 'Accept: application/json' ] ]);
		$text = curl_exec($ch);
		$code = curl_getinfo($ch, CURLINFO_RESPONSE_CODE);
		if ($text === false) fatal("$d: ".curl_error($ch));
		curl_close($ch);
		if ($code == 404) return [];
		if ($code != 200) fatal("$d: HTTP $code");
	}

	$data = json_decode($text, true);
	if (!is_array($data)) fatal("$d: no JSON in the answer");
	if (!isset($data['base'])) fatal("$d: no 'base' in the answer, keys: ".implode(', ', array_keys($data)));

	$days = [];
	foreach ($data['base'] as $item) {
		$start = strtotime($item['start'] ?? '');
		$end = strtotime($item['end'] ?? '');
		$price = $item['price']['value'] ?? null;
		if (!$start || !$end || !is_numeric($price)) fatal("$d: unexpected item ".json_encode($item));
		// a gas day lasts 23, 24 or 25 hours
		if ($end - $start < 23*3600 || $end - $start > 25*3600)
			fatal("$d: ".json_encode($item).' is not one gas day');
		$days[$start] = [ 'start' => $start, 'end' => $end,
			'price' => sprintf('%.5f', round((float)$price, 5)) ];
	}
	return $days;
}

function local($t) {
	return (new DateTime("@$t"))->setTimezone(new DateTimeZone(TZ))->format('D d-m-Y H:i');
}

/* add the gas days to the chain, in one transaction */
function store($pdo, $days) {
	$stored = [];

	$pdo->beginTransaction();
	$tail = tail($pdo);
	$fill = $pdo->prepare('UPDATE egsi SET egsi_price = ? WHERE egsi_id = ?');
	$add = $pdo->prepare('INSERT INTO egsi (prev_egsi_id, egsi_start, egsi_price) VALUES (?, ?, ?)');

	foreach ($days as $day) {
		if ($tail && $day['start'] < $tail['egsi_start']) continue;	// known

		if ($tail && $day['start'] == $tail['egsi_start']) {
			if ($tail['egsi_price'] !== null) continue;		// known
			// the sentinel gets the price
			$fill->execute([ $day['price'], $tail['egsi_id'] ]);
			$id = $tail['egsi_id'];
		} else {
			// empty table, or a gap after the sentinel (which then
			// stays NULL: unknown)
			if ($tail && $tail['egsi_price'] !== null)
				fprintf(STDERR, "egsi_fetch: warning: last row (%s) has no sentinel, ".
						"it now lasts until %s\n", local($tail['egsi_start']),
						local($day['start']));
			$add->execute([ $tail ? $tail['egsi_id'] : null, $day['start'], $day['price'] ]);
			$id = $pdo->lastInsertId();
		}

		// new sentinel: the end of this price
		$add->execute([ $id, $day['end'], null ]);
		$tail = [ 'egsi_id' => $pdo->lastInsertId(), 'egsi_start' => $day['end'], 'egsi_price' => null ];
		$stored[] = $day;
	}

	$pdo->commit();
	return $stored;
}

$opt = getopt('c:nfvh', [ 'from:', 'dsn:', 'testdir:' ]);
if (isset($opt['h'])) usage();
$opt['c'] = $opt['c'] ?? '/etc/domoctopus/domoctopus.jsonc';
$verbose = isset($opt['v']);
date_default_timezone_set(TZ);

// cron: not twice at the same time
$lock = fopen(LOCK, 'c');
if (!$lock || !flock($lock, LOCK_EX|LOCK_NB)) {
	verbose('another one is running');
	exit(0);
}

try {
	$pdo = connect($opt);
	$tail = tail($pdo);

	// tomorrow's gas day ends the day after tomorrow at 06:00 (local,
	// so 23 or 25 hours on a DST change)
	$needed = (new DateTime('today 06:00'))->modify('+2 days')->getTimestamp();
	// known until the sentinel; without one (empty table, or a last row
	// with a price) the end is not known
	$known = $tail && $tail['egsi_price'] === null ? $tail['egsi_start'] : 0;

	if ($known >= $needed && !isset($opt['f'])) {
		verbose('known until '.local($tail['egsi_start']).', nothing to do');
		exit(0);
	}

	if (!isset($opt['n'])) {
		$wait = random_int(0, MAX_WAIT);
		verbose("waiting $wait s");
		sleep($wait);
	}

	// from the date of the last known end (or --from, or today) on
	if ($tail) $first = (new DateTime("@{$tail['egsi_start']}"))->setTimezone(new DateTimeZone(TZ));
	else if (isset($opt['from'])) $first = DateTime::createFromFormat('!d-m-Y', $opt['from']);
	else $first = new DateTime('today');
	if (!$first) usage();
	$first->setTime(0, 0);
	$last = (new DateTime('today'))->modify('+'.DAYS_AHEAD.' days');

	$days = [];
	for ($date = clone $first; $date <= $last; $date->modify('+1 day')) {
		$got = fetch($date, $opt);
		verbose($date->format('d-m-Y').': '.count($got).' gas day(s)');
		// the API may give more than the asked date, the start is the key
		$days = $got + $days;
		// a future date without prices: later dates don't have any either
		if (!$got && $date > new DateTime('today')) break;
	}
	ksort($days);

	$stored = store($pdo, $days);
	foreach ($stored as $day)
		echo 'egsi '.local($day['start']).' - '.local($day['end']).": {$day['price']} EUR/m3\n";

	// the last run of the evening: say it if tomorrow is still missing
	$tail = tail($pdo);
	if ((!$tail || $tail['egsi_start'] < $needed) && (int)date('Hi') >= 2350)
		echo "egsi: the gas price of tomorrow is still not known\n";
} catch (PDOException $e) {
	fatal('database: '.$e->getMessage());
}
