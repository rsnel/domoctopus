#!/usr/bin/env python3
# stroom_analyze.py - extract compact datasets from the stroom database and
# write a first report: what the battery plan needs to know about the house
# (consumption, solar, prices, the bill) and the battery (temperatures,
# batstats since the battery was healthy)
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# Only the Python standard library and the mariadb command line client are
# needed. Run it on the database host:
#
#     python3 stroom_analyze.py --credentials /path/to/db.credentials
#
# (db.credentials as command_from_db uses it: USERNAME=... and PASSWORD=...;
# or --defaults-file with a [client] section, or nothing for ~/.my.cnf).
# It writes a directory stroom_report_<date>_<random>/ with report.md and
# gzipped CSV files, and a .tar.gz of that directory to hand back. The
# queries only read; the big tables are read per aspect over the index
# (aspect_id, value_lastseen_ms), grouped per quarter on the server where
# possible. It takes some minutes.
#
#     python3 stroom_analyze.py --selftest
#
# runs everything against a synthetic database in SQLite instead.

import argparse
import csv
import datetime
import gzip
import math
import os
import pickle
import random
import shlex
import sqlite3
import statistics
import subprocess
import sys
import tarfile
import tempfile
import time

try:
    from zoneinfo import ZoneInfo
    TZ = ZoneInfo("Europe/Amsterdam")
except Exception:  # no tzdata: local time of the machine
    TZ = None

Q_MS = 900000           # a quarter in ms
Q_S = 900

# ---------------------------------------------------------------- database

class MariaDB:
    """the mariadb command line client: TSV out, \\N for NULL"""

    def __init__(self, args):
        self.cmd = shlex.split(args.client)
        self.tmp = None
        if args.defaults_file:
            self.cmd.insert(1, "--defaults-extra-file=" + args.defaults_file)
        elif args.credentials:
            user, password = read_credentials(args.credentials)
            fd, self.tmp = tempfile.mkstemp(prefix="stroom_", suffix=".cnf")
            os.chmod(self.tmp, 0o600)
            with os.fdopen(fd, "w") as f:
                f.write("[client]\n")
                if user:
                    f.write("user=%s\n" % user)
                if password:
                    f.write('password="%s"\n' % password.replace('"', '\\"'))
            self.cmd.insert(1, "--defaults-extra-file=" + self.tmp)
        self.cmd += ["--batch", "--skip-column-names", "--quick", args.database]

    def close(self):
        if self.tmp:
            os.unlink(self.tmp)

    def rows(self, sql):
        """the rows of a query as lists of strings (None for NULL), streamed"""
        p = subprocess.Popen(self.cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True, bufsize=1 << 20)
        p.stdin.write(sql + ";\n")
        p.stdin.close()
        for line in p.stdout:
            # NULL: \N with --raw, the word NULL without it
            yield [None if x in ("\\N", "NULL") else x for x in line.rstrip("\n").split("\t")]
        err = p.stderr.read()
        if p.wait() != 0:
            raise RuntimeError("mariadb failed on %s: %s" % (sql[:120], err.strip()))


class SQLiteDB:
    """the self test: the same queries on SQLite (DIV is integer division)"""

    def __init__(self, path):
        self.db = sqlite3.connect(path)

    def close(self):
        self.db.close()

    def rows(self, sql):
        sql = sql.replace(" DIV ", " / ").replace("GREATEST(", "MAX(").replace("LEAST(", "MIN(")
        for r in self.db.execute(sql):
            yield [None if x is None else str(x) for x in r]


def read_credentials(path):
    """USERNAME= and PASSWORD= from a shell file, without running it"""
    user = password = None
    with open(path) as f:
        for line in f:
            line = line.strip()
            if line.startswith("export "):
                line = line[7:]
            if "=" not in line or line.startswith("#"):
                continue
            k, v = line.split("=", 1)
            try:
                v = shlex.split(v)[0] if v.strip() else ""
            except ValueError:
                v = v.strip()
            if k.strip() in ("USERNAME", "USER", "DB_USER"):
                user = v
            elif k.strip() in ("PASSWORD", "PASS", "DB_PASSWORD"):
                password = v
    return user, password

# ---------------------------------------------------------------- time

def local(t):
    if TZ:
        return datetime.datetime.fromtimestamp(t, TZ)
    return datetime.datetime.fromtimestamp(t)


def epoch_local(y, m, d):
    if TZ:
        return int(datetime.datetime(y, m, d, tzinfo=TZ).timestamp())
    return int(time.mktime((y, m, d, 0, 0, 0, 0, 0, -1)))


def parse_date(s):
    y, m, d = (int(x) for x in s.split("-"))
    return epoch_local(y, m, d)


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, file=sys.stderr, flush=True)

# ---------------------------------------------------------------- aspects

class Aspect:
    def __init__(self, aid, device, source, quantity, unit, exponent, expiry):
        self.id, self.device, self.source, self.quantity = aid, device, source, quantity
        self.unit, self.exp, self.expiry = unit, exponent, expiry

    def scale(self, v):
        return v / 10 ** self.exp


def load_aspects(db):
    sql = ("SELECT a.aspect_id, d.device_name, s.source_uid, q.quantity, u.unit, "
           "a.aspect_exponent, a.aspect_expiry_ms FROM aspects a "
           "JOIN devices d ON d.device_id = a.device_id "
           "JOIN sources s ON s.source_id = a.source_id "
           "JOIN quantities q ON q.quantity_id = a.quantity_id "
           "JOIN units u ON u.unit_id = q.unit_id ORDER BY a.aspect_id")
    out = []
    for r in db.rows(sql):
        out.append(Aspect(int(r[0]), r[1] or "", r[2], r[3], r[4], int(r[5]), int(r[6])))
    return out


def find(aspects, device, quantity):
    for a in aspects:
        if a.device == device and a.quantity == quantity:
            return a
    return None

# ---------------------------------------------------------------- quarters

