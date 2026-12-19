#!/usr/bin/env python3
# plants_fetch.py - the outages of EDF's power stations (the French
# nuclear fleet above all), for the status page of domoctopus
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# Under REMIT every planned or unplanned outage of a big unit is
# published, with its start, its (expected) end and the power that is
# left. EDF publishes its own as one CSV (all versions of all
# publications, updated continuously):
#
#   https://www.edf.fr/doaat/export/light/csv
#
# cp1252, separated by ';', a title line, then the header:
#   Status;Identifiant;"Numero de version";Nom;Filiere;"Date de debut";
#   "Date de fin";Type;Cause;"Information complementaire";
#   "Puissance maximale (MW)";"Puissance disponible (MW)";"Date de publication"
#
# Per Identifiant the highest version counts, and only when its status is
# Active; rows without the two powers (e.g. the aFRR chronicles) are no
# outages. The dates are in French time.
#
# usage: plants_fetch.py [--days N] [--fuel NAME] [--sql] [--selftest]
#   without --sql: the French nuclear power that is unavailable per day
#     (at noon) and the units that are out now
#   --sql: the outages (all fuels) as REPLACE statements for the table
#     plant_outage (plant_outage.sql), for
#     plants_fetch.py --sql | mariadb stroom   (e.g. every hour from cron)
#
# Only the standard library.

import argparse
import csv
import datetime
import io
import os
import sys
import time
import urllib.error
import urllib.request
from zoneinfo import ZoneInfo

URL = "https://www.edf.fr/doaat/export/light/csv"
USER_AGENT = os.environ.get("PLANTS_USER_AGENT", "plants_fetch/1.0 (domoctopus)")
PARIS = ZoneInfo("Europe/Paris")
NUCLEAR = "Nucléaire"
# the French nuclear fleet: 57 reactors, about 63 GW (with Flamanville 3)
NUCLEAR_MW = 63000

class ApiError(Exception):
	pass

def download(opener=None, tries=3):
	req = urllib.request.Request(URL, headers={ "User-Agent": USER_AGENT })
	for attempt in range(tries):
		try:
			with (opener or urllib.request.urlopen)(req, timeout=120) as f:
				return f.read()
		except urllib.error.HTTPError as e:
			if (e.code == 429 or e.code >= 500) and attempt + 1 < tries:
				time.sleep(30*(attempt + 1))
				continue
			raise ApiError("HTTP %d for %s" % (e.code, URL))

def number(s):
	"""MW: '1300', '1 300', '1300,5'; None if empty"""
	s = (s or "").replace(" ", "").replace(" ", "").replace(",", ".")
	if not s: return None
	try:
		return float(s)
	except ValueError:
		return None

def paris(s):
	"""'2026-12-04 00:00:00' in French time as unix time; None if empty"""
	s = (s or "").strip()
	if not s: return None
	for fmt in ("%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M", "%d/%m/%Y %H:%M:%S", "%d/%m/%Y %H:%M"):
		try:
			return int(datetime.datetime.strptime(s, fmt).replace(tzinfo=PARIS).timestamp())
		except ValueError:
			pass
	return None

def parse(raw):
	"""the current outages: a list of dicts (id, version, name, fuel, start,
	end, type, cause, pmax, pavail, published)"""
	text = raw.decode("cp1252", "replace") if isinstance(raw, bytes) else raw
	lines = text.splitlines()
	# the title line ("Export de toutes les versions ...") before the header
	k = next((i for i, l in enumerate(lines[:5]) if l.startswith("Status;")), None)
	if k is None: raise ApiError("no header line (Status;...) in the CSV")
	rd = csv.reader(io.StringIO("\n".join(lines[k:])), delimiter=";")
	head = [h.strip() for h in next(rd)]
	need = { "status": "Status", "id": "Identifiant", "version": "Num", "name": "Nom", "fuel": "Fili",
		"start": "Date de d", "end": "Date de fin", "type": "Type", "cause": "Cause",
		"pmax": "Puissance maximale", "pavail": "Puissance disponible", "published": "Date de publication" }
	col = {}
	for key, prefix in need.items():
		c = [i for i, h in enumerate(head) if h.startswith(prefix)]
		if not c: raise ApiError("no column %s... in the header: %s" % (prefix, ";".join(head)))
		col[key] = c[0]
	latest = {}
	for row in rd:
		if len(row) < len(head): continue
		g = lambda key: row[col[key]].strip()
		try:
			version = int(g("version"))
		except ValueError:
			continue
		ident = g("id")
		if ident in latest and latest[ident]["version"] >= version: continue
		latest[ident] = { "id": ident, "version": version, "status": g("status"), "name": g("name"),
			"fuel": g("fuel"), "start": paris(g("start")), "end": paris(g("end")),
			"type": g("type"), "cause": g("cause"), "pmax": number(g("pmax")),
			"pavail": number(g("pavail")), "published": paris(g("published")) }
	out = [o for o in latest.values() if o["status"].lower().startswith("activ") and
		o["pmax"] is not None and o["pavail"] is not None and o["start"] is not None and
		o["end"] is not None and o["pavail"] < o["pmax"]]
	if latest and not out and not any(o["status"].lower().startswith("activ") for o in latest.values()):
		raise ApiError("no Active publications: has the CSV changed?")
	return sorted(out, key=lambda o: (o["start"], o["name"]))

