#!/usr/bin/env python3
# de_weather.py - a German wind and solar index from the weather forecast
# (Open-Meteo), per quarter, for the price model of the day planner of
# domoctopus
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# German wind and sun move the Dutch price as much as the Dutch ones, but
# the forecasts of the German production (Energy-Charts, ENTSO-E) don't
# go further than tomorrow, when the prices of tomorrow are already known.
# The weather forecast goes on for days: Open-Meteo (no key, free for
# non-commercial use, CC BY 4.0) gives per hour the wind speed at 100 m
# and the solar radiation at points where Germany has its wind turbines
# and its solar panels, for the past days (to fit the prices on) and the
# coming days. From that two indices per quarter, both 0 to 1:
#
#   de_wind (type 201): the mean over the wind points (weights: on land
#     and at sea) of a power curve: 0 below 3 m/s, (v^3 - 27)/(12^3 - 27)
#     up to 12 m/s, 1 from 12 to 25 m/s, 0 above (storm stop); the speed
#     is interpolated to the middle of the quarter
#   de_solar (type 202): the mean radiation over the solar points / 1000
#     W/m2 (Open-Meteo: the mean of the preceding hour)
#   nl_temp (type 203): the outdoor temperature (C, 2 m) of De Bilt in the
#     middle of the quarter, for the heat demand of the house
#
# They go into the table ned (ned.sql) next to NED's Dutch data, a quarter
# that has passed as measured (classification 2), else as forecast (1);
# the day planner fits the prices on the Dutch share and these indices
# and uses them when they make the price model better.
#
# usage: de_weather.py [--days-back N] [--days-ahead N] [--sql] [--selftest]
#        de_weather.py --archive YYYY-MM-DD [--archive-to YYYY-MM-DD] [--sql]
#   --archive: the measured past from the archive of Open-Meteo (ERA5,
#          free, since 1940, about 5 days behind), in parts of a month, to
#          fit the prices on more history (the forecast API goes back 92
#          days at most); then the usual run fills the last days
#   --sql: REPLACE statements for the table ned, for
#          de_weather.py --sql | mariadb stroom   (e.g. every hour from cron)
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

URL = "https://api.open-meteo.com/v1/forecast"
ARCHIVE = "https://archive-api.open-meteo.com/v1/archive"	# ERA5, since 1940, ~5 days behind
ARCHIVE_DAYS = 31		# days per request of the archive
USER_AGENT = os.environ.get("DE_WEATHER_USER_AGENT", "de_weather/1.0 (domoctopus)")
WIND, SOLAR, TEMP = 201, 202, 203
TYPES = { WIND: "de_wind", SOLAR: "de_solar", TEMP: "nl_temp" }
FORECAST, CURRENT = 1, 2
QUARTER = 900

# (latitude, longitude, weight as wind point, weight as solar point,
# weight as temperature point): the wind on land in the north and east,
# the wind at sea (North Sea, Baltic; about an eighth of the German wind
# power), the sun in the south; the outdoor temperature of the
# Netherlands (De Bilt) for the heat demand of the house
WEIGHT_SEA = 0.06
POINTS = [
	(54.5, 9.3, 1, 0, 0),		# Schleswig-Holstein
	(53.3, 7.6, 1, 0, 0),		# Ostfriesland
	(52.8, 9.8, 1, 1, 0),		# Lower Saxony
	(53.6, 12.4, 1, 0, 0),		# Mecklenburg
	(52.4, 13.0, 1, 1, 0),		# Brandenburg
	(51.9, 11.6, 1, 0, 0),		# Saxony-Anhalt
	(51.5, 7.5, 1, 1, 0),		# North Rhine-Westphalia
	(54.2, 6.5, WEIGHT_SEA*7, 0, 0),	# North Sea (German Bight)
	(54.8, 14.0, WEIGHT_SEA*2, 0, 0),	# Baltic
	(48.4, 11.6, 0, 2, 0),		# Bavaria, north of Munich
	(49.4, 11.1, 0, 1, 0),		# Franconia
	(48.7, 9.2, 0, 2, 0),		# Baden-Wuerttemberg
	(51.1, 13.4, 0, 1, 0),		# Saxony
	(52.10, 5.18, 0, 0, 1),		# De Bilt (KNMI)
]

