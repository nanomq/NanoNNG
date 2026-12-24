// Copyright 2026 NanoMQ Team, Inc.
// SPDX-License-Identifier: MIT

#include <nng/supplemental/nanolib/log.h>

#include "nuts.h"

#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <syslog.h>
#include <unistd.h>

static void
test_uds_syslog(void)
{
	static const int severity[] = { LOG_EMERG, LOG_ERR, LOG_WARNING,
		LOG_INFO, LOG_DEBUG, LOG_DEBUG };
	char               dir[] = "/tmp/nng-log-XXXXXX";
	struct sockaddr_un addr  = { .sun_family = AF_UNIX };
	char               buf[1200];
	char               expected[128];
	int                fd;

	NUTS_ASSERT(mkdtemp(dir) != NULL);
	snprintf(addr.sun_path, sizeof(addr.sun_path), "%s/syslog", dir);
	fd = socket(AF_UNIX, SOCK_DGRAM, 0);
	NUTS_ASSERT(fd >= 0);
	NUTS_ASSERT(bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == 0);
	log_add_uds(addr.sun_path, "nmq", NNG_LOG_TRACE, NULL);
	for (int level = NNG_LOG_FATAL; level <= NNG_LOG_TRACE; level++) {
		log_log(level, "file%%.c", 42, "compute%%", "value=%d %s", 7,
		    "50% done");
		ssize_t len = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT);
		NUTS_ASSERT(len > 0);
		buf[len] = '\0';
		snprintf(expected, sizeof(expected), "<%d>",
		    LOG_DAEMON | severity[level]);
		NUTS_TRUE(strncmp(buf, expected, strlen(expected)) == 0);

		// SDV includes the RFC 3164 timestamp and hostname before the tag.
		NUTS_ASSERT(strstr(buf, " nmq: [") != NULL);
		char *suffix = strchr(buf, ']');
		NUTS_ASSERT(suffix != NULL);
		snprintf(expected, sizeof(expected), "] %-5s %s",
		    log_level_string(level), "file%%.c:42 compute%%: value=7 50% done");
		NUTS_MATCH(suffix, expected);
	}
	log_clear_callback();
	uds_closelog();
	close(fd);
	unlink(addr.sun_path);
	rmdir(dir);
}

NUTS_TESTS = {
	{ "UDS severity and formatting", test_uds_syslog },
	{ NULL, NULL },
};
