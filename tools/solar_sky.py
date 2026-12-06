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
#   tools/solar_sky.py --lat 52.0 --lon 5.0 solar_export_<..>.tar.gz --weather archive.json.gz \
#           --model solar_model.json [--same-face A,B] [--opposite A,B] [--check]
#   tools/solar_sky.py --selftest
#
# --model (numpy and scipy) fits the model of domoctopus (sky.c, README:
# the orientation, the inverter, the panels, the skyline and a chimney)
# per inverter on a year of quarters and the weather archive.
#
# The position of the sun: the NOAA solar position algorithm (the
# equations of the NOAA solar calculator, after Meeus; about 0.01 degree,
# with refraction), at the middle of every quarter, in UTC (so no trouble
# with summer time). The yield per quarter: the counters (Wh) of every
# inverter, the last reading of a quarter minus that of the quarter
# before (both there); the old and new aspect of a device are one series
# ("SB15 Left (old)" is SB15 Left). Out: quarters with a negative sell
# price (the inverters were curtailed or off).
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


# ---------------------------------------------------------------- the model

def weather(path):
	"""the archive of Open-Meteo (hourly, the radiation the average of the
	preceding hour): {end of the hour: (GHI, DNI, DHI, T, cloud cover or None)}"""
	import json
	with (gzip.open(path) if path.endswith('.gz') else open(path, 'rb')) as f:
		h = json.load(f)['hourly']
	cc = h.get('cloud_cover') or [None]*len(h['time'])
	return {t: (g, dn, df, T, c) for t, g, dn, df, T, c in zip(h['time'], h['shortwave_radiation'],
		h['direct_normal_irradiance'], h['diffuse_radiation'], h['temperature_2m'], cc)
		if None not in (g, dn, df, T)}


def rated(name):
	"""the AC maximum (W) of an SMA Sunny Boy from its name: SB40 / SB4.0
	4000, SB15 / SB1.5 1500; None: not known"""
	import re
	m = re.match(r'SB\s*(\d)\.?(\d)', name)
	return (int(m.group(1))*1000 + int(m.group(2))*100) if m else None


# the efficiency of the datasheets (max, European weighted) per rated AC
# power: SB4.0-1AV-41 and SB1.5-1VL-40
EFFICIENCY = {4000: (0.970, 0.965), 1500: (0.972, 0.961)}
EFF_DEFAULT = (0.970, 0.963)
EU_WEIGHTS = [(0.05, .03), (0.10, .06), (0.20, .13), (0.30, .10), (0.50, .48), (1.0, .20)]

# the fixed parts of the model (as in sky.h)
IAM_B0, DIFF_IAM, ALBEDO, NOCT_K, TAU_H = 0.05, 0.95, 0.2, 25/800, 0.03
GT = -0.0037			# 1/K, the temperature coefficient of the panels
SKY_STEP, SKY_BINS, H_MAX = 2.5, 144, 45


def inverter_loss(etamax, etaeu, peak=0.4):
	"""the loss model of an inverter, loss = pn (l0 + l1 p + l2 p^2) with
	p = AC/pn, from the efficiency of the datasheet: the peak (etamax) at
	peak of the rated power and the European weighted efficiency; when
	that needs l1 < 0: l1 0 and the peak where it fits (the higher one)"""
	import numpy as np
	from scipy.optimize import fsolve
	def eta(p, l0, l1, l2): return p/(p + l0 + l1*p + l2*p*p)
	def f(x):
		l0, l1 = x
		l2 = l0/peak**2
		return [1/(1 + l1 + 2*math.sqrt(max(l0*l2, 0))) - etamax, sum(w*eta(p, l0, l1, l2) for p, w in EU_WEIGHTS) - etaeu]
	l0, l1 = fsolve(f, [0.005, 0.01])
	if l1 >= 0: return (float(l0), float(l1), float(l0/peak**2))
	c = ((1/etamax - 1)/2)**2		# l0 l2 with l1 0
	best = None
	for pk in np.linspace(0.05, 2, 4000):
		l0 = pk*math.sqrt(c)
		e = sum(w*eta(p, l0, 0, c/l0) for p, w in EU_WEIGHTS)
		if abs(e - etaeu) < 2e-4 and (best is None or pk > best[0]): best = (pk, l0)
	if best is None: raise ValueError("no loss model for %.3f / %.3f" % (etamax, etaeu))
	return (float(best[1]), 0.0, float(c/best[1]))


