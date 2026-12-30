#include "mqtt_qos_db_api.h"
#include <stdlib.h>
#ifdef NNG_HAVE_MQTT_BROKER
#include "nng/protocol/mqtt/mqtt_parser.h"
#endif

void
nni_qos_db_set(bool is_sqlite, void *db, uint32_t pipe_id, uint16_t packet_id,
    nng_msg *msg)
{
	if (db == NULL)
		return;
	if (is_sqlite) {
#if defined(NNG_SUPP_SQLITE) && defined(NNG_HAVE_MQTT_BROKER)
		nni_mqtt_qos_db_set((sqlite3 *) (db), pipe_id, packet_id, msg);
		nni_msg_free(msg);
#else
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(packet_id);
		NNI_ARG_UNUSED(msg);
#endif
	} else {
		if (db == NULL)
			nni_msg_free(msg);
		if (nni_id_set((nni_id_map *) (db), packet_id, msg) != 0) {
			log_warn("insert QoS msg into hashmap failed! msg lost");
			nni_msg_free(msg);
		}
	}
}

nng_msg *
nni_qos_db_get(bool is_sqlite, void *db, uint32_t pipe_id, uint16_t packet_id)
{
	if (db == NULL)
		return NULL;
	nng_msg *msg = NULL;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		msg =
		    nni_mqtt_qos_db_get((sqlite3 *) (db), pipe_id, packet_id);
#endif
	} else {
		NNI_ARG_UNUSED(pipe_id);
		msg = nni_id_get((nni_id_map *) (db), packet_id);
	}
	return msg;
}

nng_msg *
nni_qos_db_get_one(
    bool is_sqlite, void *db, uint32_t pipe_id, uint16_t *packet_id)
{
	nng_msg *msg = NULL;
	if (db == NULL)
		return msg;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		msg = nni_mqtt_qos_db_get_one(
		    (sqlite3 *) (db), pipe_id, (uint16_t *) packet_id);
#endif
	} else {
		NNI_ARG_UNUSED(pipe_id);
		msg = nni_id_get_min((nni_id_map *) (db), packet_id);
	}
	return msg;
}

static int
compare_packet_ids(const void *a, const void *b)
{
	return (int) *(const uint16_t *) a - (int) *(const uint16_t *) b;
}

int
nni_qos_db_foreach_id(bool is_sqlite, void *db, uint32_t pipe_id,
    nni_qos_db_id_cb cb, void *arg)
{
	if (db == NULL) {
		return 0;
	}
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		return nni_mqtt_qos_db_foreach_id(db, pipe_id, cb, arg);
#else
		NNI_ARG_UNUSED(pipe_id);
		return NNG_ENOTSUP;
#endif
	}

	// Walk the hash table once. Probing successive packet IDs would walk
	// the entire 16-bit ID space even for a sparse session.
	uint32_t count = nni_id_count(db);
	if (count == 0) {
		return 0;
	}
	uint16_t *ids = nni_alloc(count * sizeof(*ids));
	if (ids == NULL) {
		return NNG_ENOMEM;
	}
	uint32_t cursor = 0, n = 0;
	uint64_t id;
	int      rv = 0;
	while (nni_id_visit(db, &id, NULL, &cursor)) {
		ids[n++] = (uint16_t) id;
	}
	qsort(ids, n, sizeof(*ids), compare_packet_ids);
	for (uint32_t i = 0; i < n && rv == 0; i++) {
		rv = cb(arg, ids[i]);
	}
	nni_free(ids, count * sizeof(*ids));
	return rv;
}

void
nni_qos_db_remove(
    bool is_sqlite, void *db, uint32_t pipe_id, uint16_t packet_id)
{
	if (db == NULL)
		return;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove((sqlite3 *) (db), pipe_id, packet_id);
#endif
	} else {
		NNI_ARG_UNUSED(pipe_id);
		nni_id_remove((nni_id_map *) (db), packet_id);
	}
}

void
nni_qos_db_remove_delivery(bool is_sqlite, void *db, uint32_t pipe_id,
    uint16_t packet_id, nng_msg *msg)
{
	if (msg == NULL) {
		msg = nni_qos_db_get(is_sqlite, db, pipe_id, packet_id);
	}
	msg = MQTT_DB_GET_MSG_POINTER(msg);
	nni_qos_db_remove(is_sqlite, db, pipe_id, packet_id);
#ifdef NNG_SUPP_SQLITE
	// Other IDs can reference this blob. Check just the affected message
	// instead of sweeping every client's cache for each acknowledgment.
	if (is_sqlite && msg != NULL) {
		nni_mqtt_qos_db_check_remove_msg(db, msg);
	}
#endif
	nni_msg_free(msg);
}

