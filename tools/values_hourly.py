#!/usr/bin/env python3
# values_hourly.py - keep the table `values` of the stroom database small:
# rows older than two months become hourly, the raw rows go to a
# compressed SQL file per day first
#
# Copyright (C) 2026  Rik Snel <rik@snel.it>
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# The table: domoctopus stores a quantity (an aspect) on change. A row
# holds its value from value_firstseen_ms until the next row of the aspect
# starts, but not longer than value_lastseen_ms + the aspect's expiry
# (later than that nothing was seen: no data). prev_value_id chains the
# rows of an aspect; aspects.value_id is the row domoctopus is extending.
#
# What happens to the rows before the cutoff (local midnight two months
# ago):
#
# - counters (unit kWh, Ah, m3): per hour the reading at the start of the
#   hour (literally, as the meter said it), held for the hour;
# - the rest that is measured (W, A, V, degrees, Hz, ...): per hour the
#   average over the time with data;
# - states (unit SMATAG): untouched, they are stored on change already;
# - a gap in the data (longer than the expiry) stays a gap: an hour with
#   a gap gets a row per stretch with data;
# - hours after each other with the same value become one row, as
#   domoctopus does it.
#
# Only rows that are finished are touched: not the row domoctopus is
# extending (aspects.value_id) and not a row that holds past the cutoff;
# where an aspect meets such a row it waits there (its next row continues
# the chain). The table values_hourly (created when missing) keeps per
# aspect how far it is done: rows starting before vh_until_ms are hourly.
#
# Before rows are removed they are written to <dump-dir>/values_<day>.sql.gz
# (the day of value_firstseen_ms; values_<day>_2.sql.gz and on when rows of
# that day come later, from an aspect that was waiting): INSERT IGNORE of
# the rows exactly as they were. To look at the raw data again, load the
# files into another database (with the CREATE TABLE of `values`), not
# into stroom itself, where the hours are already there:
#
#     zcat values_2026-09-*.sql.gz | mariadb stroom_raw
#
# Run it daily (from cron, after midnight):
#
#     17 3 * * * cd /path && python3 values_hourly.py --credentials db.credentials --dump-dir /backup/values
#
# The first time there is a lot of history: it does at most --max-minutes
# (default 50) per run and goes on the next day; or run it by hand with a
# larger limit. --dry-run says what it would do, and writes nothing.
#
#     python3 values_hourly.py --selftest
#
# checks it on a synthetic database in SQLite.

import argparse
import datetime
import fcntl
import gzip
import math
import os
import random
import shlex
import sqlite3
import subprocess
import sys
import tempfile
import time

try:
    from zoneinfo import ZoneInfo
    TZ = ZoneInfo("Europe/Amsterdam")
except Exception:  # no tzdata: local time of the machine
    TZ = None

HOUR_MS = 3600000
COUNTER_UNITS = ("kWh", "Ah", "㎥", "m3", "m³")
STATE_UNITS = ("SMATAG",)
INF = float("inf")

# ---------------------------------------------------------------- database

