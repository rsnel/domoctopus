#!/usr/bin/env python3
# test_fetch_diff.py - the same (random) answers through the Python
# fetchers and through their C port in domoctopus (test_fetchers), the
# rows must be the same
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# usage (in the directory of domoctopus, after make test_fetchers):
#   tools/test_fetch_diff.py [--rounds N] [--seed S]

import argparse, io, json, os, random, subprocess, sys, tempfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
# the scripts that domoctopus replaced completely (solar, plants) are in attic/
sys.path.insert(1, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "attic"))
sys.dont_write_bytecode = True

class Answer(io.BytesIO):
	def __enter__(self): return self
	def __exit__(self, *a): pass

def c_rows(kind, text, *extra):
	with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as f:
		f.write(text)
		path = f.name
	try:
		out = subprocess.run(["./test_fetchers", kind, path] + [str(x) for x in extra],
			capture_output=True, text=True).stdout
	finally:
		os.unlink(path)
	if out.startswith("error"): return out.strip()
	rows = {}
	for line in out.splitlines():
		s, typ, cl, cap, vol = line.split()
		rows[(int(s), int(typ))] = (int(cl), float(cap), float(vol))
	return rows

def same(name, py, c, fails):
	if isinstance(py, str) or isinstance(c, str):
		if isinstance(py, str) != isinstance(c, str):
			fails.append("%s: python %s, C %s" % (name, py if isinstance(py, str) else "%d rows" % len(py),
				c if isinstance(c, str) else "%d rows" % len(c)))
		return
	if set(py) != set(c):
		fails.append("%s: rows only in python %s, only in C %s" % (name,
			sorted(set(py) - set(c))[:3], sorted(set(c) - set(py))[:3]))
		return
	for k in py:
		a, b = py[k], c[k]
		if a[0] != b[0] or abs(a[1] - b[1]) > 1e-6 or abs(a[2] - b[2]) > 1e-6*max(1, abs(a[2])):
			fails.append("%s: %s python %s, C %s" % (name, k, a, b))
			return

def maybe(rnd, x, p=0.05):
	return None if rnd.random() < p else x

def solar(rnd, fails):
	import solar_fetch
	t0 = 1796083200 + 900*rnd.randrange(0, 96)
	n = rnd.randrange(0, 40)
	m = { "time": [t0 + 900*k for k in range(n)] }
	for v in ("shortwave_radiation", "direct_normal_irradiance", "diffuse_radiation", "temperature_2m"):
		if rnd.random() < 0.1: continue		# a variable missing
		m[v] = [maybe(rnd, round(rnd.uniform(-5, 900), 1)) for k in range(n)]
	text = json.dumps({ "minutely_15": m })
	try:
		py = { (s, t): (1, 0.0, v) for s, t, v in solar_fetch.fetch(52, 5, 3, lambda req, timeout=None: Answer(text.encode())) }
	except solar_fetch.ApiError as e:
		py = "error %s" % e
	same("solar", py, c_rows("solar", text), fails)

def de_weather(rnd, fails):
	import de_weather
	t0 = 1796083200
	n = rnd.randrange(2, 30)
	locs = []
	for p in de_weather.POINTS:
		off = 3600*rnd.choice((0, 0, 0, 1))		# a location may start later
		h = { "time": [t0 + off + 3600*k for k in range(n)],
			"wind_speed_100m": [maybe(rnd, round(rnd.uniform(0, 30), 2), 0.02) for k in range(n)],
			"shortwave_radiation": [maybe(rnd, round(rnd.uniform(-2, 900), 1), 0.02) for k in range(n)] }
		if p[4] and rnd.random() < 0.9:
			h["temperature_2m"] = [maybe(rnd, round(rnd.uniform(-10, 30), 1), 0.05) for k in range(n)]
		locs.append({ "hourly": h })
	now = t0 + rnd.randrange(0, n*3600)
	text = json.dumps(locs)
	try:
		py = { (q, typ): (cl, cap, v) for q, typ, cl, cap, v, upd in
			de_weather.fetch(30, 8, lambda req, timeout=None: Answer(text.encode()), now=now) }
	except de_weather.ApiError as e:
		py = "error %s" % e
	same("de_weather", py, c_rows("de_weather", text, now), fails)

