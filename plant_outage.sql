-- the table of plants_fetch.py: the current outages of EDF's power stations
-- (REMIT, the latest version of each publication that is still active)
CREATE TABLE IF NOT EXISTS plant_outage (
	po_id VARCHAR(64) NOT NULL,		-- Identifiant of the publication
	po_version INT NOT NULL,
	po_name VARCHAR(64) NOT NULL,		-- the unit, e.g. PALUEL 2
	po_fuel VARCHAR(64) NOT NULL,		-- Filiere, e.g. Nucleaire (with the accent)
	po_start BIGINT NOT NULL,		-- unix time
	po_end BIGINT NOT NULL,			-- unix time, (expected) end
	po_type VARCHAR(64) NOT NULL,		-- e.g. planned, unplanned
	po_cause VARCHAR(255) NOT NULL,
	po_pmax DOUBLE NOT NULL,		-- MW
	po_pavail DOUBLE NOT NULL,		-- MW left during the outage
	po_published BIGINT NOT NULL,
	po_fetched BIGINT NOT NULL,
	PRIMARY KEY (po_id),
	KEY (po_fuel, po_start, po_end)
) DEFAULT CHARSET = utf8mb4;
