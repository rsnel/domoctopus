#!/usr/bin/env python3
# ned_fetch.py - forecasts and measurements of the Nationaal Energie
# Dashboard (ned.nl): wind on land, wind at sea, solar and the total load
# of the Netherlands, per quarter, for the day planner of domoctopus
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# The API (https://api.ned.nl/v1, an API key of an account on ned.nl in
# the header X-AUTH-TOKEN) gives "utilizations": per type (1 wind on land,
# 2 solar, 51 wind at sea as on ned.nl, 59 the total load), point (0 the
# Netherlands), granularity (4: 15 minutes), time zone (1: UTC),
# classification (forecast, current) and activity (1: providing) the
# volume (kWh in the period) and the capacity (kW). Forecasts go 7 days
# ahead: further than the day-ahead prices, so the planner can estimate
# the prices after the end of the known ones (wind and solar against the
# load push the price).
#
# The ids of the classifications are not the same in every version of
# the manual (1 or 3 for forecast): --probe lists what the API says, and
# by default the names are looked up (/v1/classifications).
#
# usage: ned_fetch.py [--key-file F] [--days-back N] [--days-ahead N]
#                     [--sql] [--probe] [--selftest]
#   the key: $NED_KEY or the file (default ~/.ned.key), never printed
#   --sql: REPLACE statements for the table ned (ned.sql), for
#          ned_fetch.py --sql | mariadb stroom   (e.g. every hour from cron)
#
# Only the standard library.

import argparse
import datetime
import io
import json
import os
import sys
import urllib.parse
import urllib.request

BASE = "https://api.ned.nl"
TYPES = { 1: "wind", 2: "solar", 51: "wind_offshore", 59: "load" }
POINT = 0		# the Netherlands
GRANULARITY = 4		# 15 minutes
TIMEZONE = 1		# UTC
ACTIVITY = 1		# providing
PER_PAGE = 200

def get(path, key, opener=None):
	"""one GET of the API, the answer as a dict (JSON-LD)"""
	req = urllib.request.Request(BASE + path, headers={
		"Accept": "application/ld+json",
		"X-AUTH-TOKEN": key,
	})
	with (opener or urllib.request.urlopen)(req, timeout=60) as f:
		return json.load(f)

def members(answer):
	"""the records of an answer (hydra:member, or member, or a list)"""
	if isinstance(answer, list): return answer
	for k in ("hydra:member", "member"):
		if k in answer: return answer[k]
	return []

def next_page(answer):
	if not isinstance(answer, dict): return None
	view = answer.get("hydra:view") or answer.get("view") or {}
	return view.get("hydra:next") or view.get("next")

def get_all(path, key, opener=None):
	"""every record, following the pages"""
	out = []
	seen = set()
	while path and path not in seen:
		seen.add(path)
		a = get(path, key, opener)
		out += members(a)
		path = next_page(a)
	return out

def last_id(ref):
	"""/v1/classifications/2 -> 2"""
	if isinstance(ref, int): return ref
	if isinstance(ref, dict): ref = ref.get("@id", ref.get("id"))
	return int(str(ref).rstrip("/").split("/")[-1])

def classifications(key, opener=None):
	"""{name in lower case: id} from the API"""
	out = {}
	for r in get_all("/v1/classifications", key, opener):
		name = str(r.get("name", r.get("description", ""))).lower()
		out[name] = last_id(r.get("@id", r.get("id")))
	return out

def utilizations(key, typ, classification, after, before, opener=None):
	"""the records of one type and classification from date after (YYYY-MM-DD)
	until date before"""
	q = urllib.parse.urlencode([
		("point", POINT), ("type", typ), ("granularity", GRANULARITY),
		("granularitytimezone", TIMEZONE), ("classification", classification),
		("activity", ACTIVITY), ("validfrom[after]", after),
		("validfrom[strictly_before]", before), ("itemsPerPage", PER_PAGE),
	])
	return get_all("/v1/utilizations?" + q, key, opener)

def parse_time(s):
	return datetime.datetime.fromisoformat(str(s).replace("Z", "+00:00"))

def rows(records, typ, classification):
	"""(start unix, type, classification, capacity kW, volume kWh, lastupdate unix)"""
	out = []
	for r in records:
		try:
			start = int(parse_time(r["validfrom"]).timestamp())
			cap = float(r.get("capacity") or 0)
			vol = float(r.get("volume") or 0)
			upd = int(parse_time(r["lastupdate"]).timestamp()) if r.get("lastupdate") else 0
		except (KeyError, ValueError, TypeError) as e:
			print("# skipped a record: %s" % e, file=sys.stderr)
			continue
		out.append((start, typ, classification, cap, vol, upd))
	return out

def read_key(path):
	if os.environ.get("NED_KEY"): return os.environ["NED_KEY"].strip()
	with open(os.path.expanduser(path)) as f:
		return f.read().strip()

