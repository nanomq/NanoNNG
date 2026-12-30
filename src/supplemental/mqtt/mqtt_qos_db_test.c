#include <stdio.h>
#include <string.h>

#include "mqtt_msg.h"
#include "mqtt_qos_db.h"
#include "nng/nng.h"
#include "nuts.h"
#include "nng/supplemental/nanolib/cvector.h"

#define test_db "test.db"

void
test_db_init(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_set(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	char *   header = "uvwxyz";
	char *   body   = "abcdefg";
	nni_time ts     = 1648004331;

	nni_msg *msg;
	nni_msg_alloc(&msg, 0);
	nni_msg_header_append(msg, header, strlen(header));
	nni_msg_append(msg, body, strlen(body));
	nni_msg_set_timestamp(msg, ts);

	uint32_t pipe_id   = 1001;
	uint16_t packet_id = 999;
	uint8_t  qos       = 1;
	msg                = MQTT_DB_PACKED_MSG_QOS(msg, qos);
	nni_mqtt_qos_db_set(db, pipe_id, packet_id, msg);
	msg = MQTT_DB_GET_MSG_POINTER(msg);

	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_get(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	char *   header = "uvwxyz";
	char *   body   = "abcdefg";
	nni_time ts     = 1648004331;

	uint32_t pipe_id   = 1001;
	uint16_t packet_id = 999;

	nni_msg *msg = nni_mqtt_qos_db_get(db, pipe_id, packet_id);
	TEST_CHECK(MQTT_DB_GET_QOS_BITS(msg) == 1);
	// be careful nni_msg had been changed in nni_mqtt_qos_db_get();
	msg = MQTT_DB_GET_MSG_POINTER(msg);
	TEST_CHECK(strncmp(header, nni_msg_header(msg),
	               nni_msg_header_len(msg)) == 0);
	TEST_CHECK(strncmp(body, nni_msg_body(msg), nni_msg_len(msg)) == 0);
	TEST_CHECK(nni_msg_get_timestamp(msg) == ts);

	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_get_one(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	uint32_t pipe_id   = 1001;
	uint16_t packet_id = 999;
	nni_msg *msg       = nni_mqtt_qos_db_get_one(db, pipe_id, &packet_id);
	// be careful nni_msg had been changed in nni_mqtt_qos_db_get();
	msg = MQTT_DB_GET_MSG_POINTER(msg);
	TEST_CHECK(msg != NULL);
	TEST_CHECK(packet_id == 999);
	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_remove(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	nni_mqtt_qos_db_remove(db, 1001, 999);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_check_remove_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	char *header = "uvwxyz";
	char *body   = "abcdefg";

	nni_msg *msg;
	nni_msg_alloc(&msg, 0);
	nni_msg_header_append(msg, header, strlen(header));
	nni_msg_append(msg, body, strlen(body));

	nni_mqtt_qos_db_check_remove_msg(db, msg);

	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
}

void
handle_cb(void *pipe_id, void *msg)
{
	TEST_CHECK(pipe_id != NULL);
	TEST_CHECK(msg != NULL);
}

void
test_qos_db_foreach(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	nni_mqtt_qos_db_foreach(db, handle_cb);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_remove_all_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	nni_mqtt_qos_db_remove_all_msg(db);
	nni_mqtt_qos_db_close(db);
}

void
test_pipe_set(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	nni_mqtt_qos_db_set_pipe(db, 1001, "nanomq-client-1001");
	nni_mqtt_qos_db_close(db);
}

void
test_pipe_remove(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	nni_mqtt_qos_db_remove_pipe(db, 1001);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_get_one_fifo(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	uint32_t pipe_id = 3221225473U; // > INT32_MAX: pins 64-bit binds
	nni_mqtt_qos_db_set_pipe(db, pipe_id, "nanomq-client-fifo");

	char *   header = "uvwxyz";
	nni_time ts     = 1648004331;
	// insertion order differs from packet id order on purpose,
	// fetch order must follow insertion order, not packet id order
	uint16_t packet_ids[] = { 3, 1, 2 };
	char *   bodies[]     = { "fifo-msg-a", "fifo-msg-b", "fifo-msg-c" };

	for (int i = 0; i < 3; i++) {
		nni_msg *msg;
		nni_msg_alloc(&msg, 0);
		nni_msg_header_append(msg, header, strlen(header));
		nni_msg_append(msg, bodies[i], strlen(bodies[i]));
		nni_msg_set_timestamp(msg, ts);
		msg = MQTT_DB_PACKED_MSG_QOS(msg, 1);
		nni_mqtt_qos_db_set(db, pipe_id, packet_ids[i], msg);
		msg = MQTT_DB_GET_MSG_POINTER(msg);
		nni_msg_free(msg);
	}

	for (int i = 0; i < 3; i++) {
		uint16_t packet_id = 0;
		nni_msg *msg =
		    nni_mqtt_qos_db_get_one(db, pipe_id, &packet_id);
		// be careful nni_msg had been changed in
		// nni_mqtt_qos_db_get_one();
		msg = MQTT_DB_GET_MSG_POINTER(msg);
		NUTS_ASSERT(msg != NULL);
		TEST_CHECK(packet_id == packet_ids[i]);
		TEST_CHECK(strncmp(bodies[i], nni_msg_body(msg),
		               nni_msg_len(msg)) == 0);
		// remove the returned row the same way the transport does
		nni_mqtt_qos_db_remove_msg(db, msg);
		nni_mqtt_qos_db_remove(db, pipe_id, packet_id);
		nni_msg_free(msg);
	}

	uint16_t packet_id = 0;
	TEST_CHECK(nni_mqtt_qos_db_get_one(db, pipe_id, &packet_id) == NULL);

	nni_mqtt_qos_db_remove_pipe(db, pipe_id);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_get_one_pipe_rebind(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	uint32_t old_pipe_id = 3221225474U; // > INT32_MAX
	uint32_t new_pipe_id = 3221225475U;
	uint16_t packet_id   = 77;
	char *   client_id   = "nanomq-client-rebind";
	char *   header      = "uvwxyz";
	char *   body        = "rebind-msg";

	nni_mqtt_qos_db_set_pipe(db, old_pipe_id, client_id);

	nni_msg *msg;
	nni_msg_alloc(&msg, 0);
	nni_msg_header_append(msg, header, strlen(header));
	nni_msg_append(msg, body, strlen(body));
	nni_msg_set_timestamp(msg, 1648004331);
	msg = MQTT_DB_PACKED_MSG_QOS(msg, 1);
	nni_mqtt_qos_db_set(db, old_pipe_id, packet_id, msg);
	msg = MQTT_DB_GET_MSG_POINTER(msg);
	nni_msg_free(msg);

	// simulate a broker restart: all pipes are reset to 0, then the
	// client reconnects and its client id is bound to a new pipe id
	nni_mqtt_qos_db_update_all_pipe(db, 0);
	nni_mqtt_qos_db_set_pipe(db, new_pipe_id, client_id);

	uint16_t got_packet_id = 0;
	msg = nni_mqtt_qos_db_get_one(db, new_pipe_id, &got_packet_id);
	// be careful nni_msg had been changed in nni_mqtt_qos_db_get_one();
	msg = MQTT_DB_GET_MSG_POINTER(msg);
	NUTS_ASSERT(msg != NULL);
	TEST_CHECK(got_packet_id == packet_id);
	TEST_CHECK(strncmp(body, nni_msg_body(msg), nni_msg_len(msg)) == 0);

	nni_mqtt_qos_db_remove_msg(db, msg);
	nni_mqtt_qos_db_remove(db, new_pipe_id, got_packet_id);
	nni_msg_free(msg);
	nni_mqtt_qos_db_remove_pipe(db, new_pipe_id);
	nni_mqtt_qos_db_close(db);
}

void
test_qos_db_remove_by_pipe(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	uint32_t pipe_id   = 3221225476U; // > INT32_MAX: pins 64-bit bind
	uint16_t packet_id = 11;
	char *   client_id = "nanomq-client-rm-by-pipe";
	char *   header    = "uvwxyz";
	char *   body      = "remove-by-pipe-msg";

	nni_mqtt_qos_db_set_pipe(db, pipe_id, client_id);

	nni_msg *msg;
	nni_msg_alloc(&msg, 0);
	nni_msg_header_append(msg, header, strlen(header));
	nni_msg_append(msg, body, strlen(body));
	nni_msg_set_timestamp(msg, 1648004331);
	msg = MQTT_DB_PACKED_MSG_QOS(msg, 1);
	nni_mqtt_qos_db_set(db, pipe_id, packet_id, msg);
	msg = MQTT_DB_GET_MSG_POINTER(msg);
	nni_msg_free(msg);

	// the session-expiry cleanup path removes all rows of the pipe
	nni_mqtt_qos_db_remove_by_pipe(db, pipe_id);
	nni_mqtt_qos_db_remove_unused_msg(db);

	uint16_t got_packet_id = 0;
	msg = nni_mqtt_qos_db_get_one(db, pipe_id, &got_packet_id);
	NUTS_ASSERT(msg == NULL);

	nni_mqtt_qos_db_remove_pipe(db, pipe_id);
	nni_mqtt_qos_db_close(db);
}

void
test_pipe_update_all(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);
	nni_mqtt_qos_db_update_all_pipe(db, 0);
	nni_mqtt_qos_db_close(db);
}

void
test_set_client_info(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);

	nni_mqtt_qos_db_set_client_info(
	    db, "nanomq", "client-2984792", "MQTT", 4);
	nni_mqtt_qos_db_set_client_info(
	    db, "emqx", "client-2984792", "MQTT", 4);
	nni_mqtt_qos_db_set_client_info(
	    db, "aws", "client-2984791", "MQTT", 4);

	nni_mqtt_qos_db_close(db);
}

void
test_set_client_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);

	nni_time ts        = 1650944298;
	uint32_t pipe_id   = 12345;
	uint16_t packet_id = 54321;

	nni_msg *msg;
	nni_mqtt_msg_alloc(&msg, 0);

	nni_mqtt_msg_set_packet_type(msg, NNG_MQTT_CONNECT);
	NUTS_TRUE(nng_mqtt_msg_get_packet_type(msg) == NNG_MQTT_CONNECT);
	nni_mqtt_msg_set_connect_client_id(msg, "nanomq-client-0FADECF");
	nni_mqtt_msg_set_connect_proto_version(msg, 4);

	char user[]   = "nanomq";
	char passwd[] = "nanomq";

	nng_mqtt_msg_set_connect_user_name(msg, user);
	nng_mqtt_msg_set_connect_password(msg, passwd);
	nng_mqtt_msg_set_connect_clean_session(msg, true);
	nng_mqtt_msg_set_connect_keep_alive(msg, 60);
	nni_msg_set_timestamp(msg, ts);

	nni_mqtt_msg_encode(msg);

	TEST_CHECK(
	    nni_mqtt_qos_db_set_client_msg(db, pipe_id, packet_id, msg, "emqx", 4) == 0);
	nni_mqtt_qos_db_close(db);
}

void
test_get_client_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);

	nni_time ts = 1650944298;

	nni_msg *msg = nni_mqtt_qos_db_get_client_msg(db, 12345, 54321, "emqx");
	TEST_CHECK(msg != NULL);
	TEST_CHECK(nni_mqtt_msg_get_packet_type(msg) == NNG_MQTT_CONNECT);
	TEST_CHECK(nni_mqtt_msg_get_connect_proto_version(msg) == 0x04);
	TEST_CHECK(nni_mqtt_msg_get_connect_keep_alive(msg) == 60);
	TEST_CHECK(strcmp(nni_mqtt_msg_get_connect_client_id(msg),
	               "nanomq-client-0FADECF") == 0);
	TEST_CHECK(
	    strcmp(nni_mqtt_msg_get_connect_user_name(msg), "nanomq") == 0);

	TEST_CHECK(nni_msg_get_timestamp(msg) == ts);

	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
}