class MariaDB:
    """the mariadb command line client: TSV out, NULL as \\N or NULL"""

    def __init__(self, args):
        self.cmd = shlex.split(args.client)
        self.tmp = None
        if args.defaults_file:
            self.cmd.insert(1, "--defaults-extra-file=" + args.defaults_file)
        elif args.credentials:
            user, password = read_credentials(args.credentials)
            fd, self.tmp = tempfile.mkstemp(prefix="values_hourly_", suffix=".cnf")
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
        p = subprocess.Popen(self.cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE, text=True, bufsize=1 << 20)
        p.stdin.write(sql + ";\n")
        p.stdin.close()
        for line in p.stdout:
            yield [None if x in ("\\N", "NULL") else x for x in line.rstrip("\n").split("\t")]
        err = p.stderr.read()
        if p.wait() != 0:
            raise RuntimeError("mariadb failed on %s: %s" % (sql[:120], err.strip()))

    def execute(self, sql):
        """a script; stops at the first error (an open transaction is then
        rolled back), the error is raised"""
        p = subprocess.run(self.cmd, input=sql, capture_output=True, text=True)
        if p.returncode != 0:
            raise RuntimeError("mariadb failed: %s" % p.stderr.strip())

    def ensure_state(self):
        self.execute("CREATE TABLE IF NOT EXISTS values_hourly ( "
                     "aspect_id INT NOT NULL PRIMARY KEY, "
                     "vh_until_ms BIGINT NOT NULL "
                     "-- rows of the aspect starting before this are hourly\n"
                     ") ENGINE=InnoDB;\n")

    def apply(self, jobs):
        """per aspect one transaction: remove the raw rows, insert the
        hourly ones (chained), link the next row to the last of them, store
        how far the aspect is; what failed is done again the next time"""
        out = ["SET FOREIGN_KEY_CHECKS = 0;"]
        for j in jobs:
            out.append("START TRANSACTION;")
            for k in range(0, len(j.remove), 1000):
                out.append("DELETE FROM `values` WHERE aspect_id = %d AND value_id IN (%s);"
                           % (j.aspect, ",".join(str(x) for x in j.remove[k:k + 1000])))
            out.append("SET @p = %s;" % ("NULL" if j.prev is None else j.prev))
            for o in j.rows:
                out.append("INSERT INTO `values` ( prev_value_id, aspect_id, value_firstseen_ms, "
                           "value_lastseen_ms, value ) VALUES ( @p, %d, %d, %d, %d ); "
                           "SET @p = LAST_INSERT_ID();" % (j.aspect, o[0], o[1], o[2]))
            if j.next is not None:
                out.append("UPDATE `values` SET prev_value_id = @p WHERE value_id = %d;" % j.next)
            out.append("INSERT INTO values_hourly ( aspect_id, vh_until_ms ) VALUES ( %d, %d ) "
                       "ON DUPLICATE KEY UPDATE vh_until_ms = VALUES(vh_until_ms);" % (j.aspect, j.until))
            out.append("COMMIT;")
        self.execute("\n".join(out) + "\n")


class SQLiteDB:
    """the self test: the same queries and changes on SQLite"""

    def __init__(self, path):
        self.db = sqlite3.connect(path)

    def close(self):
        self.db.close()

    def rows(self, sql):
        for r in self.db.execute(sql):
            yield [None if x is None else str(x) for x in r]

    def ensure_state(self):
        self.db.execute("CREATE TABLE IF NOT EXISTS values_hourly ( aspect_id INTEGER PRIMARY KEY, "
                        "vh_until_ms INTEGER NOT NULL )")

    def apply(self, jobs):
        for j in jobs:
            c = self.db.cursor()
            c.execute("BEGIN")
            c.executemany("DELETE FROM `values` WHERE value_id = ?", [(x,) for x in j.remove])
            p = j.prev
            for o in j.rows:
                c.execute("INSERT INTO `values` ( prev_value_id, aspect_id, value_firstseen_ms, "
                          "value_lastseen_ms, value ) VALUES ( ?, ?, ?, ?, ? )", (p, j.aspect, o[0], o[1], o[2]))
                p = c.lastrowid
            if j.next is not None:
                c.execute("UPDATE `values` SET prev_value_id = ? WHERE value_id = ?", (p, j.next))
            c.execute("INSERT OR REPLACE INTO values_hourly ( aspect_id, vh_until_ms ) VALUES ( ?, ? )",
                      (j.aspect, j.until))
            c.execute("COMMIT")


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

def local_midnight_ms(d):
    """local midnight at the start of date d, in ms"""
    if TZ:
        return int(datetime.datetime(d.year, d.month, d.day, tzinfo=TZ).timestamp()) * 1000
    return int(time.mktime((d.year, d.month, d.day, 0, 0, 0, 0, 0, -1))) * 1000


def local_date(ms):
    if TZ:
        return datetime.datetime.fromtimestamp(ms / 1000, TZ).date()
    return datetime.datetime.fromtimestamp(ms / 1000).date()


