/* fakes.h - what the integration tests see of the fakes (fakes.c) */
#ifndef INCLUDE_DOMOCTOPUS_ITEST_FAKES_H
#define INCLUDE_DOMOCTOPUS_ITEST_FAKES_H 1

/* every MQTT publish ("PUB topic=payload"), modbus and SQL call, in order */
#define FAKE_LOG_N	20000
#define FAKE_LOG_LEN	2048
extern char fake_log[FAKE_LOG_N][FAKE_LOG_LEN];
extern int fake_n;

/* modbus_connect calls */
extern int fake_connects;

/* the answer of curl to a URL (NULL: a failure) and its HTTP status */
extern const char *(*fake_curl_answer)(const char *url);
extern int fake_curl_n;
extern long fake_curl_code;

/* the MariaDB client: errors and a slow ping */
extern unsigned fake_errno;
extern const char *fake_errmsg;
extern int fake_ping_ms;

#endif /* INCLUDE_DOMOCTOPUS_ITEST_FAKES_H */
