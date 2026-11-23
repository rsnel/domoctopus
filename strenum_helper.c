#include "strenum.h"
#include "verbose.h"
#include <stdio.h>
#include <stdlib.h>
#include <assert.h>

bool research(strenum_t *s) {
	s->tweak = 0;
	s->lookup = alloca(sizeof(char**)<<s->bits);
	VERBOSE("trying with %d bits", s->bits);

	do {
		if (strenum_setup_and_check(s)) return true;
		s->tweak++;
	} while (s->tweak != 0);

	return false;
}

int main(int argc, char *argv[]) {
	strenum_t s;
	int log = 0;

	verbose_init(argv[0]);
	argc--; // disregard program name
	s.no_keys = argc;
	argc--; // to compute minimum required bits, we decrease by 1
	if (argc < 1) FATAL("program requires at least two arguments");
	VERBOSE("argc=%d", argc);
	do log++;
	while (argc >>= 1);

	VERBOSE("log=%d", log);

	s.keys = (const char**)&argv[1];
	s.bits = log;
	VERBOSE("s->no_keys=%d", s.no_keys);

	while (!research(&s)) s.bits++;

	printf("s->bits=%d\n", s.bits);
	printf("s->tweak=%u\n", s.tweak);
}