void
nni_qos_db_remove_oldest(bool is_sqlite, void *db, uint64_t limit)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_oldest_and_unused((sqlite3 *) (db), limit);
#endif
	} else if (db != NULL) {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(limit);
	}
}

void
nni_qos_db_remove_by_pipe(bool is_sqlite, void *db, uint32_t pipe_id)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_by_pipe((sqlite3 *) (db), pipe_id);
#endif
	} else if (db != NULL) {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(pipe_id);
	}
}

void
nni_qos_db_remove_msg(bool is_sqlite, void *db, nng_msg *msg)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_msg((sqlite3 *) (db), msg);
		nni_msg_free(msg);
#endif
	} else if (db != NULL) {
		NNI_ARG_UNUSED(db);
		nni_msg_free(msg);
	}
}

void
nni_qos_db_remove_unused_msg(bool is_sqlite, void *db)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_unused_msg((sqlite3 *) (db));
#endif
	} else if (db != NULL) {
		NNI_ARG_UNUSED(db);
	}
}

void
nni_qos_db_remove_all_msg(bool is_sqlite, void *db, nni_idhash_cb cb)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_all_msg((sqlite3 *) (db));
#endif
	} else if (db != NULL) {
		nni_id_map_foreach((nni_id_map *) (db), cb);
	}
}

void
nni_qos_db_reset_pipe(bool is_sqlite, void *db)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_update_all_pipe((sqlite3 *) (db), 0);
#endif
	} else if (db != NULL) {
		NNI_ARG_UNUSED(db);
	}
}

void
nni_qos_db_set_pipe(
    bool is_sqlite, void *db, uint32_t pipe_id, const char *client_id)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_set_pipe((sqlite3 *) db, pipe_id, client_id);
#endif
	} else {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(client_id);
	}
}

void
nni_qos_db_remove_pipe(bool is_sqlite, void *db, uint32_t pipe_id)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_pipe((sqlite3 *) db, pipe_id);
#endif
	} else {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(pipe_id);
	}
}

int
nni_qos_db_set_client_msg(bool is_sqlite, void *db, uint32_t pipe_id,
    uint16_t packet_id, nng_msg *msg, const char *config_name,
    uint8_t proto_ver)
{
	int rv = 0;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		rv = nni_mqtt_qos_db_set_client_msg((sqlite3 *) db, pipe_id,
		    packet_id, msg, config_name, proto_ver);
#endif
	} else if (db != NULL) {
		rv = nni_id_set((nni_id_map *) db, packet_id, msg);
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(config_name);
	}
	NNI_ARG_UNUSED(proto_ver);
	return rv;
}

nng_msg *
nni_qos_db_get_client_msg(bool is_sqlite, void *db, uint32_t pipe_id,
    uint16_t packet_id, const char *config_name)
{
	nng_msg *msg = NULL;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		msg = nni_mqtt_qos_db_get_client_msg(
		    (sqlite3 *) db, pipe_id, packet_id, config_name);
#endif
	} else if (db != NULL) {
		msg = nni_id_get((nni_id_map *) db, packet_id);
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(config_name);
	}
	return msg;
}

void
nni_qos_db_remove_client_msg(
    bool is_sqlite, void *db, uint32_t pipe_id, uint16_t packet_id, const char *config_name)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_client_msg(
		    (sqlite3 *) db, pipe_id, packet_id, config_name);
#endif
	} else if (db != NULL) {
		nni_id_remove((nni_id_map *) db, packet_id);
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(config_name);
	}
}

void
nni_qos_db_remove_oldest_client_msg(
    bool is_sqlite, void *db, uint64_t limit, const char *config_name)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_oldest_client_msg(
		    (sqlite3 *) (db), limit, config_name);
#endif
	} else {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(limit);
		NNI_ARG_UNUSED(config_name);
	}
}

void
nni_qos_db_remove_client_msg_by_id(bool is_sqlite, void *db, uint64_t row_id)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_client_msg_by_id(
		    (sqlite3 *) db, row_id);
#endif
	} else {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(row_id);
	}
}

nng_msg *
nni_qos_db_get_one_client_msg(bool is_sqlite, void *db, uint64_t *row_id,
    uint16_t *packet_id, const char *config_name)
{
	nng_msg *msg = NULL;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		msg = nni_mqtt_qos_db_get_one_client_msg(
		    (sqlite3 *) db, row_id, packet_id, config_name);
#endif
	} else if (db != NULL) {
		NNI_ARG_UNUSED(row_id);
		NNI_ARG_UNUSED(config_name);
		msg = nni_id_get_min((nni_id_map *) db, packet_id);
	}
	return msg;
}

void
nni_qos_db_reset_client_msg_pipe_id(
    bool is_sqlite, void *db, const char *config_name)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_reset_client_msg_pipe_id(
		    (sqlite3 *) db, config_name);
#endif
	} else {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(config_name);
	}
}
