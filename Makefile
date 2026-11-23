CFLAGS=-Wall -I/usr/include/modbus -g
LDLIBS=-lmosquitto -ljansson -lm -lpthread -lev -lmodbus -lmariadb -lcurl

all: domoctopus strenum_helper

domoctopus: domoctopus.c verbose.c verbose.h shashtbl.c shashtbl.h llist.c llist.h utils.h mq.c mq.h strenum.c strenum.h sma.c sma.h

strenum_helper: strenum_helper.c strenum.c strenum.h verbose.c verbose.h

clean:
	rm domoctopus

install: domoctopus
	sudo mv /usr/local/bin/domoctopus /usr/local/bin/domoctopus.old
	sudo cp domoctopus /usr/local/bin/domoctopus
	sudo systemctl restart domoctopus


restore:
	sudo rm /usr/local/bin/domoctopus
	sudo mv /usr/local/bin/domoctopus.old /usr/local/bin/domoctopus
	sudo systemctl restart domoctopus

