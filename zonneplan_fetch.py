#!/usr/bin/env python3
# zonneplan_fetch.py - the electricity (per quarter) and gas (per gas day)
# prices of a Zonneplan contract, all-in, for the database of domoctopus
#
# Copyright (C) 2026  Rik Snel
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# Zonneplan has no public API documentation, but doesn't object to
# customers fetching their prices; this follows what its app and the Home
# Assistant integration (github.com/fsaris/home-assistant-zonneplan-one,
# MIT) do:
#
#   login, once: POST app-api.zonneplan.nl/oauth/authorize-challenge with
#     the e-mail address and a PKCE challenge -> 403 {otp_required,
#     auth_session}; Zonneplan e-mails a 6 digit code; the same URI with
#     {auth_session, otp} -> {authorization_code}; POST oauth/token
#     (grant_type authorization_code, code, code_verifier) -> access_token,
#     refresh_token, expires_in
#   after that: oauth/token with grant_type refresh_token; the answer has a
#     new refresh token, which is saved at once (the old one may stop
#     working)
#   prices: GET api/consumer-prices/charts/electricity-quarter-hourly and
#     .../gas-daily -> {"data": {"chart": {"series": {"prices": [
#     {"start_date", "end_date", "price_tax_included": {"amount"},
#     "price_tax_excluded": {"amount"}, ...}]}}}}, amounts in 1e-7 EUR per
#     kWh or m3; today and, from about 13:00-15:00, tomorrow
#
# The tokens are kept in ~/.zonneplan.json (or $ZONNEPLAN_TOKEN_FILE),
# chmod 600: whoever has the refresh token can see the account.
#
# usage:
#   zonneplan_fetch.py --login you@example.org   once: asks for the e-mailed code
#   zonneplan_fetch.py                           the prices, readable
#   zonneplan_fetch.py --sql                     INSERT statements for the table
#                                                zonneplan_price (zonneplan_price.sql):
#     zonneplan_fetch.py --sql | mariadb stroom  (e.g. every hour from cron)
#   zonneplan_fetch.py --token-sql | mariadb stroom
#                                                the login into the table
#                                                zonneplan_token, for domoctopus
#                                                (fetch.zonneplan), which refreshes
#                                                it from then on: the token file is
#                                                stale after that (and the cron line
#                                                should go); with --login it logs in
#                                                first (the question on stderr)
#   zonneplan_fetch.py --selftest
#
# Only the standard library.

import argparse
import base64
import datetime
import hashlib
import io
import json
import os
import secrets
import sys
import tempfile
import time
import urllib.error
import urllib.request

API = "https://app-api.zonneplan.nl/"
CHALLENGE = API + "oauth/authorize-challenge"
TOKEN = API + "oauth/token"
CHARTS = { "electricity": "api/consumer-prices/charts/electricity-quarter-hourly",
	"gas": "api/consumer-prices/charts/gas-daily" }
# the app version the API expects (as the Home Assistant integration)
APP_VERSION = os.environ.get("ZONNEPLAN_APP_VERSION", "5.10.1")
USER_AGENT = os.environ.get("ZONNEPLAN_USER_AGENT", "zonneplan_fetch/1.0 (domoctopus)")
SOURCE_NAME = "domoctopus"	# how the login shows up in the Zonneplan app
TOKEN_FILE = os.environ.get("ZONNEPLAN_TOKEN_FILE", os.path.expanduser("~/.zonneplan.json"))
AMOUNT = 1e-7			# EUR per unit of "amount"

class ApiError(Exception):
	pass

def headers(token=None):
	h = { "Content-Type": "application/json;charset=utf-8", "Accept": "application/json",
		"User-Agent": USER_AGENT, "x-app-version": APP_VERSION, "x-app-environment": "production" }
	if token: h["Authorization"] = "Bearer " + token
	return h

