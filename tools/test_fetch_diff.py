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

def main():
	p = argparse.ArgumentParser()
	p.add_argument("--rounds", type=int, default=200)
	p.add_argument("--seed", type=int, default=1)
	a = p.parse_args()
	rnd = random.Random(a.seed)
	fails = []
	for k in range(a.rounds):
		solar(rnd, fails)
		de_weather(rnd, fails)
	for f in fails[:10]: print("FAIL", f)
	print("test_fetch_diff: %d rounds, %d differences" % (a.rounds, len(fails)))
	sys.exit(1 if fails else 0)

if __name__ == "__main__":
	main()
