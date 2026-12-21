#ifndef SQLITE_HANDLER_H
#define SQLITE_HANDLER_H

#include "core/nng_impl.h"
#include "nng/nng.h"
#include "supplemental/mqtt/mqtt_qos_db.h"

extern uint32_t sqlite_get_cache_msg_count(nni_mqtt_sqlite_option *);
extern bool     sqlite_is_enabled(nni_mqtt_sqlite_option *);
extern nni_msg *sqlite_get_cache_msg(nni_mqtt_sqlite_option *);
extern nni_msg *sqlite_peek_cache_msg(
    nni_mqtt_sqlite_option *, int64_t *);
extern int      sqlite_remove_cache_msg(nni_mqtt_sqlite_option *, int64_t);
extern int      sqlite_flush_lmq(nni_mqtt_sqlite_option *, nni_lmq *);
extern int      sqlite_flush_offline_cache(nni_mqtt_sqlite_option *);

#endif
