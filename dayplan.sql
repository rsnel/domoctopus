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
	netload_stored DOUBLE NULL,
	-- the heat loss of the house: of netload_hp_kwh what the aircos used
	-- while cooling (or drying), and the heat of the inverters (their
	-- losses, the battery drain: heat_loss in domoctopus.jsonc)
	netload_cool_kwh DOUBLE NULL,
	netload_inv_kwh DOUBLE NULL
);
ALTER TABLE netload ADD COLUMN IF NOT EXISTS netload_cool_kwh DOUBLE NULL,
	ADD COLUMN IF NOT EXISTS netload_inv_kwh DOUBLE NULL;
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
	dayplan_power DOUBLE NULL,			-- W AC of CHARGE and DISCHARGE (power levels)
	-- what the battery plan did with a CHARGE or DISCHARGE (bp_follow,
	-- stored at the end of the quarter; NULL: no CHARGE or DISCHARGE, or
	-- the planner not in control): floor (at least the power, the plan
	-- expects no import while discharging / no export while charging) or
	-- cap (at most the power); the seconds it followed the load (floor: a
	-- bigger load covered, cap: only a smaller one); Wh of a pulse (NULL:
	-- no pulse)
	dayplan_follow VARCHAR(8) NULL,
	dayplan_follow_s DOUBLE NULL,
	dayplan_pulse_wh DOUBLE NULL,
	-- the cost price of the energy in the battery at the start of the
	-- quarter (EUR per extractable kWh, bs_cost: average cost), NULL:
	-- unknown (empty)
	dayplan_cost DOUBLE NULL
);
ALTER TABLE dayplan ADD COLUMN IF NOT EXISTS dayplan_power DOUBLE NULL,
	ADD COLUMN IF NOT EXISTS dayplan_follow VARCHAR(8) NULL,
	ADD COLUMN IF NOT EXISTS dayplan_follow_s DOUBLE NULL,
	ADD COLUMN IF NOT EXISTS dayplan_pulse_wh DOUBLE NULL,
	ADD COLUMN IF NOT EXISTS dayplan_cost DOUBLE NULL;

-- the planner next to the commands, per quarter (with the net load)
CREATE OR REPLACE VIEW v_dayplan AS
SELECT dayplan_start, FROM_UNIXTIME(dayplan_start) AS quarter, dayplan_command,
	(SELECT command FROM commands WHERE command_start <= dayplan_start
		ORDER BY command_start DESC, command_id DESC LIMIT 1) AS command,
	dayplan_soc, dayplan_buy, dayplan_sell, dayplan_forecast, dayplan_heat,
	dayplan_eprice/dayplan_cop AS hp_heat_price, dayplan_gas_heat,
	netload_kwh, netload_hp_kwh, netload_heat_kwh, netload_dhw_kwh
FROM dayplan LEFT JOIN netload ON netload_start = dayplan_start;

-- the planner's CHARGE and DISCHARGE per quarter with what the meter
-- counted (it counts import and export apart): to judge the rules of the
-- battery plan (floor: at least the power, cap: at most)
--   wrong_kwh: import during a DISCHARGE, export during a CHARGE
--   wrong_eur: what it was worth: the import at buy, the export at sell
--   both_kwh: import and export in the same quarter (the smaller of the
--     two), both_eur: that x (buy - sell), what doing both cost
CREATE OR REPLACE VIEW v_follow AS
SELECT dayplan_start AS start, FROM_UNIXTIME(dayplan_start) AS quarter,
	dayplan_command AS command, dayplan_power AS power, dayplan_forecast AS forecast,
	dayplan_follow AS follow, dayplan_follow_s AS follow_s, dayplan_pulse_wh AS pulse_wh,
	netload_grid_in AS grid_in, netload_grid_out AS grid_out,
	netload_bat_in AS bat_in, netload_bat_out AS bat_out,
	buy/100000 AS buy, sell/100000 AS sell,
	IF(dayplan_command = 'DISCHARGE', netload_grid_in, netload_grid_out) AS wrong_kwh,
	IF(dayplan_command = 'DISCHARGE', netload_grid_in*buy, netload_grid_out*sell)/100000 AS wrong_eur,
	LEAST(netload_grid_in, netload_grid_out) AS both_kwh,
	LEAST(netload_grid_in, netload_grid_out)*(buy - sell)/100000 AS both_eur
