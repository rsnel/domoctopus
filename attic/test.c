#include "strenum.h"
#include "verbose.h"
#include <stdio.h>
#include <stdlib.h>

const char *noc[] = { "normal", "open", "close" };
const char **noc_lookup[4];

int main(int argc, char *argv[]) {
	strenum_t s;
	bool ret;
	verbose_init(argv[0]);
	strenum_init(&s, noc, 3, 0, noc_lookup, 2);
	VERBOSE("%s", strenum_to_string(&s, 0));
	VERBOSE("%s", strenum_to_string(&s, 1));
	VERBOSE("%s", strenum_to_string(&s, 2));
	int index;
	ret = strenum_to_enum(&s, "close", &index);
	VERBOSE("ret=%d index %d", ret, index);
	/*
	shashtbl_t h;
	shashtbl_init_simple(&h, 2, 1);
	shashtbl_elt_t elts[3] = {
		{ .key = "normal" },
		{ .key = "open" },
		{ .key = "close" }
	};
	shashtbl_add_elt(&h, &elts[0]);
	shashtbl_add_elt(&h, &elts[1]);
	shashtbl_add_elt(&h, &elts[2]);
	for (int i = 0; i < 4; i++) {
		printf("bucket[%d]=%d\n", i, llist_get_count(&h.buckets[i]));
	}
	*/
}
