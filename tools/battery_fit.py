#!/usr/bin/env python3
# battery_fit.py - the losses of the battery cluster versus power, from
# the export of tools/battery_export.sh, for day_planner.loss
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
#   tools/battery_fit.py battery_export_<date>_<random>.tar.gz (or the
#                        unpacked directory)
#   tools/battery_fit.py --selftest
#
# The DC side: batstats (voltage x current at the terminals of the
# battery, current > 0: discharging), the AC side: the battery power total
# of the battery inverter (> 0: to the AC side), both per minute; only
# steady minutes (current and power hardly change). The loss per
# direction against the AC power P (kW):
#
#   loss(P) = c0 + c1 P + c2 P^2     (W, W/kW, W/kW^2)
#
# charging: AC in - DC stored, discharging: DC taken - AC out; with the
# loss in the cells, I^2 R (R from batconsts: r0 + r1 + a third of r2,
# at the nominal voltage), on top of what the inverters lose; c0 without
# the idle draw of the inverters (in the standby of the day planner). The
# output: day_planner.loss for the configuration, and a table.
#
# Needs numpy (no pandas).

import argparse, gzip, io, os, sys, tarfile
import numpy as np

V_NOM = 52.0		# V, for I^2 R
STEADY_I = 0.08		# relative change of the current within a minute
STEADY_P = 0.08		# and of the AC power


def read_tsv(f):
	lines = f.read().decode().splitlines()
	head = lines[0].split('\t')
	rows = [l.split('\t') for l in lines[1:] if l]
	return head, rows


def load(path):
	"""{name: (head, rows)} from the tar.gz or the directory"""
	out = {}
	if os.path.isdir(path):
		for n in os.listdir(path):
			if n.endswith('.tsv.gz'):
				with gzip.open(os.path.join(path, n)) as f:
					out[n[:-7]] = read_tsv(f)
		return out
	with tarfile.open(path) as t:
		for m in t.getmembers():
			n = os.path.basename(m.name)
			if m.isfile() and n.endswith('.tsv.gz'):
				out[n[:-7]] = read_tsv(gzip.GzipFile(fileobj=io.BytesIO(t.extractfile(m).read())))
	return out


def col(tab, name, conv=float):
	head, rows = tab
	i = head.index(name)
	return np.array([conv(r[i]) if r[i] not in ('NULL', '') else np.nan for r in rows])