FROM dayplan
JOIN netload ON netload_start = dayplan_start
LEFT JOIN v_electricity_price ON epex_start = dayplan_start
WHERE dayplan_command IN ('CHARGE', 'DISCHARGE') AND netload_grid_in IS NOT NULL;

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

-- the model of our solar panels (day_planner solar_model, tools/solar_sky.py
-- --model): domoctopus fills solar_model from the file when it is empty;
-- the clear quarters it learns the skyline from go into solar_skyline_obs;
-- for a new fit: empty both (DELETE FROM ...) and restart
-- (solar_map_device and solar_map_cell of before may be dropped)
CREATE TABLE IF NOT EXISTS solar_model (
	sm_device VARCHAR(32) NOT NULL PRIMARY KEY,	-- as in the model: SB40, SB15 Left
	sm_params MEDIUMTEXT NOT NULL,			-- json: the inverter, panels and shade
	sm_stored BIGINT NOT NULL			-- unix time
);

CREATE TABLE IF NOT EXISTS solar_skyline_obs (
	sso_device VARCHAR(32) NOT NULL,
	sso_time BIGINT NOT NULL,			-- unix time of the quarter
	sso_az FLOAT NOT NULL,				-- degrees, the sun in its middle
	sso_el FLOAT NOT NULL,
	sso_s FLOAT NOT NULL,				-- the part of the sun beam that got through
	PRIMARY KEY (sso_device, sso_time)
);

-- where the solar energy went, per quarter of netload (solaracct.c,
-- SOLAR_ACCOUNTING.md): solar first to the house, then into the battery,
-- the rest exported; the battery's loss first from its solar part, to
-- the house from its solar part first, exported from its grid part
-- first; pool: what it holds at the end by origin (NULL: not known yet);
-- domoctopus fills it after netload, the first time over all of netload
-- (DELETE FROM solar_account: all over again)
CREATE TABLE IF NOT EXISTS solar_account (
	sa_start BIGINT NOT NULL PRIMARY KEY,		-- netload_start
	sa_usage DOUBLE NOT NULL,
	sa_pv_house DOUBLE NOT NULL,
	sa_pv_bat DOUBLE NOT NULL,
	sa_pv_grid DOUBLE NOT NULL,			-- solar exported directly
	sa_grid_house DOUBLE NOT NULL,
	sa_grid_bat DOUBLE NOT NULL,
	sa_bat_house_solar DOUBLE NOT NULL,
	sa_bat_house_grid DOUBLE NOT NULL,
	sa_bat_grid_solar DOUBLE NOT NULL,		-- solar exported via the battery
	sa_bat_grid_grid DOUBLE NOT NULL,
	sa_loss_solar DOUBLE NOT NULL,
	sa_loss_grid DOUBLE NOT NULL,
	sa_pool_solar DOUBLE NULL,
	sa_pool_grid DOUBLE NULL
);

-- with the price: what the exported solar brought (sell)
CREATE OR REPLACE VIEW v_solar_account AS
SELECT sa_start AS start, netload_pv AS pv, sa_usage AS e_usage,
	sa_pv_house AS pv_house, sa_pv_bat AS pv_bat, sa_pv_grid AS pv_grid,
	sa_grid_house AS grid_house, sa_grid_bat AS grid_bat,
	sa_bat_house_solar AS bat_house_solar, sa_bat_house_grid AS bat_house_grid,
	sa_bat_grid_solar AS bat_grid_solar, sa_bat_grid_grid AS bat_grid_grid,
	sa_loss_solar AS loss_solar, sa_loss_grid AS loss_grid,
	sa_pool_solar AS pool_solar, sa_pool_grid AS pool_grid,
	sell/100000 AS sell,
	sa_pv_grid*sell/100000 AS pv_grid_eur,
	sa_bat_grid_solar*sell/100000 AS bat_grid_solar_eur
FROM solar_account
JOIN netload ON netload_start = sa_start
LEFT JOIN v_electricity_price ON epex_start = sa_start;