def c_plants(raw):
	with tempfile.NamedTemporaryFile("wb", suffix=".csv", delete=False) as f:
		f.write(raw)
		path = f.name
	try:
		out = subprocess.run(["./test_fetchers", "plants", path], capture_output=True).stdout.decode("utf-8", "replace")
	finally:
		os.unlink(path)
	if out.startswith("error"): return out.strip()
	rows = {}
	for line in out.splitlines():
		f = [x.replace("\\n", "\n").replace("\\t", "\t").replace("\\\\", "\\") for x in line.split("\t")]
		rows[f[0]] = (int(f[1]), f[2], f[3], int(f[4]), int(f[5]), f[6], f[7], float(f[8]), float(f[9]), int(f[10]))
	return rows

def plants(rnd, fails):
	import plants_fetch
	q = lambda s: '"' + s.replace('"', '""') + '"' if rnd.random() < 0.7 or any(c in s for c in ';"\n') else s
	names = ["PALUEL 2", "FLAMANVILLE 1", "BORT", "CATTENOM 1", "L'\xe9toile", "Saint-\u0152uvre", "A;B", 'Le "grand"']
	fuels = ["Nucl\xe9aire", "R\xe9servoir hydraulique", "Charbon", "Gaz \u2013 fioul"]
	def date():
		r = rnd.random()
		if r < 0.05: return ""
		if r < 0.08: return "not a date"
		y, mo, d = 2026, rnd.choice((3, 10, 12)), rnd.choice((1, 25, 29, 31, 28))
		h, mi = rnd.choice((0, 2, 2, 3, 12, 23)), rnd.choice((0, 30))
		if mo == 12 and d > 28: d = 28
		if r < 0.2: return "%02d/%02d/%04d %02d:%02d" % (d, mo, y, h, mi)
		if r < 0.3: return "%04d-%02d-%02d %02d:%02d" % (y, mo, d, h, mi)
		return "%04d-%02d-%02d %02d:%02d:%02d" % (y, mo, d, h, mi, 0)
	def mw():
		return rnd.choice(["", "1330", "1 330", "1\xa0330", "1330,5", "900", "0", "abc", " 200 ", "1300.0"])
	lines = ['"Export de toutes les versions ( le 03/12/2026 \xe0 11:26 )"',
		'Status;Identifiant;"Num\xe9ro de version";Nom;Fili\xe8re;"Date de d\xe9but";"Date de fin";'
		'Type;Cause;"Information compl\xe9mentaire";"Puissance maximale (MW)";"Puissance disponible (MW)";"Date de publication"']
	for k in range(rnd.randrange(0, 40)):
		if rnd.random() < 0.05:
			lines.append("")
			continue
		f = [rnd.choice(["Active", "Inactive", "active", "ACTIVE", " Active", "Annul\xe9e"]),
			"X%d" % rnd.randrange(0, 8), rnd.choice(["1", "2", "3", "x", " 2 ", "10"]),
			q(rnd.choice(names)), q(rnd.choice(fuels)), q(date()), q(date()),
			q(rnd.choice(["Planifi\xe9e", "Fortuite", "Chronique aFRR"])),
			q(rnd.choice(["", "Avarie", "Travaux d'\xe9t\xe9", "deux\nlignes", "\u2018quote\u2019"])),
			q(rnd.choice(["", "info"])), mw(), mw(), q(date())]
		if rnd.random() < 0.05: f = f[:rnd.randrange(1, len(f))]
		lines.append(";".join(f))
	raw = ("\r\n".join(lines) + "\r\n").encode("cp1252", "replace")
	try:
		py = { o["id"]: (o["version"], o["name"], o["fuel"], o["start"], o["end"], o["type"], o["cause"],
			o["pmax"], o["pavail"], o["published"] or 0) for o in plants_fetch.parse(raw) }
	except plants_fetch.ApiError as e:
		py = "error %s" % e
	c = c_plants(raw)
	if isinstance(py, str) or isinstance(c, str):
		if isinstance(py, str) != isinstance(c, str):
			fails.append("plants: python %s, C %s" % (py if isinstance(py, str) else "%d outages" % len(py),
				c if isinstance(c, str) else "%d outages" % len(c)))
		return 0
	if py.keys() != c.keys():
		fails.append("plants: ids python %s, C %s" % (sorted(py), sorted(c)))
		return 0
	for k in py:
		a, b = py[k], c[k]
		if a[:7] != b[:7] or abs(a[7] - b[7]) > 0.05 or abs(a[8] - b[8]) > 0.05 or a[9] != b[9]:
			fails.append("plants: %s python %s, C %s" % (k, a, b))
			return 0
	return len(py)

