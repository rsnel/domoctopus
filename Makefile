CFLAGS=-Wall -I/usr/include/modbus -g
LDLIBS=-lmosquitto -ljansson -lm -lpthread -lev -lmodbus -lmariadb -lcurl

.PHONY: all clean install restore check itest checkconfig regs

all: domoctopus strenum_helper

DOMOCTOPUS_DEPS = domoctopus.c verbose.c verbose.h shashtbl.c shashtbl.h llist.c llist.h utils.h mq.c mq.h strenum.c strenum.h sma.c sma.h codec.c codec.h mbcmd.c modbus_regs.c modbus_regs.h config.c config.h http.c http.h cop.c cop.h cluster.c cluster.h fuse.c fuse.h solar.c solar.h batplan.c batplan.h batsoc.c batsoc.h solaracct.c solaracct.h trafo.c trafo.h dayplan.c dayplan.h aircomode.c aircomode.h heatloss.c heatloss.h sky.c sky.h status_html.c schema.c schema.h schema_sql.c netwatch.c netwatch.h pricefetch.c pricefetch.h openmeteo.c openmeteo.h plants.c plants.h ned.c ned.h zp.c zp.h gas.c gas.h cantext.c cantext.h candecode.c candecode.h beamer.c beamer.h

domoctopus: $(DOMOCTOPUS_DEPS)

# the tables and views, compiled in and applied by domoctopus when they
# changed (schema.h); in this order: a view after what it uses
SCHEMA_SQL = price_views.sql ned.sql plant_outage.sql gas_quote.sql transformer.sql dayplan.sql zonneplan_price.sql netwatch.sql

schema_sql.c: $(SCHEMA_SQL) Makefile
	( echo '#include "schema.h"'; echo 'const schema_file_t schema_files[] = {'; \
		for f in $(SCHEMA_SQL); do echo "{ \"$$f\","; \
			sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $$f; echo '},'; done; \
		echo '};'; echo 'const int schema_nfiles = sizeof(schema_files)/sizeof(schema_files[0]);' ) > $@

# the status page, compiled in
status_html.c: status.html
	( echo '#include <stddef.h>'; echo 'const char status_html[] ='; \
		sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $<; \
		echo ';'; echo 'const size_t status_html_len = sizeof(status_html) - 1;' ) > $@

strenum_helper: strenum_helper.c strenum.c strenum.h verbose.c verbose.h

# CAN frames from MQTT (canbus/<id>), not built by 'make all'
cansniff: cansniff.c candecode.c candecode.h cantext.c cantext.h verbose.c verbose.h
	$(CC) $(CFLAGS) -o $@ cansniff.c candecode.c cantext.c verbose.c -lmosquitto -ljansson -lpthread

# unit tests for codec.c, needs none of the libraries of domoctopus
test_codec: test_codec.c codec.c codec.h verbose.c verbose.h
	$(CC) $(CFLAGS) -o $@ test_codec.c codec.c verbose.c -lpthread

test_mbcmd: test_mbcmd.c mbcmd.c modbus_regs.c modbus_regs.h sma.c sma.h codec.h verbose.c verbose.h
	$(CC) $(CFLAGS) -o $@ test_mbcmd.c mbcmd.c modbus_regs.c sma.c verbose.c -lpthread

# cluster.c against frames from the CAN captures
test_cluster: test_cluster.c cluster.c cluster.h
	$(CC) $(CFLAGS) -o $@ test_cluster.c cluster.c

# the model of the main circuit breakers (for current limiting)
test_fuse: test_fuse.c fuse.c fuse.h
	$(CC) $(CFLAGS) -o $@ test_fuse.c fuse.c -lm

# the solar control rules in a simulated house
test_solar: test_solar.c solar.c solar.h
	$(CC) $(CFLAGS) -o $@ test_solar.c solar.c -lm

# the rules of command_from_db and the fuse protection of the battery
test_batplan: test_batplan.c batplan.c batplan.h
	$(CC) $(CFLAGS) -o $@ test_batplan.c batplan.c -lm

# the state of charge estimator against the output of batsoc.php
test_batsoc: test_batsoc.c batsoc.c batsoc.h
	$(CC) $(CFLAGS) -o $@ test_batsoc.c batsoc.c -lm

# the plausible transformer temperature (a PTC with a bad contact)
test_dayplan: test_dayplan.c dayplan.c dayplan.h batplan.h test_dayplan.ref
	$(CC) $(CFLAGS) -o $@ test_dayplan.c dayplan.c -lm

test_heatloss: test_heatloss.c heatloss.c heatloss.h
	$(CC) $(CFLAGS) -o $@ test_heatloss.c heatloss.c -lm

test_sky: test_sky.c sky.c sky.h
	$(CC) $(CFLAGS) -o $@ test_sky.c sky.c $(LDFLAGS) -ljansson -lm

test_aircomode: test_aircomode.c aircomode.c aircomode.h
	$(CC) $(CFLAGS) -o $@ test_aircomode.c aircomode.c -lm

test_netwatch: test_netwatch.c netwatch.c netwatch.h
	$(CC) $(CFLAGS) -o $@ test_netwatch.c netwatch.c -lm

