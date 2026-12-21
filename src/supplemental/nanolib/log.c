#include "nng/supplemental/nanolib/log.h"
#include "nng/supplemental/nanolib/conf.h"
#include "nng/supplemental/nanolib/file.h"
#include "core/nng_impl.h"
#include "core/defs.h"

#define INDEX_FILE_NAME ".idx"
#define MAX_CALLBACKS 10

#if NNG_PLATFORM_WINDOWS
#include <share.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#define ssize_t int  /* Windows doesn't have ssize_t */
#define nano_localtime(t, pTm) localtime_s(pTm, t)
#else
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/types.h>
#if !defined(NNG_PLATFORM_QNX)
#include <sys/syscall.h>
#endif
#include <errno.h>
#if defined(SUPP_SYSLOG)
#include <syslog.h>
static int syslog_socket = -1;
static struct sockaddr_un syslog_addr;
static const char *log_ident = NULL;
static int log_option = 0;
static int log_facility = LOG_USER;
#endif
#define nano_localtime(t, pTm) localtime_r(t, pTm)
#endif


typedef struct {
	log_func  fn;
	void *    udata;
	uint8_t   level;
	nng_mtx * mtx;
	conf_log *config;
} log_callback;

static struct {
	void *         udata;
	uint8_t        level;
	nni_atomic_int session_conflict_interval;
	log_callback   callbacks[MAX_CALLBACKS];
} L;

static const char *level_strings[] = {
	"FATAL",
	"ERROR",
	"WARN",
	"INFO",
	"DEBUG",
	"TRACE",
};

#ifdef LOG_USE_COLOR
static const char *level_colors[] = {
	"\x1b[35m",
	"\x1b[31m",
	"\x1b[33m",
	"\x1b[32m",
	"\x1b[36m",
	"\x1b[94m",
};
#endif

static void file_rotation(FILE *fp, conf_log *config);

static void
stdout_callback(log_event *ev)
{
	char buf[64];
#if (NNG_PLATFORM_WINDOWS || NNG_PLATFORM_DARWIN || NNG_PLATFORM_QNX)
	int pid = nni_plat_getpid();
#else
	pid_t pid = syscall(__NR_gettid);
#endif

	buf[strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &ev->time)] = '\0';
#ifdef LOG_USE_COLOR
#ifdef ENABLE_LOG_LINE
	fprintf(ev->udata,
	    "%s [%i] %s%-5s\x1b[0m \x1b[0m%s:%d \x1b[0m %s: ", buf, pid,
	    level_colors[ev->level], level_strings[ev->level], ev->file,
	    ev->line, ev->func);
#else
	fprintf(ev->udata,
	    "%s [%i] %s%-5s\x1b[0m \x1b[0m%s: \x1b[0m %s: ", buf, pid,
	    level_colors[ev->level], level_strings[ev->level], ev->file,
	    ev->func);
#endif // ENABLE_LOG_LINE

#else // LOG_USE_COLOR

#ifdef ENABLE_LOG_LINE
	fprintf(ev->udata, "%s [%i] %-5s %s:%d %s: ", buf, pid,
	    level_strings[ev->level], ev->file, ev->line, ev->func);
#else
	fprintf(ev->udata, "%s [%i] %-5s %s: %s: ", buf, pid,
	    level_strings[ev->level], ev->file, ev->func);
#endif

#endif
	vfprintf(ev->udata, ev->fmt, ev->ap);
	fprintf(ev->udata, "\n");
	fflush(ev->udata);
}

static void
file_callback(log_event *ev)
{
	char buf[64];
#if (NNG_PLATFORM_WINDOWS || NNG_PLATFORM_DARWIN || NNG_PLATFORM_QNX)
	int pid = nni_plat_getpid();
#else
	pid_t pid = syscall(__NR_gettid);
#endif
#ifndef NNG_PLATFORM_WINDOWS
	if (nng_access(ev->config->dir, W_OK) < 0) {
		fprintf(stderr, "open path %s failed! close file!\n",
				ev->config->dir);
		if (ev->config->fp != NULL)
			fclose(ev->config->fp);
		ev->config->fp = NULL;
		return;
	}
#endif
	if (ev->config->fp == NULL) {
#ifdef NANO_PLATFORM_WINDOWS
		ev->config->fp = _fsopen(ev->config->abs_path, "a", _SH_DENYNO);
#else
		ev->config->fp = fopen(ev->config->abs_path, "a");
#endif
	}
	FILE *fp = ev->config->fp;
	buf[strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &ev->time)] = '\0';