def ned(rnd, fails):
	import ned_fetch, io, contextlib
	def iso():
		r = rnd.random()
		if r < 0.05: return rnd.choice(["yesterday", "2025-02-30T00:00:00Z", "", None, 17, "2025-12-01T25:00:00Z"])
		t = 1764547200 + 900*rnd.randrange(-2000, 2000)
		import datetime
		d = datetime.datetime.fromtimestamp(t, datetime.timezone.utc)
		off = rnd.choice([0, 0, 3600, 7200, -5400])
		d = d.astimezone(datetime.timezone(datetime.timedelta(seconds=off)))
		fmt = rnd.choice(["%Y-%m-%dT%H:%M:%S", "%Y-%m-%d %H:%M:%S", "%Y-%m-%dT%H:%M", "%Y-%m-%dT%H:%M:%S.123"])
		s = d.strftime(fmt)
		z = rnd.random()
		if z < 0.3 and off == 0: return s + "Z"
		if z < 0.9: return s + d.strftime("%z")[:3] + ":" + d.strftime("%z")[3:]
		if z < 0.95: return s + d.strftime("%z")
		return s		# naive: local time
	def num():
		return rnd.choice([0, 1500, 12.5, "375.5", " 42 ", "", None, "abc", -3, 1e6, "1e3", True, [1], "  "])
	recs = []
	for k in range(rnd.randrange(0, 30)):
		r = {}
		if rnd.random() < 0.97: r["validfrom"] = iso()
		if rnd.random() < 0.9: r["capacity"] = num()
		if rnd.random() < 0.9: r["volume"] = num()
		if rnd.random() < 0.7: r["lastupdate"] = iso()
		if rnd.random() < 0.03: r = rnd.choice(["str", 5, [1, 2]])
		recs.append(r)
	shape = rnd.random()
	nxt = rnd.choice([None, "", "/v1/utilizations?page=2", "https://api.ned.nl/v1/x?page=3"])
	if shape < 0.1: page = recs
	elif shape < 0.6: page = { "hydra:member": recs, "hydra:view": { "hydra:next": nxt } if nxt is not None else {} }
	elif shape < 0.8: page = { "member": recs, "view": { "next": nxt } }
	else: page = { "hydra:member": recs, "hydra:view": {}, "view": { "hydra:next": nxt } }
	typ, cl = rnd.choice(ned_fetch.TYPES and list(ned_fetch.TYPES)), rnd.choice((1, 2))
	with contextlib.redirect_stderr(io.StringIO()):
		py = ned_fetch.rows(ned_fetch.members(page), typ, cl)
	pyn = ned_fetch.next_page(page) or ""
	with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as f:
		json.dump(page, f)
		path = f.name
	try:
		out = subprocess.run(["./test_fetchers", "ned_page", path, str(typ), str(cl)], capture_output=True, text=True).stdout
	finally:
		os.unlink(path)
	lines = out.splitlines()
	if not lines or not lines[-1].startswith("end "):
		fails.append("ned: C said %r" % out[:200])
		return 0
	c = [tuple(float(x) for x in l.split()) for l in lines[:-1]]
	cn = lines[-1].split(" ", 3)[3] if len(lines[-1].split(" ", 3)) > 3 else ""
	if len(c) != len(py) or cn != pyn:
		fails.append("ned: python %d rows next %r, C %d rows next %r (%s)" % (len(py), pyn, len(c), cn, json.dumps(page)[:300]))
		return 0
	for a, b in zip(py, c):
		if a[0] != b[0] or a[1] != b[1] or a[2] != b[2] or abs(a[3] - b[3]) > 1e-6 or abs(a[4] - b[4]) > 1e-6 or a[5] != b[5]:
			fails.append("ned: python %s, C %s" % (a, b))
			return 0
	return len(py)

