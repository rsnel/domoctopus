#include <stdint.h>
#include <assert.h>
#include "strenum.h"
#include "verbose.h"

static uint32_t hash_sdbm_tweak(const char *str, uint32_t hash) {
        int c;

        while ((c = ((unsigned char)*str++))) hash = c + (hash<<6) + (hash<<16) - hash;

        return hash;
}

static int get_index(strenum_t *s, const char *key) {
	return hash_sdbm_tweak(key, s->tweak)>>(32-s->bits);
}

#define SIZE (1<<s->bits)

bool strenum_setup_and_check(strenum_t *s) {
	if (SIZE < s->no_keys) return false;
	bzero(s->lookup, sizeof(char*)*SIZE);
	for (uint32_t i = 0; i < s->no_keys; i++) {
		uint32_t index = get_index(s, s->keys[i]);
		if (s->lookup[index] != NULL) return false;
		s->lookup[index] = &s->keys[i];
	}
	return true;
}

void strenum_init(strenum_t *s, const char **keys, int no_keys, uint32_t tweak,
		const char ***lookup, int bits) {
	assert(s && bits <= 30 && NULL == 0);
	s->keys = keys;
	s->no_keys = no_keys;
	s->tweak = tweak;
	s->lookup = lookup;
	s->bits = bits;

	bool ret = strenum_setup_and_check(s);
	assert(ret);
}

bool strenum_to_enum(strenum_t *s, const char *key, void *ret) {
	const char **ptr = s->lookup[get_index(s, key)];

	if (!ptr) return false;

	*(int*)ret = ptr - s->keys;

	return !strcmp(*ptr, key);
}

const char *strenum_to_string(strenum_t *s, int index) {
	assert(index >= 0 && index < s->no_keys);
	return s->keys[index];
}

