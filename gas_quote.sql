-- every gas price of every source per gas day (egsi_fetch.php creates it
-- itself when the database user may): which source is early, do they agree
-- (egsi_fetch.php --report); egsi gets the best one (manual, energyzero, frank)
CREATE TABLE IF NOT EXISTS gas_quote (
	gas_quote_start BIGINT NOT NULL,	-- the gas day, 06:00 local
	gas_quote_source VARCHAR(16) NOT NULL,	-- manual, energyzero, frank
	gas_quote_end BIGINT NOT NULL,
	gas_quote_price DOUBLE NOT NULL,	-- EUR/m3, bare, excl. btw
	gas_quote_first BIGINT NOT NULL,	-- when the source first had it
	gas_quote_last BIGINT NOT NULL,		-- the last time it said so
	PRIMARY KEY (gas_quote_start, gas_quote_source)
);
