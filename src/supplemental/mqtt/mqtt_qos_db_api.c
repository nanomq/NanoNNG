#include "mqtt_qos_db_api.h"
#ifdef NNG_HAVE_MQTT_BROKER
#include "nng/protocol/mqtt/mqtt_parser.h"
#include "core/sockimpl.h"
#include "mqtt_msg.h"

// One 32-bit word per non-default delivery. The upper 28 bits hold
// Subscription Identifier. The remaining bits encode QoS, RETAIN and
// the distinction between queued, sent, and sent on a previous connection.
enum {
	QOS_ACTIVE     = 1,
	QOS_RESUME     = 2,
	QOS_QUEUED     = 3,
	QOS_STATE_MASK = 3,
	QOS_RETAIN     = 4,
	QOS_LEVEL2     = 8,
	QOS_EXTENDED   = 3, // message tag for attributes under meta_key(pid)
};

// A session already owns a PID -> message map. The common QoS 1 case
// needs just the existing two tag bits. Tag 3 uses a second key outside
// the 16-bit PID space. Reverse the low bits to avoid hashing PID and its
// attributes to the same bucket. Both keys move with the session.
static uint32_t
meta_key(uint16_t pid)
{
	return UINT32_MAX - pid;
}

static uint32_t
cached_meta(void *db, uint16_t pid, nni_msg *raw)
{
	uint32_t tag = MQTT_DB_GET_QOS_BITS(raw);
	return tag == QOS_EXTENDED
	    ? (uint32_t) (uintptr_t) nni_id_get(db, meta_key(pid)) : tag;
}

static int
cache_delivery(nni_id_map *db, uint16_t pid, nni_msg *msg, uint32_t tag)
{
	if (tag >= QOS_EXTENDED) {
		int rv = nni_id_set(db, meta_key(pid), (void *) (uintptr_t) tag);
		if (rv != 0) {
			return rv;
		}
		tag = QOS_EXTENDED;
	}
	int rv = nni_id_set(db, pid, MQTT_DB_PACKED_MSG_QOS(msg, tag));
	if (rv != 0 && tag == QOS_EXTENDED) {
		nni_id_remove(db, meta_key(pid));
	}
	return rv;
}

static int
delivery_meta(nni_pipe *pipe, bool sqlite, uint16_t pid, uint32_t *meta,
    bool update)
{
	void *db = pipe->nano_qos_db;
	if (db == NULL) {
		return NNG_ECLOSED;
	}
#ifdef NNG_SUPP_SQLITE
	if (sqlite) {
		return nni_mqtt_qos_db_meta(db, pipe->p_id, pid, meta, update);
	}
#else
	NNI_ARG_UNUSED(sqlite);
#endif
	nni_msg *raw = nni_id_get(db, pid);
	if (raw == NULL) {
		return NNG_ENOENT;
	}
	if (!update) {
		*meta = cached_meta(db, pid, raw);
		return 0;
	}
	if (MQTT_DB_GET_QOS_BITS(raw) == QOS_EXTENDED) {
		return nni_id_set(db, meta_key(pid), (void *) (uintptr_t) *meta);
	}
	return cache_delivery(db, pid, MQTT_DB_GET_MSG_POINTER(raw), *meta);
}

static int
store_delivery(nni_pipe *pipe, conf *cfg, uint16_t pid, nni_msg *msg,
    uint32_t meta)
{
	void *db = pipe->nano_qos_db;
	if (db == NULL) {
		return NNG_ECLOSED;
	}
#ifdef NNG_SUPP_SQLITE
	if (cfg->sqlite.enable) {
		return nni_mqtt_qos_db_store(db, pipe->p_id, pid, msg, meta,
		    cfg->sqlite.disk_cache_size);
	}
#else
	NNI_ARG_UNUSED(cfg);
#endif
	if (nni_id_get(db, pid) != NULL) {
		return NNG_EEXIST;
	}
	int rv = cache_delivery(db, pid, msg, meta);
	if (rv == 0) {
		nni_msg_clone(msg);
	}
	return rv;
}

