#!/usr/bin/env python3
# netload_backfill.py - fill the energy columns of the table netload (grid
# in/out, battery in/out, solar) for the quarters before domoctopus
# measured them, from the counters in the stroom database, for the energy
# table of the status page
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# It reads the counters as stroom_analyze.py does (the P1 meter, the
# charge and discharge energy of the SI60, the solar counters, the SB15
# Left from its power where its counter is coarse), per quarter, and
# writes INSERT statements for netload: a quarter that is not there gets
# a row (netload_kwh = grid in - grid out + battery out - battery in, as
# domoctopus measures it); in a quarter that is there only the empty
# columns are filled, what domoctopus measured itself stays. Only quarters
# where every counter is known; netload_stored stays empty (the battery
# loss of those quarters is then unknown).
#
#   python3 tools/netload_backfill.py --credentials db.credentials \
#       --since 2026-10-01 > backfill.sql
#   mariadb stroom < backfill.sql
#
#   python3 tools/netload_backfill.py --selftest
#
# Only the Python standard library and the mariadb command line client.

import argparse
import os
import shutil
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import stroom_analyze as sa

Q_S = sa.Q_S


def energies(db, q0, q1):
    """per quarter q0..q1-1: (grid in, grid out, battery in, battery out,
    solar) in kWh, only where all are known"""
    aspects = sa.load_aspects(db)
    want = {
        "buy_n": ("Grid", "energy buy N"), "buy_d": ("Grid", "energy buy D"),
        "sell_n": ("Grid", "energy sell N"), "sell_d": ("Grid", "energy sell D"),
        "bat_out": ("SI60", "discharge energy"), "bat_in": ("SI60", "charge energy"),
    }
    solar_devices = sorted({a.device for a in aspects if a.quantity == "solar energy"})
    for dname in solar_devices:
        want["solar:" + dname] = (dname, "solar energy")
    e = {}
    for key, (dev, qty) in want.items():
        a = sa.find(aspects, dev, qty)
        if not a:
            if not key.startswith("solar:"):
                raise RuntimeError("no aspect %s / %s" % (dev, qty))
            continue
        sa.log("counter", key, "aspect", a.id)
        readings, covered, n = sa.counter_quarters(db, a, q0, q1)
        e[key] = sa.counter_energy(readings, covered, q0, q1)
    # a solar counter with a coarse unit (whole kWh): from its power
    power = {}
    for dname in solar_devices:
        a = sa.find(aspects, dname, "solar energy")
        p = sa.find(aspects, dname, "solar power total")
        if a and p and a.exp < 3:
            sa.log("solar power of", dname, "aspect", p.id)
            avg, cov, n = sa.raw_quarter_average(db, p, q0, q1)
            power[dname] = {q: avg[q] / 4000 for q in avg if cov[q] >= 0.9}

    out = {}
    for q in range(q0, q1):
        g = lambda k: e.get(k, {}).get(q)
        parts = [g(k) for k in ("buy_n", "buy_d", "sell_n", "sell_d", "bat_in", "bat_out")]
        if any(x is None for x in parts):
            continue
        solar = 0.0
        for dname in solar_devices:
            v = power[dname].get(q) if dname in power else g("solar:" + dname)
            if v is None:
                # a device without any data around here (old or new) counts as 0
                known = power.get(dname) if dname in power else e.get("solar:" + dname, {})
                if any(known.get(x) is not None for x in (q - 96 * 7, q + 96 * 7)):
                    solar = None
                    break
                continue
            solar += v
        if solar is None:
            continue
        out[q] = (parts[0] + parts[1], parts[2] + parts[3], parts[4], parts[5], solar)
    return out


def sql(rows):
    """INSERT ... ON DUPLICATE KEY UPDATE: new quarters get a row, a quarter
    that is there only its empty columns"""
    lines = []
    keys = sorted(rows)
    for k in range(0, len(keys), 500):
        part = keys[k:k + 500]
        vals = []
        for q in part:
            gin, gout, bin_, bout, pv = rows[q]
            vals.append("(%d, %.4f, %.4f, %.4f, %.4f, %.4f, %.4f)" % (
                q * Q_S, gin - gout + bout - bin_, gin, gout, bin_, bout, pv))
        lines.append(
            "INSERT INTO netload (netload_start, netload_kwh, netload_grid_in, netload_grid_out, "
            "netload_bat_in, netload_bat_out, netload_pv) VALUES\n" + ",\n".join(vals) + "\n"
            "ON DUPLICATE KEY UPDATE "
            + ", ".join("%s = IFNULL(%s, VALUES(%s))" % (c, c, c) for c in (
                "netload_grid_in", "netload_grid_out", "netload_bat_in", "netload_bat_out",
                "netload_pv")) + ";")
    return "\n".join(lines)


def selftest():
    d = tempfile.mkdtemp(prefix="netload_backfill_")
    try:
        path, truth, t0, days, outage = sa.synthetic_db(d)
        db = sa.SQLiteDB(path)
        q0, q1 = t0 // Q_S + 1, (t0 + days * 86400) // Q_S - 1
        rows = energies(db, q0, q1)
        db.close()
        fails = checked = 0
        for q, (gin, gout, bin_, bout, pv) in rows.items():
            tr = truth[q]
            checked += 1
            for got, want, tol in ((gin, tr["imp"], 0.0021), (gout, tr["exp"], 0.0021),
                                   (bin_, tr["bi"], 0.0011), (bout, tr["bo"], 0.0011),
                                   (pv, tr["solar"], 0.002 + 0.01 * tr["solar"] / 1000)):
                if abs(got - want / 1000) > tol:
                    fails += 1
                    if fails < 5:
                        print("FAIL %d: %.4f against %.4f" % (q, got, want / 1000))
        gap = [q for q in range(outage[0] // Q_S, outage[1] // Q_S) if q in rows]
        s = sql({q: rows[q] for q in sorted(rows)[:2]})
        q = sorted(rows)[0]
        sql_ok = s.startswith("INSERT INTO netload") and \
            "netload_pv = IFNULL(netload_pv, VALUES(netload_pv));" in s and \
            ("(%d, %.4f," % (q * Q_S, rows[q][0] - rows[q][1] + rows[q][3] - rows[q][2])) in s
        print("selftest: %d quarters, %d failures, the outage left out: %s, SQL %s"
              % (checked, fails, not gap, sql_ok))
        ok = checked > 1900 and fails == 0 and not gap and sql_ok
        print("SELFTEST", "OK" if ok else "FAILED")
        return 0 if ok else 1
    finally:
        shutil.rmtree(d, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description="fill the energy columns of netload from the counters")
    ap.add_argument("--credentials", help="shell file with USERNAME= and PASSWORD= "
                    "(default: ./db.credentials if it exists)")
    ap.add_argument("--defaults-file", help="a mariadb option file with a [client] section")
    ap.add_argument("--client", default="mariadb", help="the client command (default mariadb)")
    ap.add_argument("--database", default="stroom")
    ap.add_argument("--since", default="2026-10-01", help="first day (local time)")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    if args.selftest:
        return selftest()
    if not args.credentials and not args.defaults_file and os.path.exists("db.credentials"):
        args.credentials = "db.credentials"
    db = sa.MariaDB(args)
    try:
        q0 = sa.parse_date(args.since) // Q_S
        q1 = int(time.time()) // Q_S - 1        # the last complete quarter, not the one now
        rows = energies(db, q0, q1)
    finally:
        db.close()
    sa.log("quarters with every counter: %d of %d" % (len(rows), q1 - q0))
    print(sql(rows))
    return 0


if __name__ == "__main__":
    sys.exit(main())
