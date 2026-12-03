-- the table of ned_fetch.py: wind, solar and the load of the Netherlands
-- per quarter from the Nationaal Energie Dashboard (ned.nl)
CREATE TABLE IF NOT EXISTS ned (
	ned_start BIGINT NOT NULL,		-- unix time of the quarter
	ned_type INT NOT NULL,			-- 1 wind on land, 2 solar, 51 wind at sea, 59 load;
						-- de_weather.py: 201 German wind index, 202 solar index,
						-- 203 outdoor temperature (De Bilt, C)
	ned_classification INT NOT NULL,	-- 1 forecast, 2 measured (current)
	ned_capacity DOUBLE NOT NULL,		-- kW
	ned_volume DOUBLE NOT NULL,		-- kWh in the quarter (201, 202: the index, 0 to 1; 203: C)
	ned_lastupdate BIGINT NOT NULL,		-- of NED
	ned_fetched BIGINT NOT NULL,
	PRIMARY KEY (ned_start, ned_type, ned_classification)
);