def months_back(d, n):
    """the same day n months before d (the last day of a shorter month)"""
    y, m = d.year, d.month - n
    while m < 1:
        y, m = y - 1, m + 12
    for day in range(d.day, 0, -1):
        try:
            return datetime.date(y, m, day)
        except ValueError:
            pass


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, file=sys.stderr, flush=True)

# ---------------------------------------------------------------- the hours

class Aspect:
    def __init__(self, aid, name, unit, expiry, current):
        self.id, self.name, self.unit, self.expiry, self.current = aid, name, unit, expiry, current
        self.counter = unit in COUNTER_UNITS


def hourly(rows, next_first, expiry, counter):
    """rows (value_id, prev, first, last, value) of one aspect in order, all
    finished; next_first: where the row after them starts (None: none).
    Returns the hourly rows [first, last, value], each kept as long as the
    raw ones held: a row holds from its first until the next one starts,
    but not longer than last + expiry"""
    pieces = []     # (start, end, value), cut at the hours
    for i, r in enumerate(rows):
        nf = rows[i + 1][2] if i + 1 < len(rows) else (INF if next_first is None else next_first)
        s, e = r[2], min(nf, r[3] + expiry)
        while s < e:
            he = (s // HOUR_MS + 1) * HOUR_MS
            pe = min(e, he)
            pieces.append((s, pe, r[4]))
            s = pe
    # stretches with data within an hour: pieces that touch
    out = []
    i = 0
    while i < len(pieces):
        h = pieces[i][0] // HOUR_MS
        j = i
        while (j + 1 < len(pieces) and pieces[j + 1][0] == pieces[j][1] and
               pieces[j + 1][0] // HOUR_MS == h):
            j += 1
        s, e = pieces[i][0], pieces[j][1]
        if counter:
            v = pieces[i][2]    # the reading at the start
        else:
            v = sum(p[2] * (p[1] - p[0]) for p in pieces[i:j + 1]) / (e - s)
            v = int(math.floor(v + 0.5))
        # the same as the one before it, and right after it: one row
        if out and out[-1][3] == s and out[-1][2] == v:
            out[-1][1] = max(out[-1][0], e - expiry)
            out[-1][3] = e
        else:
            out.append([s, max(s, e - expiry), v, e])
        i = j + 1
    return [o[:3] for o in out]


class Job:
    def __init__(self, aspect, remove, prev, rows, next_id, until):
        self.aspect, self.remove, self.prev, self.rows = aspect, remove, prev, rows
        self.next, self.until = next_id, until


def write_dump(path_dir, day, rows, dry):
    """the raw rows, as they were, into values_<day>[_n].sql.gz (written
    to a temporary file, synced, then renamed: a file is complete or not
    there); returns the path"""
    base = os.path.join(path_dir, "values_%s" % day.isoformat())
    path, n = base + ".sql.gz", 1
    while os.path.exists(path):
        n += 1
        path = "%s_%d.sql.gz" % (base, n)
    if dry:
        return path
    tmp = path + ".tmp"
    with open(tmp, "wb") as raw:
        with gzip.GzipFile(fileobj=raw, mode="wb", compresslevel=6) as f:
            f.write(("-- values_hourly.py: the raw rows of `values` that started on %s, "
                     "before they were made hourly\nSET FOREIGN_KEY_CHECKS = 0;\n" % day.isoformat()).encode())
            for k in range(0, len(rows), 1000):
                f.write(("INSERT IGNORE INTO `values` ( value_id, prev_value_id, aspect_id, "
                         "value_firstseen_ms, value_lastseen_ms, value ) VALUES\n" +
                         ",\n".join("(%d,%s,%d,%d,%d,%d)" % (r[0], "NULL" if r[1] is None else r[1],
                                    r[5], r[2], r[3], r[4]) for r in rows[k:k + 1000]) +
                         ";\n").encode())
        raw.flush()
        os.fsync(raw.fileno())
    os.rename(tmp, path)
    dfd = os.open(path_dir, os.O_RDONLY)
    try:
        os.fsync(dfd)
    finally:
        os.close(dfd)
    return path


def verify_dump(path, ids):
    """every row is in the file"""
    want = set(ids)
    with gzip.open(path, "rt") as f:
        for line in f:
            if line.startswith("("):
                want.discard(int(line[1:line.index(",")]))
    return not want

# ---------------------------------------------------------------- the run

def load_aspects(db):
    sql = ("SELECT a.aspect_id, CONCAT(COALESCE(d.device_name, d.device_uid), ' ', q.quantity), u.unit, "
           "a.aspect_expiry_ms, a.value_id FROM aspects a "
           "JOIN devices d ON d.device_id = a.device_id "
           "JOIN quantities q ON q.quantity_id = a.quantity_id "
           "JOIN units u ON u.unit_id = q.unit_id ORDER BY a.aspect_id")
    return {int(r[0]): Aspect(int(r[0]), r[1], r[2], int(r[3]), None if r[4] is None else int(r[4]))
            for r in db.rows(sql)}


def run(db, args, cutoff, out=None):
    """returns a dict with the counts"""
    t_end = time.time() + 60 * args.max_minutes
    db.ensure_state()
    aspects = load_aspects(db)
    until = {int(r[0]): int(r[1]) for r in db.rows("SELECT aspect_id, vh_until_ms FROM values_hourly")}
    todo = {}
    for a in aspects.values():
        if a.unit in STATE_UNITS:
            continue
        if a.unit in COUNTER_UNITS or a.unit in args.gauge_units:
            todo[a.id] = until.get(a.id)
        else:
            log("aspect %d (%s, %s): unit not known, left alone" % (a.id, a.name, a.unit))
    # where the not yet started ones begin: the first row of their chain
    fresh = [a for a, u in todo.items() if u is None]
    if fresh:
        first = {int(r[0]): int(r[1]) for r in db.rows(
            "SELECT aspect_id, MIN(value_firstseen_ms) FROM `values` WHERE prev_value_id IS NULL "
            "AND aspect_id IN (%s) GROUP BY aspect_id" % ",".join(map(str, fresh)))}
        for a in fresh:
            todo[a] = first.get(a, cutoff)
    todo = {a: u for a, u in todo.items() if u < cutoff}
    stats = {"days": 0, "removed": 0, "inserted": 0, "waiting": [], "files": []}
    while todo:
        if time.time() > t_end:
            log("time is up (--max-minutes %g): the rest the next time" % args.max_minutes)
            break
        if args.max_days and stats["days"] >= args.max_days:
            break
        day = min(local_date(u) for u in todo.values())
        d0 = local_midnight_ms(day)
        d1 = local_midnight_ms(day + datetime.timedelta(days=1))
        if d0 >= cutoff:
            break
        group = [a for a, u in todo.items() if u < d1]
        per = {a: [] for a in group}
        for r in db.rows("SELECT value_id, prev_value_id, value_firstseen_ms, value_lastseen_ms, value, aspect_id "
                         "FROM `values` WHERE aspect_id IN (%s) AND value_firstseen_ms >= %d AND "
                         "value_firstseen_ms < %d" % (",".join(map(str, group)), d0, d1)):
            r = (int(r[0]), None if r[1] is None else int(r[1]), int(r[2]), int(r[3]), int(r[4]), int(r[5]))
            if r[2] >= todo[r[5]]:
                per[r[5]].append(r)
        for a in group:
            per[a].sort(key=lambda r: (r[2], r[0]))
        # the row after the day's (it may hold past midnight)
        nxt = {}
        q = ["SELECT * FROM (SELECT aspect_id, value_id, value_firstseen_ms FROM `values` WHERE aspect_id = %d "
             "AND value_lastseen_ms >= %d AND value_firstseen_ms >= %d ORDER BY value_lastseen_ms, value_id "
             "LIMIT 1) n%d" % (a, d1, d1, a) for a in group]
        for k in range(0, len(q), 50):
            for r in db.rows(" UNION ALL ".join(q[k:k + 50])):
                nxt[int(r[0])] = (int(r[1]), int(r[2]))
        jobs, dump = [], []
        for a in group:
            asp, rows = aspects[a], per[a]
            if not rows:    # nothing this day: on to the next
                if a in nxt:
                    todo[a] = nxt[a][1]
                else:       # nothing after it either
                    del todo[a]
                continue
            # the finished rows from the start: not the one domoctopus
            # extends, and holding no later than the cutoff
            n = 0
            for i, r in enumerate(rows):
                if r[0] == asp.current:
                    break
                nf = rows[i + 1][2] if i + 1 < len(rows) else (nxt[a][1] if a in nxt else None)
                if nf is None or min(nf, r[3] + asp.expiry) > cutoff:
                    break
                n += 1
            done, rest = rows[:n], rows[n:]
            if rest:
                nid, nfirst = rest[0][0], rest[0][2]
            elif a in nxt:
                nid, nfirst = nxt[a]
            else:
                nid, nfirst = None, None
            if done:
                hours = hourly(done, nfirst, asp.expiry, asp.counter)
                jobs.append(Job(a, [r[0] for r in done], done[0][1], hours, nid,
                                nfirst if nfirst is not None else cutoff))
                dump += done
                stats["removed"] += len(done)
                stats["inserted"] += len(hours)
            if rest or nfirst is None:
                # waits at a row that isn't finished
                stats["waiting"].append((a, rest[0][2] if rest else None))
                del todo[a]
            elif nfirst >= cutoff:
                del todo[a]
            else:
                todo[a] = nfirst
        if jobs:
            path = write_dump(args.dump_dir, day, dump, args.dry_run)
            if not args.dry_run:
                if not verify_dump(path, [r[0] for r in dump]):
                    raise RuntimeError("%s doesn't have all the rows: stopped, nothing removed" % path)
                db.apply(jobs)
            stats["files"].append(path)
            log("%s: %d rows -> %d hourly (%d aspects)%s" % (day, len(dump), sum(len(j.rows) for j in jobs),
                len(jobs), ", dry run" if args.dry_run else ", " + os.path.basename(path)))
        stats["days"] += 1
    for a, t in stats["waiting"]:
        log("aspect %d (%s) waits at a row that isn't finished%s" % (a, aspects[a].name,
            "" if t is None else " (from %s)" % local_date(t)))
    return stats

# ---------------------------------------------------------------- self test

def synthetic(path, t0, days, seed=7):
    """three aspects: power (W, changes every few seconds, a gap), a counter
    (kWh, exponent 3), a state (SMATAG); the last rows are current"""
    random.seed(seed)
    db = sqlite3.connect(path)
    db.executescript("""
        CREATE TABLE devices (device_id INTEGER PRIMARY KEY, device_uid TEXT, device_name TEXT);
        CREATE TABLE units (unit_id INTEGER PRIMARY KEY, unit TEXT);
        CREATE TABLE quantities (quantity_id INTEGER PRIMARY KEY, quantity TEXT, unit_id INTEGER);
        CREATE TABLE aspects (aspect_id INTEGER PRIMARY KEY, device_id INTEGER, source_id INTEGER,
            quantity_id INTEGER, aspect_exponent INTEGER, aspect_expiry_ms INTEGER, value_id INTEGER);
        CREATE TABLE `values` (value_id INTEGER PRIMARY KEY AUTOINCREMENT, prev_value_id INTEGER,
            aspect_id INTEGER, value_firstseen_ms INTEGER, value_lastseen_ms INTEGER, value INTEGER);
        CREATE INDEX vf ON `values` (value_firstseen_ms);
        CREATE INDEX va ON `values` (aspect_id, value_lastseen_ms);
        CREATE INDEX vp ON `values` (prev_value_id);
        INSERT INTO devices VALUES (1, 'X1', 'inv'), (2, 'X2', 'meter');
        INSERT INTO units VALUES (1, 'W'), (2, 'kWh'), (3, 'SMATAG');
        INSERT INTO quantities VALUES (1, 'power', 1), (2, 'energy', 2), (3, 'state', 3), (4, 'gas', 2);
        INSERT INTO aspects VALUES (1, 1, 1, 1, 0, 3000, NULL), (2, 2, 1, 2, 3, 3000, NULL),
            (3, 1, 1, 3, 0, 3000, NULL), (4, 2, 1, 4, 3, 300000, NULL);
    """)
    last = {}

    def emit(a, t, v, expiry=3000):
        p = last.get(a)
        if p and p[1] == v and t < p[2] + expiry:
            db.execute("UPDATE `values` SET value_lastseen_ms = ? WHERE value_id = ?", (t, p[0]))
            last[a] = (p[0], v, t)
            return
        c = db.execute("INSERT INTO `values` (prev_value_id, aspect_id, value_firstseen_ms, value_lastseen_ms, "
                       "value) VALUES (?, ?, ?, ?, ?)", (p[0] if p else None, a, t, t, v))
        last[a] = (c.lastrowid, v, t)

    t, p, e = t0, 500, 1000000
    gap = (t0 + 30 * HOUR_MS + 1234567, t0 + 30 * HOUR_MS + 2234567)    # 17 minutes without data
    while t < t0 + days * 86400000:
        if not gap[0] <= t < gap[1]:
            p = max(0, p + random.choice((-30, 0, 0, 20, 40)) if random.random() < 0.6 else p)
            if (t // HOUR_MS) % 24 < 5:
                p = 0           # nights: 0, long runs
            emit(1, t, p)
            e += p * 2.5 / 3600     # Wh in 2.5 s, the counter in Wh (kWh with exponent 3)
            emit(2, t, int(e))
            emit(3, t, 307 if (t // HOUR_MS) % 50 != 7 else 455)
        t += 2500
    # the gas meter: every 5 minutes, the same reading for days (a long run)
    for k in range(0, days * 288):
        emit(4, t0 + k * 300000, 1234567 + (k // (288 * 3)) * 10, 300000)
    for a, (vid, v, ts) in last.items():
        db.execute("UPDATE aspects SET value_id = ? WHERE aspect_id = ?", (vid, a))
    db.commit()
    db.close()


def held(rows, expiry, t0, t1):
    """from rows (first, last, value) of an aspect in order: the covered
    stretches (start, end, value) within [t0, t1)"""
    out = []
    for i, r in enumerate(rows):
        nf = rows[i + 1][0] if i + 1 < len(rows) else INF
        s, e = max(t0, r[0]), min(t1, nf, r[1] + expiry)
        if s < e:
            out.append((s, e, r[2]))
    return out


def chain_ok(db, a):
    """the chain from the current row back is every row of the aspect
    once, in time order"""
    rows = {int(r[0]): (None if r[1] is None else int(r[1]), int(r[2])) for r in db.rows(
        "SELECT value_id, prev_value_id, value_firstseen_ms FROM `values` WHERE aspect_id = %d" % a)}
    cur = int(next(db.rows("SELECT value_id FROM aspects WHERE aspect_id = %d" % a))[0])
    seen, t = 0, INF
    while cur is not None:
        if cur not in rows or rows[cur][1] > t:
            return False
        t = rows[cur][1]
        cur = rows[cur][0]
        seen += 1
    return seen == len(rows)


def selftest(args):
    checks = [0, 0]

    def check(ok, what):
        checks[0] += 1
        if not ok:
            checks[1] += 1
        print("%s %s" % ("ok  " if ok else "FAIL", what))

    d = tempfile.mkdtemp(prefix="values_hourly_test_")
    t0 = local_midnight_ms(datetime.date(2026, 3, 27))     # over the change to summer time
    days = 6
    path = os.path.join(d, "test.db")
    synthetic(path, t0, days)
    db = SQLiteDB(path)
    raw = {a: [(int(r[0]), int(r[1]), int(r[2])) for r in db.rows(
        "SELECT value_firstseen_ms, value_lastseen_ms, value FROM `values` WHERE aspect_id = %d "
        "ORDER BY value_firstseen_ms" % a)] for a in (1, 2, 3, 4)}
    raw_ids = {int(r[0]): r for r in db.rows("SELECT value_id, prev_value_id, aspect_id, value_firstseen_ms, "
                                              "value_lastseen_ms, value FROM `values`")}
    n_raw = len(raw_ids)
    cutoff = local_midnight_ms(datetime.date(2026, 3, 31))
    args.dump_dir = os.path.join(d, "dumps")
    os.makedirs(args.dump_dir)
    args.dry_run = False
    # in two steps (a day, then the rest), as the daily runs do
    run(db, args, local_midnight_ms(datetime.date(2026, 3, 29)))
    st = run(db, args, cutoff)
    new = {a: [(int(r[0]), int(r[1]), int(r[2])) for r in db.rows(
        "SELECT value_firstseen_ms, value_lastseen_ms, value FROM `values` WHERE aspect_id = %d "
        "ORDER BY value_firstseen_ms" % a)] for a in (1, 2, 3, 4)}
    n_old = sum(1 for r in raw_ids.values() if int(r[3]) < cutoff and int(r[2]) != 3)
    n_new = int(next(db.rows("SELECT COUNT(*) FROM `values` WHERE value_firstseen_ms < %d AND aspect_id != 3"
                             % cutoff))[0])
    print("before the cutoff: %d rows -> %d" % (n_old, n_new))
    check(n_new < n_old / 300, "far fewer rows before the cutoff")
    # power: per hour the same average and coverage as the raw rows
    worst, cov_bad = 0, 0
    for h in range(t0, cutoff, HOUR_MS):
        a = held(raw[1], 3000, h, h + HOUR_MS)
        b = held(new[1], 3000, h, h + HOUR_MS)
        ca, cb = sum(x[1] - x[0] for x in a), sum(x[1] - x[0] for x in b)
        if abs(ca - cb) > 0:
            cov_bad += 1
        if ca:
            va = sum(x[2] * (x[1] - x[0]) for x in a) / ca
            vb = sum(x[2] * (x[1] - x[0]) for x in b) / cb
            worst = max(worst, abs(va - vb))
    check(worst <= 0.5, "power: the hourly average as from the raw rows (at most %.2f W off)" % worst)
    check(cov_bad == 0, "power: the same time with data per hour, the gap stays (%d hours differ)" % cov_bad)
    # the counter: the reading at every hour start
    bad = 0
    for h in range(t0, cutoff, HOUR_MS):
        a = held(raw[2], 3000, h, h + 1)
        b = held(new[2], 3000, h, h + 1)
        if (a[0][2] if a else None) != (b[0][2] if b else None):
            bad += 1
    check(bad == 0, "counter: the reading at the start of every hour (%d differ)" % bad)
    # the gas meter: the long runs, one row where the reading stayed
    bad = 0
    for h in range(t0, cutoff, HOUR_MS):
        a, b = held(raw[4], 300000, h, h + 1), held(new[4], 300000, h, h + 1)
        if (a[0][2] if a else None) != (b[0][2] if b else None):
            bad += 1
    # (a row per day at most: the days are done one by one)
    check(bad == 0 and len([r for r in new[4] if r[0] < cutoff]) <= 6,
          "gas: the readings, a row per reading (%d rows before the cutoff)" % len([r for r in new[4] if r[0] < cutoff]))
    # after the cutoff, the state, the current rows: untouched
    after = {int(r[0]): r for r in db.rows("SELECT value_id, prev_value_id, aspect_id, value_firstseen_ms, "
                                           "value_lastseen_ms, value FROM `values` WHERE value_firstseen_ms >= %d "
                                           "OR aspect_id = 3" % cutoff)}
    want = {i: r for i, r in raw_ids.items() if int(r[3]) >= cutoff or int(r[2]) == 3}
    changed = [i for i in want if i not in after or after[i][2:] != want[i][2:]]
    check(not changed, "rows from the cutoff on and the state: the same (%d differ)" % len(changed))
    check(new[3] == raw[3], "the state (SMATAG): untouched")
    # the chains, and the removed rows in the files
    check(all(chain_ok(db, a) for a in (1, 2, 3, 4)), "the chains: every row once, in time order")
    dumped = {}
    for f in sorted(os.listdir(args.dump_dir)):
        with gzip.open(os.path.join(args.dump_dir, f), "rt") as g:
            for line in g:
                if line.startswith("("):
                    v = line.strip().rstrip(",;").strip("()").split(",")
                    dumped[int(v[0])] = v
    gone = set(raw_ids) - set(int(r[0]) for r in db.rows("SELECT value_id FROM `values`"))
    check(set(dumped) == gone, "the files: exactly the removed rows (%d)" % len(gone))
    # (prev_value_id as it was then: the first run links the first row it
    # leaves to its hours)
    check(all(dumped[i][2:] == [raw_ids[i][2], raw_ids[i][3], raw_ids[i][4], raw_ids[i][5]] for i in gone),
          "the files: the rows as they were")
    check(len(os.listdir(args.dump_dir)) == len(set(os.listdir(args.dump_dir))) and
          all(f.endswith(".sql.gz") for f in os.listdir(args.dump_dir)), "files per day, no temporary ones left")
    # again: nothing to do
    st2 = run(db, args, cutoff)
    check(st2["removed"] == 0 and st2["inserted"] == 0, "a second run changes nothing")
    # a run before the next day: a day further
    db.close()
    print("values_hourly selftest: %d checks, %d failures" % (checks[0], checks[1]))
    return 1 if checks[1] else 0

# ---------------------------------------------------------------- main

def main():
    ap = argparse.ArgumentParser(description="make the rows of `values` older than two months hourly, "
                                 "after writing them to a file per day (see the top of the file)")
    ap.add_argument("--credentials", help="shell file with USERNAME= and PASSWORD= "
                    "(default: ./db.credentials if it exists)")
    ap.add_argument("--defaults-file", help="a mariadb option file with a [client] section")
    ap.add_argument("--client", default="mariadb", help="the client command (default mariadb)")
    ap.add_argument("--database", default="stroom")
    ap.add_argument("--dump-dir", help="where the files of the raw rows go (required)")
    ap.add_argument("--keep-months", type=int, default=2, help="the raw rows of the last months stay (default 2)")
    ap.add_argument("--max-minutes", type=float, default=50, help="stop after this (default 50)")
    ap.add_argument("--max-days", type=int, default=0, help="at most this many days per run (default: no limit)")
    ap.add_argument("--gauge-units", default="W,A,V,℃,°C,Hz,%,€",
                    help="units that are averaged per hour (counters: kWh, Ah, m3; SMATAG: untouched)")
    ap.add_argument("--dry-run", action="store_true", help="say what it would do, change nothing")
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args()
    args.gauge_units = [u for u in args.gauge_units.split(",") if u]

    if args.selftest:
        args.max_minutes, args.max_days = 60, 0
        return selftest(args)
    if not args.dump_dir:
        ap.error("--dump-dir is required (the raw rows go there before they are removed)")
    os.makedirs(args.dump_dir, exist_ok=True)
    if not args.credentials and not args.defaults_file and os.path.exists("db.credentials"):
        args.credentials = "db.credentials"
    # one at a time
    lock = open(os.path.join(args.dump_dir, ".values_hourly.lock"), "w")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError:
        log("another run is busy (%s): stopped" % lock.name)
        return 1
    cutoff = local_midnight_ms(months_back(datetime.date.today(), args.keep_months))
    log("rows starting before %s become hourly%s" % (local_date(cutoff), " (dry run)" if args.dry_run else ""))
    db = MariaDB(args)
    try:
        t = time.time()
        st = run(db, args, cutoff)
    finally:
        db.close()
    log("done in %.0f s: %d days, %d rows -> %d, %d files" % (time.time() - t, st["days"], st["removed"],
        st["inserted"], len(st["files"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())