#ifdef ENABLE_LOG_LINE
	fprintf(fp, "%s [%i] %-5s %s:%d: ", buf, pid,
	    level_strings[ev->level], ev->file, ev->line);
#else
	fprintf(fp, "%s [%i] %-5s %s: ", buf, pid,
	    level_strings[ev->level], ev->file);
#endif
	vfprintf(fp, ev->fmt, ev->ap);
	fprintf(fp, "\n");
	fflush(fp);

	file_rotation(fp, ev->config);
}

#if defined(SUPP_SYSLOG)

static uint8_t
convert_syslog_level(uint8_t level)
{
	switch (level) {
	case NNG_LOG_FATAL:
		return LOG_EMERG;
	case NNG_LOG_ERROR:
		return LOG_ERR;
	case NNG_LOG_WARN:
		return LOG_WARNING;
	case NNG_LOG_INFO:
		return LOG_INFO;
	case NNG_LOG_DEBUG:
	case NNG_LOG_TRACE:
		return LOG_DEBUG;
	default:
		return LOG_WARNING;
	}
}

static void
format_syslog_msg(log_event *ev, char *out, size_t out_sz)
{
#if (NNG_PLATFORM_WINDOWS || NNG_PLATFORM_DARWIN || NNG_PLATFORM_QNX)
	int pid = nni_plat_getpid();
#else
	pid_t pid = syscall(__NR_gettid);
#endif
	char    prefix[256];
	char    body[1024];
	va_list ap;

	snprintf(prefix, sizeof(prefix), "[%i] %-5s %s:%d %s: ", pid,
	    level_strings[ev->level], ev->file, ev->line, ev->func);

	va_copy(ap, ev->ap);
	vsnprintf(body, sizeof(body), ev->fmt, ap);
	va_end(ap);

	snprintf(out, out_sz, "%s%s", prefix, body);
}

static void
syslog_callback(log_event *ev)
{
	char msg[1280];

	format_syslog_msg(ev, msg, sizeof(msg));
	syslog(convert_syslog_level(ev->level), "%s", msg);
}

void
log_add_syslog(const char *log_name, uint8_t level, void *mtx)
{
	openlog(log_name, LOG_PID, LOG_DAEMON);
	log_add_callback(syslog_callback, NULL, level, mtx, NULL);
}
#ifndef NNG_PLATFORM_WINDOWS
void
uds_openlog(const char *uds_path, const char *ident, int option, int facility)
{
	log_ident    = ident;
	log_option   = option;
	log_facility = facility;

	if ((syslog_socket = socket(AF_UNIX, SOCK_DGRAM, 0)) < 0) {
		fprintf(stderr, "socket %s", strerror(errno));
		exit(EXIT_FAILURE);
	}

	memset(&syslog_addr, 0, sizeof(syslog_addr));
	syslog_addr.sun_family = AF_UNIX;
	strncpy(
	    syslog_addr.sun_path, uds_path, sizeof(syslog_addr.sun_path) - 1);

	int len = offsetof(struct sockaddr_un, sun_path) + strlen(uds_path);
	if (connect(syslog_socket, (struct sockaddr *) &syslog_addr, len) <
	    0) {
		fprintf(stderr, "connect to %s %s", uds_path, strerror(errno));
		exit(EXIT_FAILURE);
	}
}