def lost(outages, t, fuel=NUCLEAR):
	"""{unit: (MW lost, the outage)} at t; overlapping outages of a unit:
	the largest loss"""
	units = {}
	for o in outages:
		if o["fuel"] != fuel or not (o["start"] <= t < o["end"]): continue
		mw = o["pmax"] - o["pavail"]
		if o["name"] not in units or mw > units[o["name"]][0]: units[o["name"]] = (mw, o)
	return units

def sql(outages, now):
	lines = []
	for k in range(0, len(outages), 200):
		part = outages[k:k + 200]
		esc = lambda s: "'" + s.replace("\\", "\\\\").replace("'", "''") + "'"
		lines.append("REPLACE INTO plant_outage (po_id, po_version, po_name, po_fuel, po_start, "
			"po_end, po_type, po_cause, po_pmax, po_pavail, po_published, po_fetched) VALUES\n" +
			",\n".join("(%s, %d, %s, %s, %d, %d, %s, %s, %.1f, %.1f, %d, %d)" % (
				esc(o["id"]), o["version"], esc(o["name"]), esc(o["fuel"]), o["start"], o["end"],
				esc(o["type"]), esc(o["cause"]), o["pmax"], o["pavail"], o["published"] or 0, now)
				for o in part) + ";")
	# what is no longer active (or no longer in the CSV) goes
	lines.append("DELETE FROM plant_outage WHERE po_fetched < %d;" % now)
	return "\n".join(lines)

def report(outages, now, days, fuel=NUCLEAR):
	out = []
	day0 = datetime.datetime.fromtimestamp(now, PARIS).replace(hour=12, minute=0, second=0, microsecond=0)
	out.append("%s unavailable at noon (French time):" % fuel)
	for k in range(days):
		t = int((day0 + datetime.timedelta(days=k)).timestamp())
		u = lost(outages, t, fuel)
		mw = sum(x[0] for x in u.values())
		out.append("  %s  %5.1f GW%s  (%d units)" % (
			datetime.datetime.fromtimestamp(t, PARIS).strftime("%a %d %b"), mw/1000,
			" of about %.0f" % (NUCLEAR_MW/1000) if fuel == NUCLEAR else "", len(u)))
	u = lost(outages, now, fuel)
	out.append("out now:")
	for name, (mw, o) in sorted(u.items(), key=lambda x: -x[1][0]):
		out.append("  %-16s %5.0f of %5.0f MW until %s  (%s%s)" % (name, mw, o["pmax"],
			datetime.datetime.fromtimestamp(o["end"], PARIS).strftime("%a %d %b %H:%M"),
			o["type"], ", " + o["cause"] if o["cause"] else ""))
	return "\n".join(out)