void
test_remove_client_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);
	nni_mqtt_qos_db_remove_client_msg(db, 12345, 54321, "emqx");
	nni_mqtt_qos_db_close(db);
}

void
test_set_client_offline_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);
	// The batch test leaves messages for this client on a repeated run.
	NUTS_PASS(nni_mqtt_qos_db_remove_all_client_offline_msg(db, "emqx"));

	nni_time ts = 1650944298;

	nni_msg *msg;
	nni_mqtt_msg_alloc(&msg, 0);

	nni_mqtt_msg_set_packet_type(msg, NNG_MQTT_CONNECT);
	NUTS_TRUE(nng_mqtt_msg_get_packet_type(msg) == NNG_MQTT_CONNECT);
	nni_mqtt_msg_set_connect_client_id(msg, "nanomq-client-0FADECF");
	nni_mqtt_msg_set_connect_proto_version(msg, 4);

	char user[]   = "nanomq";
	char passwd[] = "nanomq";

	nng_mqtt_msg_set_connect_user_name(msg, user);
	nng_mqtt_msg_set_connect_password(msg, passwd);
	nng_mqtt_msg_set_connect_clean_session(msg, true);
	nng_mqtt_msg_set_connect_keep_alive(msg, 60);
	nni_msg_set_timestamp(msg, ts);

	nni_mqtt_msg_encode(msg);

	TEST_CHECK(
	    nni_mqtt_qos_db_set_client_offline_msg(db, msg, "emqx", 4) == 0);
	nni_mqtt_qos_db_close(db);
}