def per_minute(data):
	"""the steady minutes: arrays pdc (W, + discharging), pac (W, + to AC), temp"""
	bs = data['batstats']
	ts = col(bs, 'batstat_timestamp'); v = col(bs, 'batstat_voltage'); i = col(bs, 'batstat_current')
	ok = v > 40
	ts, v, i = ts[ok], v[ok], i[ok]
	mi = (ts//60).astype(np.int64)
	dc = {}
	for m, vv, ii in zip(mi, v, i):
		dc.setdefault(m, []).append((vv*ii, ii))

	asp = data['aspects']
	ids = dict(zip(col(asp, 'quantity', str), col(asp, 'aspect_id', int)))
	exps = dict(zip(col(asp, 'aspect_id', int), col(asp, 'aspect_exponent', int)))
	va = data['values']
	a = col(va, 'aspect_id', int); mm = col(va, 'minute', int)
	vmin = col(va, 'vmin'); vavg = col(va, 'vavg'); vmax = col(va, 'vmax')
	ac, tmp = {}, {}
	pid, tid = ids.get('battery power total'), ids.get('battery temperature')
	for k in range(len(a)):
		if a[k] == pid: ac[mm[k]] = (vavg[k], vmin[k], vmax[k])
		elif a[k] == tid: tmp[mm[k]] = vavg[k]/10**exps[tid]

	P, A, T = [], [], []
	for m, s in dc.items():
		if m not in ac or len(s) < 4: continue
		p = np.array([x[0] for x in s]); cur = np.array([x[1] for x in s])
		pa, pamin, pamax = ac[m]
		if np.ptp(cur) > STEADY_I*abs(cur.mean()) + 3: continue
		if pamax - pamin > STEADY_P*abs(pa) + 150: continue
		P.append(p.mean()); A.append(pa); T.append(tmp.get(m, np.nan))
	return np.array(P), np.array(A), np.array(T)


def idle_draw(P, A):
	k = np.abs(A) < 30
	return float(np.median(P[k])) if k.sum() > 20 else 0.0


def resistance(data):
	c = dict(zip(col(data['batconsts'], 'batconst_name', str), col(data['batconsts'], 'batconst_value')))
	return c.get('r0', 0.0025) + c.get('r1', 0.0) + c.get('r2', 0.0)/3


def fit(P, A, R, idle):
	"""(charge, discharge) coefficients (W, W/kW, W/kW^2) against the AC power"""
	out = {}
	for name, sgn in (('charge', -1), ('discharge', 1)):
		k = sgn*P > 300
		pdc = sgn*P[k]; pac = sgn*A[k]
		cells = (pdc/V_NOM)**2*R		# W, I^2 R in the cells
		loss = (pac - pdc + cells) if sgn == -1 else (pdc + cells - pac)
		x = pac/1000
		X = np.c_[np.ones_like(x), x, x*x]
		# least squares with c >= 0 (few points at low power: keep it physical)
		c = np.linalg.lstsq(X, loss, rcond=None)[0]
		for j in range(3):
			if c[j] < 0:
				keep = [m for m in range(3) if m != j]
				c = np.zeros(3)
				c[keep] = np.linalg.lstsq(X[:, keep], loss, rcond=None)[0]
				c = np.maximum(c, 0)
				break
		rms = float(np.sqrt(np.mean((loss - X@c)**2)))
		c[0] = max(c[0] - idle, 0)
		out[name] = (c, rms, int(k.sum()), float(x.min()) if k.any() else 0, float(x.max()) if k.any() else 0)
	return out


def eta(c, p):
	"""efficiency of one direction at p kW AC (without the idle draw)"""
	loss = (c[0] + c[1]*p + c[2]*p*p)/1000
	return 1 - loss/p


def report(res, R, idle):
	print("cells: R %.2f mOhm, inverters idle %.0f W (in the standby of the planner)" % (R*1000, idle))
	for n in ('charge', 'discharge'):
		c, rms, cnt, lo, hi = res[n]
		print("%-9s loss = %.0f W + %.1f W/kW P + %.2f W/kW2 P^2  (rms %.0f W, %d minutes, %.1f..%.1f kW)" %
			(n, c[0], c[1], c[2], rms, cnt, lo, hi))
	print("  kW AC   charge  discharge  round trip")
	for p in (1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 13.8):
		ec, ed = eta(res['charge'][0], p), eta(res['discharge'][0], p)
		print("  %5.1f   %.4f    %.4f     %.4f" % (p, ec, ed, ec*ed))
	print("\nfor the configuration (day_planner):")
	print('\t"loss": { "charge": [ %.0f, %.1f, %.2f ], "discharge": [ %.0f, %.1f, %.2f ] },' %
		(tuple(res['charge'][0]) + tuple(res['discharge'][0])))


def selftest():
	rs = np.random.RandomState(1)
	cc, cd, R, idle = np.array([60, 5, 6]), np.array([50, 7, 4]), 0.003, 18
	P, A = [], []
	for _ in range(3000):
		x = rs.uniform(0.5, 14)
		if rs.rand() < 0.5:	# charge: AC x in
			loss = cc[0] + cc[1]*x + cc[2]*x*x
			stored = x*1000 - loss
			# stored = terminal - I^2 R: terminal from stored (iterate)
			t = stored
			for _ in range(5): t = stored + (t/V_NOM)**2*R
			P.append(-t + rs.randn()*5); A.append(-x*1000)
		else:
			loss = cd[0] + cd[1]*x + cd[2]*x*x
			internal = x*1000 + loss
			t = internal
			for _ in range(5): t = internal - (t/V_NOM)**2*R
			P.append(t + rs.randn()*5); A.append(x*1000)
	for _ in range(200): P.append(idle + rs.randn()); A.append(rs.randn()*5)
	P, A = np.array(P), np.array(A)
	idl = idle_draw(P, A)
	res = fit(P, A, R, idl)
	ok = abs(idl - idle) < 2
	for n, c in (('charge', cc), ('discharge', cd)):
		got = res[n][0] + np.array([idl, 0, 0])
		ok &= abs(got[0] - c[0]) < 8 and abs(got[1] - c[1]) < 2 and abs(got[2] - c[2]) < 0.2
		print(n, np.round(got, 2), 'expected', c)
	print("SELFTEST", "OK" if ok else "FAILED")
	return 0 if ok else 1


def main():
	ap = argparse.ArgumentParser(description=__doc__)
	ap.add_argument('export', nargs='?')
	ap.add_argument('--selftest', action='store_true')
	a = ap.parse_args()
	if a.selftest: sys.exit(selftest())
	if not a.export: ap.error("the export (tar.gz or directory) is needed")
	data = load(a.export)
	P, A, T = per_minute(data)
	idle = idle_draw(P, A)
	R = resistance(data)
	report(fit(P, A, R, idle), R, idle)


if __name__ == '__main__':
	main()