static bool
remove_delivery(nni_pipe *pipe, bool sqlite, uint16_t pid)
{
	void *db = pipe->nano_qos_db;
#ifdef NNG_SUPP_SQLITE
	if (sqlite) {
		return nni_mqtt_qos_db_remove(db, pipe->p_id, pid);
	}
#else
	NNI_ARG_UNUSED(sqlite);
#endif
	nni_msg *raw = nni_id_get(db, pid);
	if (MQTT_DB_GET_QOS_BITS(raw) == QOS_EXTENDED) {
		nni_id_remove(db, meta_key(pid));
	}
	nni_id_remove(db, pid);
	nni_msg_free(MQTT_DB_GET_MSG_POINTER(raw));
	return true;
}

// Called under the transport lock, before exposing the PID on the wire.
// The caller owns the source message. Store one reference for each PID.
uint16_t
nni_qos_publish(nni_pipe *pipe, conf *cfg, nni_msg *msg, uint8_t qos,
    uint32_t subid, bool retain, uint16_t *quota, uint16_t *pending,
    uint16_t *backlog)
{
	bool queued = pending == NULL ||
	    (quota != NULL && (*quota == 0 || *backlog != 0));
	// Receive Maximum limits in-flight packets. Bound unsent copies
	// separately, before reserving a PID or retaining the payload.
	if (queued && backlog != NULL) {
		const conn_param *cp = pipe->conn_param;
		unsigned in_flight = cp->rx_max - *quota;
		if (*backlog >= cfg->msq_len || in_flight + *backlog >= UINT16_MAX) {
			return 0;
		}
	}
	uint32_t meta = (subid << 4) | (qos == 2 ? QOS_LEVEL2 : 0) |
	    (retain ? QOS_RETAIN : 0) | (queued ? QOS_QUEUED : QOS_ACTIVE);

	uint16_t previous = pipe->packet_id;
	for (unsigned i = 0; i < UINT16_MAX; ++i) {
		uint16_t pid = nni_pipe_inc_packetid(pipe);
		int rv = store_delivery(pipe, cfg, pid, msg, meta);
		if (rv == NNG_EEXIST) {
			continue;
		}
		if (rv != 0) {
			pipe->packet_id = previous;
			if (rv != NNG_ENOSPC) {
				log_error("Cannot cache QoS delivery: %s", nng_strerror(rv));
			}
			return 0;
		}
		if (queued) {
			if (backlog != NULL && (*backlog)++ == 0) {
				*pending = pid;
			}
			return 0;
		}
		if (quota != NULL) {
			(*quota)--;
		}
		return pid;
	}
	log_warn("No free MQTT packet identifier");
	return 0;
}

// Only an active delivery occupies a slot on this connection. A resumed
// or queued copy still occupies waiting capacity until its first send.
static bool
retire_delivery(nni_pipe *pipe, bool sqlite, uint16_t pid, uint32_t meta,
    uint16_t *quota, uint16_t *backlog)
{
	const conn_param *cp = pipe->conn_param;
	uint32_t state = meta & QOS_STATE_MASK;
	if (!remove_delivery(pipe, sqlite, pid)) {
		return false;
	}
	if (state == QOS_ACTIVE && *quota < cp->rx_max) {
		(*quota)++;
	} else if ((state == QOS_RESUME || state == QOS_QUEUED) && *backlog != 0) {
		(*backlog)--;
	}
	return true;
}

bool
nni_qos_ack(nni_pipe *pipe, bool sqlite, uint16_t pid, uint8_t cmd,
    uint16_t *quota, uint16_t *backlog)
{
	uint32_t meta;
	if (delivery_meta(pipe, sqlite, pid, &meta, false) != 0 || meta == 0 ||
	    (meta & QOS_STATE_MASK) == QOS_QUEUED ||
	    ((meta & QOS_LEVEL2) != 0) != (cmd == CMD_PUBCOMP)) {
		return false;
	}
	return retire_delivery(pipe, sqlite, pid, meta, quota, backlog);
}