class Dev:
	"""an inverter and its panels"""
	def __init__(self, name, pmax, loss):
		self.name, self.pmax, self.pn = name, pmax, pmax
		self.l0, self.l1, self.l2 = loss
		self.k, self.tilt, self.azimuth, self.diffuse = 1.0, 30.0, 180.0, 1.0
		self.sky = [0.0]*SKY_BINS
		self.ob = []

	def ac(self, pdc):
		import numpy as np
		x = np.asarray(pdc)/self.pn
		disc = (1 + self.l1)**2 - 4*self.l2*(self.l0 - x)
		p = (-(1 + self.l1) + np.sqrt(np.maximum(disc, 0)))/(2*self.l2)
		return np.clip(p, 0, None)*self.pn*(x > self.l0)

	def dc(self, pac):
		import numpy as np
		p = np.asarray(pac)/self.pn
		return self.pn*(p + self.l0 + self.l1*p + self.l2*p*p)*(p > 0)


def poa(R, tilt, azimuth):
	"""the beam (without shade) and the diffuse light + ground on the panels"""
	import numpy as np
	el, az = np.radians(R['el']), np.radians(R['az'])
	b, g = math.radians(tilt), math.radians(azimuth)
	cosi = np.sin(el)*math.cos(b) + np.cos(el)*math.sin(b)*np.cos(az - g)
	iam = np.where(cosi > 0.05, 1 - IAM_B0*(1/np.maximum(cosi, 0.05) - 1), 0)
	beam = R['dni']*np.maximum(cosi, 0)*np.clip(iam, 0, 1)
	diff = R['dhi']*(1 + math.cos(b))/2*DIFF_IAM + R['ghi']*ALBEDO*(1 - math.cos(b))/2
	return beam, diff


def shade(R, d, skyline=True):
	import numpy as np
	s = np.ones(len(R['az']))
	if skyline:
		h = np.array(d.sky)[(np.floor(R['az']/SKY_STEP).astype(int))%SKY_BINS]
		s = np.where(R['el'] < h, TAU_H, 1.0)
	for a1, a2, el, tau in d.ob:
		s = s*np.where((R['az'] >= a1) & (R['az'] <= a2) & (R['el'] <= el), tau, 1)
	return s


def model_ac(R, d, k=None, tilt=None, azimuth=None, diffuse=None, sh=None):
	import numpy as np
	beam, diff = poa(R, d.tilt if tilt is None else tilt, d.azimuth if azimuth is None else azimuth)
	g = beam*(shade(R, d) if sh is None else sh) + (d.diffuse if diffuse is None else diffuse)*diff
	pdc = (d.k if k is None else k)*g*(1 + GT*(R['t'] + NOCT_K*g - 25))
	return np.minimum(d.ac(pdc), d.pmax)


def through(R, d):
	"""per quarter the part of the beam that got through (without the
	skyline, the obstacles divided out), and the beam on the panels"""
	import numpy as np
	beam, diff = poa(R, d.tilt, d.azimuth)
	ob = shade(R, d, skyline=False)
	pdc = d.dc(R['p'])
	a = d.k*GT*NOCT_K; b = d.k*(1 + GT*(R['t'] - 25))
	g = (-b + np.sqrt(np.maximum(b*b + 4*a*pdc, 0)))/(2*a)
	return (g - d.diffuse*diff)/np.maximum(beam*ob, 1e-9), beam*ob


