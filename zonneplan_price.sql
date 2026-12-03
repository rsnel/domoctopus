-- the table of zonneplan_fetch.py: the prices of the Zonneplan contract,
-- all-in (incl. energy tax, the fee of Zonneplan and btw) as Zonneplan
-- bills them; electricity per quarter, gas per gas day
CREATE TABLE IF NOT EXISTS zonneplan_price (
	zp_kind VARCHAR(16) NOT NULL,		-- electricity (per kWh), gas (per m3)
	zp_start BIGINT NOT NULL,		-- unix time
	zp_end BIGINT NOT NULL,
	zp_incl DOUBLE NOT NULL,		-- EUR, all-in
	zp_excl DOUBLE NULL,			-- EUR, "price_tax_excluded" of Zonneplan
	zp_fetched BIGINT NOT NULL,
	PRIMARY KEY (zp_kind, zp_start)
);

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