void
test_get_client_offline_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);

	nni_time ts     = 1650944298;
	int64_t  row_id = 0;

	nni_msg *msg = nni_mqtt_qos_db_get_client_offline_msg(db, &row_id, "emqx");
	TEST_CHECK(msg != NULL);
	TEST_CHECK(nni_mqtt_msg_get_packet_type(msg) == NNG_MQTT_CONNECT);
	TEST_CHECK(nni_mqtt_msg_get_connect_proto_version(msg) == 0x04);
	TEST_CHECK(nni_mqtt_msg_get_connect_keep_alive(msg) == 60);
	TEST_CHECK(strcmp(nni_mqtt_msg_get_connect_client_id(msg),
	               "nanomq-client-0FADECF") == 0);
	TEST_CHECK(
	    strcmp(nni_mqtt_msg_get_connect_user_name(msg), "nanomq") == 0);

	TEST_CHECK(nni_msg_get_timestamp(msg) == ts);

	nni_msg_free(msg);
	nni_mqtt_qos_db_close(db);
}

void
test_remove_client_offline_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);
	int64_t row_id = 0;
	nni_msg *msg = nni_mqtt_qos_db_get_client_offline_msg(db, &row_id, "emqx");
	NUTS_ASSERT(msg != NULL);
	nni_msg_free(msg);
	NUTS_PASS(nni_mqtt_qos_db_remove_client_offline_msg(db, row_id));
	nni_mqtt_qos_db_close(db);
}

