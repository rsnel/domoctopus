-- price_report.sql - the sources of the energy prices: what each has, when
-- it was fetched, and whether they agree on the bare price (without tax,
-- fee and btw)
--
--   mariadb --force -t stroom < price_report.sql
--   mariadb --force -t stroom -e 'SET @days = 30; source price_report.sql'
--
-- --force: a source whose table is missing gives an error and the rest
-- still runs. Needs price_views.sql (the periods of tax, fee and btw).
--
-- The sources:
--   electricity  epex             our own (EUR/kWh, bare), per quarter
--                zonneplan        zonneplan_fetch.py, all-in; bare here as
--                                 incl / (1 + btw) - tax - fee (our tables), and
--                                 Zonneplan's own "price_tax_excluded"
--   gas          egsi             the one domoctopus uses (egsi_fetch.php: the
--                                 best of the sources below), EUR/m3 bare
--                gas_quote        every source of egsi_fetch.php (energyzero,
--                                 frank, manual) with first and last seen
--                zonneplan        all-in; bare as incl / (1 + btw) - tax - fee
--
-- When a price was fetched: zonneplan_price.zp_first (the first time, from
-- the zonneplan_fetch.py of 2026-12-06; zonneplan_price.sql adds the
-- column) and zp_fetched (the last time); gas_quote_first and _last; epex
-- has no time of its own.

SET @days = COALESCE(@days, 14);
SET @from = UNIX_TIMESTAMP(CURDATE() - INTERVAL @days DAY);

-- 1. what every source has

SELECT 'electricity' AS kind, 'epex' AS source, COUNT(*) AS prices,
	FROM_UNIXTIME(MIN(epex_start)) AS first_price, FROM_UNIXTIME(MAX(epex_start)) AS last_price,
	NULL AS last_fetched
FROM epex WHERE epex_price IS NOT NULL;

SELECT 'electricity' AS kind, 'zonneplan' AS source, COUNT(*) AS prices,
	FROM_UNIXTIME(MIN(zp_start)) AS first_price, FROM_UNIXTIME(MAX(zp_start)) AS last_price,
	FROM_UNIXTIME(MAX(zp_fetched)) AS last_fetched
FROM zonneplan_price WHERE zp_kind = 'electricity';

SELECT 'gas' AS kind, 'egsi' AS source, COUNT(*) AS prices,
	FROM_UNIXTIME(MIN(egsi_start)) AS first_price, FROM_UNIXTIME(MAX(egsi_start)) AS last_price,
	NULL AS last_fetched
FROM egsi WHERE egsi_price IS NOT NULL;

SELECT 'gas' AS kind, gas_quote_source AS source, COUNT(*) AS prices,
	FROM_UNIXTIME(MIN(gas_quote_start)) AS first_price, FROM_UNIXTIME(MAX(gas_quote_start)) AS last_price,
	FROM_UNIXTIME(MAX(gas_quote_last)) AS last_fetched
FROM gas_quote GROUP BY gas_quote_source;

SELECT 'gas' AS kind, 'zonneplan' AS source, COUNT(*) AS prices,
	FROM_UNIXTIME(MIN(zp_start)) AS first_price, FROM_UNIXTIME(MAX(zp_start)) AS last_price,
	FROM_UNIXTIME(MAX(zp_fetched)) AS last_fetched
FROM zonneplan_price WHERE zp_kind = 'gas';

-- 2. electricity per day: the quarters of each source, when Zonneplan first
-- had the day, and the bare price of Zonneplan against epex (ct/kWh):
-- mean, lowest and highest difference, quarters more than 0.05 ct apart;
-- a difference that is the same every quarter is a fee, tax or btw of our
-- tables that differs from Zonneplan's

SELECT d.day,
	(SELECT COUNT(*) FROM epex WHERE epex_price IS NOT NULL AND
		epex_start >= UNIX_TIMESTAMP(d.day) AND epex_start < UNIX_TIMESTAMP(d.day + INTERVAL 1 DAY)) AS epex_q,
	(SELECT COUNT(*) FROM zonneplan_price WHERE zp_kind = 'electricity' AND
		zp_start >= UNIX_TIMESTAMP(d.day) AND zp_start < UNIX_TIMESTAMP(d.day + INTERVAL 1 DAY)) AS zp_q,
	(SELECT FROM_UNIXTIME(MIN(zp_first)) FROM zonneplan_price WHERE zp_kind = 'electricity' AND
		zp_start >= UNIX_TIMESTAMP(d.day) AND zp_start < UNIX_TIMESTAMP(d.day + INTERVAL 1 DAY)) AS zp_first_seen,
	c.both_q,
	c.mean_ct, c.min_ct, c.max_ct, c.off_q, c.excl_mean_ct, c.excl_min_ct, c.excl_max_ct