void uds_vsyslog(int priority, const char *format, va_list args)
{
    char message[1024];
    char final_message[2048];
    char timestamp[32];
    char hostname[64];

    // Get the current time and format it in RFC 3164 style (e.g., "May  1 20:51:40")
    time_t now = time(NULL);
    struct tm *tm_info = localtime(&now);
    strftime(timestamp, sizeof(timestamp), "%b %d %H:%M:%S", tm_info);

    // Get the hostname
    if (gethostname(hostname, sizeof(hostname)) != 0) {
        strncpy(hostname, "localhost", sizeof(hostname) - 1);
        hostname[sizeof(hostname) - 1] = '\0';  // Ensure null termination
    }

    // Format the message
    vsnprintf(message, sizeof(message), format, args);

    // Ensure log_ident is set, use default if not provided
    const char *ident = log_ident ? log_ident : "unknown";

    // Build the final syslog message in the format: <PRI>timestamp hostname tag: message
    snprintf(final_message, sizeof(final_message), "<%d>%s %s %s: %s",
             priority | log_facility, timestamp, hostname, ident, message);

    size_t message_len = strlen(final_message);

    // Send the message via UDS
    if (syslog_socket >= 0) {
        if (sendto(syslog_socket, final_message, message_len, 0,
                   (struct sockaddr *) &syslog_addr, sizeof(syslog_addr)) < 0) {
            perror("sendto");
        }
    } else {
        fprintf(stderr, "Syslog socket not open\n");
    }
}
void uds_syslog(int priority, const char *format, ...) {
    va_list args;
    va_start(args, format);
    uds_vsyslog(priority, format, args);
    va_end(args);
}

void uds_closelog(void) {
    if (syslog_socket >= 0) {
        close(syslog_socket);
        syslog_socket = -1;
    }
}

static void
uds_syslog_callback(log_event *ev)
{
	char msg[1280];

	format_syslog_msg(ev, msg, sizeof(msg));
	uds_syslog(convert_syslog_level(ev->level), "%s", msg);
}

void
log_add_uds(const char *uds_path, const char *log_name, uint8_t level, void *mtx)
{
	uds_openlog(uds_path, log_name, LOG_PID, LOG_DAEMON);
	log_add_callback(uds_syslog_callback, NULL, level, mtx, NULL);
}
#endif

#else

void
log_add_syslog(const char *log_name, uint8_t level, void *mtx)
{
	NNI_ARG_UNUSED(log_name);
	NNI_ARG_UNUSED(level);
	NNI_ARG_UNUSED(mtx);
}

void
log_add_uds(const char *uds_path, const char *log_name, uint8_t level, void *mtx)
{
	NNI_ARG_UNUSED(uds_path);
	NNI_ARG_UNUSED(log_name);
	NNI_ARG_UNUSED(level);
	NNI_ARG_UNUSED(mtx);
}

#endif


const char *
log_level_string(int level)
{
	return level_strings[level];
}

int
log_level_num(const char *level)
{
	int count = (int) (sizeof(level_strings) / sizeof(level_strings[0]));
	for (int i = 0; i < count; i++) {
		if (nni_strcasecmp(level, level_strings[i]) == 0) {
			return i;
		}
	}
	return -1;
}
// for log level hot update
void
log_update_level(int new_level)
{
    L.level = new_level;
    for (int i = 0; i < MAX_CALLBACKS; i++) {
		// let it race, modern CPU will take care of it.
        if (L.callbacks[i].fn)
			L.callbacks[i].level = new_level;
    }
}

void
log_set_level(int level)
{
	L.level = level;
}

void
log_set_session_conflict_interval(uint16_t interval)
{
	nni_atomic_set(&L.session_conflict_interval, interval);
}

uint16_t
log_get_session_conflict_interval(void)
{
	int interval = nni_atomic_get(&L.session_conflict_interval);
	return interval == 0 ? LOG_SESSION_CONFLICT_INTERVAL_DEFAULT
	                     : (uint16_t) interval;
}

int
log_add_callback(
    log_func fn, void *udata, int level, void *mtx, conf_log *config)
{
	for (int i = 0; i < MAX_CALLBACKS; i++) {
		if (!L.callbacks[i].fn) {
			L.callbacks[i] = (log_callback) {
				.fn     = fn,
				.udata  = udata,
				.level  = level,
				.mtx    = (nng_mtx *) mtx,
				.config = config,
			};
			return 0;
		}
	}
	return -1;
}

void
log_clear_callback()
{
	memset(L.callbacks, 0, sizeof(log_callback) * MAX_CALLBACKS);
}

