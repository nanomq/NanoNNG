#include "sqlite_handler.h"
#include "nng/mqtt/mqtt_client.h"
#include "nng/supplemental/nanolib/log.h"

#if defined(NNG_SUPP_SQLITE)

inline bool
sqlite_is_enabled(nni_mqtt_sqlite_option *sqlite)
{
	if (sqlite != NULL && sqlite->sqlite_conf != NULL) {
		return sqlite->sqlite_conf->enable;
	}
	return false;
}

inline nni_msg *
sqlite_peek_cache_msg(nni_mqtt_sqlite_option *sqlite, int64_t *row_id)
{
	if (!sqlite_is_enabled(sqlite) || sqlite->db == NULL ||
	    row_id == NULL) {
		return (NULL);
	}

	for (;;) {
		int64_t  id  = 0;
		nni_msg *msg = nni_mqtt_qos_db_get_client_offline_msg(
		    sqlite->db, &id, sqlite->bridge_name);
		if (msg != NULL) {
			*row_id = id;
			return (msg);
		}
		if (id == 0) {
			return (NULL);
		}
		log_warn("dropping corrupt MQTT offline cache row");
		if (sqlite_remove_cache_msg(sqlite, id) != 0) {
			log_error("removing corrupt MQTT offline cache row "
			          "failed");
			return (NULL);
		}
	}
}

inline int
sqlite_remove_cache_msg(nni_mqtt_sqlite_option *sqlite, int64_t row_id)
{
	int rv;

	if (!sqlite_is_enabled(sqlite) || sqlite->db == NULL) {
		return (NNG_ECLOSED);
	}
	rv = nni_mqtt_qos_db_remove_client_offline_msg(sqlite->db, row_id);
	switch (rv) {
	case SQLITE_OK:
		return (0);
	case SQLITE_NOMEM:
		return (NNG_ENOMEM);
	case SQLITE_FULL:
		return (NNG_ENOSPC);
	case SQLITE_BUSY:
	case SQLITE_LOCKED:
		return (NNG_EBUSY);
	case SQLITE_READONLY:
		return (NNG_EPERM);
	default:
		return (NNG_EINTERNAL);
	}
}

inline nni_msg *
sqlite_get_cache_msg(nni_mqtt_sqlite_option *sqlite)
{
	int64_t  row_id = 0;
	nni_msg *msg    = sqlite_peek_cache_msg(sqlite, &row_id);

	if (msg != NULL) {
		(void) sqlite_remove_cache_msg(sqlite, row_id);
	}
	return (msg);
}

inline int
sqlite_flush_lmq(nni_mqtt_sqlite_option *sqlite, nni_lmq *lmq)
{
	int rv;

	if (!sqlite_is_enabled(sqlite) || sqlite->db == NULL) {
		return (0);
	}
	if ((rv = nni_mqtt_qos_db_set_client_offline_msg_batch(sqlite->db,
	         lmq, sqlite->bridge_name, sqlite->proto_ver)) != 0) {
		return (rv);
	}
	nni_mqtt_qos_db_remove_oldest_client_offline_msg(sqlite->db,
	    sqlite->sqlite_conf->disk_cache_size, sqlite->bridge_name);
	return (0);
}

inline int
sqlite_flush_offline_cache(nni_mqtt_sqlite_option *sqlite)
{
	return (sqlite_flush_lmq(sqlite, &sqlite->offline_cache));
}

inline uint32_t
sqlite_get_cache_msg_count(nni_mqtt_sqlite_option *sqlite)
{
	if (sqlite == NULL || !sqlite_is_enabled(sqlite) ||
	    sqlite->db == NULL) {
		return (0);
	}
	return nni_mqtt_qos_db_get_client_offline_msg_count(
		sqlite->db, sqlite->bridge_name);
}

#else

inline uint32_t
sqlite_get_cache_msg_count(nni_mqtt_sqlite_option *sqlite)
{
	NNI_ARG_UNUSED(sqlite);
	return 0;
}

inline bool
sqlite_is_enabled(nni_mqtt_sqlite_option *sqlite)
{
	NNI_ARG_UNUSED(sqlite);
	return false;
}

inline nni_msg *
sqlite_peek_cache_msg(nni_mqtt_sqlite_option *sqlite, int64_t *row_id)
{
	NNI_ARG_UNUSED(sqlite);
	NNI_ARG_UNUSED(row_id);
	return NULL;
}

inline int
sqlite_remove_cache_msg(nni_mqtt_sqlite_option *sqlite, int64_t row_id)
{
	NNI_ARG_UNUSED(sqlite);
	NNI_ARG_UNUSED(row_id);
	return 0;
}

inline nni_msg *
sqlite_get_cache_msg(nni_mqtt_sqlite_option *sqlite)
{
	NNI_ARG_UNUSED(sqlite);
	return NULL;
}

inline int
sqlite_flush_lmq(nni_mqtt_sqlite_option *sqlite, nni_lmq *lmq)
{
	NNI_ARG_UNUSED(sqlite);
	NNI_ARG_UNUSED(lmq);
	return 0;
}

inline int
sqlite_flush_offline_cache(nni_mqtt_sqlite_option *sqlite)
{
	NNI_ARG_UNUSED(sqlite);
	return 0;
}

#endif