def call(url, body=None, token=None, opener=None, ok=(200,)):
	"""(status, JSON answer); statuses in ok are no error"""
	data = json.dumps(body).encode() if body is not None else None
	req = urllib.request.Request(url, data=data, headers=headers(token),
		method="POST" if body is not None else "GET")
	try:
		with (opener or urllib.request.urlopen)(req, timeout=30) as f:
			return f.status if hasattr(f, "status") else 200, json.load(f)
	except urllib.error.HTTPError as e:
		text = e.read(2000).decode("utf-8", "replace") if hasattr(e, "read") else ""
		if e.code in ok:
			try:
				return e.code, json.loads(text)
			except ValueError:
				pass
		if e.code == 429:
			raise ApiError("rate limited (HTTP 429, retry after %s s)" %
				(e.headers.get("Retry-After", "?") if e.headers else "?"))
		raise ApiError("HTTP %d for %s: %s" % (e.code, url, text.strip()[:300]))

def pkce():
	verifier = secrets.token_urlsafe(96)[:128]
	challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode("ascii")).digest())
	return verifier, challenge.rstrip(b"=").decode("ascii")

def save_token(tok, path=None):
	"""atomically, chmod 600; expires_at from expires_in"""
	path = path or TOKEN_FILE
	tok = dict(tok)
	if "expires_at" not in tok:
		tok["expires_at"] = time.time() + int(tok.get("expires_in", 3600))
	d = os.path.dirname(os.path.abspath(path))
	fd, tmp = tempfile.mkstemp(dir=d, prefix=".zonneplan.")
	try:
		os.fchmod(fd, 0o600)
		with os.fdopen(fd, "w") as f:
			json.dump(tok, f)
		os.replace(tmp, path)
	except BaseException:
		os.unlink(tmp)
		raise
	return tok

def load_token(path=None):
	path = path or TOKEN_FILE
	try:
		with open(path) as f:
			return json.load(f)
	except FileNotFoundError:
		raise ApiError("no %s: log in once with --login <e-mail address>" % path)

def login(email, ask=input, opener=None, path=None):
	verifier, challenge = pkce()
	status, a = call(CHALLENGE, { "response_type": "code", "email": email, "code_challenge": challenge,
		"code_challenge_method": "S256", "source_name": SOURCE_NAME }, opener=opener, ok=(200, 403))
	if not a.get("otp_required") or "auth_session" not in a:
		raise ApiError("unexpected answer to the login request: %s" % json.dumps(a)[:300])
	otp = ask("Zonneplan e-mailed a 6 digit code to %s, the code: " % email).strip()
	status, a = call(CHALLENGE, { "auth_session": a["auth_session"], "otp": otp }, opener=opener)
	if not a.get("authorization_code"):
		raise ApiError("no authorization code (a wrong or expired code?)")
	status, tok = call(TOKEN, { "grant_type": "authorization_code", "code": a["authorization_code"],
		"code_verifier": verifier }, opener=opener)
	if "access_token" not in tok or "refresh_token" not in tok:
		raise ApiError("no tokens in the answer")
	return save_token(tok, path)

def access_token(opener=None, path=None, now=None):
	"""a valid access token, refreshed (and saved) when it (nearly) expired"""
	tok = load_token(path)
	if tok.get("expires_at", 0) - 120 > (now or time.time()):
		return tok["access_token"]
	status, new = call(TOKEN, { "grant_type": "refresh_token", "refresh_token": tok["refresh_token"] },
		opener=opener)
	if "access_token" not in new:
		raise ApiError("no access token when refreshing: log in again with --login")
	new.setdefault("refresh_token", tok["refresh_token"])
	return save_token(new, path)["access_token"]

def iso(s):
	"""'2026-11-07T13:00:00+00:00' -> unix time"""
	return int(datetime.datetime.fromisoformat(s.replace("Z", "+00:00")).timestamp())

def prices(kind, token, opener=None):
	"""[(start, end, incl, excl)] in EUR per kWh (electricity) or m3 (gas)"""
	status, a = call(API + CHARTS[kind], token=token, opener=opener)
	try:
		series = a["data"]["chart"]["series"]["prices"]
	except (KeyError, TypeError):
		raise ApiError("%s: no data.chart.series.prices in the answer" % kind)
	out = []
	for p in series:
		incl = (p.get("price_tax_included") or {}).get("amount")
		excl = (p.get("price_tax_excluded") or {}).get("amount")
		if incl is None or not p.get("start_date") or not p.get("end_date"): continue
		out.append((iso(p["start_date"]), iso(p["end_date"]), incl*AMOUNT,
			None if excl is None else excl*AMOUNT))
	return sorted(out)