FROM (SELECT DISTINCT DATE(FROM_UNIXTIME(epex_start)) AS day FROM epex
		WHERE epex_price IS NOT NULL AND epex_start >= @from
	UNION SELECT DISTINCT DATE(FROM_UNIXTIME(zp_start)) FROM zonneplan_price
		WHERE zp_kind = 'electricity' AND zp_start >= @from) AS d
LEFT JOIN (
	SELECT DATE(FROM_UNIXTIME(z.zp_start)) AS day, COUNT(*) AS both_q,
		ROUND(AVG(100*(z.bare - e.epex_price)), 3) AS mean_ct,
		ROUND(MIN(100*(z.bare - e.epex_price)), 3) AS min_ct,
		ROUND(MAX(100*(z.bare - e.epex_price)), 3) AS max_ct,
		SUM(ABS(100*(z.bare - e.epex_price)) > 0.05) AS off_q,
		ROUND(AVG(100*(z.zp_excl - e.epex_price)), 3) AS excl_mean_ct,
		ROUND(MIN(100*(z.zp_excl - e.epex_price)), 3) AS excl_min_ct,
		ROUND(MAX(100*(z.zp_excl - e.epex_price)), 3) AS excl_max_ct
	FROM (SELECT zp_start, zp_excl,
			zp_incl/(1 + btw_percent/100) - tax_per_kwh - fee_per_kwh AS bare
		FROM zonneplan_price
		JOIN v_tax_period ON tax_start <= zp_start AND tax_end > zp_start
		JOIN v_fee_period ON fee_start <= zp_start AND fee_end > zp_start
		JOIN v_btw_period ON btw_start <= zp_start AND btw_end > zp_start
		WHERE zp_kind = 'electricity' AND zp_start >= @from) AS z
	JOIN epex AS e ON e.epex_start = z.zp_start AND e.epex_price IS NOT NULL
	GROUP BY day) AS c ON c.day = d.day
ORDER BY d.day;

-- 3. gas per gas day: the price domoctopus uses (egsi), every source of
-- egsi_fetch.php with when it first had it, and the bare price of
-- Zonneplan (EUR/m3); their differences with egsi in ct/m3

SELECT FROM_UNIXTIME(g.egsi_start) AS gas_day,
	ROUND(g.egsi_price, 5) AS egsi,
	ROUND(ez.gas_quote_price, 5) AS energyzero, FROM_UNIXTIME(ez.gas_quote_first) AS ez_first,
	ROUND(100*(ez.gas_quote_price - g.egsi_price), 3) AS ez_diff_ct,
	ROUND(fr.gas_quote_price, 5) AS frank, FROM_UNIXTIME(fr.gas_quote_first) AS frank_first,
	ROUND(100*(fr.gas_quote_price - g.egsi_price), 3) AS frank_diff_ct,
	ROUND(ma.gas_quote_price, 5) AS manual,
	ROUND(z.bare, 5) AS zonneplan, FROM_UNIXTIME(z.zp_first) AS zp_first,
	ROUND(100*(z.bare - g.egsi_price), 3) AS zp_diff_ct
FROM egsi AS g
LEFT JOIN gas_quote AS ez ON ez.gas_quote_start = g.egsi_start AND ez.gas_quote_source = 'energyzero'
LEFT JOIN gas_quote AS fr ON fr.gas_quote_start = g.egsi_start AND fr.gas_quote_source = 'frank'
LEFT JOIN gas_quote AS ma ON ma.gas_quote_start = g.egsi_start AND ma.gas_quote_source = 'manual'
LEFT JOIN (SELECT zp_start, zp_first,
		zp_incl/(1 + btw_percent/100) - tax_gas_per_m3 - fee_gas_per_m3 AS bare
	FROM zonneplan_price
	JOIN v_tax_gas_period ON tax_gas_start <= zp_start AND tax_gas_end > zp_start
	JOIN v_fee_gas_period ON fee_gas_start <= zp_start AND fee_gas_end > zp_start
	JOIN v_btw_period ON btw_start <= zp_start AND btw_end > zp_start
	WHERE zp_kind = 'gas') AS z
	ON z.zp_start >= g.egsi_start - 3600 AND z.zp_start <= g.egsi_start + 3600
WHERE g.egsi_price IS NOT NULL AND g.egsi_start >= @from
ORDER BY g.egsi_start;
