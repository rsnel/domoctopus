#include <stdio.h>
#include <math.h>
#include <float.h>
#include <assert.h>
#include <string.h>
#include "mq.h"
#include "verbose.h"

typedef struct outbuf_s {
        char *buf;
        size_t size, len;
} outbuf_t;

static size_t write_callback(char *ptr, size_t size,
                size_t nmemb, void *userdata) {
        assert(size == 1);
        outbuf_t *o = userdata;

        if (o->len + nmemb > o->size) return 0;

        memcpy(o->buf + o->len, ptr, nmemb);
        o->len += nmemb;

        return nmemb;
}

static void *curlsend(void *priv, const char *path, int len, const char *buf) {
	char out[65536];
	int ret;
        json_error_t error;
        outbuf_t o = {
                .buf = out,
                .size = sizeof(out)
        };

	curl_t *c = priv;

	if ((ret = curl_url_set(c->url, CURLUPART_PATH, path, 0))
			!= CURLUE_OK) {
		WARNING("curl_url_set(CURLUPART_PATH, \"%s\", 0): %s",
				path, curl_url_strerror(ret));
		return NULL;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_CURLU, c->url))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_CURLU, url): %s",
				curl_easy_strerror(ret));
		return NULL;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_POSTFIELDS, buf))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_POSTFIELDS, buf): %s",
				curl_easy_strerror(ret));
		return NULL;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_POSTFIELDSIZE, len))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_POSTFIELDSIZE, len): %s",
				curl_easy_strerror(ret));
		return NULL;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_WRITEFUNCTION,
					write_callback)) != CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_WRITEFUNCTION, url): %s",
				curl_easy_strerror(ret));
		return NULL;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_WRITEDATA, &o))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_WRITEDATA, &o): %s",
				curl_easy_strerror(ret));
		return NULL;
	}


	if ((ret = curl_easy_perform(c->ch)) != CURLE_OK) {
		WARNING("curl_easy_perform(): %s", curl_easy_strerror(ret));
		return NULL;
	}

	json_t *j = json_loadb(out, o.len, JSON_DECODE_ANY|JSON_REJECT_DUPLICATES, &error);

	if (!j) {
		WARNING("unable to parse JSON on line %d and column %d: %s (%s)",
                        error.line, error.column, error.text, error.source);
		return NULL;
	}

	if (!json_unpack(j, "{ s: i }", "err", &ret)) {
		WARNING("webserver returned error %d for %s", ret, path);
		json_decref(j); // was leaked
		return NULL;
	}

        return j;
}

static void *publish(void *m, const char *topic, int len, const char *buf) {
	mosquitto_call(publish, m, NULL, topic, len, buf, 1, 1);
	return NULL;
}

static void *will_set(void *m, const char *topic, int len, const char *buf) {
	mosquitto_call(will_set, m, topic, len, buf, 1, 1);
	return NULL;
}

static size_t vpf(size_t size, char *buf, const char *topic, const char *format, va_list ap) {
	int ret = vsnprintf(buf, size, format, ap);

	if (ret < 0) return 0;

	// vsnprintf needs room for the terminating NUL, if the output
	// has exactly size characters it is truncated; report it as too
	// long, vsenda() treats size > sizeof(buf) as an error
	if (ret >= size) return size + 1;

	return ret;
}

json_t *mq_packj_fatal(const char *format, ...) {
	va_list ap;
	json_error_t error;
	va_start(ap, format);
	json_t *j = json_vpack_ex(&error, 0, format, ap);
	va_end(ap);

	if (!j) FATAL("unable to pack JSON data on line %d and column %d "
			"for format string: %s (%s)", error.line, error.column,
			error.text, error.source);

	return j;
}

static size_t vpj(size_t size, char *buf, const char *path, const char *format, va_list ap) {
	size_t ret;
	json_error_t error;
	json_t *j = json_vpack_ex(&error, 0, format, ap);

	if (!j) FATAL("unable to pack JSON data on line %d and column %d "
			"of format string for path %s: %s (%s)",
			error.line, error.column, path, error.text, error.source);

	ret = json_dumpb(j, buf, size, JSON_REAL_PRECISION(10));

	json_decref(j);

	return ret;
}