def sql(rows, now):
	"""rows: (kind, start, end, incl, excl); zp_first keeps when a price
	was first seen (price_report.sql: when the prices of a day came)"""
	if not rows: return ""
	return ("INSERT INTO zonneplan_price (zp_kind, zp_start, zp_end, zp_incl, zp_excl, zp_fetched, zp_first) VALUES\n" +
		",\n".join("('%s', %d, %d, %.7f, %s, %d, %d)" % (k, s, e, i, "NULL" if x is None else "%.7f" % x, now, now)
			for k, s, e, i, x in rows) +
		"\nON DUPLICATE KEY UPDATE zp_end = VALUES(zp_end), zp_incl = VALUES(zp_incl), zp_excl = VALUES(zp_excl),"
		"\n\tzp_fetched = VALUES(zp_fetched), zp_first = COALESCE(zp_first, VALUES(zp_first));")

def token_sql(tok, now):
	"""the login as SQL for the table zonneplan_token (one row)"""
	esc = lambda s: "'" + str(s).replace("\\", "\\\\").replace("'", "''") + "'"
	return ("REPLACE INTO zonneplan_token (zt_id, zt_access, zt_refresh, zt_expires, zt_saved) VALUES "
		"(1, %s, %s, %d, %d);" % (esc(tok["access_token"]), esc(tok["refresh_token"]),
		int(tok.get("expires_at", 0)), now))

def selftest():
	class Answer(io.BytesIO):
		status = 200
		def __enter__(self): return self
		def __exit__(self, *a): pass
	calls = []
	def opener(req, timeout=None):
		body = json.loads(req.data) if req.data else None
		calls.append((req.full_url, body, dict(req.header_items())))
		h = { k.lower(): v for k, v in req.header_items() }
		assert h["x-app-version"] and h["x-app-environment"] == "production", h
		if req.full_url == CHALLENGE and "email" in body:
			assert body["code_challenge_method"] == "S256" and body["source_name"] == SOURCE_NAME
			raise urllib.error.HTTPError(req.full_url, 403, "Forbidden", {},
				io.BytesIO(b'{"otp_required": true, "auth_session": "S1"}'))
		if req.full_url == CHALLENGE:
			assert body == { "auth_session": "S1", "otp": "123456" }, body
			return Answer(b'{"authorization_code": "C1"}')
		if req.full_url == TOKEN and body["grant_type"] == "authorization_code":
			v = body["code_verifier"]
			assert body["code"] == "C1" and 43 <= len(v) <= 128, body
			return Answer(b'{"access_token": "A1", "refresh_token": "R1", "expires_in": 3600}')
		if req.full_url == TOKEN:
			assert body == { "grant_type": "refresh_token", "refresh_token": "R1" }, body
			return Answer(b'{"access_token": "A2", "refresh_token": "R2", "expires_in": 3600}')
		assert h["authorization"] in ("Bearer A1", "Bearer A2"), h
		if req.full_url.endswith("electricity-quarter-hourly"):
			return Answer(json.dumps({ "data": { "chart": { "series": { "prices": [
				{ "start_date": "2026-12-03T23:15:00+00:00", "end_date": "2026-12-03T23:30:00+00:00",
				  "price_tax_included": { "amount": 2534000 }, "price_tax_excluded": { "amount": 1500000 } },
				{ "start_date": "2026-12-03T23:00:00+00:00", "end_date": "2026-12-03T23:15:00+00:00",
				  "price_tax_included": { "amount": 2500000 }, "price_tax_excluded": { "amount": 1480000 } },
				{ "start_date": "2026-12-03T23:30:00+00:00", "end_date": "2026-12-03T23:45:00+00:00" } ] } } } }).encode())
		if req.full_url.endswith("gas-daily"):
			return Answer(json.dumps({ "data": { "chart": { "series": { "prices": [
				{ "start_date": "2026-12-03T05:00:00+00:00", "end_date": "2026-12-04T05:00:00+00:00",
				  "price_tax_included": { "amount": 18337612 } } ] } } } }).encode())
		raise AssertionError(req.full_url)
	with tempfile.TemporaryDirectory() as d:
		path = os.path.join(d, "tok.json")
		try:
			access_token(opener, path)
			raise AssertionError("no token file accepted")
		except ApiError as e:
			assert "--login" in str(e)
		tok = login("someone@example.org", lambda prompt: " 123456\n", opener, path)
		assert tok["access_token"] == "A1" and os.stat(path).st_mode & 0o777 == 0o600
		assert access_token(opener, path) == "A1" and len(calls) == 3	# still valid: no call
		# nearly expired: refreshed, the new refresh token saved
		assert access_token(opener, path, now=time.time() + 3550) == "A2"
		assert load_token(path)["refresh_token"] == "R2"
		r4 = lambda rows: [(s, e, round(i, 7), None if x is None else round(x, 7)) for s, e, i, x in rows]
		e = prices("electricity", "A2", opener)	# sorted, the one without a price skipped
		assert r4(e) == [(1796338800, 1796339700, 0.25, 0.148), (1796339700, 1796340600, 0.2534, 0.15)], e
		g = prices("gas", "A2", opener)
		assert r4(g) == [(1796274000, 1796360400, 1.8337612, None)], g
		s = sql([("electricity",) + r for r in e] + [("gas",) + r for r in g], 7)
		assert "('electricity', 1796338800, 1796339700, 0.2500000, 0.1480000, 7, 7)" in s, s
		assert "('gas', 1796274000, 1796360400, 1.8337612, NULL, 7, 7)\nON DUPLICATE KEY UPDATE" in s, s
		assert s.endswith("zp_first = COALESCE(zp_first, VALUES(zp_first));"), s
		t = token_sql({ "access_token": "A'2", "refresh_token": "R\\2", "expires_at": 99.5 }, 7)
		assert t == "REPLACE INTO zonneplan_token (zt_id, zt_access, zt_refresh, zt_expires, zt_saved) VALUES " \
			"(1, 'A''2', 'R\\\\2', 99, 7);", t
	print("selftest OK")