int
nni_qos_drop(nni_pipe *pipe, bool sqlite, uint16_t pid, uint16_t *quota,
    uint16_t *backlog)
{
	if (pid == 0) {
		return 0; // A fresh publication has no cached delivery.
	}
	uint32_t meta;
	int rv = delivery_meta(pipe, sqlite, pid, &meta, false);
	if (rv != 0) {
		// An ACK can retire the PID between selection and the send lock.
		return rv == NNG_ENOENT ? 0 : rv;
	}
	return retire_delivery(pipe, sqlite, pid, meta, quota, backlog)
	    ? 0 : NNG_EINTERNAL;
}

// The protocol has moved the verified session to this transport. Before
// sending CONNACK, mark its active PIDs for replay and rebuild the MQTT 5
// waiting count in the same pass. No slot is used on the new connection yet.
int
nni_qos_resume(nni_pipe *pipe, bool sqlite, nni_msg *connack,
    uint16_t *first, uint16_t *count)
{
	if (nni_msg_len(connack) == 0 || *(uint8_t *) nni_msg_body(connack) == 0) {
		return 0; // Session Present is clear.
	}
	if (pipe->nano_qos_db == NULL) {
		return NNG_ECLOSED;
	}
#ifdef NNG_SUPP_SQLITE
	if (sqlite) {
		return nni_mqtt_qos_db_resume(
		    pipe->nano_qos_db, pipe->p_id, first, count);
	}
#else
	NNI_ARG_UNUSED(sqlite);
#endif
	nni_id_map *db = pipe->nano_qos_db;
	uint32_t cursor = 0;
	uint16_t waiting = 0;
	uint64_t key;
	void    *value;
	while (nni_id_visit(db, &key, &value, &cursor)) {
		uintptr_t v = (uintptr_t) value;
		if ((v & QOS_STATE_MASK) == QOS_ACTIVE) {
			uint32_t cap = db->id_cap;
			v = (v & ~(uintptr_t) QOS_STATE_MASK) | QOS_RESUME;
			int rv = nni_id_set(db, key, (void *) v);
			if (rv != 0) {
				return rv;
			}
			if (db->id_cap != cap) {
				cursor = 0;
				waiting = 0;
				continue;
			}
		}
		// Skip extended attribute keys and unbound preset messages.
		if (count == NULL || key > UINT16_MAX || MQTT_DB_GET_QOS_BITS(value) == 0) {
			continue;
		}
		if (waiting == 0 || (uint16_t) (pipe->packet_id - key) >
		        (uint16_t) (pipe->packet_id - *first)) {
			*first = (uint16_t) key;
		}
		waiting++;
	}
	if (count != NULL) {
		*count = waiting;
	}
	return 0;
}

static bool
match_subscription(nni_pipe *pipe, subinfo *info, nni_msg *msg,
    const char *topic, size_t len)
{
	return info->qos != 0 &&
	    !(info->no_local && pipe->p_id == nni_msg_get_pipe(msg)) &&
	    topic_filtern(shared_filter_skip(info->topic), topic, len);
}

void
nni_qos_offline(nni_pipe *pipe, conf *cfg, nni_msg *msg, const char *mount)
{
	if (pipe->subinfol == NULL || nni_msg_get_type(msg) != CMD_PUBLISH ||
	    nni_msg_get_pub_qos(msg) == 0) {
		return;
	}
	uint16_t len;
	char    *topic  = nni_msg_get_pub_topic(msg, &len);
	size_t   prefix = mount == NULL ? 0 : strlen(mount);
	uint8_t  qos    = nni_msg_get_pub_qos(msg);
	if (prefix > 0 && len > prefix && topic[prefix] == '/' &&
	    memcmp(topic, mount, prefix) == 0) {
		topic += prefix + 1;
		len -= prefix + 1;
	}
	subinfo *info;
	NNI_LIST_FOREACH (pipe->subinfol, info) {
		if (match_subscription(pipe, info, msg, topic, len)) {
			bool retain = (*(uint8_t *) nni_msg_header(msg) & 1) &&
			    (info->rap || nni_mqtt_msg_get_sub_retain_bool(msg));
			nni_qos_publish(pipe, cfg, msg,
			    qos < info->qos ? qos : info->qos, info->subid,
			    retain, NULL, NULL, NULL);
		}
	}
}

