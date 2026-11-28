#!/usr/bin/env python3
# energyzero_gas.py - the bare TTF gas price per gas day (06:00-06:00) from
# the public EnergyZero API
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# EnergyZero passes the EEX TTF day price on one-to-one and adds a fixed
# purchase fee (inkoopvergoeding) per m3, energy tax and 21% btw. The API
# gives four series per gas day, in EUR/m3:
#
#   base             market price (the bare price, what we want)
#   base_with_vat    base + 21% btw
#   all_in           base + inkoopvergoeding + energiebelasting
#   all_in_with_vat  all_in + 21% btw
#
# This script prints base per gas day in EUR/m3, converts it to EUR/MWh
# (the unit of the EGSI) with 1 m3 (n; 35.17 MJ) = 9.7694 kWh, and checks
# the other series: base_with_vat/base should be 1.21, all_in - base is
# inkoopvergoeding + energiebelasting (the same every day of a year).
#
# usage: energyzero_gas.py [-d DD-MM-YYYY] [-n DAYS] [--sql] [--file F]
#
# Only the standard library; network access needed (except with --file).
# Written from the client library python-energyzero; check the first
# output against the EnergyZero app or website before relying on it.

import argparse
import datetime
import json
import sys
import urllib.parse
import urllib.request
from zoneinfo import ZoneInfo

URL = "https://public.api.energyzero.nl/public/v1/prices"
KWH_PER_M3 = 9.7694		# m3 (n; 35.17 MJ), Groningen calorific value
TZ = ZoneInfo("Europe/Amsterdam")

def fetch(date):
	"""the API answer for one (local) date, as a dict"""
	query = urllib.parse.urlencode({
		"energyType": "ENERGY_TYPE_GAS",
		"date": date.strftime("%d-%m-%Y"),
		"interval": "INTERVAL_DAY",
	})
	req = urllib.request.Request(URL + "?" + query, headers={ "Accept": "application/json" })
	with urllib.request.urlopen(req, timeout=30) as f:
		return json.load(f)

def parse_time(s):
	# "2026-11-28T05:00:00Z" or with an offset
	return datetime.datetime.fromisoformat(s.replace("Z", "+00:00"))

def series(data, name):
	"""{start: (end, value)} of one of the four series"""
	out = {}
	for item in data.get(name) or []:
		start, end = parse_time(item["start"]), parse_time(item["end"])
		out[start] = (end, float(item["price"]["value"]))
	return out

def gas_days(data):
	"""one row per gas day: start, end, base and the other series"""
	base = series(data, "base")
	if not base:
		sys.exit("no 'base' series in the answer; keys: %s" % ", ".join(sorted(data)))
	other = { name: series(data, name) for name in ("base_with_vat", "all_in", "all_in_with_vat") }
	rows = []
	for start in sorted(base):
		end, b = base[start]
		row = { "start": start, "end": end, "base": b }
		for name, s in other.items():
			row[name] = s.get(start, (None, None))[1]
		rows.append(row)
	return rows

def main():
	p = argparse.ArgumentParser(description="bare TTF gas price per gas day from EnergyZero")
	p.add_argument("-d", "--date", help="first date DD-MM-YYYY (default today)")
	p.add_argument("-n", "--days", type=int, default=2, help="number of dates to ask (default 2: today and tomorrow)")
	p.add_argument("--sql", action="store_true", help="print INSERT statements instead of a table")
	p.add_argument("--file", help="read one answer from a file instead of the API (testing)")
	args = p.parse_args()

	first = datetime.datetime.strptime(args.date, "%d-%m-%Y").date() if args.date \
			else datetime.datetime.now(TZ).date()

	rows = {}
	for i in range(args.days):
		date = first + datetime.timedelta(days=i)
		try:
			data = json.load(open(args.file)) if args.file else fetch(date)
		except Exception as e:
			# tomorrow's price is known from about 18:00
			print("# %s: %s" % (date, e), file=sys.stderr)
			continue
		for row in gas_days(data):
			rows[row["start"]] = row
		if args.file: break

	for start in sorted(rows):
		r = rows[start]
		local = r["start"].astimezone(TZ)
		mwh = r["base"]/KWH_PER_M3*1000
		checks = []
		if r["base_with_vat"] is not None and r["base"]:
			checks.append("btw %.4f" % (r["base_with_vat"]/r["base"]))
		if r["all_in"] is not None:
			checks.append("all_in-base %.5f" % (r["all_in"] - r["base"]))
		if local.hour != 6:
			checks.append("NOTE: starts at %s, not 06:00" % local.strftime("%H:%M"))
		if args.sql:
			# millicents per MWh, like the electricity prices; adapt to
			# your own table
			print("INSERT INTO ttf_gas (gasday_start, price) VALUES (%d, %d) "
					"ON DUPLICATE KEY UPDATE price = VALUES(price);" %
					(int(r["start"].timestamp()), round(mwh*100000)))
		else:
			print("%s - %s  %.5f EUR/m3  %7.3f EUR/MWh  (%s)" % (
				local.strftime("%a %d-%m-%Y %H:%M"),
				r["end"].astimezone(TZ).strftime("%H:%M"),
				r["base"], mwh, ", ".join(checks)))

main()