def main():
	p = argparse.ArgumentParser(description="Zonneplan electricity and gas prices")
	p.add_argument("--login", metavar="EMAIL", help="log in once (a code is e-mailed)")
	p.add_argument("--sql", action="store_true", help="INSERT statements for the table zonneplan_price")
	p.add_argument("--token-sql", action="store_true", help="the login as SQL for the table "
		"zonneplan_token (domoctopus, fetch.zonneplan, refreshes it from then on)")
	p.add_argument("--selftest", action="store_true")
	a = p.parse_args()
	if a.selftest:
		selftest()
		return
	if a.token_sql:
		if a.login:
			def ask(prompt):
				print(prompt, end="", file=sys.stderr, flush=True)
				return sys.stdin.readline()
			tok = login(a.login, ask)
		else:
			tok = load_token()
		print(token_sql(tok, int(time.time())))
		print("zonneplan_fetch: the login is for domoctopus now (it refreshes it): %s is stale after this, "
			"remove the cron line of this script" % TOKEN_FILE, file=sys.stderr)
		return
	if a.login:
		login(a.login)
		print("logged in, the tokens are in %s" % TOKEN_FILE)
		return
	token = access_token()
	now = int(time.time())
	rows = [(k,) + r for k in ("electricity", "gas") for r in prices(k, token)]
	if not rows: raise ApiError("no prices in the answer")
	if a.sql:
		print(sql(rows, now))
		return
	for k, s, e, i, x in rows:
		print("%-11s %s  %8.4f EUR%s" % (k,
			datetime.datetime.fromtimestamp(s).strftime("%a %d %b %H:%M"), i,
			"" if x is None else "  (%.4f without taxes)" % x))

if __name__ == "__main__":
	try:
		main()
	except Exception as e:
		print("zonneplan_fetch: %s" % e, file=sys.stderr)
		sys.exit(1)