// Recheck under the send lock. An ACK can race GET_QOS_RESEND.
// Use the original match even if the client has since resubscribed.
bool
nni_qos_replay(nni_pipe *pipe, bool sqlite, uint16_t pid, nni_msg *msg,
    const char *topic, size_t len, subinfo *saved, bool *dup, uint16_t *quota,
    uint16_t *backlog)
{
	uint32_t meta;
	if (delivery_meta(pipe, sqlite, pid, &meta, false) != 0) {
		return false;
	}
	bool preset = meta == 0;
	if (preset) {
		// Preset sessions and old SQLite rows have no saved match.
		subinfo *info;
		NNI_LIST_FOREACH (pipe->subinfol, info) {
			if (match_subscription(pipe, info, msg, topic, len) &&
			    info->qos > saved->qos) {
				saved->qos = info->qos;
				saved->subid = info->subid;
				saved->rap = info->rap;
			}
		}
		if (saved->qos == 0) {
			return false;
		}
		meta = ((uint32_t) saved->subid << 4) |
		    (saved->qos == 2 && nni_msg_get_pub_qos(msg) == 2 ? QOS_LEVEL2 : 0) |
		    (saved->rap ? QOS_RETAIN : 0) | QOS_RESUME;
	}
	*dup = (meta & QOS_STATE_MASK) != QOS_QUEUED;
	if ((meta & QOS_STATE_MASK) != QOS_ACTIVE) {
		if (quota != NULL && *quota == 0) {
			return false;
		}
		meta = (meta & ~QOS_STATE_MASK) | QOS_ACTIVE;
		if (delivery_meta(pipe, sqlite, pid, &meta, true) != 0) {
			return false;
		}
		if (quota != NULL) {
			(*quota)--;
			if (!preset && *backlog != 0) {
				(*backlog)--;
			}
		}
	}
	saved->qos = (meta & QOS_LEVEL2) ? 2 : 1;
	saved->rap = (meta & QOS_RETAIN) != 0;
	saved->subid = meta >> 4;
	return true;
}

