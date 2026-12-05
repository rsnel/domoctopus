-- the tables of the day planner (day_planner in domoctopus.jsonc)

-- the net load of the house per quarter (consumption minus solar, AC
-- kWh, + from the grid without the battery), measured by domoctopus:
-- the grid plus what the battery delivered; the forecast of a quarter
-- is the same quarter yesterday
CREATE TABLE IF NOT EXISTS netload (
	netload_start BIGINT NOT NULL PRIMARY KEY,	-- unix time of the quarter
	netload_kwh DOUBLE NOT NULL,
	netload_hp_kwh DOUBLE NULL,			-- of it the heat pump (the Wh of the Faikins)
	netload_heat_kwh DOUBLE NULL,			-- the boiler for heating (EMS-ESP nrgheat)
	netload_dhw_kwh DOUBLE NULL,			-- the boiler for hot water (dhw.nrg)
	netload_t_out DOUBLE NULL,			-- C outside at the end of the quarter
	netload_t_in DOUBLE NULL,			-- C inside: the mean of the heated rooms
	netload_solar_kwh DOUBLE NULL,			-- the solar panels (NULL: limited by solar control)
	-- the energy table (AC, kWh in the quarter): the grid (the meter, all
	-- phases together), the battery cluster, the solar panels (also when
	-- limited), and what the battery holds at the end (DC, kWh above the
	-- reserve, the estimate)
	netload_grid_in DOUBLE NULL,
	netload_grid_out DOUBLE NULL,
	netload_bat_in DOUBLE NULL,
	netload_bat_out DOUBLE NULL,
	netload_pv DOUBLE NULL,
	netload_stored DOUBLE NULL
);
-- an older table:
--   ALTER TABLE netload ADD COLUMN IF NOT EXISTS netload_t_in DOUBLE NULL;
--   ALTER TABLE netload ADD COLUMN IF NOT EXISTS netload_solar_kwh DOUBLE NULL;
--   ALTER TABLE netload ADD COLUMN IF NOT EXISTS netload_grid_in DOUBLE NULL,
--	ADD COLUMN IF NOT EXISTS netload_grid_out DOUBLE NULL,
--	ADD COLUMN IF NOT EXISTS netload_bat_in DOUBLE NULL,
--	ADD COLUMN IF NOT EXISTS netload_bat_out DOUBLE NULL,
--	ADD COLUMN IF NOT EXISTS netload_pv DOUBLE NULL,
--	ADD COLUMN IF NOT EXISTS netload_stored DOUBLE NULL;

-- the command the planner chose for every quarter, at its start (next to
-- the table commands, to compare in dry_run)
CREATE TABLE IF NOT EXISTS dayplan (
	dayplan_start BIGINT NOT NULL PRIMARY KEY,	-- unix time of the quarter
	dayplan_command VARCHAR(16) NOT NULL,		-- IDLE CHARGE DISCHARGE ZERO NODISC NOCHRG
	dayplan_kwh DOUBLE NOT NULL,			-- DC kWh above the reserve at the start
	dayplan_soc DOUBLE NOT NULL,			-- %, our estimate
	dayplan_buy DOUBLE NOT NULL,			-- EUR/kWh
	dayplan_sell DOUBLE NOT NULL,
	dayplan_forecast DOUBLE NOT NULL,		-- kWh net load expected
	dayplan_until BIGINT NOT NULL,			-- the prices were known until
	dayplan_heat VARCHAR(10) NULL,			-- heat_pump or gas (the rooms with an airco)
	dayplan_eprice DOUBLE NULL,			-- EUR/kWh electricity at the margin
	dayplan_gas_heat DOUBLE NULL,			-- EUR/kWh heat from gas
	dayplan_cop DOUBLE NULL,
	dayplan_power DOUBLE NULL			-- W AC of CHARGE and DISCHARGE (power levels)
);
-- an existing table:
--   ALTER TABLE dayplan ADD COLUMN IF NOT EXISTS dayplan_power DOUBLE NULL;

-- the planner next to the commands, per quarter (with the net load)
CREATE OR REPLACE VIEW v_dayplan AS
SELECT dayplan_start, FROM_UNIXTIME(dayplan_start) AS quarter, dayplan_command,
	(SELECT command FROM commands WHERE command_start <= dayplan_start
		ORDER BY command_start DESC, command_id DESC LIMIT 1) AS command,
	dayplan_soc, dayplan_buy, dayplan_sell, dayplan_forecast, dayplan_heat,
	dayplan_eprice/dayplan_cop AS hp_heat_price, dayplan_gas_heat,
	netload_kwh, netload_hp_kwh, netload_heat_kwh, netload_dhw_kwh