class ApiError(Exception):
	pass

def get(params, opener=None, tries=4, base=URL):
	"""one GET of Open-Meteo, the answer as a list of locations"""
	url = base + "?" + urllib.parse.urlencode(params)
	req = urllib.request.Request(url, headers={ "User-Agent": USER_AGENT })
	for attempt in range(tries):
		try:
			with (opener or urllib.request.urlopen)(req, timeout=60) as f:
				a = json.load(f)
			return a if isinstance(a, list) else [a]
		except urllib.error.HTTPError as e:
			body = e.read(300).decode("utf-8", "replace") if hasattr(e, "read") else ""
			if (e.code == 429 or e.code >= 500) and attempt + 1 < tries:
				time.sleep(30*(attempt + 1))
				continue
			raise ApiError("HTTP %d for %s: %s" % (e.code, base, body.strip()))

def power_curve(v):
	"""the share of the rated power of a wind turbine at v m/s (100 m)"""
	if v is None or v < 3 or v > 25: return 0.0
	if v >= 12: return 1.0
	return (v**3 - 27)/(12**3 - 27)

def interp(times, values, t):
	"""linear between the hours, None where a value is missing"""
	if not times or t < times[0] or t > times[-1]: return None
	k = min((t - times[0])//3600, len(times) - 2) if len(times) > 1 else 0
	t0, v0 = times[k], values[k]
	if t == t0 or len(times) == 1: return v0
	t1, v1 = times[k + 1], values[k + 1]
	if v0 is None or v1 is None: return None
	return v0 + (v1 - v0)*(t - t0)/(t1 - t0)

def preceding(times, values, t):
	"""the value of the hour that ends after t (a mean of the preceding hour)"""
	if not times: return None
	k = (t - times[0])//3600 + 1
	if k < 0 or k >= len(times): return None
	return values[k]

def indices(locations, now):
	"""{(quarter start, type): index} of the quarters that every point covers"""
	if len(locations) != len(POINTS):
		raise ApiError("%d locations in the answer, %d asked" % (len(locations), len(POINTS)))
	series = []
	for loc in locations:
		h = loc.get("hourly") or {}
		t = [int(x) for x in h.get("time", [])]
		if not t: raise ApiError("no hourly data in the answer")
		series.append((t, h.get("wind_speed_100m", []), h.get("shortwave_radiation", []),
			h.get("temperature_2m", [])))
	start = max(s[0][0] for s in series)
	end = min(s[0][-1] for s in series)
	start += -start % QUARTER
	out = {}
	for q in range(start, end, QUARTER):
		mid = q + QUARTER//2
		w = sw = s = ss = tt = st = 0.0
		ok = True
		for (lat, lon, ww, ws, wt), (t, wind, rad, temp) in zip(POINTS, series):
			if wt and st >= 0:
				v = interp(t, temp, mid) if temp else None
				if v is None: st = -1	# no temperature: the others still count
				else:
					tt += wt*v
					st += wt
			if ww:
				v = interp(t, wind, mid)
				if v is None: ok = False; break
				w += ww*power_curve(v)
				sw += ww
			if ws:
				r = preceding(t, rad, mid)
				if r is None: ok = False; break
				s += ws*max(r, 0)/1000
				ss += ws
		if st > 0: out[(q, TEMP)] = tt/st
		if not ok: continue
		out[(q, WIND)] = w/sw
		out[(q, SOLAR)] = s/ss
	return out

def fetch(days_back, days_ahead, opener=None, now=None):
	"""rows (start, type, classification, capacity, volume, lastupdate) for
	the table ned: volume is the index"""
	now = now or int(time.time())
	params = [
		("latitude", ",".join(str(p[0]) for p in POINTS)),
		("longitude", ",".join(str(p[1]) for p in POINTS)),
		("hourly", "wind_speed_100m,shortwave_radiation,temperature_2m"),
		("wind_speed_unit", "ms"), ("timeformat", "unixtime"), ("timezone", "GMT"),
		("past_days", days_back), ("forecast_days", days_ahead),
	]
	idx = indices(get(params, opener), now)
	return [(q, typ, CURRENT if q + QUARTER <= now else FORECAST, 0.0, v, now)
		for (q, typ), v in sorted(idx.items())]

def fetch_archive(start, end, opener=None, now=None, log=None, pause=2):
	"""the measured past from the archive (ERA5) of Open-Meteo, from date
	start until date end (both datetime.date, inclusive), in parts of
	ARCHIVE_DAYS days; yields the rows of every part (all measured,
	classification 2), so a long history is stored as it comes"""
	now = now or int(time.time())
	day = datetime.timedelta(days=1)
	a = start
	while a <= end:
		b = min(a + (ARCHIVE_DAYS - 1)*day, end)
		params = [
			("latitude", ",".join(str(p[0]) for p in POINTS)),
			("longitude", ",".join(str(p[1]) for p in POINTS)),
			("hourly", "wind_speed_100m,shortwave_radiation,temperature_2m"),
			("wind_speed_unit", "ms"), ("timeformat", "unixtime"), ("timezone", "GMT"),
			("start_date", a.isoformat()), ("end_date", b.isoformat()),
		]
		idx = indices(get(params, opener, base=ARCHIVE), now)
		rows_ = [(q, typ, CURRENT, 0.0, v, now) for (q, typ), v in sorted(idx.items())]
		if log: log("%s..%s: %d quarters" % (a, b, len(rows_)//3 if rows_ else 0))
		yield rows_
		a = b + day
		if a <= end and pause: time.sleep(pause)	# be kind to a free service

def sql(rows_, now):
	"""REPLACE statements for the table ned"""
	lines = []
	for k in range(0, len(rows_), 500):
		part = rows_[k:k + 500]
		lines.append("REPLACE INTO ned (ned_start, ned_type, ned_classification, ned_capacity, "
			"ned_volume, ned_lastupdate, ned_fetched) VALUES\n" + ",\n".join(
			"(%d, %d, %d, %.3f, %.4f, %d, %d)" % (r + (now,)) for r in part) + ";")
	return "\n".join(lines)

def selftest():
	"""the indices from a fake answer"""
	class Answer(io.BytesIO):
		def __enter__(self): return self
		def __exit__(self, *a): pass
	t0 = 1796083200		# 2026-12-01 00:00 UTC
	hours = [t0 + 3600*k for k in range(6)]
	def loc(wind, rad, temp=None):
		h = { "time": hours, "wind_speed_100m": wind, "shortwave_radiation": rad }
		if temp is not None: h["temperature_2m"] = temp
		return { "hourly": h }
	asked = []
	def opener(req, timeout=None):
		asked.append(req.full_url)
		assert "past_days=30" in req.full_url and "forecast_days=8" in req.full_url, req.full_url
		# every point: wind 3, 6, 12, 12, 30, 30 m/s; sun 0, 0, 500, 1000, 1000, 1000 W/m2
		# De Bilt: -2, 0, 2, 4, 6, 8 C
		return Answer(json.dumps([loc([3, 6, 12, 12, 30, 30], [0, 0, 500, 1000, 1000, 1000],
			[-2, 0, 2, 4, 6, 8] if p[4] else None) for p in POINTS]).encode())
	assert power_curve(2) == 0 and power_curve(12) == 1 and power_curve(26) == 0
	assert abs(power_curve(6) - (216 - 27)/(1728 - 27)) < 1e-12
	r = fetch(30, 8, opener, now=t0 + 2*3600)
	d = { (q, typ): (cl, v) for q, typ, cl, cap, v, upd in r }
	# the first quarter: wind at 00:07:30 between 3 and 6 m/s, sun of the hour until 01:00: 0
	v = 3 + 3*450/3600
	assert abs(d[(t0, WIND)][1] - power_curve(v)) < 1e-9, d[(t0, WIND)]
	assert d[(t0, SOLAR)] == (CURRENT, 0.0), d[(t0, SOLAR)]
	# 02:00-02:15: wind 12 -> 12: 1; sun of 02:00-03:00 (the value at 03:00): 1000 -> 1
	assert d[(t0 + 7200, WIND)] == (FORECAST, 1.0) and d[(t0 + 7200, SOLAR)][1] == 1.0
	# 01:45: the sun of 01:00-02:00 (the value at 02:00, 500)
	assert d[(t0 + 6300, SOLAR)] == (CURRENT, 0.5), d[(t0 + 6300, SOLAR)]
	# 04:00 on: above 25 m/s, storm stop
	assert d[(t0 + 4*3600, WIND)][1] == 0.0
	# the last hour has no sun of the hour after it: no quarters after 04:45
	assert max(q for q, typ in d) == t0 + 4*3600 + 2700, max(q for q, typ in d)
	# the temperature of De Bilt in the middle of the quarter: 01:07:30 -> 0.25 C
	assert abs(d[(t0 + 3600, TEMP)][1] - 0.25) < 1e-9 and d[(t0 + 3600, TEMP)][0] == CURRENT, d[(t0 + 3600, TEMP)]
	# the SQL
	s = sql(r[:2], 5)
	assert s.startswith("REPLACE INTO ned") and "(%d, 201, 2, 0.000, " % t0 in s, s
	# without temperature: the wind and the sun still
	i = indices([loc([3, 6, 12, 12, 30, 30], [0, 0, 500, 1000, 1000, 1000]) for p in POINTS], t0)
	assert (t0, WIND) in i and not any(typ == TEMP for q, typ in i)
	# the archive: in parts, every quarter measured
	asked.clear()
	def arch(req, timeout=None):
		asked.append(req.full_url)
		assert req.full_url.startswith(ARCHIVE), req.full_url
		return Answer(json.dumps([loc([3, 6, 12, 12, 30, 30], [0, 0, 500, 1000, 1000, 1000],
			[-2, 0, 2, 4, 6, 8] if p[4] else None) for p in POINTS]).encode())
	parts = list(fetch_archive(datetime.date(2026, 1, 1), datetime.date(2026, 3, 5), arch, now=t0 + 86400, pause=0))
	assert len(asked) == 3 and "start_date=2026-01-01" in asked[0] and "end_date=2026-01-31" in asked[0], asked
	assert "start_date=2026-03-04" in asked[2] and "end_date=2026-03-05" in asked[2], asked[2]
	assert all(r[2] == CURRENT for p in parts for r in p) and len(parts) == 3
	# a point missing in the answer
	try:
		indices([loc([3]*6, [0]*6)], t0)
		raise AssertionError("one location accepted")
	except ApiError:
		pass
	print("selftest OK")

def main():
	p = argparse.ArgumentParser(description="German wind and solar index from Open-Meteo, per quarter")
	p.add_argument("--days-back", type=int, default=30)
	p.add_argument("--days-ahead", type=int, default=8)
	p.add_argument("--sql", action="store_true", help="REPLACE statements for the table ned")
	p.add_argument("--archive", metavar="YYYY-MM-DD", help="the measured past from this date on "
		"(the archive of Open-Meteo, until 5 days ago), in parts of a month")
	p.add_argument("--archive-to", metavar="YYYY-MM-DD", help="until this date (default: 5 days ago)")
	p.add_argument("--selftest", action="store_true")
	a = p.parse_args()
	if a.selftest:
		selftest()
		return
	now = int(time.time())
	if a.archive:
		start = datetime.date.fromisoformat(a.archive)
		end = datetime.date.fromisoformat(a.archive_to) if a.archive_to else \
			datetime.datetime.now(datetime.timezone.utc).date() - datetime.timedelta(days=5)
		say = lambda m: print("# " + m, file=sys.stderr, flush=True)
		n = 0
		for part in fetch_archive(start, end, now=now, log=say):
			n += len(part)
			if a.sql: print(sql(part, now), flush=True)
		say("done: %d rows" % n)
		return
	r = fetch(a.days_back, a.days_ahead, now=now)
	if not r: raise ApiError("no quarters")
	if a.sql:
		print(sql(r, now))
		return
	for start, typ, cl, cap, v, upd in r:
		print("%s  %-8s %-8s %.3f" % (
			datetime.datetime.fromtimestamp(start, datetime.timezone.utc).strftime("%Y-%m-%d %H:%M"),
			TYPES[typ], "forecast" if cl == FORECAST else "current", v))

if __name__ == "__main__":
	try:
		main()
	except Exception as e:
		print("de_weather: %s" % e, file=sys.stderr)
		sys.exit(1)