test_pricefetch: test_pricefetch.c pricefetch.c pricefetch.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_pricefetch.c pricefetch.c -ljansson -lm

FETCHERS = openmeteo.c plants.c ned.c zp.c gas.c
test_fetchers: test_fetchers.c $(FETCHERS) openmeteo.h plants.h ned.h zp.h gas.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_fetchers.c $(FETCHERS) -ljansson -lm

test_schema: test_schema.c schema.c schema.h schema_sql.c
	$(CC) $(CFLAGS) -o $@ test_schema.c schema.c schema_sql.c

test_beamer: test_beamer.c beamer.c beamer.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_beamer.c beamer.c

test_cantext: test_cantext.c cantext.c cantext.h candecode.c candecode.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ test_cantext.c cantext.c candecode.c

test_trafo: test_trafo.c trafo.c trafo.h
	$(CC) $(CFLAGS) -o $@ test_trafo.c trafo.c -lm

# try that model: trip curve (-c) or a scenario, not built by 'make all'
fuse_sim: fuse_sim.c fuse.c fuse.h
	$(CC) $(CFLAGS) -o $@ fuse_sim.c fuse.c -lm

# where the solar energy went (SOLAR_ACCOUNTING.md)
test_solaracct: test_solaracct.c solaracct.c solaracct.h
	$(CC) $(CFLAGS) -o $@ test_solaracct.c solaracct.c -lm

# the COP estimate against the values of the Python model it was ported from
test_cop: test_cop.c cop.c cop.h test_cop.ref
	$(CC) $(CFLAGS) -o $@ test_cop.c cop.c -lm

# loads domoctopus.jsonc (and broken variants of it) with config.c
test_config: test_config.c config.c config.h verbose.c verbose.h batplan.c batplan.h sky.c sky.h trafo.h domoctopus.jsonc
	$(CC) $(CFLAGS) -o $@ test_config.c config.c verbose.c batplan.c sky.c -ljansson -lpthread -lm

check: test_codec test_mbcmd test_config test_cop test_cluster test_fuse test_solar test_batplan test_batsoc test_solaracct test_trafo test_dayplan test_aircomode test_heatloss test_sky test_schema test_netwatch test_pricefetch test_fetchers test_cantext test_beamer
	./test_cop
	./test_codec
	./test_mbcmd
	./test_config domoctopus.jsonc
	./test_cluster
	./test_fuse
	./test_solar
	./test_batplan
	./test_batsoc
	./test_solaracct
	./test_trafo
	./test_dayplan
	./test_aircomode
	./test_heatloss
	./test_sky
	./test_schema
	TZ=Europe/Amsterdam ./test_netwatch
	./test_pricefetch
	./test_fetchers
	./test_cantext
	./test_beamer

# check the installed configuration file
# integration tests (itest/README): the whole daemon, domoctopus.c
# included with its main renamed, against fakes of mosquitto, libmodbus,
# MariaDB, curl and libev (itest/fakes.c), with the example config; only
# jansson is real; built and logged in ITEST_DIR (default
# /tmp/domoctopus-itest), one line per test; make itest ITESTS=itest_p1
ITEST_MODULES = $(filter-out domoctopus.c,$(filter %.c,$(DOMOCTOPUS_DEPS)))
ITESTS = $(basename $(notdir $(wildcard itest/itest_*.c)))

itest: $(ITEST_MODULES)
	@CC="$(CC)" CFLAGS="$(CFLAGS)" LDFLAGS="$(LDFLAGS)" ITEST_MODULES="$(ITEST_MODULES)" sh itest/run.sh $(ITESTS)

checkconfig: domoctopus
	./domoctopus -t -c /etc/domoctopus/domoctopus.jsonc

# regenerate the table of writable registers from SMA's HTML modbus
# lists (after a firmware update), e.g.
# make regs SB15=modbuslist_en-1vl.html SB40=Parameters_and_Measured_Values.html SI60=si60.html
regs:
	./gen_modbus_regs.py sb15=$(SB15) sb40=$(SB40) si60=$(SI60) > modbus_regs.c.new
	mv modbus_regs.c.new modbus_regs.c

clean:
	rm -f domoctopus strenum_helper cansniff test_codec test_mbcmd test_config test_cop test_cluster test_fuse test_solar test_batplan test_batsoc test_solaracct test_trafo test_dayplan test_aircomode test_heatloss test_sky test_schema test_netwatch test_pricefetch test_fetchers test_cantext test_beamer fuse_sim status_html.c schema_sql.c

# the old binary is kept as domoctopus.old for 'make restore', on the
# very first install there is no old binary to keep
install: domoctopus
	./domoctopus -t -c /etc/domoctopus/domoctopus.jsonc
	if [ -e /usr/local/bin/domoctopus ]; then sudo mv /usr/local/bin/domoctopus /usr/local/bin/domoctopus.old; fi
	sudo cp domoctopus /usr/local/bin/domoctopus
	sudo systemctl restart domoctopus


restore:
	sudo rm /usr/local/bin/domoctopus
	sudo mv /usr/local/bin/domoctopus.old /usr/local/bin/domoctopus
	sudo systemctl restart domoctopus
