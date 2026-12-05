#!/usr/bin/env python3
# solar_sky.py - the yield of the solar inverters per part of the sky,
# from the export of tools/solar_export.sh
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
#   tools/solar_sky.py --lat 52.0 --lon 5.0 solar_export_<..>.tar.gz [--out map.tsv]
#   tools/solar_sky.py --selftest
#
# The position of the sun: the NOAA solar position algorithm (the
# equations of the NOAA solar calculator, after Meeus; about 0.01 degree,
# with refraction), at the middle of every quarter, in UTC (so no trouble
# with summer time). The yield per quarter: the counters (Wh) of every
# inverter, the last reading of a quarter minus that of the quarter
# before (both there); the old and new aspect of a device are one series
# ("SB15 Left (old)" is SB15 Left); where SB15 Left has nothing, SB15
# Right fills in (marked). Out: quarters with a negative sell price (the
# inverters were curtailed or off).
#
# The sky in cells of 5 degrees azimuth, elevation 0-2, 2-5, 5-10 and then
# 5 degrees (the sun moves about 4 degrees in a quarter: smaller cells add
# nothing; near the horizon finer for shading). Per cell and inverter: the
# number of quarters, the median and a high percentile (--pct, 95) of the
# yield in W (average over the quarter): the high percentile is what it
# gives with a clear sky there, the map of the system (orientation, tilt,
# shading).

import argparse, gzip, io, math, os, sys, tarfile

ELEV_EDGES = [0, 2, 5, 10] + list(range(15, 95, 5))
AZ_STEP = 5


# ---------------------------------------------------------------- the sun

def sun_position(t, lat, lon):
	"""azimuth (degrees from north, clockwise) and elevation (degrees,
	with refraction) of the sun at unix time t (UTC), NOAA"""
	jd = t/86400.0 + 2440587.5
	jc = (jd - 2451545.0)/36525.0
	l0 = (280.46646 + jc*(36000.76983 + jc*0.0003032)) % 360
	m = 357.52911 + jc*(35999.05029 - 0.0001537*jc)
	e = 0.016708634 - jc*(0.000042037 + 0.0000001267*jc)
	mr = math.radians(m)
	c = (math.sin(mr)*(1.914602 - jc*(0.004817 + 0.000014*jc)) +
		math.sin(2*mr)*(0.019993 - 0.000101*jc) + math.sin(3*mr)*0.000289)
	true_long = l0 + c
	omega = 125.04 - 1934.136*jc
	app_long = true_long - 0.00569 - 0.00478*math.sin(math.radians(omega))
	mean_obl = 23 + (26 + (21.448 - jc*(46.815 + jc*(0.00059 - jc*0.001813)))/60)/60
	obl = mean_obl + 0.00256*math.cos(math.radians(omega))
	decl = math.degrees(math.asin(math.sin(math.radians(obl))*math.sin(math.radians(app_long))))
	y = math.tan(math.radians(obl/2))**2
	l0r = math.radians(l0)
	eqt = 4*math.degrees(y*math.sin(2*l0r) - 2*e*math.sin(mr) + 4*e*y*math.sin(mr)*math.cos(2*l0r) -
		0.5*y*y*math.sin(4*l0r) - 1.25*e*e*math.sin(2*mr))		# minutes
	minutes = (t % 86400)/60.0
	tst = (minutes + eqt + 4*lon) % 1440
	ha = tst/4 - 180 if tst/4 >= 0 else tst/4 + 180
	latr, declr, har = math.radians(lat), math.radians(decl), math.radians(ha)
	cosz = math.sin(latr)*math.sin(declr) + math.cos(latr)*math.cos(declr)*math.cos(har)
	zen = math.degrees(math.acos(max(-1, min(1, cosz))))
	el = 90 - zen
	# refraction (NOAA)
	if el > 85: r = 0
	elif el > 5:
		te = math.tan(math.radians(el))
		r = 58.1/te - 0.07/te**3 + 0.000086/te**5
	elif el > -0.575: r = 1735 + el*(-518.2 + el*(103.4 + el*(-12.79 + el*0.711)))
	else: r = -20.772/math.tan(math.radians(el))
	el += r/3600
	zr = math.radians(zen)
	den = math.cos(latr)*math.sin(zr)
	if abs(den) < 1e-9: az = 180.0 if lat > decl else 0.0
	else:
		ca = (math.sin(latr)*math.cos(zr) - math.sin(declr))/den
		a = math.degrees(math.acos(max(-1, min(1, ca))))
		az = (a + 180) % 360 if ha > 0 else (540 - a) % 360
	return az, el