FROM dayplan LEFT JOIN netload ON netload_start = dayplan_start;

-- the energy table of the status page (/energy.json), per quarter: kWh and
-- EUR with the prices of the quarter (price_views.sql; EUR/kWh)
--   usage: what the house used, solar + grid in - grid out + battery out - in
--   loss: of the battery, in - out - what it holds more than a quarter before
--   solar_eur: the solar energy at the sell price (what it is worth)
--   grid_eur: the money with the grid, out x sell - in x buy
--   battery_eur: out x what it replaced (buy when importing, else sell)
--     - in x what it cost (sell when exporting: a surplus, else buy)
--   savings_eur: our own energy used (usage - grid in) x (buy - sell): it
--     could have been sold, so using it saves the difference only (with
--     saldering, sell = buy, nothing)
--   benefit_eur: usage x buy + grid_eur, what solar and battery together
--     saved compared with buying everything
CREATE OR REPLACE VIEW v_energy_quarter AS
SELECT netload_start AS start,
	netload_pv AS pv, netload_grid_in AS grid_in, netload_grid_out AS grid_out,
	netload_bat_in AS bat_in, netload_bat_out AS bat_out,
	netload_pv + netload_grid_in - netload_grid_out + netload_bat_out - netload_bat_in AS e_usage,
	IF(LAG(netload_start) OVER (ORDER BY netload_start) = netload_start - 900,
		netload_bat_in - netload_bat_out
		- (netload_stored - LAG(netload_stored) OVER (ORDER BY netload_start)), NULL) AS loss,
	buy/100000 AS buy, sell/100000 AS sell,
	netload_pv*sell/100000 AS solar_eur,
	(netload_grid_out*sell - netload_grid_in*buy)/100000 AS grid_eur,
	(netload_bat_out*IF(netload_grid_in > 0, buy, sell)
		- netload_bat_in*IF(netload_grid_out > 0, sell, buy))/100000 AS battery_eur,
	(netload_pv - netload_grid_out + netload_bat_out - netload_bat_in)*(buy - sell)/100000 AS savings_eur,
	((netload_pv + netload_grid_in - netload_grid_out + netload_bat_out - netload_bat_in)*buy
		+ netload_grid_out*sell - netload_grid_in*buy)/100000 AS benefit_eur
FROM netload
LEFT JOIN v_electricity_price ON epex_start = netload_start
WHERE netload_grid_in IS NOT NULL;

-- the map of our solar panels (day_planner solar_map, tools/solar_sky.py
-- --map): domoctopus fills these from the file when they are empty and
-- then refines b on clear quarters; for a new fit: empty both and restart
CREATE TABLE IF NOT EXISTS solar_map_device (
	smd_device VARCHAR(32) NOT NULL PRIMARY KEY,	-- as in the map: SB40, SB15 Left
	smd_pmax DOUBLE NOT NULL,			-- W, where the inverter clips
	smd_az_step INT NOT NULL,			-- degrees of azimuth per cell
	smd_edges VARCHAR(255) NOT NULL			-- the edges of elevation: 0,2,5,10,...,90
);

CREATE TABLE IF NOT EXISTS solar_map_cell (
	smc_device VARCHAR(32) NOT NULL,
	smc_az SMALLINT NOT NULL,			-- degrees, where the cell starts
	smc_el DOUBLE NOT NULL,				-- degrees, its lower edge
	smc_b DOUBLE NOT NULL,				-- W per W/m2 DNI, now (learned)
	smc_b0 DOUBLE NOT NULL,				-- ... of the year fit
	smc_d DOUBLE NOT NULL,				-- W per W/m2 DHI
	smc_sxx DOUBLE NOT NULL DEFAULT 0,		-- clear quarters: the sum of DNI^2,
	smc_sxr DOUBLE NOT NULL DEFAULT 0,		-- of DNI (P - d DHI), halved every year
	smc_n INT NOT NULL DEFAULT 0,			-- clear quarters learned from
	smc_updated BIGINT NULL,			-- unix time of the last
	PRIMARY KEY (smc_device, smc_az, smc_el)
);
