#!/usr/bin/env python3
# ned_fetch.py - forecasts and measurements of the Nationaal Energie
# Dashboard (ned.nl): wind on land, wind at sea, solar and the total load
# of the Netherlands, per quarter, for the day planner of domoctopus
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# The API (https://api.ned.nl/v1, an API key of an account on ned.nl in
# the header X-AUTH-TOKEN; see https://ned.nl/nl/handleiding-api) gives
# "utilizations": per type (1 Wind on land, 2 Solar, 51 WindOffshoreC
# the wind at sea, 59 ElectricityLoad), point (0 the Netherlands),
# granularity (4: 15 minutes), granularitytimezone (0 UTC, 1 CET; the
# times are always returned in UTC), classification (1 forecast, 2
# current) and activity (1 providing) the volume (kWh in the period) and
# the capacity (kW). Forecasts go 7 days ahead: further than the
# day-ahead prices, so the planner can estimate the prices after the end
# of the known ones (wind and solar against the load push the price).
# At most 200 requests per 5 minutes: it keeps itself below that (and on
# HTTP 429 it waits and tries again). A long --days-back (e.g. 365 to fit
# the prices on more history: about 4 x 175 pages of 200 quarters, some
# 20 minutes) is fetched in parts of 30 days; with --sql every part is
# written at once, progress on stderr.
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
import time
import urllib.error
import urllib.parse
import urllib.request

BASE = "https://api.ned.nl"
TYPES = { 1: "wind", 2: "solar", 51: "wind_offshore", 59: "load" }
POINT = 0		# the Netherlands
GRANULARITY = 4		# 15 minutes
TIMEZONE = 1		# CET (as the example of NED; the times come in UTC)
FORECAST = 1		# classification
CURRENT = 2
# Cloudflare in front of the API refuses the default of urllib
# (Python-urllib/3.x: error 1010, "the browser's signature"); a neutral
# name of the program, or $NED_USER_AGENT
USER_AGENT = os.environ.get("NED_USER_AGENT", "ned_fetch/1.2 (domoctopus)")
ACTIVITY = 1		# providing
# the load (59) is consumption: 2 (consuming) first, else 1
ACTIVITIES = { 59: (2, 1) }
PER_PAGE = 200

CHUNK_DAYS = 30		# a long --days-back in parts, each stored at once
RATE_N, RATE_S = 190, 300	# at most 200 requests per 5 minutes: stay below

class ApiError(Exception):
	pass

def say(msg):
	"""progress on stderr (also with --sql: that goes to mariadb)"""
	print("# " + msg, file=sys.stderr, flush=True)

_requests = []		# times of the last requests, for the rate limit

def throttle(now=time.monotonic, sleep=None):
	"""wait so that there are at most RATE_N requests per RATE_S seconds"""
	sleep = sleep or time.sleep
	t = now()
	while _requests and _requests[0] <= t - RATE_S: _requests.pop(0)
	if len(_requests) >= RATE_N:
		wait = _requests[0] + RATE_S - t + 1
		say("rate limit of NED: waiting %.0f s" % wait)
		sleep(wait)
		t = now()
		while _requests and _requests[0] <= t - RATE_S: _requests.pop(0)
	_requests.append(t)

def get(path, key, opener=None, tries=5):
	"""one GET of the API, the answer as a dict (JSON-LD); waits and tries
	again on HTTP 429 (too many requests) and 5xx"""
	url = path if path.startswith("http") else BASE + path
	req = urllib.request.Request(url, headers={
		"Accept": "application/ld+json",
		"X-AUTH-TOKEN": key,
		"User-Agent": USER_AGENT,
	})
	for attempt in range(tries):
		if not opener: throttle()
		try:
			with (opener or urllib.request.urlopen)(req, timeout=60) as f:
				return json.load(f)
		except urllib.error.HTTPError as e:
			body = e.read(300).decode("utf-8", "replace") if hasattr(e, "read") else ""
			if (e.code == 429 or e.code >= 500) and attempt + 1 < tries:
				wait = int(e.headers.get("Retry-After", "0") or 0) if e.headers else 0
				wait = max(wait, 30*(attempt + 1))
				say("HTTP %d: waiting %d s" % (e.code, wait))
				time.sleep(wait)
				continue
			hint = {401: " (the API key? ~/.ned.key or $NED_KEY)",
				403: " (the API key, or refused; Cloudflare error 1010: try another $NED_USER_AGENT)",
				429: " (too many requests: 200 per 5 minutes)"}.get(e.code, "")
			raise ApiError("HTTP %d%s for %s: %s" % (e.code, hint, url.split("?")[0], body.strip()))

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