def model_rows(yd, w, lat, lon, neg, pos):
	"""the quarters of a device with the weather of their hour, as arrays"""
	import numpy as np
	cols = {c: [] for c in ('q', 'p', 'az', 'el', 'ghi', 'dni', 'dhi', 't', 'clear')}
	for q, wh in sorted(yd.items()):
		if q in neg: continue
		s = q*900
		hw = w.get((s//3600 + 1)*3600)
		if hw is None: continue
		if q not in pos: pos[q] = sun_position(s + 450, lat, lon)
		az, el = pos[q]
		if el <= 0: continue
		g, dn, df, T, cc = hw
		cols['q'].append(q); cols['p'].append(wh*4); cols['az'].append(az); cols['el'].append(el)
		cols['ghi'].append(g); cols['dni'].append(dn); cols['dhi'].append(df); cols['t'].append(T)
		cols['clear'].append(cc <= 25 if cc is not None else df <= 0.3*max(g, 1))
	return {c: np.array(v, dtype=float if c != 'clear' else bool) for c, v in cols.items()}


def subset(R, m):
	return {c: v[m] for c, v in R.items()}


def fit_orientation(R, devs, faces, azs, keep=None):
	"""k per device, tilt per face, azimuth per group of faces (offsets of
	180: the other side of the roof) on the clear quarters that are not
	clipped (and in keep)"""
	import numpy as np
	from scipy.optimize import least_squares
	names = list(devs)
	nf, na = max(faces.values()) + 1, max(g for g, o in azs.values()) + 1
	sel = {n: R[n]['clear'] & (R[n]['dni'] >= 250) & (R[n]['el'] >= 8) & (R[n]['p'] > 0) &
		(R[n]['p'] < 0.97*devs[n].pmax) & (keep[n] if keep else True) for n in names}
	def unpack(x, n):
		f = faces[n]; g, off = azs[f]
		return x[names.index(n)], x[len(names) + f], (x[len(names) + nf + g] + off)%360
	def res(x):
		out = []
		for n in names:
			k, t, a = unpack(x, n)
			S = subset(R[n], sel[n])
			out.append((model_ac(S, devs[n], k, t, a, 1.0, sh=np.ones(len(S['p']))) - S['p'])/devs[n].pmax)
		return np.concatenate(out)
	lo = [0.05]*len(names) + [0]*nf + [-360]*na
	hi = [30]*len(names) + [90]*nf + [720]*na
	best = None
	import itertools
	for t0 in (15, 35, 55, 75):
		for a0 in (90, 135, 180, 225, 270):
			x0 = [2*devs[n].pmax/1000 for n in names] + [t0]*nf + [a0]*na
			r = least_squares(res, x0, bounds=(lo, hi), loss='soft_l1', f_scale=0.05)
			if best is None or r.cost < best.cost: best = r
	for n in names:
		k, t, a = unpack(best.x, n)
		devs[n].k, devs[n].tilt, devs[n].azimuth = float(k), float(t), float(a)
	return sel


SKY_MID = 0.3

def sky_cost(s, blocked):
	"""how wrong the skyline is for a quarter with s of the beam through:
	0 to 1, about SKY_MID the border (half through, a chimney, is not
	behind the skyline); as sky_cost() in sky.c"""
	import numpy as np
	return np.where(blocked, np.clip((s - TAU_H)/(SKY_MID - TAU_H), 0, 1), np.clip((1 - s)/(1 - SKY_MID), 0, 1))


def skyline_dp(az, el, sv, base, lam=0.15):
	"""the skyline: per bin the elevation below which the beam is blocked;
	a jump between bins costs lam per degree, exactly by dynamic
	programming over the bins (0 where there is no data)"""
	import numpy as np
	hs = np.arange(0, H_MAX + 0.5, 0.5)
	C = np.zeros((SKY_BINS, len(hs)))
	b = (np.floor(az/SKY_STEP).astype(int))%SKY_BINS
	for i in range(SKY_BINS):
		m = b == i
		if not m.any(): continue
		blocked = el[m][:, None] < hs[None, :]
		C[i] = np.sum(sky_cost(sv[m][:, None]/np.maximum(base[m][:, None], 0.05), blocked), axis=0) + 0.01*hs
	D = np.abs(hs[:, None] - hs[None, :])*lam
	cost = C[0].copy(); back = []
	for i in range(1, SKY_BINS):
		t = cost[:, None] + D
		back.append(np.argmin(t, axis=0)); cost = t[back[-1], np.arange(len(hs))] + C[i]
	j = int(np.argmin(cost)); path = [j]
	for bk in reversed(back): j = int(bk[j]); path.append(j)
	return [float(hs[j]) for j in reversed(path)]


def obstacle_fit(az, el, sv, base):
	"""one partial obstacle (a chimney): azimuth a1-a2 (at most 90
	degrees), below el, tau of the beam through; None: none worth it"""
	import numpy as np
	c0 = np.sum(np.abs(sv - base))
	hs = np.arange(5, H_MAX + 1, 1.0)
	below = el[None, :] <= hs[:, None]			# h x quarters
	best = None
	for a1 in np.arange(np.floor(az.min()/2.5)*2.5, az.max(), 2.5):
		for a2 in np.arange(a1 + 5, min(a1 + 90, az.max() + 2.5) + 0.1, 2.5):
			inaz = (az >= a1) & (az <= a2)
			if inaz.sum() < 15: continue
			inside = below & inaz[None, :]
			n = np.sum(inside & (base > 0.5)[None, :], axis=1)
			ok = n >= 15
			if not ok.any(): continue
			tau = np.clip(np.nanmedian(np.where(inside & (base > 0.5)[None, :], sv[None, :], np.nan)[ok], axis=1), 0, 1)
			cost = np.sum(np.abs(sv[None, :] - base[None, :]*np.where(inside[ok], tau[:, None], 1)), axis=1)
			i = int(np.argmin(cost))
			if best is None or cost[i] < best[0]: best = (float(cost[i]), float(a1), float(a2), float(hs[ok][i]), float(tau[i]))
	if best is None or c0 - best[0] < 0.03*c0 or best[4] > 0.85: return None
	return best[1:]


def fit_shade(R, d):
	"""the skyline and at most one partial obstacle of a device, from the
	clear quarters"""
	import numpy as np
	d.sky, d.ob = [0.0]*SKY_BINS, []
	s, beam = through(R, d)
	ok = (R['dni'] >= 150) & R['clear'] & (R['p'] < 0.97*d.pmax) & (beam > 50)
	az, el, sv = R['az'][ok], R['el'][ok], np.clip(s[ok], -0.2, 1.5)
	if len(sv) < 50: return
	sky = skyline_dp(az, el, sv, np.ones(len(sv)))
	for it in range(2):
		d.sky, d.ob = sky, []
		sk = shade(subset(R, ok), d)
		o = obstacle_fit(az, el, sv, sk)
		d.ob = [o] if o else []
		ob = shade(subset(R, ok), d, skyline=False)
		sky = skyline_dp(az, el, sv, ob)
	d.sky = sky


def calibrate(R, d):
	"""k and the diffuse factor for a forecast: least squares on every
	quarter that is not clipped (the clouds of the hour of the archive and
	of the quarter differ); orientation and shade stay"""
	from scipy.optimize import least_squares
	m = R['p'] < 0.97*d.pmax
	S = subset(R, m)
	r = least_squares(lambda x: model_ac(S, d, x[0], diffuse=x[1]) - S['p'], [d.k, d.diffuse],
		bounds=([0.05, 0.1], [30, 3.0]))
	d.k, d.diffuse = float(r.x[0]), float(r.x[1])


def groups(names, same_face, opposite):
	"""faces (same tilt and azimuth) and azimuth groups with offsets"""
	face = {n: i for i, n in enumerate(names)}
	def merge(a, b):
		fa, fb = face[a], face[b]
		for n in names:
			if face[n] == fb: face[n] = fa
	for g in same_face:
		for n in g[1:]: merge(g[0], n)
	ids = sorted(set(face.values()))
	face = {n: ids.index(f) for n, f in face.items()}
	azs = {f: (f, 0.0) for f in range(len(ids))}	# face: (group, offset)
	for a, b in opposite:
		fa, fb = face[a], face[b]
		ga, oa = azs[fa]; gb, ob = azs[fb]
		for f, (g, o) in list(azs.items()):
			if g == gb: azs[f] = (ga, (oa + 180 - ob + o)%360)
	gids = sorted(set(g for g, o in azs.values()))
	return face, {f: (gids.index(g), o) for f, (g, o) in azs.items()}


def fit_model(R, devs, same_face=(), opposite=(), log=print):
	"""the whole model: orientation (unshaded clear quarters), skyline
	and obstacle, then k and diffuse for a forecast"""
	import numpy as np
	names = list(devs)
	faces, azs = groups(names, same_face, opposite)
	keep = None
	for it in range(4):
		sel = fit_orientation(R, devs, faces, azs, keep)
		keep = {}
		for n in names:
			s, beam = through(R[n], devs[n])
			keep[n] = s >= 0.8	# not shaded (or a cloud the archive missed)
		log("  orientation %d: " % (it + 1) + ", ".join("%s tilt %.1f facing %.1f (%d quarters)" % (n,
			devs[n].tilt, devs[n].azimuth, (sel[n] & keep[n]).sum()) for n in names))
	for n in names:
		fit_shade(R[n], devs[n])
		calibrate(R[n], devs[n])


def model_json(devs):
	return {'version': 2,
		'model': 'per inverter: P = min(pmax, inverter(k G (1 + gt (T_air + %g G - 25)))), G the light on '
			'the panels (beam x shade + diffuse x (DHI, ground)); the beam below the skyline x %g' % (NOCT_K, TAU_H),
		'devices': {n: {'pmax': d.pmax, 'inverter': [d.pn, round(d.l0, 6), round(d.l1, 6), round(d.l2, 6)],
			'k': round(d.k, 4), 'tilt': round(d.tilt, 2), 'azimuth': round(d.azimuth, 2),
			'diffuse': round(d.diffuse, 4), 'gt': GT, 'skyline_step': SKY_STEP,
			'skyline': [round(h, 1) for h in d.sky], 'obstacles': [[round(v, 3) for v in o] for o in d.ob]}
			for n, d in devs.items()}}


def model_check(R, devs, same_face, opposite):
	"""fit on even weeks, check on odd ones and back: the error per quarter
	and per day of every device"""
	import numpy as np, copy
	pred = {n: np.zeros(len(R[n]['p'])) for n in devs}
	for f in (0, 1):
		tr = {n: (R[n]['q']*900//(7*86400)).astype(int)%2 != f for n in devs}
		dv = copy.deepcopy(devs)
		fit_model({n: subset(R[n], tr[n]) for n in devs}, dv, same_face, opposite, log=lambda s: None)
		for n in devs:
			te = ~tr[n]
			pred[n][te] = model_ac(subset(R[n], te), dv[n])
	out = {}
	for n in devs:
		p, a = pred[n], R[n]['p']
		days = (R[n]['q']*900//86400).astype(int)
		ud, ix = np.unique(days, return_inverse=True)
		da, dp = np.bincount(ix, a/4000), np.bincount(ix, p/4000)
		out[n] = (float(np.sqrt(np.mean((p - a)**2))), float(np.sqrt(np.mean((dp - da)**2))),
			float(1 - np.sum((dp - da)**2)/np.sum((da - da.mean())**2)), float((dp.sum() - da.sum())/da.sum()*100))
	return out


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
	ok &= rated('SB15 Left') == 1500 and rated('SB4.0') == 4000 and rated('SB40') == 4000 and rated('Grid') is None
	# the inverters of the datasheets: the peak and the European efficiency
	for pn, (emax, eeu) in EFFICIENCY.items():
		l0, l1, l2 = inverter_loss(emax, eeu)
		eta = lambda p: p/(p + l0 + l1*p + l2*p*p)
		peak = math.sqrt(l0/l2)
		ok &= abs(eta(peak) - emax) < 2e-4 and abs(sum(w*eta(p) for p, w in EU_WEIGHTS) - eeu) < 3e-4 and l1 >= 0
		print("inverter %d W: l0 %.4f l1 %.4f l2 %.4f, peak %.2f, 5%% %.3f" % (pn, l0, l1, l2, peak, eta(0.05)))
	d = Dev('X', 4000, inverter_loss(0.970, 0.965))
	ok &= abs(float(d.dc(d.ac(2000.0))) - 2000) < 1e-6
	# the model: two devices on the two sides of a roof (35 degrees, facing
	# 200 and 20), a skyline of 15 degrees at 240-270 for A, a chimney at
	# 120-140 below 30 (half through) for A; a year of hours, every third
	# day grey; the fit finds them back
	import numpy as np
	t0 = int(dt.datetime(2025, 10, 1, tzinfo=U).timestamp())
	w, ya, yb = {}, {}, {}
	A = Dev('A', 4000, inverter_loss(0.970, 0.965)); A.k, A.tilt, A.azimuth, A.diffuse = 4.5, 35, 200, 0.9
	A.sky = [15.0 if 240 <= i*SKY_STEP < 270 else 0.0 for i in range(SKY_BINS)]
	A.ob = [(120.0, 140.0, 30.0, 0.5)]
	B = Dev('B', 1500, inverter_loss(0.972, 0.961)); B.k, B.tilt, B.azimuth, B.diffuse = 1.8, 35, 20, 0.95
	for h in range(t0//3600, t0//3600 + 365*24):
		az, el = sun_position(h*3600 + 1800, 52.0, 5.0)
		day = (h - t0//3600)//24
		grey = day%3 == 2
		dni = 0 if el <= 0 or grey else 850*math.sin(math.radians(max(el, 0)))**0.25
		dhi = 0 if el <= 0 else (150 if grey else 60 + 40*math.sin(math.radians(max(el, 0))))
		ghi = dni*max(0, math.sin(math.radians(el))) + dhi
		w[(h + 1)*3600] = (ghi, dni, dhi, 10 + 8*math.sin(2*math.pi*(day - 100)/365), 90 if grey else 5)
	pos = {}
	for dv, y in ((A, ya), (B, yb)):
		qs = [q for q in range(t0//900, t0//900 + 365*96)]
		R = model_rows({q: 1 for q in qs}, w, 52.0, 5.0, set(), pos)
		p = model_ac(R, dv)
		for q, v in zip(R['q'], p): y[int(q)] = float(v)/4
	R = {'A': model_rows(ya, w, 52.0, 5.0, set(), pos), 'B': model_rows(yb, w, 52.0, 5.0, set(), pos)}
	fit = {'A': Dev('A', 4000, A.ac and (A.l0, A.l1, A.l2)), 'B': Dev('B', 1500, (B.l0, B.l1, B.l2))}
	fit_model(R, fit, opposite=[('A', 'B')], log=lambda s: None)
	fa, fb = fit['A'], fit['B']
	print("fit: A tilt %.2f facing %.2f k %.3f diffuse %.3f, B tilt %.2f facing %.2f k %.3f" % (
		fa.tilt, fa.azimuth, fa.k, fa.diffuse, fb.tilt, fb.azimuth, fb.k))
	ok &= abs(fa.tilt - 35) < 1 and abs(fa.azimuth - 200) < 1 and abs((fb.azimuth - fa.azimuth)%360 - 180) < 1e-6
	ok &= abs(fa.k - 4.5) < 0.1 and abs(fb.k - 1.8) < 0.05 and abs(fb.tilt - 35) < 1
	sky = [h for i, h in enumerate(fa.sky) if 245 <= i*SKY_STEP < 265]
	print("skyline of A at 245-265: %s; obstacles %s" % (sky, fa.ob))
	ok &= all(abs(h - 15) <= 1.5 for h in sky) and max(fa.sky[:int(230/SKY_STEP)] + fa.sky[int(280/SKY_STEP):]) <= 2
	ok &= len(fa.ob) == 1 and abs(fa.ob[0][0] - 120) <= 5 and abs(fa.ob[0][1] - 140) <= 5 and abs(fa.ob[0][3] - 0.5) < 0.1
	ok &= max(fb.sky) <= 2 and not fb.ob
	j = model_json(fit)
	ok &= j['version'] == 2 and len(j['devices']['A']['skyline']) == SKY_BINS
	print("SELFTEST", "OK" if ok else "FAILED")
	return 0 if ok else 1


def main():
	ap = argparse.ArgumentParser(description="the yield per part of the sky, and the model of the panels")
	ap.add_argument('export', nargs='?')
	ap.add_argument('--lat', type=float)
	ap.add_argument('--lon', type=float)
	ap.add_argument('--pct', type=float, default=95)
	ap.add_argument('--out', help="the yield per cell of the sky as TSV (device, azimuth, elevation, n, median W, pct W)")
	ap.add_argument('--weather', help="the archive of Open-Meteo at the place (hourly, json[.gz]) for --model")
	ap.add_argument('--rated', action='append', default=[], metavar='DEVICE=W',
		help="the AC maximum of an inverter (default from its name: SB15 1500, SB40 4000)")
	ap.add_argument('--efficiency', action='append', default=[], metavar='DEVICE=MAX,EU',
		help="the efficiency of the datasheet in %% (default SB4.0 97.0,96.5, SB1.5 97.2,96.1)")
	ap.add_argument('--same-face', action='append', default=[], metavar='DEV1,DEV2',
		help="these inverters have panels on one roof face: the same tilt and azimuth")
	ap.add_argument('--opposite', action='append', default=[], metavar='DEV1,DEV2',
		help="the panels of these face 180 degrees apart (the two sides of a roof)")
	ap.add_argument('--model', help="the model for domoctopus (json, version 2): per inverter the panels, "
		"the inverter and the shade (skyline, obstacles)")
	ap.add_argument('--check', action='store_true', help="with --model: fit on even weeks, check on odd ones")
	ap.add_argument('--selftest', action='store_true')
	a = ap.parse_args()
	if a.selftest: sys.exit(selftest())
	if not a.export or a.lat is None or a.lon is None: ap.error("the export, --lat and --lon are needed")
	data = load(a.export)
	y = yields(data)
	neg = negative_quarters(data)
	for d in sorted(y):
		print("%-11s %6d quarters, %8.0f kWh" % (d, len(y[d]), sum(y[d].values())/1000))
	print("negative sell price: %d quarters left out" % len(neg))
	if a.model:
		import json
		if not a.weather: ap.error("--model needs --weather")
		ratings = {k: float(v) for k, v in (r.split('=', 1) for r in a.rated)}
		eff = {k: tuple(float(x)/100 for x in v.split(',')) for k, v in (r.split('=', 1) for r in a.efficiency)}
		same = [tuple(x.strip() for x in g.split(',')) for g in a.same_face]
		opp = [tuple(x.strip() for x in g.split(',')) for g in a.opposite]
		for g in same + opp:
			for n in g:
				if n not in y: ap.error("no device %s (%s)" % (n, ", ".join(sorted(y))))
		w = weather(a.weather)
		pos = {}
		devs, R = {}, {}
		for n in sorted(y):
			pmax = ratings.get(n) or rated(n)
			if not pmax: ap.error("the AC maximum of %s: --rated" % n)
			emax, eeu = eff.get(n) or EFFICIENCY.get(int(pmax), EFF_DEFAULT)
			devs[n] = Dev(n, pmax, inverter_loss(emax, eeu))
			R[n] = model_rows(y[n], w, a.lat, a.lon, neg, pos)
		fit_model(R, devs, same, opp)
		for n, d in devs.items():
			runs = []
			for i, h in enumerate(d.sky):
				if runs and runs[-1][2] == h: runs[-1][1] = (i + 1)*SKY_STEP
				else: runs.append([i*SKY_STEP, (i + 1)*SKY_STEP, h])
			print("%s: %.2f kWp(ish), tilt %.1f, facing %.1f, diffuse %.2f; skyline %s%s" % (n, d.k, d.tilt, d.azimuth,
				d.diffuse, ", ".join("%g-%g: %g" % tuple(r) for r in runs if r[2] > 0) or "none",
				"".join("; obstacle azimuth %g-%g below %g: %.0f%% through" % (o[0], o[1], o[2], o[3]*100) for o in d.ob)))
		if a.check:
			for n, (qr, dr, r2, bias) in sorted(model_check(R, devs, same, opp).items()):
				print("%-11s check (even/odd weeks): per quarter rms %.0f W; per day rms %.2f kWh, R2 %.3f, bias %+.1f%%" % (
					n, qr, dr, r2, bias))
		with open(a.model, 'w') as f: json.dump(model_json(devs), f)
	if a.out:
		m = sky_map(y, a.lat, a.lon, neg, a.pct)
		with open(a.out, 'w') as f:
			f.write("device\taz\tel\tn\tmedian_w\tp%g_w\n" % a.pct)
			for d in sorted(m):
				for (az, el), (n, med, hi) in sorted(m[d].items()):
					f.write("%s\t%d\t%d\t%d\t%.0f\t%.0f\n" % (d, az, el, n, med, hi))


if __name__ == '__main__':
	main()
