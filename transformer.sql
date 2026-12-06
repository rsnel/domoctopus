-- the transformer and inverter temperatures of the Sunny Island cluster per
-- minute and the jumps of the transformer (the status page: Transformer and
-- inverter temperatures)

CREATE TABLE IF NOT EXISTS transformer_minute (
	tm_minute BIGINT NOT NULL,		-- unix time of the start of the minute
	tm_unit TINYINT NOT NULL,		-- 0 the master, 1 and 2 the slaves
	tm_raw_min FLOAT NOT NULL,		-- degrees C, the lowest reading
	tm_raw_max FLOAT NOT NULL,		-- ... the highest
	tm_value FLOAT NOT NULL,		-- the plausible value at the end
	tm_suspect TINYINT NOT NULL,		-- 1: the reading was not plausible
	tm_inv FLOAT NULL,			-- degrees C, the inverter (heat sink)
	PRIMARY KEY (tm_minute, tm_unit)
);
-- a table of before without the inverter
ALTER TABLE transformer_minute ADD COLUMN IF NOT EXISTS tm_inv FLOAT NULL AFTER tm_suspect;

CREATE TABLE IF NOT EXISTS transformer_jump (
	tj_time DOUBLE NOT NULL,		-- unix time
	tj_unit TINYINT NOT NULL,
	tj_from FLOAT NOT NULL,			-- degrees C, the reading before
	tj_to FLOAT NOT NULL,			-- ... after
	PRIMARY KEY (tj_time, tj_unit)
);
