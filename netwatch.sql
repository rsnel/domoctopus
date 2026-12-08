-- netwatch (netwatch.h): the network per minute and its events, so the
-- timeline of the status page survives a restart; domoctopus applies
-- this file itself (schema.h) and keeps keep_days (30) days of minutes
CREATE TABLE IF NOT EXISTS netwatch_minute (
	nm_minute BIGINT NOT NULL,		-- unix time of the start of the minute
	nm_target VARCHAR(48) NOT NULL,		-- the name; @emeter: the energy meter's datagrams
	nm_sent SMALLINT UNSIGNED NOT NULL,	-- pings (@emeter: 60)
	nm_lost SMALLINT UNSIGNED NOT NULL,	-- lost (@emeter: the seconds of a gap)
	nm_slow SMALLINT UNSIGNED NOT NULL,	-- answered slower than rtt_warn
	nm_max FLOAT NOT NULL,			-- the slowest answer, ms
	PRIMARY KEY (nm_minute, nm_target)
) ENGINE=InnoDB;

CREATE TABLE IF NOT EXISTS netwatch_event (
	ne_id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY,
	ne_time DOUBLE NOT NULL,		-- unix time
	ne_line VARCHAR(255) NOT NULL,		-- as in the log, without "net: "
	KEY ne_time (ne_time)
) ENGINE=InnoDB;