def ned_spans(rnd, fails):
	import ned_fetch, datetime, io, contextlib
	asked = []
	class Answer(io.BytesIO):
		def __enter__(self): return self
		def __exit__(self, *a): pass
	def opener(req, timeout=None):
		asked.append(req.full_url[len(ned_fetch.BASE):])
		return Answer(b'{"hydra:member": []}')
	today = datetime.date(2026, 1, 1) + datetime.timedelta(days=rnd.randrange(0, 800))
	back, ahead = rnd.choice([0, 1, 2, 29, 30, 31, 65, 90]), rnd.choice([0, 1, 7, 14])
	errors = []
	with contextlib.redirect_stderr(io.StringIO()):
		list(ned_fetch.fetch_parts("k", back, ahead, opener, today, None, errors))
	day = (today - datetime.date(1970, 1, 1)).days
	c = subprocess.run(["./test_fetchers", "ned_spans", str(day), str(back), str(ahead)], capture_output=True, text=True).stdout.split()
	if c != asked:
		fails.append("ned spans %s %d %d: python %s, C %s" % (today, back, ahead, asked[:3], c[:3]))

def zonneplan(rnd, fails):
	import zonneplan_fetch, datetime
	def date():
		r = rnd.random()
		if r < 0.04: return rnd.choice([None, "", 0])
		if r < 0.06: return "soon"
		t = 1796338800 + 900*rnd.randrange(-400, 400)
		d = datetime.datetime.fromtimestamp(t, datetime.timezone.utc)
		return d.strftime("%Y-%m-%dT%H:%M:%S") + rnd.choice(["+00:00", "Z", ".000000+00:00"])
	def amount():
		r = rnd.random()
		if r < 0.05: return None
		if r < 0.1: return {}
		if r < 0.13: return { "amount": None }
		return { "amount": rnd.choice([rnd.randrange(-5000000, 50000000), 2534000, 0, rnd.random()*1e7]) }
	prices = []
	for k in range(rnd.randrange(0, 40)):
		p = {}
		if rnd.random() < 0.97: p["start_date"] = date()
		if rnd.random() < 0.97: p["end_date"] = date()
		a = amount()
		if a is not None: p["price_tax_included"] = a
		if rnd.random() < 0.7: p["price_tax_excluded"] = amount()
		prices.append(p)
	answer = { "data": { "chart": { "series": { "prices": prices } } } }
	if rnd.random() < 0.03: answer = { "data": { "chart": {} } }
	kind = rnd.choice(["electricity", "gas"])
	class Answer(io.BytesIO):
		status = 200
		def __enter__(self): return self
		def __exit__(self, *a): pass
	try:
		py = zonneplan_fetch.sql([(kind,) + r for r in zonneplan_fetch.prices(kind, "T",
			lambda req, timeout=None: Answer(json.dumps(answer).encode()))], 7)
	except Exception as e:
		py = "error"
	with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False) as f:
		json.dump(answer, f)
		path = f.name
	try:
		c = subprocess.run(["./test_fetchers", "zp_prices", path, kind], capture_output=True, text=True).stdout
	finally:
		os.unlink(path)
	if c.startswith("error"): c = "error"
	if c != py:
		fails.append("zonneplan: python %r, C %r (%s)" % (py[:200], c[:200], json.dumps(answer)[:300]))
		return 0
	return py.count("\n(") + py.count("VALUES\n(")

