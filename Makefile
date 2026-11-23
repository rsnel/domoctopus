CFLAGS=-Wall -I/usr/include/modbus -g
LDLIBS=-lmosquitto -ljansson -lm -lpthread -lev -lmodbus -lmariadb -lcurl

.PHONY: all clean install restore check

all: domoctopus strenum_helper

domoctopus: domoctopus.c verbose.c verbose.h shashtbl.c shashtbl.h llist.c llist.h utils.h mq.c mq.h strenum.c strenum.h sma.c sma.h codec.c codec.h

strenum_helper: strenum_helper.c strenum.c strenum.h verbose.c verbose.h

# unit tests for codec.c, needs none of the libraries of domoctopus
test_codec: test_codec.c codec.c codec.h verbose.c verbose.h
	$(CC) $(CFLAGS) -o $@ test_codec.c codec.c verbose.c -lpthread

check: test_codec
	./test_codec

clean:
	rm -f domoctopus strenum_helper test_codec

# the old binary is kept as domoctopus.old for 'make restore', on the
# very first install there is no old binary to keep
install: domoctopus
	if [ -e /usr/local/bin/domoctopus ]; then sudo mv /usr/local/bin/domoctopus /usr/local/bin/domoctopus.old; fi
	sudo cp domoctopus /usr/local/bin/domoctopus
	sudo systemctl restart domoctopus


restore:
	sudo rm /usr/local/bin/domoctopus
	sudo mv /usr/local/bin/domoctopus.old /usr/local/bin/domoctopus
	sudo systemctl restart domoctopus