def fetch(key, days_back, days_ahead, opener=None, today=None):
	"""measurements of the last days (to fit the prices on) and the
	forecasts ahead, per type; in the rows classification 1 is forecast,
	2 current (whatever ids the API uses)"""
	cl = classifications(key, opener)
	wanted = {}
	for want in ("forecast", "current"):
		ids = [i for n, i in cl.items() if want in n]
		if not ids: raise RuntimeError("no classification '%s' in %s" % (want, sorted(cl)))
		wanted[want] = ids[0]
	today = today or datetime.datetime.now(datetime.timezone.utc).date()
	day = datetime.timedelta(days=1)
	out = []
	for typ in TYPES:
		for want, a, b in (("current", today - days_back*day, today + day),
				("forecast", today - day, today + (days_ahead + 1)*day)):
			recs = utilizations(key, typ, wanted[want], a.isoformat(), b.isoformat(), opener)
			out += rows(recs, typ, 1 if want == "forecast" else 2)
	return out

def sql(rows_, now):
	"""REPLACE statements for the table ned"""
	lines = []
	for k in range(0, len(rows_), 500):
		part = rows_[k:k + 500]
		lines.append("REPLACE INTO ned (ned_start, ned_type, ned_classification, ned_capacity, "
			"ned_volume, ned_lastupdate, ned_fetched) VALUES\n" + ",\n".join(
			"(%d, %d, %d, %.3f, %.3f, %d, %d)" % (r + (now,)) for r in part) + ";")
	return "\n".join(lines)

def selftest():
	"""the parsing and the pages, with a fake API"""
	class Answer(io.BytesIO):
		def __enter__(self): return self
		def __exit__(self, *a): pass
	class Fake:
		def __init__(self, pages):
			self.pages = pages
			self.asked = []
		def __call__(self, req, timeout=None):
			self.asked.append(req.full_url)
			assert req.get_header("X-auth-token") == "k", "the key in the header"
			path = req.full_url[len(BASE):]
			for prefix, answer in self.pages:
				if path.startswith(prefix): return Answer(json.dumps(answer).encode())
			raise AssertionError("unexpected " + path)
	def rec(t, vol):
		return { "validfrom": t, "validto": t, "capacity": vol*4, "volume": vol,
			"lastupdate": "2026-12-01T10:00:00+00:00" }
	fake = Fake([
		("/v1/classifications", { "hydra:member": [
			{ "@id": "/v1/classifications/1", "name": "Backcast" },
			{ "@id": "/v1/classifications/2", "name": "Current" },
			{ "@id": "/v1/classifications/3", "name": "Forecast" } ] }),
		("/v1/utilizations?point=0&type=1&granularity=4&granularitytimezone=1&classification=3",
			{ "hydra:member": [ rec("2026-12-02T00:00:00+00:00", 1000.0) ],
			  "hydra:view": { "hydra:next": "/v1/utilizationsP2" } }),
		("/v1/utilizationsP2", { "hydra:member": [ rec("2026-12-02T00:15:00+00:00", 1100.0) ] }),
		("/v1/utilizations", { "hydra:member": [ rec("2026-12-01T00:00:00Z", 5.0) ] }),
	])
	r = fetch("k", 2, 7, fake, datetime.date(2026, 12, 1))
	w = [x for x in r if x[1] == 1 and x[2] == 1]
	assert [x[4] for x in w] == [1000.0, 1100.0], w
	assert w[0][0] == 1796169600 and w[0][3] == 4000.0, w[0]
	assert any("classification=2" in u and "type=59" in u for u in fake.asked), "the measurements"
	assert any("validfrom%5Bafter%5D=2026-11-29" in u for u in fake.asked), "2 days back"
	assert len([x for x in r if x[2] == 2]) == 4, "a current record per type"
	s = sql(r, 1796130000)
	assert s.startswith("REPLACE INTO ned") and "(1796169600, 1, 1, 4000.000, 1000.000," in s, s[:200]
	print("selftest OK")

def main():
	p = argparse.ArgumentParser(description="wind, solar and load of NED per quarter")
	p.add_argument("--key-file", default="~/.ned.key")
	p.add_argument("--days-back", type=int, default=2)
	p.add_argument("--days-ahead", type=int, default=7)
	p.add_argument("--sql", action="store_true", help="REPLACE statements for the table ned")
	p.add_argument("--probe", action="store_true", help="list the classifications, granularities and types")
	p.add_argument("--selftest", action="store_true")
	a = p.parse_args()
	if a.selftest:
		selftest()
		return
	key = read_key(a.key_file)
	if a.probe:
		for what in ("classifications", "granularities", "granularity_time_zones", "activities", "types"):
			print("%s:" % what)
			for r in get_all("/v1/" + what, key):
				print("  %s  %s" % (last_id(r.get("@id", r.get("id"))), r.get("name", r.get("description"))))
		return
	r = fetch(key, a.days_back, a.days_ahead)
	if a.sql:
		print(sql(r, int(datetime.datetime.now().timestamp())))
		return
	for start, typ, cl, cap, vol, upd in sorted(r):
		print("%s  %-13s %-8s %10.0f kW %10.0f kWh" % (
			datetime.datetime.fromtimestamp(start, datetime.timezone.utc).strftime("%Y-%m-%d %H:%M"),
			TYPES[typ], "forecast" if cl == 1 else "current", cap, vol))

if __name__ == "__main__":
	try:
		main()
	except Exception as e:
		print("ned_fetch: %s" % e, file=sys.stderr)
		sys.exit(1)