// Fresh sends cannot overtake a copy deferred by Receive Maximum.
// The normal retry cursor is independent of the IOV continuation pointer.
int
nni_qos_next(nni_pipe *pipe, conf *cfg, nmq_req *req, uint16_t *pending,
    uint16_t quota, uint16_t *backlog)
{
	bool sqlite = cfg->sqlite.enable;
	void *db = pipe->nano_qos_db;
	uint16_t pid = req->packet_id;
	if (db == NULL || (req->pending_only && (*backlog == 0 || quota == 0))) {
		return NNG_ENOENT;
	}
	for (;;) {
		bool drain = *backlog != 0 && quota != 0 && *pending != 0;
		if (drain) {
			pid = *pending;
		}
		uint32_t meta;
		nni_msg *raw = NULL;
		if (sqlite) {
#ifdef NNG_SUPP_SQLITE
			raw = nni_mqtt_qos_db_next(db, pipe->p_id, &pid, &meta);
#endif
		} else {
			raw  = nni_id_get_min(db, &pid);
			meta = cached_meta(db, pid, raw);
		}
		if (raw == NULL) {
			*pending = 0;
			return NNG_ENOENT;
		}
		nni_msg *msg = MQTT_DB_GET_MSG_POINTER(raw);
		bool queued = (meta & QOS_STATE_MASK) == QOS_QUEUED;
		bool waiting = queued || (meta & QOS_STATE_MASK) == QOS_RESUME;
		if (drain && !waiting) {
			// A late ACK may already have retired this cursor.
			*pending = 0;
		}
		nni_time now = nni_clock();
		nni_time ts = nni_msg_get_timestamp(msg);
		uint32_t seconds;
		if ((queued || meta == 0) && nni_msg_cmd_type(msg) == CMD_PUBLISH_V5 &&
		    nni_mqtt_msg_read_expiry(msg, &seconds) &&
		    now > ts + (nni_time) seconds * 1000) {
			if (sqlite) {
				nni_msg_free(msg);
			}
			if (!remove_delivery(pipe, sqlite, pid)) {
				return NNG_EINTERNAL;
			}
			if (queued && *backlog != 0) {
				(*backlog)--;
			}
			continue;
		}
		if ((req->pending_only && !waiting) ||
		    ((meta & QOS_STATE_MASK) == QOS_ACTIVE &&
		        now - ts < (nni_time) cfg->qos_duration * 1250)) {
			if (sqlite) {
				nni_msg_free(msg);
			}
			return NNG_ENOENT;
		}
		if (drain && waiting) {
			*pending = *backlog == 1 ? 0 :
			    (pid == UINT16_MAX ? 1 : pid + 1);
		}
		if (!sqlite) {
			nni_msg_clone(msg);
		}
		req->msg = msg;
		req->packet_id = pid;
		return 0;
	}
}
#endif

void
nni_qos_db_set(bool is_sqlite, void *db, uint32_t pipe_id, uint16_t packet_id,
    nng_msg *msg, uint64_t limit)
{
	if (db == NULL) {
		nni_msg_free(msg);
		return;
	}
	if (is_sqlite) {
#if defined(NNG_SUPP_SQLITE) && defined(NNG_HAVE_MQTT_BROKER)
		(void) nni_mqtt_qos_db_store(db, pipe_id, packet_id, msg, 0, limit);
		nni_msg_free(msg);
#else
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(packet_id);
		NNI_ARG_UNUSED(msg);
		NNI_ARG_UNUSED(limit);
#endif
	} else {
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
		msg = MQTT_DB_GET_MSG_POINTER(nni_id_get(db, packet_id));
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
		    (sqlite3 *) (db), pipe_id, packet_id);
#endif
	} else {
		NNI_ARG_UNUSED(pipe_id);
		msg = MQTT_DB_GET_MSG_POINTER(nni_id_get_min(db, packet_id));
	}
	return msg;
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
		uint32_t cursor = 0;
		uint64_t key;
		void    *raw;
		while (nni_id_visit(db, &key, &raw, &cursor)) {
			if (key <= UINT16_MAX) {
				cb(&key, MQTT_DB_GET_MSG_POINTER(raw));
			}
		}
	}
}

void
nni_qos_db_reset_pipe(bool is_sqlite, void *db)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_reset(db);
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
    uint16_t packet_id, nng_msg *msg, int info_id,
    uint8_t proto_ver)
{
	int rv = 0;
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		rv = nni_mqtt_qos_db_set_client_msg((sqlite3 *) db, pipe_id,
		    packet_id, msg, info_id, proto_ver);
#endif
	} else if (db != NULL) {
		rv = nni_id_set((nni_id_map *) db, packet_id, msg);
		NNI_ARG_UNUSED(pipe_id);
		NNI_ARG_UNUSED(info_id);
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
    bool is_sqlite, void *db, uint64_t limit, int info_id)
{
	if (is_sqlite) {
#ifdef NNG_SUPP_SQLITE
		nni_mqtt_qos_db_remove_oldest_client_msg(
		    (sqlite3 *) (db), limit, info_id);
#endif
	} else {
		NNI_ARG_UNUSED(db);
		NNI_ARG_UNUSED(limit);
		NNI_ARG_UNUSED(info_id);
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