void
test_batch_insert_client_offline_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, false);

	int      before = sqlite3_total_changes(db);
	nni_lmq lmq;
	nni_msg *ack;
	nni_lmq_init(&lmq, 11);

	// The pipe also queues wire acknowledgments while a send is busy.
	NUTS_PASS(nni_msg_alloc(&ack, 0));
	NUTS_PASS(nni_mqtt_msgack_encode(ack, 1, 0, NULL, 4));
	NUTS_PASS(nni_mqtt_pubres_header_encode(ack, CMD_PUBACK));
	NUTS_PASS(nni_lmq_put(&lmq, ack));

	for (int i = 0; i < 10; i++) {
		nni_msg *msg;
		nni_mqtt_msg_alloc(&msg, 0);
		nni_mqtt_msg_set_packet_type(msg, NNG_MQTT_CONNECT);
		NUTS_TRUE(
		    nng_mqtt_msg_get_packet_type(msg) == NNG_MQTT_CONNECT);
		nni_mqtt_msg_set_connect_proto_version(msg, 4);
		nng_mqtt_msg_set_connect_keep_alive(msg, 60 + i);
		nni_mqtt_msg_encode(msg);
		nni_lmq_put(&lmq, msg);
	}

	TEST_CHECK(
	    nni_mqtt_qos_db_set_client_offline_msg_batch(db, &lmq, "emqx", 4) == 0);
	NUTS_TRUE(nni_lmq_empty(&lmq));
	NUTS_TRUE(sqlite3_total_changes(db) == before + 10);
	nni_lmq_fini(&lmq);
	nni_mqtt_qos_db_close(db);
}

static void
check_bridge_cache(sqlite3 *db, int first_id)
{
	sqlite3_stmt *stmt = NULL;
	// Both queues should keep the same interleaved sequence of rows.
	const char *queries[] = {
		"SELECT id FROM t_client_offline_msg ORDER BY id",
		"SELECT id FROM t_client_msg ORDER BY id",
	};
	for (size_t i = 0; i < sizeof(queries) / sizeof(queries[0]); i++) {
		int id = first_id;
		int rv;
		NUTS_ASSERT(sqlite3_prepare_v2(db, queries[i], -1, &stmt,
		                NULL) == SQLITE_OK);
		while ((rv = sqlite3_step(stmt)) == SQLITE_ROW) {
			NUTS_TRUE(sqlite3_column_int(stmt, 0) == id);
			id++;
		}
		NUTS_TRUE(rv == SQLITE_DONE);
		NUTS_TRUE(id == 7);
		sqlite3_finalize(stmt);
	}
}