def utilizations(key, typ, classification, after, before, opener=None, activity=ACTIVITY):
	"""the records of one type and classification from date after (YYYY-MM-DD)
	until date before"""
	q = urllib.parse.urlencode([
		("point", POINT), ("type", typ), ("granularity", GRANULARITY),
		("granularitytimezone", TIMEZONE), ("classification", classification),
		("activity", activity), ("validfrom[after]", after),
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

def fetch_parts(key, days_back, days_ahead, opener=None, today=None, log=None, errors=None):
	"""measurements of the last days (to fit the prices on) and the
	forecasts ahead, per type; classification 1 forecast, 2 current; the
	measurements in parts of CHUNK_DAYS days, every part yields its rows
	(so a long --days-back is stored as it goes); a type that fails is
	reported in errors and skipped (the others still come)"""
	today = today or datetime.datetime.now(datetime.timezone.utc).date()
	day = datetime.timedelta(days=1)
	errors = errors if errors is not None else []
	for typ in TYPES:
		acts = ACTIVITIES.get(typ, (ACTIVITY,))
		spans = []
		a = today - days_back*day
		while a < today + day:
			b = min(a + CHUNK_DAYS*day, today + day)
			spans.append((CURRENT, a, b))
			a = b
		spans.append((FORECAST, today - day, today + (days_ahead + 1)*day))
		for cl, a, b in spans:
			what = "%s %s %s..%s" % (TYPES[typ], "forecast" if cl == FORECAST else "current", a, b - day)
			try:
				# the load is consumption: NED's manual doesn't say which
				# activity it has, an empty answer is no error, so try both
				# (the one that answers is kept for the next parts)
				recs = []
				for act in acts:
					recs = utilizations(key, typ, cl, a.isoformat(), b.isoformat(), opener, act)
					if recs:
						acts = (act,) + tuple(x for x in acts if x != act)
						break
			except ApiError as e:
				errors.append("%s: %s" % (what, e))
				continue
			if not recs:
				# without the load there is no share of wind and solar:
				# the planner can't estimate prices
				errors.append("%s: no data (activity %s)" % (what, " and ".join(str(x) for x in acts)))
				continue
			if log: log("%s: %d quarters" % (what, len(recs)))
			yield rows(recs, typ, cl)

def fetch(key, days_back, days_ahead, opener=None, today=None, log=None):
	"""fetch_parts as one list"""
	out, errors = [], []
	for part in fetch_parts(key, days_back, days_ahead, opener, today, log, errors):
		out += part
	for e in errors: print("ned_fetch: %s" % e, file=sys.stderr)
	if errors and not out: raise ApiError("nothing fetched")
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
			self.headers = req.headers
			assert req.get_header("X-auth-token") == "k", "the key in the header"
			path = req.full_url[len(BASE):]
			for prefix, answer in self.pages:
				if path.startswith(prefix): return Answer(json.dumps(answer).encode())
			raise AssertionError("unexpected " + path)
	def rec(t, vol):
		return { "validfrom": t, "validto": t, "capacity": vol*4, "volume": vol,
			"lastupdate": "2026-12-01T10:00:00+00:00" }
	fake = Fake([
		("/v1/utilizations?point=0&type=1&granularity=4&granularitytimezone=1&classification=1",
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

	# HTTP 429: wait and try again; 401: a clear error, the other types still come
	class Flaky(Fake):
		def __call__(self, req, timeout=None):
			path = req.full_url[len(BASE):]
			if "type=2&" in path and "classification=1" in path and not self.failed:
				self.failed = 1
				raise urllib.error.HTTPError(req.full_url, 429, "Too Many Requests", {"Retry-After": "1"}, io.BytesIO(b""))
			if "type=59&" in path:
				raise urllib.error.HTTPError(req.full_url, 401, "Unauthorized", {}, io.BytesIO(b'{"message":"Invalid API key"}'))
			return Fake.__call__(self, req, timeout)
	flaky = Flaky([("/v1/utilizations", { "hydra:member": [ rec("2026-12-01T00:00:00Z", 5.0) ] })])
	flaky.failed = 0
	slept = []
	orig = time.sleep
	time.sleep = slept.append
	try:
		r = fetch("k", 2, 7, flaky, datetime.date(2026, 12, 1))
	finally:
		time.sleep = orig
	assert slept and slept[0] >= 1, "waited after 429: %s" % slept
	assert len(r) == 6 and not [x for x in r if x[1] == 59], "the load failed, the others came: %d" % len(r)
	try:
		get("/v1/utilizations?type=59&", "k", flaky)
		assert False, "401 must raise"
	except ApiError as e:
		assert "HTTP 401" in str(e) and "API key" in str(e) and "Invalid API key" in str(e), str(e)
	# the load: activity 2 first; empty there: activity 1; empty both: an error
	load = Fake([
		("/v1/utilizations?point=0&type=59&granularity=4&granularitytimezone=1&classification=2&activity=2",
			{ "hydra:member": [] }),
		("/v1/utilizations?point=0&type=59&granularity=4&granularitytimezone=1&classification=1&activity=2",
			{ "hydra:member": [] }),
		("/v1/utilizations?point=0&type=59&granularity=4&granularitytimezone=1&classification=1&activity=1",
			{ "hydra:member": [] }),
		("/v1/utilizations", { "hydra:member": [ rec("2026-12-01T00:00:00Z", 5.0) ] }),
	])
	r = fetch("k", 2, 7, load, datetime.date(2026, 12, 1))
	assert [x for x in r if x[1] == 59 and x[2] == CURRENT], "the measured load from activity 1"
	assert not [x for x in r if x[1] == 59 and x[2] == FORECAST], "no forecast of the load"
	assert any("type=59" in u and "activity=2" in u for u in load.asked), "activity 2 asked first"
	# a long --days-back in parts of CHUNK_DAYS days
	fake.asked = []
	parts = list(fetch_parts("k", 65, 7, fake, datetime.date(2026, 12, 1)))
	cur = [u for u in fake.asked if "type=1&" in u and "classification=2" in u]
	assert len(cur) == 3, "65 days back: 3 parts (%d)" % len(cur)
	assert "validfrom%5Bafter%5D=2026-09-27" in cur[0] and "strictly_before%5D=2026-10-27" in cur[0], cur[0]
	assert "strictly_before%5D=2026-12-02" in cur[2], cur[2]
	assert len(parts) == 4*4, "a part per type and span: %d" % len(parts)
	# the rate limit: the 191st request in 5 minutes waits
	t = [1000.0]
	waits = []
	def sl(s): waits.append(s); t[0] += s
	del _requests[:]
	for k in range(RATE_N + 1):
		throttle(lambda: t[0], sl)
		t[0] += 0.1
	assert len(waits) == 1 and 280 < waits[0] < 302, waits
	del _requests[:]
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
	if a.sql:
		# every part at once: mariadb stores it while the rest comes
		now, n, errors = int(datetime.datetime.now().timestamp()), 0, []
		for part in fetch_parts(key, a.days_back, a.days_ahead, log=say, errors=errors):
			print(sql(part, now), flush=True)
			n += len(part)
		for e in errors: print("ned_fetch: %s" % e, file=sys.stderr)
		if errors and not n: raise ApiError("nothing fetched")
		say("done: %d quarters" % n)
		return
	r = fetch(key, a.days_back, a.days_ahead, log=say)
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