def selftest():
	title = "\"Export de toutes les versions ( le 03/12/2026 \xe0 11:26 )\"\r\n"
	head = ("Status;Identifiant;\"Num\xe9ro de version\";Nom;Fili\xe8re;\"Date de d\xe9but\";\"Date de fin\";"
		"Type;Cause;\"Information compl\xe9mentaire\";\"Puissance maximale (MW)\";"
		"\"Puissance disponible (MW)\";\"Date de publication\"\r\n")
	rows = [
		# an aFRR chronicle: no powers, no outage
		"Active;05470_EDF_T_00346531;2;\"PALUEL 4\";Nucl\xe9aire;\"2026-12-04 00:00:00\";\"2026-12-06 00:00:00\";"
		"\"Chronique aFRR\";\"Informations compl\xe9mentaires\";\"aFRR 04/12/2026 00h00 : 60MW\";;;\"2026-12-03 11:26:55\"",
		# a planned outage, version 1 then 2 (later end)
		"Active;X1;1;\"FLAMANVILLE 1\";Nucl\xe9aire;\"2026-11-20 00:00:00\";\"2026-12-10 00:00:00\";"
		"\"Planifi\xe9e\";\"Maintenance\";;1330;0;\"2026-11-01 10:00:00\"",
		"Active;X1;2;\"FLAMANVILLE 1\";Nucl\xe9aire;\"2026-11-20 00:00:00\";\"2026-12-12 00:00:00\";"
		"\"Planifi\xe9e\";\"Maintenance\";;1 330;0;\"2026-12-01 10:00:00\"",
		# an unplanned reduction of another unit, and one of the same unit
		# (overlapping: the larger loss counts)
		"Active;X2;1;\"PALUEL 2\";Nucl\xe9aire;\"2026-12-02 06:00:00\";\"2026-12-05 00:00:00\";"
		"\"Fortuite\";\"Avarie\";;1330;900;\"2026-12-02 06:30:00\"",
		"Active;X3;1;\"PALUEL 2\";Nucl\xe9aire;\"2026-12-03 00:00:00\";\"2026-12-04 00:00:00\";"
		"\"Fortuite\";\"Avarie\";;1330;300;\"2026-12-03 00:30:00\"",
		# withdrawn: the latest version is not active
		"Active;X4;1;\"CATTENOM 1\";Nucl\xe9aire;\"2026-12-01 00:00:00\";\"2026-12-20 00:00:00\";"
		"\"Planifi\xe9e\";;;1300;0;\"2026-11-01 10:00:00\"",
		"Inactive;X4;2;\"CATTENOM 1\";Nucl\xe9aire;\"2026-12-01 00:00:00\";\"2026-12-20 00:00:00\";"
		"\"Planifi\xe9e\";;;1300;0;\"2026-11-15 10:00:00\"",
		# hydro, with an apostrophe in the cause
		"Active;X5;1;BORT;\"R\xe9servoir hydraulique\";\"2026-12-01 00:00:00\";\"2026-12-31 00:00:00\";"
		"\"Planifi\xe9e\";\"Travaux d'\xe9t\xe9\";;200;50;\"2026-11-01 10:00:00\"",
	]
	raw = (title + head + "\r\n".join(rows) + "\r\n").encode("cp1252")
	class Answer(io.BytesIO):
		def __enter__(self): return self
		def __exit__(self, *a): pass
	out = parse(download(lambda req, timeout=None: Answer(raw)))
	ids = [o["id"] for o in out]
	assert ids == ["X1", "X5", "X2", "X3"], ids
	x1 = out[0]
	assert x1["version"] == 2 and x1["pmax"] == 1330 and x1["fuel"] == NUCLEAR, x1
	assert x1["end"] == int(datetime.datetime(2026, 12, 12, tzinfo=PARIS).timestamp()), x1
	assert x1["end"] == 1797030000, x1["end"]		# 2026-12-11 23:00 UTC
	noon = int(datetime.datetime(2026, 12, 3, 12, tzinfo=PARIS).timestamp())
	u = lost(out, noon)
	assert u == { "FLAMANVILLE 1": (1330, x1), "PALUEL 2": (1030, out[3]) }, u
	assert lost(out, noon, "R\xe9servoir hydraulique")["BORT"][0] == 150
	r = report(out, noon, 3)
	assert "2.4 GW" in r and "1.8 GW" in r and "FLAMANVILLE 1" in r, r
	s = sql(out, 77)
	assert "'Travaux d''\xe9t\xe9'" in s and "DELETE FROM plant_outage WHERE po_fetched < 77;" in s, s
	assert "('X1', 2, 'FLAMANVILLE 1'" in s, s
	try:
		parse("nothing")
		raise AssertionError("a CSV without header accepted")
	except ApiError:
		pass
	print("selftest OK")

def main():
	p = argparse.ArgumentParser(description="outages of EDF's power stations (REMIT)")
	p.add_argument("--days", type=int, default=14, help="days in the report (14)")
	p.add_argument("--fuel", default=NUCLEAR, help="the Filiere in the report (%s)" % NUCLEAR)
	p.add_argument("--sql", action="store_true", help="REPLACE statements for the table plant_outage")
	p.add_argument("--selftest", action="store_true")
	a = p.parse_args()
	if a.selftest:
		selftest()
		return
	now = int(time.time())
	out = parse(download())
	if a.sql:
		print(sql(out, now))
		return
	print(report(out, now, a.days, a.fuel))

if __name__ == "__main__":
	try:
		main()
	except Exception as e:
		print("plants_fetch: %s" % e, file=sys.stderr)
		sys.exit(1)