def counter_quarters(db, a, q0, q1):
    """a counter (only increasing) per quarter: the reading at the start of
    each quarter q0..q1 (the last value before it) and whether the quarter
    is covered by data; from the rows grouped per quarter on the server"""
    sql = ("SELECT value_firstseen_ms DIV %d AS q, MAX(value), MIN(value_firstseen_ms), "
           "MAX(value_lastseen_ms), COUNT(*) FROM `values` WHERE aspect_id = %d "
           "AND value_lastseen_ms >= %d GROUP BY q ORDER BY q"
           % (Q_MS, a.id, (q0 - 96) * Q_MS))
    groups = [(int(r[0]), int(r[1]), int(r[2]), int(r[3]), int(r[4])) for r in db.rows(sql)]
    readings, covered = {}, {}
    gi, last_value, last_seen = 0, None, None
    # covered: the union of [first, last + expiry] of the groups
    spans = []
    for g in groups:
        s, e = g[2], g[3] + a.expiry
        if spans and s <= spans[-1][1]:
            spans[-1][1] = max(spans[-1][1], e)
        else:
            spans.append([s, e])
    si = 0
    for q in range(q0, q1 + 1):
        while gi < len(groups) and groups[gi][0] < q:
            v = groups[gi][1]
            last_value = v if last_value is None else max(last_value, v)
            last_seen = groups[gi][3] if last_seen is None else max(last_seen, groups[gi][3])
            gi += 1
        readings[q] = None if last_value is None else a.scale(last_value)
        start, end = q * Q_MS, (q + 1) * Q_MS
        while si < len(spans) and spans[si][1] < start:
            si += 1
        cov = 0
        j = si
        while j < len(spans) and spans[j][0] < end:
            cov += min(end, spans[j][1]) - max(start, spans[j][0])
            j += 1
        # the reading at the start is only right if it was seen until then
        at_start = last_seen is not None and last_seen + a.expiry >= start
        covered[q] = cov >= 0.9 * Q_MS and at_start
    return readings, covered, len(groups)


def counter_energy(readings, covered, q0, q1):
    """energy per quarter from the readings; None where not covered, a
    reset (negative) or no reading"""
    out = {}
    for q in range(q0, q1):
        r0, r1 = readings.get(q), readings.get(q + 1)
        # covered: this quarter and the start of the next (where r1 is read)
        if r0 is None or r1 is None or not covered.get(q) or not covered.get(q + 1, True) or r1 < r0:
            out[q] = None
        else:
            out[q] = r1 - r0
    return out


def raw_rows(db, a, t0_ms):
    sql = ("SELECT value_firstseen_ms, value_lastseen_ms, value FROM `values` "
           "WHERE aspect_id = %d AND value_lastseen_ms >= %d ORDER BY value_lastseen_ms"
           % (a.id, t0_ms))
    for r in db.rows(sql):
        yield int(r[0]), int(r[1]), int(r[2])


def raw_quarter_average(db, a, q0, q1):
    """the time weighted average per quarter of a quantity that is stored
    on change: a value holds from its first sighting until the next one,
    but not longer than expiry after its last sighting; also the coverage"""
    sums, dur = {}, {}
    prev = None
    n = 0

    def add(v, s, e):
        q = s // Q_MS
        while s < e:
            qe = (q + 1) * Q_MS
            x = min(e, qe) - s
            if q0 <= q < q1:
                sums[q] = sums.get(q, 0.0) + v * x
                dur[q] = dur.get(q, 0) + x
            s += x
            q += 1

    for first, last, v in raw_rows(db, a, q0 * Q_MS):
        n += 1
        if prev:
            pf, pl, pv = prev
            add(a.scale(pv), max(pf, q0 * Q_MS), min(first, pl + a.expiry))
        prev = (first, last, v)
    if prev:
        pf, pl, pv = prev
        add(a.scale(pv), max(pf, q0 * Q_MS), pl + a.expiry)
    avg = {q: sums[q] / dur[q] for q in dur if dur[q] > 0}
    cov = {q: dur[q] / Q_MS for q in dur}
    return avg, cov, n

# ---------------------------------------------------------------- extraction

def cached(out, key, fn):
    """the result of fn(), kept in out/cache so that a second run with the
    same --out doesn't query again what was done already"""
    d = os.path.join(out, "cache")
    os.makedirs(d, exist_ok=True)
    path = os.path.join(d, key.replace("/", "_").replace(" ", "_") + ".pickle")
    if os.path.exists(path):
        with open(path, "rb") as f:
            log("  (from the cache)")
            return pickle.load(f)
    r = fn()
    with open(path + ".tmp", "wb") as f:
        pickle.dump(r, f)
    os.replace(path + ".tmp", path)
    return r


QUARTER_COLUMNS = [
    "t", "local", "import_kwh", "export_kwh", "solar_kwh", "bat_out_kwh", "bat_in_kwh",
    "house_kwh", "buy", "sell", "bat_ah_in", "bat_ah_out", "bat_temp", "trafo_temp",
    "inv_temp", "gas_m3", "p1_meter",
]


