-- the table of zonneplan_fetch.py: the prices of the Zonneplan contract,
-- all-in (incl. energy tax, the fee of Zonneplan and btw) as Zonneplan
-- bills them; electricity per quarter, gas per gas day
CREATE TABLE IF NOT EXISTS zonneplan_price (
	zp_kind VARCHAR(16) NOT NULL,		-- electricity (per kWh), gas (per m3)
	zp_start BIGINT NOT NULL,		-- unix time
	zp_end BIGINT NOT NULL,
	zp_incl DOUBLE NOT NULL,		-- EUR, all-in
	zp_excl DOUBLE NULL,			-- EUR, "price_tax_excluded" of Zonneplan
	zp_fetched BIGINT NOT NULL,		-- the last time it was fetched
	zp_first BIGINT NULL,			-- the first time (NULL: before this column)
	PRIMARY KEY (zp_kind, zp_start)
);
-- a table of before: run this before the zonneplan_fetch.py that fills zp_first
ALTER TABLE zonneplan_price ADD COLUMN IF NOT EXISTS zp_first BIGINT NULL AFTER zp_fetched;

-- the prices of Zonneplan as domoctopus uses them when they go further
-- than our own (the fallback, see zp_query in domoctopus.c), in millicent
-- like price_views.sql (needs its views): buy all-in; sell the same, from
-- 2027 without the energy tax (the end of netting), as v_electricity_price
CREATE OR REPLACE VIEW v_zonneplan_electricity AS
SELECT zp_start,
	ROUND(100000*zp_incl, 0) AS buy,
	ROUND(100000*zp_incl, 0) - IF(YEAR(FROM_UNIXTIME(zp_start)) >= 2027,
		ROUND(1000*ROUND((100+btw_percent)*tax_per_kwh, 3), 0), 0) AS sell
FROM zonneplan_price
JOIN v_tax_period ON tax_start <= zp_start AND tax_end > zp_start
JOIN v_btw_period ON btw_start <= zp_start AND btw_end > zp_start
WHERE zp_kind = 'electricity';

CREATE OR REPLACE VIEW v_zonneplan_gas AS
SELECT zp_start, ROUND(100000*zp_incl, 0) AS gas
FROM zonneplan_price
WHERE zp_kind = 'gas';

-- our own buy price (v_electricity_price, price_views.sql) next to the one
-- of Zonneplan, in ct/kWh: a difference that is the same in every quarter
-- is a fee or a tax that differs (the tables fee, tax, btw)
CREATE OR REPLACE VIEW v_zonneplan_check AS
SELECT zp_start, FROM_UNIXTIME(zp_start) AS local_start,
	ROUND(100*zp_incl, 3) AS zonneplan_ct,
	ROUND(buy/1000, 3) AS ours_ct,
	ROUND(buy/1000 - 100*zp_incl, 3) AS diff_ct
FROM zonneplan_price
JOIN v_electricity_price ON epex_start = zp_start
WHERE zp_kind = 'electricity';

-- e.g. SELECT MIN(diff_ct), AVG(diff_ct), MAX(diff_ct), COUNT(*) FROM v_zonneplan_check
--	WHERE zp_start >= UNIX_TIMESTAMP() - 7*86400;

-- the same for gas, in ct/m3: our price of the gas day (v_gas_price) that
-- covers the start of Zonneplan's gas day
CREATE OR REPLACE VIEW v_zonneplan_check_gas AS
SELECT zp_start, FROM_UNIXTIME(zp_start) AS local_start,
	ROUND(100*zp_incl, 3) AS zonneplan_ct,
	ROUND(g.gas/1000, 3) AS ours_ct,
	ROUND(g.gas/1000 - 100*zp_incl, 3) AS diff_ct
FROM zonneplan_price
JOIN v_gas_price AS g ON g.egsi_start = (SELECT MAX(egsi_start) FROM egsi
	WHERE egsi_start <= zp_start + 3600)
WHERE zp_kind = 'gas';

-- the login for domoctopus (fetch.zonneplan): one row, put in with
-- zonneplan_fetch.py --token-sql | mariadb stroom; domoctopus refreshes
-- it and saves the new refresh token at once (Zonneplan replaces it at
-- every refresh): whoever can read it can see the account
CREATE TABLE IF NOT EXISTS zonneplan_token (
	zt_id TINYINT NOT NULL,			-- 1
	zt_access TEXT NOT NULL,
	zt_refresh TEXT NOT NULL,
	zt_expires BIGINT NOT NULL,		-- unix time
	zt_saved BIGINT NOT NULL,		-- when it was saved
	PRIMARY KEY (zt_id)
);