def gas(rnd, fails):
	"""a random scenario through egsi_fetch.php (SQLite) and gas_run (C),
	the tables compared after every run"""
	import sqlite3, datetime, shutil
	from zoneinfo import ZoneInfo
	AMS = ZoneInfo("Europe/Amsterdam")
	T = tempfile.mkdtemp(prefix="test_gas_")
	ans, db, state = T + "/answers", T + "/egsi.db", T + "/state"
	os.mkdir(ans)
	con = sqlite3.connect(db)
	con.execute("CREATE TABLE egsi (egsi_id INTEGER PRIMARY KEY AUTOINCREMENT, prev_egsi_id INTEGER, egsi_start BIGINT, egsi_price DOUBLE)")
	con.execute("CREATE TABLE gas_quote (gas_quote_start BIGINT NOT NULL, gas_quote_source VARCHAR(16) NOT NULL, "
		"gas_quote_end BIGINT NOT NULL, gas_quote_price DOUBLE NOT NULL, gas_quote_first BIGINT NOT NULL, "
		"gas_quote_last BIGINT NOT NULL, PRIMARY KEY (gas_quote_start, gas_quote_source))")
	con.commit()
	open(state, "w").close()
	def gas_day(d):
		s = datetime.datetime(d.year, d.month, d.day, 6, tzinfo=AMS)
		n = d + datetime.timedelta(days=1)
		e = datetime.datetime(n.year, n.month, n.day, 6, tzinfo=AMS)
		return int(s.timestamp()), int(e.timestamp())
	def z(t, frac=False):
		return datetime.datetime.fromtimestamp(t, datetime.timezone.utc).strftime(
			"%Y-%m-%dT%H:%M:%S" + (".000Z" if frac else "Z"))
	def price():
		return round(rnd.uniform(0.2, 0.6), rnd.choice([5, 5, 6, 7]))
	base = rnd.choice([datetime.date(2026, 3, 27), datetime.date(2026, 10, 23), datetime.date(2026, 12, 1),
		datetime.date(2027, 3, 26), datetime.date(2026, 7, 10)]) + datetime.timedelta(days=rnd.randrange(0, 4))
	now = int(datetime.datetime(base.year, base.month, base.day, rnd.choice([0, 9, 18, 19, 23]), rnd.randrange(0, 60),
		tzinfo=AMS).timestamp())
	truth = {}
	def write(day, today):
		d = day.strftime("%d-%m-%Y")
		s, e = gas_day(day)
		p = truth.setdefault(day, price())
		r = rnd.random()
		if r < 0.6:	# energyzero
			if rnd.random() < 0.03: text = '{"nobase": 1}'
			elif rnd.random() < 0.02: text = '{"base": [{"start": "%s", "end": "%s", "price": {"value": 0.3}}]}' % (z(s), z(s + 3600))
			else:
				q = p if rnd.random() < 0.85 else round(p + rnd.choice([0.003, 0.01, -0.02]), 5)
				items = [{"start": z(s), "end": z(e), "price": {"value": q if rnd.random() < 0.9 else str(q)}}]
				text = json.dumps({"base": items})
			open("%s/%s.json" % (ans, d), "w").write(text)
		r = rnd.random()
		if r < 0.6:	# frank
			if rnd.random() < 0.04:
				text = '{"errors": [{"message": "no prices"}], "data": null}'
			else:
				q = p if rnd.random() < 0.85 else round(p + rnd.choice([0.003, 0.01, -0.02]), 5)
				kind = rnd.random()
				if kind < 0.6:	# per hour from the start of the gas day
					items = [{"from": z(t, True), "till": z(t + 3600, True), "marketPrice": q, "perUnit": "M3"}
						for t in range(s, e, 3600)]
				elif kind < 0.8:	# per hour of the date (the first hours: the gas day before)
					m0 = int(datetime.datetime(day.year, day.month, day.day, tzinfo=AMS).timestamp())
					items = [{"from": z(t, True), "marketPrice": q if t >= s else truth.get(day - datetime.timedelta(days=1), q)}
						for t in range(m0, m0 + 24*3600, 3600)]
				else:
					items = [{"from": z(s, True), "marketPrice": q}]
				if items and rnd.random() < 0.05: items[-1]["marketPrice"] = round(q + 0.001, 5)
				if items and rnd.random() < 0.05: items[-1]["marketPrice"] = q + 0.000004
				text = json.dumps({"data": {"marketPrices": {"gasPrices": items}}})
			open("%s/frank-%s.json" % (ans, day.strftime("%Y-%m-%d")), "w").write(text)
	def dump_php():
		rows = con.execute("SELECT egsi_id, prev_egsi_id, egsi_start, egsi_price FROM egsi").fetchall()
		starts = { r[0]: r[2] for r in rows }
		e = sorted("%d %s %s" % (r[2], "N" if r[3] is None else "%.5f" % r[3], starts.get(r[1], "-")) for r in rows)
		q = sorted("%d %s %d %.5f %d %d" % r for r in con.execute("SELECT gas_quote_start, gas_quote_source, "
			"gas_quote_end, gas_quote_price, gas_quote_first, gas_quote_last FROM gas_quote"))
		return e, q
	def dump_c():
		e, q = [], []
		lines = open(state).read().split("\n")
		rows = [l.split() for l in lines if l.startswith("e ")]
		starts = { r[1]: r[3] for r in rows }
		e = sorted("%s %s %s" % (r[3], "N" if r[4] == "N" else "%.5f" % float(r[4]), starts.get(r[2], "-")) for r in rows)
		q = sorted("%s %s %s %.5f %s %s" % (f[1], f[2], f[3], float(f[4]), f[5], f[6]) for f in
			(l.split() for l in lines if l.startswith("q ")))
		return e, q
	try:
		for step in range(rnd.randrange(1, 7)):
			today = datetime.datetime.fromtimestamp(now, AMS).date()
			# mostly consecutive dates (as the sources publish), sometimes a stray one
			for k in range(rnd.randrange(-1, 3), rnd.randrange(0, 4)):
				write(today + datetime.timedelta(days=k), today)
			for k in range(rnd.randrange(0, 3)):
				write(today + datetime.timedelta(days=rnd.randrange(-2, 9)), today)
			if rnd.random() < 0.1:	# a manual quote (egsi_fetch.php -i) in both
				day = today + datetime.timedelta(days=rnd.randrange(-1, 2))
				s, e = gas_day(day)
				p = price()
				p = round(p, 5)
				con.execute("REPLACE INTO gas_quote VALUES (?, 'manual', ?, ?, ?, ?)", (s, e, p, now, now))
				con.commit()
				lines = [l for l in open(state).read().split("\n") if l and not l.startswith("q %d manual " % s)]
				lines.append("q %d manual %d %.17g %d %d" % (s, e, p, now, now))
				open(state, "w").write("\n".join(lines) + "\n")
			php = subprocess.run(["php", "egsi_fetch.php", "--dsn", "sqlite:" + db, "--testdir", ans, "-n", "--now", str(now)],
				capture_output=True, text=True)
			c = subprocess.run(["./test_fetchers", "gas_run", state, ans, str(now)], capture_output=True, text=True)
			con.commit()
			pe, pq = dump_php()
			ce, cq = dump_c()
			if (php.returncode != 0) != (c.returncode != 0) or pe != ce or pq != cq:
				fails.append("gas at %s: php %d %r, C %d %r; egsi php %s C %s; quotes php %s C %s" % (
					datetime.datetime.fromtimestamp(now, AMS), php.returncode, (php.stdout + php.stderr)[-300:],
					c.returncode, c.stdout[-300:], pe[-6:], ce[-6:], [x for x in pq if x not in cq][:4],
					[x for x in cq if x not in pq][:4]))
				return 0
			if php.returncode: break	# a fatal answer: as cron, it stays until someone looks
			now += rnd.choice([360, 360, 1800, 3600, 6*3600, 86400, 2*86400])
		return len(pe)
	finally:
		con.close()
		shutil.rmtree(T)

def main():
	p = argparse.ArgumentParser()
	p.add_argument("--rounds", type=int, default=200)
	p.add_argument("--seed", type=int, default=1)
	a = p.parse_args()
	rnd = random.Random(a.seed)
	fails = []
	compared = ned_rows = zp_rows = gas_rows = 0
	for k in range(a.rounds):
		solar(rnd, fails)
		de_weather(rnd, fails)
		compared += plants(rnd, fails)
		ned_rows += ned(rnd, fails)
		ned_spans(rnd, fails)
		zp_rows += zonneplan(rnd, fails)
		if k%4 == 0: gas_rows += gas(rnd, fails)
	print("plants: %d outages compared, ned: %d rows, zonneplan: %d prices, gas: %d egsi rows" % (compared, ned_rows,
		zp_rows, gas_rows))
	for f in fails[:10]: print("FAIL", f)
	print("test_fetch_diff: %d rounds, %d differences" % (a.rounds, len(fails)))
	sys.exit(1 if fails else 0)

if __name__ == "__main__":
	main()