def extract(db, args, out):
    report = []
    aspects = load_aspects(db)
    log("aspects:", len(aspects))
    now = int(time.time())
    q0 = parse_date(args.since) // Q_S
    q1 = now // Q_S                      # the quarter now (not complete)
    qb = parse_date(args.battery_since) // Q_S

    want = {
        "p1_buy_n": ("Grid", "energy buy N"), "p1_buy_d": ("Grid", "energy buy D"),
        "p1_sell_n": ("Grid", "energy sell N"), "p1_sell_d": ("Grid", "energy sell D"),
        "old_buy_n": ("Grid (old 1phase meter)", "energy buy N"),
        "old_buy_d": ("Grid (old 1phase meter)", "energy buy D"),
        "old_sell_n": ("Grid (old 1phase meter)", "energy sell N"),
        "old_sell_d": ("Grid (old 1phase meter)", "energy sell D"),
        "bat_out": ("SI60", "discharge energy"), "bat_in": ("SI60", "charge energy"),
        "ah_in": ("SI60", "battery charge in"), "ah_out": ("SI60", "battery charge out"),
        "gas": ("Gasmeter", "gas buy"),
    }
    solar_devices = sorted({a.device for a in aspects if a.quantity == "solar energy"})
    for dname in solar_devices:
        want["solar:" + dname] = (dname, "solar energy")

    energy, cover_info = {}, []
    for key, (dev, qty) in want.items():
        a = find(aspects, dev, qty)
        if not a:
            cover_info.append((key, dev, qty, "not found", "", "", ""))
            continue
        log("counter", key, "aspect", a.id)
        t = time.time()
        readings, covered, ngroups = cached(out, "counter_%d_%d" % (a.id, q0),
                                            lambda: counter_quarters(db, a, q0, q1))
        e = counter_energy(readings, covered, q0, q1)
        energy[key] = e
        known = [q for q in e if e[q] is not None]
        first = local(min(known) * Q_S).strftime("%Y-%m-%d") if known else "-"
        last = local(max(known) * Q_S).strftime("%Y-%m-%d %H:%M") if known else "-"
        cover_info.append((key, dev, qty, "aspect %d, exp %d" % (a.id, a.exp), first, last,
                           "%d quarters, %d groups, %.0f s" % (len(known), ngroups, time.time() - t)))

    # solar counters with a coarse unit: also from the power
    power_solar = {}
    for dname in solar_devices:
        a = find(aspects, dname, "solar energy")
        p = find(aspects, dname, "solar power total")
        if a and p and a.exp < 3:
            log("solar power of", dname, "aspect", p.id, "(the counter has exponent %d)" % a.exp)
            avg, cov, n = cached(out, "average_%d_%d" % (p.id, q0),
                                 lambda: raw_quarter_average(db, p, q0, q1))
            power_solar[dname] = {q: avg[q] / 4000 for q in avg if cov[q] >= 0.9}
            cover_info.append(("power:" + dname, dname, "solar power total",
                               "aspect %d" % p.id, "", "", "%d rows" % n))

    # temperatures of the cluster (quarter averages)
    temps = {}
    for key, qty in (("bat_temp", "battery temperature"), ("trafo_temp", "transformer temperature"),
                     ("inv_temp", "inverter temperature")):
        a = find(aspects, "SI60", qty)
        if a:
            log("temperature", key, "aspect", a.id)
            avg, cov, n = cached(out, "average_%d_%d" % (a.id, q0),
                                 lambda: raw_quarter_average(db, a, q0, q1))
            temps[key] = avg
            cover_info.append((key, "SI60", qty, "aspect %d" % a.id, "", "", "%d rows" % n))

    # prices (EUR/kWh), per quarter from the slot that covers it
    log("prices")
    slots = []
    for r in db.rows("SELECT epex_start, buy, sell FROM v_electricity_price ORDER BY epex_start"):
        if r[1] is None or r[2] is None:
            continue
        slots.append((int(r[0]), int(r[1]) / 100000.0, int(r[2]) / 100000.0))
    price = {}
    si = 0
    for q in range(q0, q1):
        t = q * Q_S
        while si + 1 < len(slots) and slots[si + 1][0] <= t:
            si += 1
        if slots and slots[si][0] <= t and t - slots[si][0] < 3600:
            price[q] = slots[si][1:]

    # the quarter table
    rows = []
    for q in range(q0, q1):
        def g(k):
            return energy.get(k, {}).get(q)

        imp = exp = None
        meter = ""
        if g("p1_buy_n") is not None and g("p1_buy_d") is not None and \
                g("p1_sell_n") is not None and g("p1_sell_d") is not None:
            imp, exp, meter = g("p1_buy_n") + g("p1_buy_d"), g("p1_sell_n") + g("p1_sell_d"), "new"
        elif g("old_buy_n") is not None and g("old_buy_d") is not None and \
                g("old_sell_n") is not None and g("old_sell_d") is not None:
            imp, exp, meter = g("old_buy_n") + g("old_buy_d"), g("old_sell_n") + g("old_sell_d"), "old"
        solar = 0.0
        for dname in solar_devices:
            v = power_solar[dname].get(q) if dname in power_solar else g("solar:" + dname)
            if v is None:
                # a device that has no data at all here (old/new) counts as 0
                if dname in power_solar:
                    known = power_solar[dname]
                else:
                    known = energy.get("solar:" + dname, {})
                if any(known.get(x) is not None for x in (q - 96 * 7, q + 96 * 7)):
                    solar = None
                    break
                continue
            solar += v
        bo, bi = g("bat_out"), g("bat_in")
        house = None
        if imp is not None and solar is not None:
            house = imp - exp + solar + (bo or 0) - (bi or 0)
            if bo is None or bi is None:
                # without battery data only when the battery was surely idle
                house = None if q >= qb else house
        pr = price.get(q)
        rows.append({
            "t": q * Q_S, "local": local(q * Q_S).strftime("%Y-%m-%d %H:%M"),
            "import_kwh": imp, "export_kwh": exp, "solar_kwh": solar,
            "bat_out_kwh": bo, "bat_in_kwh": bi, "house_kwh": house,
            "buy": pr[0] if pr else None, "sell": pr[1] if pr else None,
            "bat_ah_in": g("ah_in"), "bat_ah_out": g("ah_out"),
            "bat_temp": temps.get("bat_temp", {}).get(q),
            "trafo_temp": temps.get("trafo_temp", {}).get(q),
            "inv_temp": temps.get("inv_temp", {}).get(q),
            "gas_m3": g("gas"), "p1_meter": meter,
        })
    write_csv(os.path.join(out, "quarters.csv.gz"), QUARTER_COLUMNS, rows)
    log("quarters:", len(rows))

    # batstats since the battery was healthy, as they are (for the estimator)
    log("batstats")
    bs_cols = ["ts", "operstat", "voltage", "current", "command", "parameter", "ahin", "ahout"]
    t0 = parse_date(args.battery_since)
    n = 0
    with gzip.open(os.path.join(out, "batstats.csv.gz"), "wt", newline="") as f:
        w = csv.writer(f)
        w.writerow(bs_cols)
        for r in db.rows("SELECT batstat_timestamp, batstat_operstat, batstat_voltage, "
                         "batstat_current, batstat_command, batstat_parameter, batstat_ahin, "
                         "batstat_ahout FROM batstats WHERE batstat_timestamp >= %d "
                         "ORDER BY batstat_id" % t0):
            w.writerow(r)
            n += 1
    log("batstats:", n)
    batstats_n = n

    # the raw temperatures since then (change only)
    with gzip.open(os.path.join(out, "temperatures.csv.gz"), "wt", newline="") as f:
        w = csv.writer(f)
        w.writerow(["quantity", "first_ms", "last_ms", "celsius"])
        for qty in ("battery temperature", "transformer temperature", "inverter temperature"):
            a = find(aspects, "SI60", qty)
            if not a:
                continue
            for first, last, v in raw_rows(db, a, t0 * 1000):
                w.writerow([qty.split()[0], first, last, "%.3f" % a.scale(v)])

    # what the estimator has now
    with open(os.path.join(out, "batsoc_tables.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["table", "name", "value"])
        for table, prefix in (("batconsts", "batconst"), ("batstate", "batstate")):
            for r in db.rows("SELECT %s_name, %s_value FROM %s ORDER BY %s_name"
                             % (prefix, prefix, table, prefix)):
                w.writerow([table] + r)

    # the aspects (names, units, exponents; no ids of the devices)
    with open(os.path.join(out, "aspects.csv"), "w", newline="") as f:
        w = csv.writer(f)
        w.writerow(["aspect_id", "device", "source", "quantity", "unit", "exponent", "expiry_ms"])
        for a in aspects:
            w.writerow([a.id, a.device, a.source, a.quantity, a.unit, a.exp, a.expiry])

    return rows, cover_info, batstats_n, qb

# ---------------------------------------------------------------- report

def write_csv(path, cols, rows):
    with gzip.open(path, "wt", newline="") as f:
        w = csv.writer(f)
        w.writerow(cols)
        for r in rows:
            w.writerow(["" if r[c] is None else ("%.4f" % r[c] if isinstance(r[c], float) else r[c])
                        for c in cols])


def fmt(x, d=1):
    return "–" if x is None else ("%.*f" % (d, x))


def table(head, rows):
    out = ["| " + " | ".join(head) + " |", "|" + "|".join("---" for _ in head) + "|"]
    for r in rows:
        out.append("| " + " | ".join(str(x) for x in r) + " |")
    return "\n".join(out)


def season(m):
    return "winter (Nov-Feb)" if m in (11, 12, 1, 2) else \
        "summer (May-Aug)" if m in (5, 6, 7, 8) else "spring/autumn"


def report(rows, cover_info, batstats_n, qb, args, out):
    R = []
    R.append("# stroom: house, solar, prices and battery\n")
    R.append("Generated %s by stroom_analyze.py; quarters from %s, battery data from %s.\n"
             % (time.strftime("%Y-%m-%d %H:%M"), args.since, args.battery_since))
    R.append("Energies per quarter from the counters (the reading at the start of each quarter); "
             "house = import − export + solar + battery out − battery in. Prices from "
             "v_electricity_price (EUR/kWh, what is paid and received).\n")

    R.append("## 1. Data\n")
    R.append(table(["series", "device", "quantity", "aspect", "first", "last", "info"],
                   cover_info))
    R.append("\n\nbatstats rows since %s: %d\n" % (args.battery_since, batstats_n))

    # daily totals of the last 10 complete days: do the units look right?
    R.append("\n### Daily totals of the last 10 days (kWh; do the units look right?)\n")
    days = {}
    for r in rows:
        d = r["local"][:10]
        days.setdefault(d, []).append(r)
    last_days = sorted(days)[-11:-1]
    cols = ["import_kwh", "export_kwh", "solar_kwh", "bat_in_kwh", "bat_out_kwh", "house_kwh"]
    trows = []
    for d in last_days:
        tr = [d]
        for c in cols:
            vals = [r[c] for r in days[d] if r[c] is not None]
            tr.append("%.2f (%d)" % (sum(vals), len(vals)) if vals else "–")
        trows.append(tr)
    R.append(table(["day"] + cols, trows))
    R.append("\n(in brackets: quarters with data, 96 or 92/100 on DST days)\n")

    # per month
    R.append("\n## 2. Per month\n")
    months = {}
    for r in rows:
        months.setdefault(r["local"][:7], []).append(r)
    mrows = []
    for m in sorted(months):
        rs = months[m]
        def s(c):
            v = [r[c] for r in rs if r[c] is not None]
            return sum(v) if v else None
        valid = [r for r in rs if r["import_kwh"] is not None]
        priced = [r for r in valid if r["buy"] is not None]
        bill = sum(r["import_kwh"] * r["buy"] - r["export_kwh"] * r["sell"] for r in priced) \
            if priced else None
        nobat = None
        hp = [r for r in priced if r["house_kwh"] is not None and r["solar_kwh"] is not None]
        if hp:
            nobat = 0.0
            for r in hp:
                net = r["house_kwh"] - r["solar_kwh"]
                nobat += net * r["buy"] if net > 0 else net * r["sell"]
        mrows.append([m, "%d/%d" % (len(valid), len(rs)), fmt(s("import_kwh"), 0),
                      fmt(s("export_kwh"), 0), fmt(s("solar_kwh"), 0), fmt(s("bat_in_kwh"), 0),
                      fmt(s("bat_out_kwh"), 0), fmt(s("house_kwh"), 0), fmt(bill, 2),
                      fmt(nobat, 2), fmt(s("gas_m3"), 0)])
    R.append(table(["month", "quarters", "import", "export", "solar", "bat in", "bat out",
                    "house", "bill EUR", "without battery EUR", "gas m³"], mrows))
    R.append("\n\n(bill: the quarters with P1 data and a price; without battery: the same "
             "quarters if house − solar had gone over the meter, quarters with house and "
             "solar known only)\n")

    # consumption profile
    R.append("\n## 3. Consumption of the house (kW) by hour of the day\n")
    prof = {}
    for r in rows:
        if r["house_kwh"] is None:
            continue
        lt = local(r["t"])
        key = (season(lt.month), "weekend" if lt.weekday() >= 5 else "weekday", lt.hour)
        prof.setdefault(key, []).append(r["house_kwh"] * 4)
    seasons = ["winter (Nov-Feb)", "spring/autumn", "summer (May-Aug)"]
    head = ["hour"] + ["%s %s" % (s.split()[0], w) for s in seasons for w in ("weekday", "weekend")]
    prow = []
    for h in range(24):
        tr = ["%02d" % h]
        for s in seasons:
            for w in ("weekday", "weekend"):
                v = prof.get((s, w, h))
                tr.append("%.2f" % statistics.mean(v) if v else "–")
        prow.append(tr)
    R.append(table(head, prow))
    allh = [x for v in prof.values() for x in v]
    if allh:
        allh.sort()
        R.append("\n\nAll quarters: mean %.2f kW, median %.2f, 5%% %.2f, 95%% %.2f, max %.2f kW.\n"
                 % (statistics.mean(allh), allh[len(allh) // 2], allh[len(allh) // 20],
                    allh[len(allh) * 19 // 20], allh[-1]))
    # predictability of the consumption: same quarter yesterday, last week, the profile
    R.append(predictability(rows, "house_kwh", "consumption"))

    # solar
    R.append("\n## 4. Solar\n")
    dsolar = {}
    for d, rs in days.items():
        v = [r["solar_kwh"] for r in rs if r["solar_kwh"] is not None]
        if len(v) >= 90:
            dsolar[d] = sum(v)
    srows = []
    for m in sorted({d[:7] for d in dsolar}):
        v = sorted(x for d, x in dsolar.items() if d.startswith(m))
        srows.append([m, len(v), "%.1f" % statistics.mean(v), "%.1f" % v[0],
                      "%.1f" % v[len(v) // 2], "%.1f" % v[-1]])
    R.append(table(["month", "days", "mean kWh/day", "min", "median", "max"], srows))
    pairs = [(dsolar[a], dsolar[b]) for a, b in zip(sorted(dsolar), sorted(dsolar)[1:])
             if (parse_date(b) - parse_date(a)) < 30 * 3600]
    if len(pairs) > 10:
        x, y = zip(*pairs)
        R.append("\n\nTomorrow from today (persistence): correlation %.2f, mean absolute error "
                 "%.1f kWh/day (mean %.1f kWh/day).\n" % (corr(x, y), statistics.mean(
                     abs(a - b) for a, b in pairs), statistics.mean(y)))
    R.append(predictability(rows, "solar_kwh", "solar"))

    # prices
    R.append("\n## 5. Prices\n")
    prow = []
    for m in sorted(months):
        rs = [r for r in months[m] if r["buy"] is not None]
        if not rs:
            continue
        byday = {}
        for r in rs:
            byday.setdefault(r["local"][:10], []).append(r)
        spreads = [max(r["buy"] for r in v) - min(r["buy"] for r in v) for v in byday.values()]
        # a day with an opportunity: buy at the cheapest quarter, use at the dearest,
        # 15 % lost on the way, more than 5 ct/kWh left
        opp = sum(1 for v in byday.values()
                  if max(r["buy"] for r in v) - min(r["buy"] for r in v) / 0.85 > 0.05)
        negs = sum(1 for r in rs if r["sell"] < 0)
        prow.append([m, "%.3f" % statistics.mean(r["buy"] for r in rs),
                     "%.3f" % statistics.mean(r["sell"] for r in rs),
                     "%.3f" % min(r["buy"] for r in rs), "%.3f" % max(r["buy"] for r in rs),
                     "%.3f" % statistics.mean(spreads), "%d/%d" % (opp, len(byday)), negs])
    R.append(table(["month", "buy mean", "sell mean", "buy min", "buy max", "daily spread",
                    "days > 5 ct (85 %)", "quarters sell < 0"], prow))
    R.append("\n")

    # battery since it was healthy
    R.append("\n## 6. Battery since %s\n" % args.battery_since)
    R.append("")
    brs = [r for r in rows if r["t"] >= qb * Q_S]
    def bs(c):
        v = [r[c] for r in brs if r[c] is not None]
        return (sum(v), len(v)) if v else (None, 0)
    for c, label in (("bat_in_kwh", "AC in (SI charge energy)"),
                     ("bat_out_kwh", "AC out (SI discharge energy)"),
                     ("bat_ah_in", "Ah in"), ("bat_ah_out", "Ah out")):
        v, n = bs(c)
        R.append("- %s: %s in %d quarters" % (label, fmt(v, 1), n))
    temps = [r["bat_temp"] for r in brs if r["bat_temp"] is not None]
    if temps:
        temps.sort()
        R.append("- battery temperature: min %.1f, median %.1f, max %.1f °C"
                 % (temps[0], temps[len(temps) // 2], temps[-1]))
    tt = [r["trafo_temp"] for r in brs if r["trafo_temp"] is not None]
    if tt:
        R.append("- transformer temperature (quarter averages): max %.1f °C" % max(tt))
    # the charging and discharging as it happened, priced as in domoctopus
    paid = got = kin = kout = 0.0
    for r in brs:
        if None in (r["import_kwh"], r["export_kwh"], r["bat_in_kwh"], r["bat_out_kwh"], r["buy"]):
            continue
        net = r["import_kwh"] - r["export_kwh"]      # with the battery
        without = net - r["bat_in_kwh"] + r["bat_out_kwh"]
        def cost(x):
            return x * r["buy"] if x > 0 else x * r["sell"]
        d = cost(net) - cost(without)
        if d > 0:
            paid += d
        else:
            got -= d
        kin += r["bat_in_kwh"]
        kout += r["bat_out_kwh"]
    R.append("- per quarter, what the battery changed on the bill: %.2f EUR more in quarters it "
             "cost, %.2f EUR less in quarters it saved, net %.2f EUR saved; %.1f kWh in, %.1f "
             "kWh out" % (paid, got, got - paid, kin, kout))

    path = os.path.join(out, "report.md")
    with open(path, "w") as f:
        f.write("\n".join(R))
    return path


def corr(x, y):
    mx, my = statistics.mean(x), statistics.mean(y)
    sxy = sum((a - mx) * (b - my) for a, b in zip(x, y))
    sx = math.sqrt(sum((a - mx) ** 2 for a in x))
    sy = math.sqrt(sum((b - my) ** 2 for b in y))
    return sxy / (sx * sy) if sx and sy else float("nan")


def predictability(rows, col, name):
    """how well simple forecasts do per quarter: yesterday, a week ago, the
    mean of the same quarter over the last 4 weeks (same kind of day)"""
    by_t = {r["t"]: r[col] for r in rows if r[col] is not None}
    errs = {"yesterday": [], "a week ago": [], "profile of 4 weeks": []}
    actual = []
    for t, v in by_t.items():
        y, w = by_t.get(t - 86400), by_t.get(t - 7 * 86400)
        prof = [by_t.get(t - k * 7 * 86400) for k in range(1, 5)]
        prof = [p for p in prof if p is not None]
        if y is None or w is None or len(prof) < 3:
            continue
        actual.append(v)
        errs["yesterday"].append(abs(v - y))
        errs["a week ago"].append(abs(v - w))
        errs["profile of 4 weeks"].append(abs(v - statistics.mean(prof)))
    if not actual:
        return "\n(too little data for the forecast errors of the %s)\n" % name
    m = statistics.mean(actual)
    return ("\nForecast per quarter of the %s, mean absolute error (mean %.3f kWh/quarter): "
            % (name, m) + ", ".join("%s %.3f" % (k, statistics.mean(v)) for k, v in errs.items())
            + " kWh. (DST shifts are not corrected.)\n")

# ---------------------------------------------------------------- self test

def synthetic_db(d):
    """a synthetic stroom database in SQLite in directory d: a house with a
    daily profile, solar, a battery and prices, stored change-only as the
    real logger does; (path, the truth per quarter in Wh, t0, days, the
    outage of the logger)"""
    path = os.path.join(d, "stroom.sqlite")
    db = sqlite3.connect(path)
    c = db.cursor()
    c.executescript("""
    CREATE TABLE devices (device_id INTEGER, device_uid TEXT, device_name TEXT);
    CREATE TABLE sources (source_id INTEGER, source_uid TEXT);
    CREATE TABLE units (unit_id INTEGER, unit TEXT);
    CREATE TABLE quantities (quantity_id INTEGER, quantity TEXT, unit_id INTEGER);
    CREATE TABLE aspects (aspect_id INTEGER, device_id INTEGER, source_id INTEGER,
        quantity_id INTEGER, aspect_exponent INTEGER, aspect_expiry_ms INTEGER, value_id INTEGER);
    CREATE TABLE `values` (value_id INTEGER PRIMARY KEY, prev_value_id INTEGER, aspect_id INTEGER,
        value_firstseen_ms INTEGER, value_lastseen_ms INTEGER, value INTEGER);
    CREATE INDEX va ON `values` (aspect_id, value_lastseen_ms);
    CREATE TABLE v_electricity_price (epex_start INTEGER, buy INTEGER, sell INTEGER);
    CREATE TABLE batstats (batstat_id INTEGER PRIMARY KEY, batstat_timestamp INTEGER,
        batstat_operstat INTEGER, batstat_voltage REAL, batstat_current REAL, batstat_command TEXT,
        batstat_parameter INTEGER, batstat_ahin INTEGER, batstat_ahout INTEGER);
    CREATE TABLE batconsts (batconst_name TEXT, batconst_value REAL);
    CREATE TABLE batstate (batstate_name TEXT, batstate_value REAL);
    """)
    c.executemany("INSERT INTO devices VALUES (?,?,?)", [
        (1, "SMAx", "EMETER"), (2, "Ex", "Grid (old 1phase meter)"), (3, "SMAx", "SI60"),
        (4, "SMAx", "SB40"), (8, "Ex", "Grid"), (9, "SMAx", "SB15 Left"), (7, "Gx", "Gasmeter")])
    c.executemany("INSERT INTO sources VALUES (?,?)", [(1, "P1"), (2, "AJAX")])
    c.executemany("INSERT INTO units VALUES (?,?)", [(1, "kWh"), (2, "W"), (3, "Ah"), (4, "C"),
                                                    (11, "m3")])
    qs = {1: ("solar energy", 1), 6: ("discharge energy", 1), 7: ("charge energy", 1),
          8: ("battery charge in", 3), 9: ("battery charge out", 3), 12: ("battery temperature", 4),
          13: ("transformer temperature", 4), 14: ("inverter temperature", 4),
          22: ("energy buy N", 1), 23: ("energy sell N", 1), 24: ("energy buy D", 1),
          25: ("energy sell D", 1), 36: ("solar power total", 2), 40: ("gas buy", 11)}
    c.executemany("INSERT INTO quantities VALUES (?,?,?)", [(k, v[0], v[1]) for k, v in qs.items()])
    asp = [(1, 4, 2, 1, 3, 3000), (68, 9, 2, 1, 0, 3000), (72, 9, 2, 36, 0, 3000),
           (16, 3, 2, 6, 3, 3000), (17, 3, 2, 7, 3, 3000), (19, 3, 2, 8, 0, 3000),
           (20, 3, 2, 9, 0, 3000), (23, 3, 2, 12, 1, 3000), (24, 3, 2, 13, 1, 3000),
           (25, 3, 2, 14, 1, 3000), (52, 8, 1, 22, 3, 1500), (53, 8, 1, 23, 3, 1500),
           (54, 8, 1, 24, 3, 1500), (55, 8, 1, 25, 3, 1500), (46, 7, 1, 40, 3, 300000)]
    c.executemany("INSERT INTO aspects VALUES (?,?,?,?,?,?,NULL)", asp)

    rnd = random.Random(7)
    t0 = parse_date("2026-10-01")
    days = 21
    step = 10                       # the logger: one sample every 10 s (P1: 1 s, thinned)
    # the truth per quarter, in Wh
    truth = {}
    state = {a[0]: None for a in asp}
    counters = {52: 1000000, 53: 2000000, 54: 3000000, 55: 4000000, 1: 5000000, 16: 600000,
                17: 700000, 46: 9000000}
    ah = {19: 290000, 20: 300000}
    solar68_wh = 0.0
    batt = 0.0                      # W, + delivering
    vid = 0
    rows = []

    def emit(aid, t_ms, v):
        """the logger sees the value every second until the next sample"""
        nonlocal vid
        st = state[aid]
        seen = t_ms + (step - 1) * 1000
        if st and st[2] == v and t_ms - st[1] <= 1000:
            st[1] = seen
            return
        if st:
            rows.append((st[3], aid, st[0], st[1], st[2]))
        vid += 1
        state[aid] = [t_ms, seen, v, vid]

    outage = (t0 + 9 * 86400 + 3600, t0 + 9 * 86400 + 3600 + 1800)   # 30 min without logger
    for k in range(days * 86400 // step):
        t = t0 + k * step
        lt = local(t)
        hour = lt.hour + lt.minute / 60
        house = 300 + 700 * math.exp(-((hour - 19) / 2) ** 2) + 400 * math.exp(-((hour - 8) / 1) ** 2) \
            + rnd.uniform(-50, 50)
        sun = max(0.0, math.sin(math.pi * (hour - 8) / 9)) if 8 < hour < 17 else 0.0
        solar40 = 3000 * sun * (0.6 + 0.4 * ((lt.day * 7) % 10) / 10)
        solar15 = 1200 * sun
        # the battery: zero export, 5 kW at most
        want = house - solar40 - solar15
        batt = max(-5000.0, min(5000.0, want))
        if hour < 6:
            batt = 0.0
        grid = house - solar40 - solar15 - batt
        night = lt.hour < 7 or lt.hour >= 23
        dt_h = step / 3600
        q = t // Q_S
        tr = truth.setdefault(q, {"imp": 0.0, "exp": 0.0, "solar": 0.0, "bo": 0.0, "bi": 0.0})
        add = {52 if night else 54: max(grid, 0) * dt_h, 53 if night else 55: max(-grid, 0) * dt_h,
               1: solar40 * dt_h, 16: max(batt, 0) * dt_h, 17: max(-batt, 0) * dt_h,
               46: 0.3 * dt_h * 1000}
        for aid, wh in add.items():
            counters[aid] += wh
        tr["imp"] += max(grid, 0) * dt_h
        tr["exp"] += max(-grid, 0) * dt_h
        tr["solar"] += (solar40 + solar15) * dt_h
        tr["bo"] += max(batt, 0) * dt_h
        tr["bi"] += max(-batt, 0) * dt_h
        solar68_wh += solar15 * dt_h
        ah[19] += max(-batt, 0) / 52 * dt_h
        ah[20] += max(batt, 0) / 52 * dt_h
        if outage[0] <= t < outage[1]:
            continue
        tm = t * 1000
        for aid in (52, 53, 54, 55, 1, 16, 17, 46):
            emit(aid, tm, int(counters[aid]))
        emit(68, tm, int(solar68_wh / 1000))
        emit(72, tm, int(round(solar15)))
        for aid in (19, 20):
            emit(aid, tm, int(ah[aid]))
        emit(23, tm, int(150 + 30 * math.sin(2 * math.pi * k * step / 86400)))
        emit(24, tm, int(300 + 5 * (abs(batt) > 4000)))
        emit(25, tm, 280)
    for aid, st in state.items():
        if st:
            rows.append((st[3], aid, st[0], st[1], st[2]))
    c.executemany("INSERT INTO `values` (value_id, aspect_id, value_firstseen_ms, "
                  "value_lastseen_ms, value) VALUES (?,?,?,?,?)", rows)
    # hourly prices until 2026-10-12, quarters after
    tt = t0
    while tt < t0 + days * 86400:
        lt = local(tt)
        buy = 25000 + 10000 * math.sin(2 * math.pi * (lt.hour - 12) / 24)
        c.execute("INSERT INTO v_electricity_price VALUES (?,?,?)",
                  (tt, int(buy), int(buy - 11000 - (2000 if lt.hour == 13 else 0))))
        tt += 3600 if tt < t0 + 11 * 86400 else 900
    c.execute("INSERT INTO v_electricity_price VALUES (?,?,?)", (tt, None, None))  # not known yet
    c.executemany("INSERT INTO batstats (batstat_timestamp, batstat_operstat, batstat_voltage, "
                  "batstat_current, batstat_command, batstat_parameter, batstat_ahin, "
                  "batstat_ahout) VALUES (?,?,?,?,?,?,?,?)",
                  [(t0 + 4 * 86400 + 10 * k, 295, 52.1, 10.5, "ZERO", 0, 290000, 300000 + k // 360)
                   for k in range(1000)])
    c.executemany("INSERT INTO batconsts VALUES (?,?)", [("cap_ah", 3117.3), ("r0", 0.00253)])
    c.executemany("INSERT INTO batstate VALUES (?,?)", [("soc", 0.18), ("ts", 1796114114)])
    db.commit()
    db.close()
    log("synthetic database:", len(rows), "rows of values")
    return path, truth, t0, days, outage


def selftest(args):
    """the synthetic database (synthetic_db): the quarter energies must
    come out exactly"""
    d = tempfile.mkdtemp(prefix="stroom_selftest_")
    path, truth, t0, days, outage = synthetic_db(d)

    # the command line client: TSV, NULL as the word or as \N, the
    # credentials in a temporary option file, not on the command line
    fake = os.path.join(d, "fake_mariadb")
    with open(fake, "w") as f:
        f.write("#!/bin/sh\ncat > /dev/null\necho \"$1\" > %s/args\n"
                "printf '1\\tNULL\\t\\\\N\\t2.50\\n'\n" % d)
    os.chmod(fake, 0o755)
    cred = os.path.join(d, "db.credentials")
    with open(cred, "w") as f:
        f.write("USERNAME=someone\nPASSWORD='se cret'\n")
    cargs = argparse.Namespace(client=fake, defaults_file=None, credentials=cred, database="stroom")
    m = MariaDB(cargs)
    got = list(m.rows("SELECT 1"))
    opt = open(os.path.join(d, "args")).read().strip()
    cnf_ok = opt.startswith("--defaults-extra-file=") and "se cret" in open(opt.split("=", 1)[1]).read()
    m.close()
    cli_ok = got == [["1", None, None, "2.50"]] and cnf_ok and not os.path.exists(opt.split("=", 1)[1])
    print("selftest: client output %s, credentials file %s" % (got, cnf_ok))

    # the extraction as on the real database
    args.since = "2026-10-01"
    args.battery_since = "2026-10-05"
    out = os.path.join(d, "out")
    os.makedirs(out)
    sdb = SQLiteDB(path)
    real_time = time.time
    time.time = lambda: t0 + days * 86400 + 10   # "now": just after the data
    try:
        rows_q, cover, nb, qb = extract(sdb, args, out)
        rep = report(rows_q, cover, nb, qb, args, out)
        # a second run with the same output directory: from the cache
        rows_c = extract(sdb, args, out)[0]
    finally:
        time.time = real_time
    sdb.close()

    # checks: every quarter that the logger saw completely, exactly
    fails = 0
    checked = 0
    for r in rows_q:
        q = r["t"] // Q_S
        tr = truth.get(q)
        if not tr or q == min(truth) or r["import_kwh"] is None:
            continue
        checked += 1
        # the counters are whole Wh: the error is less than 1 Wh per reading
        for col, key, tol in (("import_kwh", "imp", 0.0021), ("export_kwh", "exp", 0.0021),
                              ("bat_out_kwh", "bo", 0.0011), ("bat_in_kwh", "bi", 0.0011)):
            if abs(r[col] - tr[key] / 1000) > tol:
                fails += 1
                if fails < 10:
                    print("FAIL %s %s: %.4f against %.4f" % (r["local"], col, r[col], tr[key] / 1000))
        # solar: SB40 from its counter, SB15 from the power (step 10 s: within 1 %)
        if r["solar_kwh"] is not None and abs(r["solar_kwh"] - tr["solar"] / 1000) > 0.002 + 0.01 * tr["solar"] / 1000:
            fails += 1
            if fails < 10:
                print("FAIL %s solar: %.4f against %.4f" % (r["local"], r["solar_kwh"], tr["solar"] / 1000))
    # the outage: those quarters unknown, the ones around it known
    oq = [r for r in rows_q if outage[0] <= r["t"] < outage[1]]
    gap_ok = all(r["import_kwh"] is None for r in oq) and len(oq) == 2
    # prices: the hourly ones on all four quarters of the hour
    pq = [r for r in rows_q if r["local"].startswith("2026-10-02 14:")]
    price_ok = len(pq) == 4 and len({r["buy"] for r in pq}) == 1 and pq[0]["buy"] is not None
    text = open(rep).read()
    report_ok = all(s in text for s in ("## 1. Data", "## 3. Consumption", "## 4. Solar",
                                        "## 5. Prices", "## 6. Battery"))
    files_ok = all(os.path.exists(os.path.join(out, f)) for f in (
        "quarters.csv.gz", "batstats.csv.gz", "temperatures.csv.gz", "batsoc_tables.csv",
        "aspects.csv"))
    with gzip.open(os.path.join(out, "batstats.csv.gz"), "rt") as f:
        nbat = sum(1 for _ in f) - 1
    print("selftest: %d quarters checked, %d failures; outage %s, prices %s, report %s, files %s, "
          "batstats %d" % (checked, fails, gap_ok, price_ok, report_ok, files_ok, nbat))
    print("selftest output in", out)
    cache_ok = rows_c == rows_q and len(os.listdir(os.path.join(out, "cache"))) >= 10
    print("selftest: second run from the cache the same: %s" % cache_ok)
    ok = cache_ok and cli_ok and fails == 0 and checked > 1900 and gap_ok and price_ok and report_ok and files_ok and nbat == 1000
    print("SELFTEST", "OK" if ok else "FAILED")
    return 0 if ok else 1

# ---------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description="extract datasets from the stroom database and write a report (see the top of the file)")
    ap.add_argument("--credentials", help="shell file with USERNAME= and PASSWORD= "
                    "(default: ./db.credentials if it exists)")
    ap.add_argument("--defaults-file", help="a mariadb option file with a [client] section")
    ap.add_argument("--client", default="mariadb", help="the client command (default mariadb)")
    ap.add_argument("--database", default="stroom")
    ap.add_argument("--since", default="2024-10-01", help="first day of the quarters")
    ap.add_argument("--battery-since", default="2026-10-05",
                    help="first day the battery data is good")
    ap.add_argument("--out", help="output directory (default stroom_report_<date>_<random>)")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()

    if args.selftest:
        return selftest(args)
    if not args.credentials and not args.defaults_file and os.path.exists("db.credentials"):
        args.credentials = "db.credentials"
    out = args.out or "stroom_report_%s_%s" % (time.strftime("%Y%m%d"), "%06x" % random.getrandbits(24))
    os.makedirs(out, exist_ok=True)
    log("output in %s (if it stops: run again with --out %s, what is done comes from %s/cache)"
        % (out, out, out))
    db = MariaDB(args)
    try:
        t = time.time()
        rows, cover, nb, qb = extract(db, args, out)
        rep = report(rows, cover, nb, qb, args, out)
    finally:
        db.close()
    tgz = out.rstrip("/") + ".tar.gz"
    with tarfile.open(tgz, "w:gz") as tf:
        tf.add(out, arcname=os.path.basename(out.rstrip("/")),
               filter=lambda ti: None if "/cache" in ti.name else ti)
    log("done in %.0f s: %s and %s" % (time.time() - t, rep, tgz))
    return 0


if __name__ == "__main__":
    sys.exit(main())