static void *vsenda(size_t (*vp)(size_t, char*, const char*, const char*, va_list),
		void *(*send)(void*, const char*, int, const char*),
		void *m, const char *path, const char *format, va_list ap) {
	char buf[2048];
	size_t size;
	size = vp(sizeof(buf), buf, path, format, ap);

	if (size == 0)
		FATAL("unable to convert format \"%s\" to string for path %s", format, path);
	else if (size > sizeof(buf))
		FATAL("message (%zu bytes) too long for buffer (%zu bytes)", size, sizeof(buf));

	return send(m, path, size, buf);
}

static void *publish_once(void *m, const char *topic, int len, const char *buf) {
	mosquitto_call(publish, m, NULL, topic, len, buf, 1, 0);
	return NULL;
}

/* a command: not retained (a broker must not replay it), any length */
void mq_commands(struct mosquitto *m, const char *path, const char *text) {
	publish_once(m, path, strlen(text), text);
}

/* a string of any length as it is */
void mq_publishs(struct mosquitto *m, const char *path, const char *text) {
	publish(m, path, strlen(text), text);
}

void mq_publishf(struct mosquitto *m, const char *path, const char *format, ...) {
	va_list ap;
	va_start(ap, format);
	vsenda(vpf, publish, m, path, format, ap);
	va_end(ap);
}

void mq_will_setf(struct mosquitto *m, const char *path, const char *format, ...) {
	va_list ap;
	va_start(ap, format);
	vsenda(vpf, will_set, m, path, format, ap);
	va_end(ap);
}

void mq_publishj(struct mosquitto *m, const char *path, const char *format, ...) {
	va_list ap;
	va_start(ap, format);
	vsenda(vpj, publish, m, path, format, ap);
	va_end(ap);
}

bool mq_unpackj(json_t *j, const char *path, const char *format, ...) {
	json_error_t error;
	va_list ap;
	va_start(ap, format);
	bool ret = json_vunpack_ex(j, &error, 0, format, ap);
	va_end(ap);

	if (ret) WARNING("unable to unpack JSON data on line %d and column %d "
			"of format string for %s: %s (%s)", error.line,
			error.column, path, error.text, error.source);

	return !ret;
}

json_t *jcurl(curl_t *c, const char *path, const char *format, ...) {
        va_list ap;
        json_t *j;

        va_start(ap, format);
	j = vsenda(vpj, curlsend, c, path, format, ap);
        va_end(ap);

        return j;
}

int curl_init(curl_t *c, const char *base) {
	int ret;

	c->url = NULL;

        if (!(c->ch = curl_easy_init())) {
		WARNING("curl_easy_init(): unable to allocate context");
		return -1;
	}

        if (!(c->url = curl_url())) {
		WARNING("curl_url(): unable to allocate context");
		goto fail;
	}

	if ((ret = curl_url_set(c->url, CURLUPART_URL, base, 0)) != CURLUE_OK) {
		WARNING("curl_url_set(CURLUPART_URL, \"%s\", 0): %s",
				base, curl_url_strerror(ret));
		goto fail;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_SSL_VERIFYPEER, 0))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_SSL_VERIFYPEER, 0): %s",
				curl_easy_strerror(ret));
		goto fail;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_SSL_VERIFYHOST, 0))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_SSL_VERIFYHOST, 0): %s",
				curl_easy_strerror(ret));
		goto fail;
	}

	if ((ret = curl_easy_setopt(c->ch, CURLOPT_TIMEOUT_MS, 10000))
			!= CURLE_OK) {
		WARNING("curl_easy_setopt(CURLOPT_TIMEOUT_MS, 10000): %s",
				curl_easy_strerror(ret));
		goto fail;
	}

	return 0;

fail:
	// the caller retries in a loop, so don't leak the handles
	curl_cleanup(c);
	return -1;
}

void curl_cleanup(curl_t *c) {
        curl_easy_cleanup(c->ch);
        curl_url_cleanup(c->url);
}

json_t *json_vofe(json_t *o) {
        void *iter = json_object_iter(o);
        if (!iter) return NULL;

        return json_object_iter_value(iter);
}