void
test_remove_oldest_client_offline_msg(void)
{
	sqlite3 *db = NULL;
	char     name[64];
	snprintf(name, sizeof(name), "test_bridge_cache_%08x.db",
	    (unsigned) nng_random());
	nni_mqtt_qos_db_init(&db, NULL, name, false);

	// Each bridge queues three messages in the same second. The timestamp
	// cannot distinguish the oldest row from its two newer neighbours.
	const char *sql =
	    "INSERT INTO t_client_info (id, config_name)"
	    " VALUES (1, 'hub'), (2, 'cloud');"
	    "INSERT INTO t_client_offline_msg (info_id, ts)"
	    " VALUES (1, 10), (2, 9), (1, 10), (2, 9), (1, 10), (2, 9);"
	    "INSERT INTO t_client_msg (id, packet_id, pipe_id, info_id, ts)"
	    " SELECT id, id, 1, info_id, ts FROM t_client_offline_msg;";
	NUTS_ASSERT(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);

	// Zero means unlimited for both queues.
	nni_mqtt_qos_db_remove_oldest_client_offline_msg(db, 0, "hub");
	nni_mqtt_qos_db_remove_oldest_client_msg(db, 0, "hub");
	check_bridge_cache(db, 1);

	// Drop only the oldest hub message (id 1), keeping all cloud rows.
	nni_mqtt_qos_db_remove_oldest_client_offline_msg(db, 2, "hub");
	nni_mqtt_qos_db_remove_oldest_client_msg(db, 2, "hub");
	check_bridge_cache(db, 2);

	nni_mqtt_qos_db_close(db);
	NUTS_TRUE(remove(name) == 0);
}

void 
test_set_retain_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	nni_msg *msg = NULL;
	nni_msg_alloc(&msg, 0);
	nni_msg_append(msg, "hello", 5);

	NUTS_TRUE(nni_mqtt_qos_db_set_retain(db, "topic1/2/3", msg, 4) == 0);

	nni_mqtt_qos_db_close(db);
	nni_msg_free(msg);
}

void 
test_get_retain_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	nni_msg *msg = nni_mqtt_qos_db_get_retain(db, "topic1/2/3");

	NUTS_ASSERT(msg != NULL);

	NUTS_TRUE(strcmp(nni_msg_body(msg), "hello") == 0);

	nni_msg_free(msg);

	nni_mqtt_qos_db_close(db);
}

void 
test_find_retain_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	nni_msg **msgs = nni_mqtt_qos_db_find_retain(db, "topic1/#");

	NUTS_ASSERT(msgs != NULL);

	for (size_t i = 0; i < cvector_size(msgs); i++) {
		nni_msg *msg = msgs[i];
		NUTS_TRUE(strcmp(nni_msg_body(msg), "hello") == 0);
		nni_msg_free(msg);
	}

	nni_mqtt_qos_db_close(db);
	cvector_free(msgs);
}


void
test_remove_retain_msg(void)
{
	sqlite3 *db = NULL;
	nni_mqtt_qos_db_init(&db, NULL, test_db, true);

	NUTS_TRUE(nni_mqtt_qos_db_remove_retain(db, "topic1/2/3") == 0);

	nni_mqtt_qos_db_close(db);
}

TEST_LIST = {
	{ "db_init", test_db_init },
	{ "db_pipe_set", test_pipe_set },
	{ "db_set", test_qos_db_set },
	{ "db_get", test_qos_db_get },
	{ "db_get_one", test_qos_db_get_one },
	{ "db_foreach", test_qos_db_foreach },
	{ "db_remove_all_msg", test_qos_db_remove_all_msg },
	{ "db_remove", test_qos_db_remove },
	{ "db_check_remove_msg", test_qos_db_check_remove_msg },
	{ "db_pipe_remove", test_pipe_remove },
	{ "db_get_one_fifo", test_qos_db_get_one_fifo },
	{ "db_get_one_pipe_rebind", test_qos_db_get_one_pipe_rebind },
	{ "db_remove_by_pipe", test_qos_db_remove_by_pipe },
	{ "db_set_retain", test_set_retain_msg },
	{ "db_get_retain", test_get_retain_msg },
	{ "db_find_retain", test_find_retain_msg },
	{ "db_remove_retain", test_remove_retain_msg },
	{ "db_set_client_info", test_set_client_info },
	{ "db_set_client_msg", test_set_client_msg },
	{ "db_get_client_msg", test_get_client_msg },
	{ "db_remove_client_msg", test_remove_client_msg },
	{ "db_set_client_offline_msg", test_set_client_offline_msg },
	{ "db_get_client_offline_msg", test_get_client_offline_msg },
	{ "db_remove_client_offline_msg", test_remove_client_offline_msg },
	{ "db_batch_insert_client_offline_msg",
	    test_batch_insert_client_offline_msg },
	{ "db_remove_oldest_client_offline_msg",
	    test_remove_oldest_client_offline_msg },
	{ NULL, NULL },
};