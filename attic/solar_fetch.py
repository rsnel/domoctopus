#!/usr/bin/env python3
# solar_fetch.py - the forecast of the sun (radiation) and the temperature
# at home, for the forecast of our solar yield (day_planner.solar_model)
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
# usage: solar_fetch.py --lat LAT --lon LON [--days-ahead N] [--sql] [--selftest]
#
# Open-Meteo (free for non-commercial use, no key), per 15 minutes at the
# given place (the first days from the local models, KNMI Harmonie and
# DWD ICON-D2, then the global ones interpolated): the radiation, average
# of the quarter (Open-Meteo gives the average of the preceding 15
# minutes: the quarter that ends at its time), W/m2, and the temperature.
# Into the table ned (ned.sql) as forecasts (classification 1), ned_volume:
#   211 global horizontal (GHI), 212 direct normal (DNI), 213 diffuse
#   horizontal (DHI), W/m2; 214 the temperature at 2 m, C
# Every run replaces the forecast; with --sql: REPLACE statements, e.g.
#   solar_fetch.py --lat 52.0 --lon 5.0 --sql | mariadb stroom
# every hour from cron. Your location is not in the repo: give it here.

import argparse, datetime, io, json, sys, time, urllib.error, urllib.parse, urllib.request

URL = "https://api.open-meteo.com/v1/forecast"
UA = "domoctopus solar_fetch.py (https://github.com/rsnel/domoctopus)"
FORECAST = 1
GHI, DNI, DHI, TEMP = 211, 212, 213, 214
VARS = (("shortwave_radiation", GHI), ("direct_normal_irradiance", DNI),
	("diffuse_radiation", DHI), ("temperature_2m", TEMP))

class ApiError(Exception):
	pass

def get(params, opener=None, tries=4):
	url = URL + "?" + urllib.parse.urlencode(params)
	req = urllib.request.Request(url, headers={"User-Agent": UA})
	for attempt in range(tries):
		try:
			with (opener or urllib.request.urlopen)(req, timeout=60) as f:
				return json.load(f)
		except urllib.error.HTTPError as e:
			body = e.read().decode(errors="replace")
			if e.code in (429, 500, 502, 503, 504) and attempt + 1 < tries:
				time.sleep(30*(attempt + 1))
				continue
			raise ApiError("HTTP %d for %s: %s" % (e.code, URL, body.strip()))
		except urllib.error.URLError as e:
			if attempt + 1 < tries:
				time.sleep(30*(attempt + 1))
				continue
			raise ApiError("%s: %s" % (URL, e))

def fetch(lat, lon, days_ahead, opener=None):
	"""[(quarter start, type, value)]"""
	j = get([("latitude", "%.4f" % lat), ("longitude", "%.4f" % lon),
		("minutely_15", ",".join(v for v, t in VARS)),
		("forecast_days", str(days_ahead)), ("past_days", "1"),
		("timeformat", "unixtime"), ("timezone", "GMT")], opener)
	m = j.get("minutely_15")
	if not m or "time" not in m: raise ApiError("no minutely_15 in the answer")
	out = []
	for i, t in enumerate(m["time"]):
		for v, typ in VARS:
			x = m.get(v, [None]*len(m["time"]))[i]
			if x is None: continue
			# radiation: the average of the preceding 15 minutes; the
			# temperature: at the time, for the quarter that ends then
			out.append((int(t) - 900, typ, float(x)))
	if not out: raise ApiError("an empty forecast")
	return out

def sql(rows, now):
	lines = []
	for k in range(0, len(rows), 500):
		part = rows[k:k + 500]
		lines.append("REPLACE INTO ned (ned_start, ned_type, ned_classification, ned_capacity, "
			"ned_volume, ned_lastupdate, ned_fetched) VALUES\n" + ",\n".join(
			"(%d, %d, %d, 0, %.3f, %d, %d)" % (s, typ, FORECAST, v, now, now) for s, typ, v in part) + ";")
	return "\n".join(lines)

def selftest():
	class Answer(io.BytesIO):
		def __enter__(self): return self
		def __exit__(self, *a): pass
	asked = []
	t0 = 1796083200
	def fake(req, timeout=None):
		asked.append(req.full_url)
		return Answer(json.dumps({"minutely_15": {"time": [t0 + 900*k for k in range(4)],
			"shortwave_radiation": [0, 10, 50, None], "direct_normal_irradiance": [0, 0, 120, 200],
			"diffuse_radiation": [0, 10, 30, 40], "temperature_2m": [3.5, 3.4, 3.6, 3.9]}}).encode())
	r = fetch(52.0, 5.0, 3, fake)
	assert "minutely_15=shortwave_radiation%2Cdirect_normal_irradiance%2Cdiffuse_radiation%2Ctemperature_2m" in asked[0], asked
	assert "latitude=52.0000" in asked[0] and "forecast_days=3" in asked[0]
	assert (t0 - 900, GHI, 0.0) in r and (t0 + 900, DNI, 120.0) in r and (t0 + 1800, TEMP, 3.9) in r
	assert not any(s == t0 + 1800 and typ == GHI for s, typ, v in r), "no value: no row"
	s = sql(r, 1)
	assert s.startswith("REPLACE INTO ned") and "(1796083200, 211, 1, 0, 10.000, 1, 1)" in s, s[:300]
	print("selftest OK")

def main():
	p = argparse.ArgumentParser(description="the forecast of the sun at home (Open-Meteo)")
	p.add_argument("--lat", type=float)
	p.add_argument("--lon", type=float)
	p.add_argument("--days-ahead", type=int, default=7)
	p.add_argument("--sql", action="store_true")
	p.add_argument("--selftest", action="store_true")
	a = p.parse_args()
	if a.selftest:
		selftest()
		return
	if a.lat is None or a.lon is None: p.error("--lat and --lon are needed")
	try:
		r = fetch(a.lat, a.lon, a.days_ahead)
	except ApiError as e:
		print("solar_fetch: %s" % e, file=sys.stderr)
		sys.exit(1)
	if a.sql:
		print(sql(r, int(time.time())))
		return
	for s, typ, v in r:
		print("%s\t%d\t%.1f" % (datetime.datetime.fromtimestamp(s, datetime.timezone.utc).strftime("%Y-%m-%d %H:%M"), typ, v))

if __name__ == "__main__":
	main()