def cell(az, el):
	"""the cell of the sky: (azimuth from, elevation from), None below 0"""
	if el < 0: return None
	i = 0
	while i + 1 < len(ELEV_EDGES) and el >= ELEV_EDGES[i + 1]: i += 1
	return (int(az // AZ_STEP)*AZ_STEP, ELEV_EDGES[i])


# ---------------------------------------------------------------- the data

def read_tsv(f):
	lines = f.read().decode().splitlines()
	head = lines[0].split('\t')
	return [dict(zip(head, l.split('\t'))) for l in lines[1:] if l]


def load(path):
	out = {}
	if os.path.isdir(path):
		for n in os.listdir(path):
			if n.endswith('.tsv.gz'):
				with gzip.open(os.path.join(path, n)) as f: out[n[:-7]] = read_tsv(f)
		return out
	with tarfile.open(path) as t:
		for m in t.getmembers():
			n = os.path.basename(m.name)
			if m.isfile() and n.endswith('.tsv.gz'):
				out[n[:-7]] = read_tsv(gzip.GzipFile(fileobj=io.BytesIO(t.extractfile(m).read())))
	return out


def device(name):
	"""one series per device: "SB15 Left (old)" is SB15 Left"""
	return name.split(' (')[0].strip()


def yields(data):
	"""{device: {quarter: Wh}} from the counters (Wh: domoctopus always
	stored 1000 x kWh, whatever the exponent says)"""
	dev = {a['aspect_id']: device(a['device_name']) for a in data['aspects'] if a['quantity'] == 'solar energy'}
	last = {}		# device: {quarter: the highest reading in it}
	for r in data['energy']:
		d = dev.get(r['aspect_id'])
		if d is None: continue
		q, v = int(r['quarter']), int(r['vmax'])
		last.setdefault(d, {})
		last[d][q] = max(last[d].get(q, v), v)
	out = {}
	for d, rd in last.items():
		y = {}
		for q, v in rd.items():
			p = rd.get(q - 1)
			if p is not None and 0 <= v - p < 2000:	# at most 8 kW for a quarter
				y[q] = v - p
		out[d] = y
	return out


def negative_quarters(data):
	"""quarters with a negative sell price (the hours before 1 Oct 2025:
	every quarter of it)"""
	neg = set()
	rows = sorted((int(r['epex_start']), r['sell']) for r in data.get('prices', []))
	for i, (s, sell) in enumerate(rows):
		if sell == 'NULL' or int(sell) >= 0: continue
		e = rows[i + 1][0] if i + 1 < len(rows) else s + 900
		for q in range(s//900, max(s//900 + 1, min(e, s + 3600)//900)): neg.add(q)
	return neg


def pct(v, p):
	if not v: return float('nan')
	v = sorted(v)
	k = (len(v) - 1)*p/100
	i = int(k)
	return v[i] if i + 1 >= len(v) else v[i] + (v[i + 1] - v[i])*(k - i)


def sky_map(y, lat, lon, neg, p=95):
	"""{device: {cell: (n, median W, pct W)}} and the quarters used"""
	pos = {}
	out = {}
	for d, yd in y.items():
		cells = {}
		for q, wh in yd.items():
			if q in neg: continue
			if q not in pos: pos[q] = sun_position(q*900 + 450, lat, lon)
			c = cell(*pos[q])
			if c is None: continue
			cells.setdefault(c, []).append(wh*4)	# W average over the quarter
		out[d] = {c: (len(v), pct(v, 50), pct(v, p)) for c, v in cells.items()}
	return out


def fill_left(y):
	"""SB15 Left where it has nothing: SB15 Right (marked)"""
	l, r = y.get('SB15 Left', {}), y.get('SB15 Right', {})
	filled = set(q for q in r if q not in l)
	l2 = dict(l)
	for q in filled: l2[q] = r[q]
	y['SB15 Left'] = l2
	return filled


# ---------------------------------------------------------------- the map

def weather(path):
	"""the archive of Open-Meteo (hourly, the radiation the average of the
	preceding hour): {end of the hour: (GHI, DNI, DHI, T)}"""
	import json
	with (gzip.open(path) if path.endswith('.gz') else open(path, 'rb')) as f:
		h = json.load(f)['hourly']
	return {t: (g, dn, df, T) for t, g, dn, df, T in zip(h['time'], h['shortwave_radiation'],
		h['direct_normal_irradiance'], h['diffuse_radiation'], h['temperature_2m'])
		if None not in (g, dn, df)}


def all_cells():
	return [(az, el) for az in range(0, 360, AZ_STEP) for el in ELEV_EDGES[:-1]]


def rated(name):
	"""the AC maximum (W) of an SMA Sunny Boy from its name: SB40 / SB4.0
	4000, SB15 / SB1.5 1500; None: not known"""
	import re
	m = re.match(r'SB\s*(\d)\.?(\d)', name)
	return (int(m.group(1))*1000 + int(m.group(2))*100) if m else None


def fit_map(y, w, lat, lon, neg, min_n=8, ratings=None):
	"""per device: the inverter maximum (W) and per cell of the sky b and
	d: P = min(pmax, b DNI + d DHI) (W, the irradiance in W/m2), least
	squares per cell on the quarters that are not at the maximum (clipped)
	or with a negative price; a cell with too few quarters gets the
	coefficients of the nearest cell that has them. Returns ({device:
	{'pmax', 'cells': {cell: (b, d)}, 'n': {cell: n}}}, rows for the
	check)"""
	pos = {}
	out, rows = {}, {}
	for dev, yd in y.items():
		# the maximum: of the inverter (it clips there: a quarter fully
		# clipped averages it), else the highest quarters seen
		ws = sorted(wh*4 for wh in yd.values())
		pmax = (ratings or {}).get(dev) or rated(dev) or \
			(round(ws[int(0.9995*(len(ws) - 1))]/50)*50 if ws else 0)
		per = {}
		rows[dev] = []
		for q, wh in yd.items():
			if q in neg: continue
			s = q*900
			hw = w.get((s//3600 + 1)*3600)
			if hw is None: continue
			if q not in pos: pos[q] = sun_position(s + 450, lat, lon)
			c = cell(*pos[q])
			if c is None: continue
			rows[dev].append((q, c, wh*4, hw))
			if wh*4 < 0.97*pmax: per.setdefault(c, []).append((hw[1], hw[2], wh*4))
		cells, ns = {}, {}
		for c, v in per.items():
			if len(v) < min_n: continue
			# 2x2 normal equations, coefficients at least 0
			sxx = sum(a*a for a, b_, p in v); syy = sum(b_*b_ for a, b_, p in v); sxy = sum(a*b_ for a, b_, p in v)
			sxp = sum(a*p for a, b_, p in v); syp = sum(b_*p for a, b_, p in v)
			det = sxx*syy - sxy*sxy
			if det > 1e-9*max(sxx*syy, 1):
				b = (sxp*syy - syp*sxy)/det
				d = (syp*sxx - sxp*sxy)/det
			else:
				b, d = 0.0, 0.0
			if b < 0: b, d = 0.0, (syp/syy if syy else 0.0)
			if d < 0: d, b = 0.0, (sxp/sxx if sxx else 0.0)
			cells[c] = (max(b, 0.0), max(d, 0.0))
			ns[c] = len(v)
		# the other cells: the nearest one that has them
		have = list(cells)
		def dist(a, b):
			daz = min(abs(a[0] - b[0]), 360 - abs(a[0] - b[0]))
			return (daz*math.cos(math.radians(a[1])))**2 + (a[1] - b[1])**2
		full = {}
		for c in all_cells():
			full[c] = cells[c] if c in cells else (cells[min(have, key=lambda h: dist(c, h))] if have else (0.0, 0.0))
		out[dev] = {'pmax': pmax, 'cells': full, 'n': ns}
	return out, rows


def predict(m, c, dni, dhi):
	b, d = m['cells'][c]
	return min(m['pmax'], b*dni + d*dhi)


def check(m, rows):
	"""the error per quarter and per day (kWh) of the map"""
	out = {}
	for dev, rr in rows.items():
		e2, day_a, day_p = 0.0, {}, {}
		for q, c, p_act, hw in rr:
			p = predict(m[dev], c, hw[1], hw[2])
			e2 += (p - p_act)**2
			d = q*900//86400
			day_a[d] = day_a.get(d, 0) + p_act/4000
			day_p[d] = day_p.get(d, 0) + p/4000
		days = list(day_a)
		da = [day_a[d] for d in days]; dp = [day_p[d] for d in days]
		mean = sum(da)/len(da)
		err = [p - a for p, a in zip(dp, da)]
		r2 = 1 - sum(x*x for x in err)/sum((a - mean)**2 for a in da)
		out[dev] = (math.sqrt(e2/len(rr)), mean, math.sqrt(sum(x*x for x in err)/len(err)), r2, len(days))
	return out


def write_map(path, m):
	import json
	j = {'version': 1, 'az_step': AZ_STEP, 'elev_edges': ELEV_EDGES,
		'model': 'P = min(pmax, b DNI + d DHI), W, irradiance W/m2, per cell [azimuth from, elevation from]',
		'devices': {dev: {'pmax': v['pmax'], 'cells': [[c[0], c[1], round(b, 4), round(d, 4)]
			for c, (b, d) in sorted(v['cells'].items())]} for dev, v in m.items()}}
	with open(path, 'w') as f: json.dump(j, f)


# ---------------------------------------------------------------- selftest

def selftest():
	import datetime as dt
	U = dt.timezone.utc
	ok = True
	# NOAA calculator, Greenwich 21 Jun 2020 12:00 UTC: elevation 62.0
	# (90 - 51.48 + 23.44 + refraction), azimuth about 180
	az, el = sun_position(dt.datetime(2020, 6, 21, 12, 0, tzinfo=U).timestamp(), 51.4769, 0)
	ok &= abs(el - 62.0) < 0.1 and abs(az - 180) < 1.5
	print("Greenwich solstice noon: az %.2f el %.2f" % (az, el))
	# equator, equinox, solar noon: about overhead
	az, el = sun_position(dt.datetime(2021, 3, 20, 12, 7, tzinfo=U).timestamp(), 0, 0)
	ok &= el > 89
	print("equator equinox: el %.2f" % el)
	# 52N 5E, 21 Dec noon (11:40 UTC): elevation about 90 - 52 - 23.44 = 14.6
	az, el = sun_position(dt.datetime(2025, 12, 21, 11, 41, tzinfo=U).timestamp(), 52.0, 5.0)
	ok &= abs(el - 14.6) < 0.3 and abs(az - 180) < 1.5
	print("52N 5E winter solstice noon: az %.2f el %.2f" % (az, el))
	# sunrise in the morning in the east, sunset in the west
	az, el = sun_position(dt.datetime(2026, 6, 21, 4, 0, tzinfo=U).timestamp(), 52.0, 5.0)
	ok &= 40 < az < 70 and el > 0
	az2, el2 = sun_position(dt.datetime(2026, 6, 21, 19, 30, tzinfo=U).timestamp(), 52.0, 5.0)
	ok &= 290 < az2 < 320 and el2 > 0
	print("summer 04:00 UTC az %.1f el %.1f, 19:30 UTC az %.1f el %.1f" % (az, el, az2, el2))
	ok &= cell(123.4, 1.0) == (120, 0) and cell(123.4, 7) == (120, 5) and cell(10, 61) == (10, 60) and cell(0, -1) is None
	# yields: two aspects of one device, a negative quarter left out
	data = {'aspects': [{'aspect_id': '5', 'device_name': 'SB15 Left (old)', 'quantity': 'solar energy'},
			{'aspect_id': '68', 'device_name': 'SB15 Left', 'quantity': 'solar energy'}],
		'energy': [{'aspect_id': '5', 'quarter': '100', 'vmax': '1000'}, {'aspect_id': '5', 'quarter': '101', 'vmax': '1250'},
			{'aspect_id': '68', 'quarter': '200', 'vmax': '5000'}, {'aspect_id': '68', 'quarter': '201', 'vmax': '5100'}],
		'prices': [{'epex_start': str(201*900), 'sell': '-100'}, {'epex_start': str(202*900), 'sell': '5'}]}
	y = yields(data)
	ok &= y == {'SB15 Left': {101: 250, 201: 100}}
	ok &= negative_quarters(data) == {201}
	# the map: a device with b 3 and d 1.5 everywhere, clipped at 2000
	t0 = int(dt.datetime(2026, 4, 1, tzinfo=U).timestamp())
	w, yd = {}, {}
	for k in range(30*96):
		q = t0//900 + k
		s = q*900
		h = s//3600	# the archive is per hour
		dni = 600*abs(math.sin(h*0.37)); dhi = 100 + 80*abs(math.cos(h*0.11))
		w[(h + 1)*3600] = (0, dni, dhi, 10)
		hw = w[(s//3600 + 1)*3600]
		yd[q] = min(2000, 3*hw[1] + 1.5*hw[2])/4
	ok &= rated('SB15 Left') == 1500 and rated('SB4.0') == 4000 and rated('SB40') == 4000 and rated('Grid') is None
	m, rows = fit_map({'X': yd}, w, 52.0, 5.0, set())
	cs = [c for c in m['X']['n']]
	ok &= m['X']['pmax'] == 2000 and cs and all(abs(m['X']['cells'][c][0] - 3) < 1e-6 and
		abs(m['X']['cells'][c][1] - 1.5) < 1e-6 for c in cs)
	ok &= len(m['X']['cells']) == len(all_cells())
	ch = check(m, rows)['X']
	ok &= ch[0] < 1e-6 and ch[3] > 0.999999
	print("map: %d cells fitted, pmax %d, rms %.2g W" % (len(cs), m['X']['pmax'], ch[0]))
	print("SELFTEST", "OK" if ok else "FAILED")
	return 0 if ok else 1


def main():
	ap = argparse.ArgumentParser(description="the yield per part of the sky")
	ap.add_argument('export', nargs='?')
	ap.add_argument('--lat', type=float)
	ap.add_argument('--lon', type=float)
	ap.add_argument('--pct', type=float, default=95)
	ap.add_argument('--out', help="the map as TSV (device, azimuth, elevation, n, median W, pct W)")
	ap.add_argument('--weather', help="the archive of Open-Meteo at the place (hourly, json[.gz]) for --map")
	ap.add_argument('--rated', action='append', default=[], metavar='DEVICE=W',
		help="the AC maximum of an inverter (default from its name: SB15 1500, SB40 4000)")
	ap.add_argument('--map', help="the map for domoctopus (json): per device and cell b and d of "
		"P = min(pmax, b DNI + d DHI)")
	ap.add_argument('--selftest', action='store_true')
	a = ap.parse_args()
	if a.selftest: sys.exit(selftest())
	if not a.export or a.lat is None or a.lon is None: ap.error("the export, --lat and --lon are needed")
	data = load(a.export)
	y = yields(data)
	filled = fill_left(y)
	neg = negative_quarters(data)
	m = sky_map(y, a.lat, a.lon, neg, a.pct)
	for d in sorted(y):
		print("%-11s %6d quarters, %8.0f kWh%s" % (d, len(y[d]), sum(y[d].values())/1000,
			" (%d quarters from SB15 Right)" % len(filled) if d == 'SB15 Left' else ""))
	print("negative sell price: %d quarters left out" % len(neg))
	if a.map:
		if not a.weather: ap.error("--map needs --weather")
		ratings = {k: float(v) for k, v in (r.split('=', 1) for r in a.rated)}
		mp, rows = fit_map(y, weather(a.weather), a.lat, a.lon, neg, ratings=ratings)
		for dev, (qr, mean, dr, r2, nd) in sorted(check(mp, rows).items()):
			print("%-11s pmax %4d W, %3d cells fitted: per quarter rms %.0f W; per day (%d days, mean "
				"%.1f kWh) rms %.2f kWh, R2 %.3f" % (dev, mp[dev]['pmax'], len(mp[dev]['n']), qr, nd, mean, dr, r2))
		write_map(a.map, mp)
	if a.out:
		with open(a.out, 'w') as f:
			f.write("device\taz\tel\tn\tmedian_w\tp%g_w\n" % a.pct)
			for d in sorted(m):
				for (az, el), (n, med, hi) in sorted(m[d].items()):
					f.write("%s\t%d\t%d\t%d\t%.0f\t%.0f\n" % (d, az, el, n, med, hi))


if __name__ == '__main__':
	main()
