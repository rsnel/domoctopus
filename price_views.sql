-- price_views.sql - views for the electricity and gas prices used by domoctopus
--
-- import with: mysql <database> < price_views.sql
--
-- All prices in millicents (EUR) incl. all fees, taxes and btw, rounded as
-- in the original queries. A period (tax, fee, btw, ...) runs from its own
-- start to the start of the row that points to it with prev_..._id; the
-- newest row has no successor and runs on indefinitely, so no sentinel
-- rows are needed (existing sentinels do no harm).

-- periods, one row per period with start and end (end exclusive)

CREATE OR REPLACE VIEW v_tax_period AS
SELECT tax.tax_per_kwh, tax.tax_start,
	COALESCE(next_tax.tax_start, 4102444800) AS tax_end	-- 2100-01-01
FROM tax
LEFT JOIN tax AS next_tax ON next_tax.prev_tax_id = tax.tax_id;

CREATE OR REPLACE VIEW v_fee_period AS
SELECT fee.fee_per_kwh, fee.fee_start,
	COALESCE(next_fee.fee_start, 4102444800) AS fee_end
FROM fee
LEFT JOIN fee AS next_fee ON next_fee.prev_fee_id = fee.fee_id;

CREATE OR REPLACE VIEW v_btw_period AS
SELECT btw.btw_percent, btw.btw_start,
	COALESCE(next_btw.btw_start, 4102444800) AS btw_end
FROM btw
LEFT JOIN btw AS next_btw ON next_btw.prev_btw_id = btw.btw_id;

CREATE OR REPLACE VIEW v_tax_gas_period AS
SELECT tax_gas.tax_gas_per_m3, tax_gas.tax_gas_start,
	COALESCE(next_tax_gas.tax_gas_start, 4102444800) AS tax_gas_end
FROM tax_gas
LEFT JOIN tax_gas AS next_tax_gas ON next_tax_gas.prev_tax_gas_id = tax_gas.tax_gas_id;

CREATE OR REPLACE VIEW v_fee_gas_period AS
SELECT fee_gas.fee_gas_per_m3, fee_gas.fee_gas_start,
	COALESCE(next_fee_gas.fee_gas_start, 4102444800) AS fee_gas_end
FROM fee_gas
LEFT JOIN fee_gas AS next_fee_gas ON next_fee_gas.prev_fee_gas_id = fee_gas.fee_gas_id;

-- electricity per quarter: buy, and sell (from 2027 without energy tax,
-- because netting ends)

CREATE OR REPLACE VIEW v_electricity_price AS
SELECT epex.epex_start,
	ROUND(1000*ROUND((100+btw_percent)*(epex_price+fee_per_kwh+tax_per_kwh), 3), 0) AS buy,
	ROUND(1000*ROUND((100+btw_percent)*(epex_price+fee_per_kwh+IF(YEAR(FROM_UNIXTIME(epex.epex_start)) >= 2027, 0, tax_per_kwh)), 3), 0) AS sell
FROM epex
JOIN v_tax_period ON tax_start <= epex.epex_start AND tax_end > epex.epex_start
JOIN v_fee_period ON fee_start <= epex.epex_start AND fee_end > epex.epex_start
JOIN v_btw_period ON btw_start <= epex.epex_start AND btw_end > epex.epex_start;

-- gas per gas day (18:00 to 18:00)

CREATE OR REPLACE VIEW v_gas_price AS
SELECT egsi.egsi_start,
	ROUND(1000*ROUND((100+btw_percent)*(egsi_price+fee_gas_per_m3+tax_gas_per_m3), 3), 0) AS gas
FROM egsi
JOIN v_tax_gas_period ON tax_gas_start <= egsi.egsi_start AND tax_gas_end > egsi.egsi_start
JOIN v_fee_gas_period ON fee_gas_start <= egsi.egsi_start AND fee_gas_end > egsi.egsi_start
JOIN v_btw_period ON btw_start <= egsi.egsi_start AND btw_end > egsi.egsi_start;

-- the queries domoctopus uses:
--
-- SELECT buy FROM v_electricity_price
--	WHERE epex_start <= UNIX_TIMESTAMP() AND epex_start + 900 > UNIX_TIMESTAMP();
-- SELECT sell FROM v_electricity_price
--	WHERE epex_start <= UNIX_TIMESTAMP() AND epex_start + 900 > UNIX_TIMESTAMP();
-- SELECT gas FROM v_gas_price
--	WHERE egsi_start <= UNIX_TIMESTAMP() AND egsi_start > UNIX_TIMESTAMP() - 2*86400
--	ORDER BY egsi_start DESC LIMIT 1;