static void
file_rotation(FILE *fp, conf_log *config)
{
	// Note : do not call log_xxx() in this function, it will cause dead lock
	size_t sz = 0;
	int    rv;
	if ((rv = nni_plat_file_size(config->abs_path, &sz)) != 0) {
		fprintf(stderr, "get file %s size failed: %s\n",
		    config->abs_path, nng_strerror(rv));
		if (!nni_plat_file_exists(config->abs_path)) {
			// file missing, recreate one
			if (fp)
				fclose(fp);
#ifndef NNG_PLATFORM_WINDOWS
			if (nng_access(config->dir, W_OK) < 0) {
				fprintf(stderr, "open path %s failed\n",
						config->dir);
				config->fp = NULL;
				return;
			}
#endif
			if (nng_file_put(config->abs_path, "\n", 1) != 0) {
				fprintf(stderr, "write to file %s failed: %s\n",
				    config->abs_path, nng_strerror(rv));
				config->fp = NULL;
				return;
			}

#ifdef NANO_PLATFORM_WINDOWS
			fp         = _fsopen(config->abs_path, "a", _SH_DENYNO);
#else
			config->fp = fopen(config->abs_path, "a");
#endif
			fp             = config->fp;
		}
		return;
	}

	if (sz >= config->rotation_sz) {
		char *index_file =
		    nano_concat_path(config->dir, INDEX_FILE_NAME);
		char * index_data = NULL;
		size_t size       = 0;
		size_t index      = 1;
		char   buf[4]     = { 0 };

		if ((rv = nni_plat_file_get(
		         index_file, (void **) &index_data, &size)) == 0) {
			memcpy(buf, index_data, size);
			if (1 != sscanf(buf, "%zu", &index)) {
				index = 1;
			}
			nni_free(index_data, size);
		}

		size_t log_name_len = strlen(config->abs_path) + 20;
		char * log_name     = nni_zalloc(log_name_len);
		snprintf(
		    log_name, log_name_len, "%s.%lu", config->file, index);
		char *backup_log_path =
		    nano_concat_path(config->dir, log_name);
		if (fp)
			fclose(fp);
		fp = NULL;
		remove(backup_log_path);
		rename(config->abs_path, backup_log_path);
		nni_free(log_name, log_name_len);
		nni_strfree(backup_log_path);
#ifndef NNG_PLATFORM_WINDOWS
		if (nng_access(config->dir, W_OK) < 0) {
			fprintf(stderr, "open path %s failed\n",
					config->dir);
			config->fp = NULL;
			nni_strfree(index_file);
			return;
		}
#endif
#ifdef NANO_PLATFORM_WINDOWS
		fp           = _fsopen(config->abs_path, "a", _SH_DENYNO);
#else
		fp           = fopen(config->abs_path, "a");
#endif
		config->fp   = fp;
		char num[20] = { 0 };
		index++; // increase index
		if (index > config->rotation_count) {
			index = 1;
		}
		snprintf(num, 20, "%zu", index);
		if ((rv = nni_plat_file_put(index_file, num, strlen(num))) !=
		    0) {
			fprintf(stderr, "write to file %s failed: %s\n",
			    index_file, nng_strerror(rv));
		}
		nni_strfree(index_file);
	}
}

int
log_add_fp(FILE *fp, int level, void *mtx, conf_log *config)
{
	return log_add_callback(file_callback, fp, level, mtx, config);
}

void
log_add_console(int level, void *mtx)
{
	log_add_callback(stdout_callback, stdout, level, mtx, NULL);
}

static void
init_event(log_event *ev, void *udata, conf_log *config)
{
	const time_t now_seconds = time(NULL);
	nano_localtime(&now_seconds, &ev->time);
	ev->udata  = udata;
	ev->config = config;
}

void
log_log(int level, const char *file, int line, const char *func,
    const char *fmt, ...)
{
	const char *file_name = file;

	log_event ev = {
		.fmt   = fmt,
		.file  = file_name,
		.line  = line,
		.level = level,
		.func  = func,
	};

	for (int i = 0; i < MAX_CALLBACKS && L.callbacks[i].fn; i++) {
		log_callback *cb = &L.callbacks[i];
		if (level <= cb->level) {
			init_event(&ev, cb->udata, cb->config);
			va_start(ev.ap, fmt);
			if (cb->mtx == NULL) {
				cb->fn(&ev);
			} else {
				nng_mtx_lock(cb->mtx);
				cb->fn(&ev);
				nng_mtx_unlock(cb->mtx);
			}
			va_end(ev.ap);
		}
	}
}
