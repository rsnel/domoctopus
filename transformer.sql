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
	tm_model FLOAT NULL,			-- degrees C, the thermal model
	tm_fan TINYINT UNSIGNED NULL,		-- %, the blower, the most in the minute
	PRIMARY KEY (tm_minute, tm_unit)
);
-- a table of before without the inverter or the model
ALTER TABLE transformer_minute ADD COLUMN IF NOT EXISTS tm_inv FLOAT NULL AFTER tm_suspect;
ALTER TABLE transformer_minute ADD COLUMN IF NOT EXISTS tm_model FLOAT NULL AFTER tm_inv;
ALTER TABLE transformer_minute ADD COLUMN IF NOT EXISTS tm_fan TINYINT UNSIGNED NULL AFTER tm_model;

CREATE TABLE IF NOT EXISTS transformer_jump (
	tj_time DOUBLE NOT NULL,		-- unix time
	tj_unit TINYINT NOT NULL,
	tj_from FLOAT NOT NULL,			-- degrees C, the reading before
	tj_to FLOAT NOT NULL,			-- ... after
	PRIMARY KEY (tj_time, tj_unit)
);

-- the learned thermal model per transformer (TRANSFORMER_TEMPERATURE_
-- NORMALIZATION.md): C dT/dt = a + b S^2 - (g + gf F) (T - T_amb), F the
-- blower (0..1); stored every
-- half hour, read at the start
CREATE TABLE IF NOT EXISTS transformer_model (
	tmo_unit TINYINT NOT NULL PRIMARY KEY,	-- 0 the master, 1 and 2 the slaves
	tmo_capacity DOUBLE NOT NULL,		-- J/K, C when it was learned
	tmo_a DOUBLE NOT NULL,			-- W, the loss without load
	tmo_b DOUBLE NOT NULL,			-- W/VA^2, the loss of the current
	tmo_g DOUBLE NOT NULL,			-- W/K, to the air
	tmo_gf DOUBLE NULL,			-- W/K more with the blower at 100 %
	tmo_p VARCHAR(512) NOT NULL,		-- the covariance, 16 numbers (9 before the blower)
	tmo_n BIGINT NOT NULL,			-- windows learned
	tmo_stored BIGINT NOT NULL		-- unix time
);
ALTER TABLE transformer_model ADD COLUMN IF NOT EXISTS tmo_gf DOUBLE NULL AFTER tmo_g;
