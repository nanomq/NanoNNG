// Exercise the broker's timer and ACK-driven WebSocket sends on the wire.
#include "core/nng_impl.h"
#include "core/sockimpl.h"
#include "supplemental/mqtt/mqtt_qos_db_api.h"
#include <nng/protocol/mqtt/mqtt_parser.h>
#include <nng/protocol/mqtt/nmq_mqtt.h>
#include <nng/supplemental/nanolib/hash_table.h>
#include <nuts.h>

typedef struct {
	nng_socket         sock;
	conf              *cfg;
	nng_pipe           pipe;
	nng_stream_dialer *dialer;
	nng_stream        *ws;
	nng_aio           *aio;
} client;

static void
start(client *c, bool batch, const char *dir)
{
	conf        *cfg = nng_zalloc(sizeof(*cfg));
	nng_listener listener;
	int          port;
	char         url[64];

	NUTS_ASSERT(cfg != NULL);
	conf_init(cfg);
	cfg->qos_duration = 1;
	cfg->batch_resend = batch;
	if (dir != NULL) {
		cfg->sqlite.enable            = true;
		cfg->sqlite.disk_cache_size   = 2;
		cfg->sqlite.mounted_file_path = nng_strdup(dir);
	}
	c->cfg       = cfg;
	c->sock.data = cfg;
	NUTS_PASS(nng_nmq_tcp0_open(&c->sock));
	NUTS_PASS(nng_socket_set_ms(c->sock, NNG_OPT_RECVTIMEO, 3000));
	NUTS_PASS(nng_listener_create(
	    &listener, c->sock, "nmq-ws://127.0.0.1:0/mqtt"));
	NUTS_PASS(nng_listener_set(listener, NANO_CONF, cfg, sizeof(*cfg)));
	NUTS_ASSERT(nng_listener_start(listener, 0) == 0);
	NUTS_PASS(nng_listener_get_int(listener, NNG_OPT_TCP_BOUND_PORT, &port));
	snprintf(url, sizeof(url), "ws://127.0.0.1:%d/mqtt", port);
	NUTS_PASS(nng_stream_dialer_alloc(&c->dialer, url));
	NUTS_PASS(nng_stream_dialer_set_string(
	    c->dialer, NNG_OPT_WS_PROTOCOL, "mqtt"));
	NUTS_PASS(nng_aio_alloc(&c->aio, NULL, NULL));
	nng_aio_set_timeout(c->aio, 3000);
}

static void
send_packet(client *c, uint8_t *packet)
{
	NUTS_ASSERT(nuts_stream_wait(nuts_stream_send_start(
	    c->ws, packet, 2 + packet[1])) == 0);
}

static void
receive_packet(client *c, uint8_t header, uint8_t *packet)
{
	NUTS_ASSERT(nuts_stream_wait(
	    nuts_stream_recv_start(c->ws, packet, 2)) == 0);
	NUTS_ASSERT(packet[0] == header && packet[1] < 126);
	if (packet[1] != 0) {
		NUTS_ASSERT(nuts_stream_wait(nuts_stream_recv_start(
		    c->ws, packet + 2, packet[1])) == 0);
	}
}

static void
broker_send(client *c, nng_msg *msg)
{
	nng_aio_set_prov_data(c->aio, &c->pipe.id);
	nng_aio_set_msg(c->aio, msg);
	nng_send_aio(c->sock, c->aio);
	NUTS_ASSERT(nng_aio_get_msg(c->aio) == NULL);
	nng_aio_finish(c->aio, 0);
	nng_aio_wait(c->aio);
}

static void
connect_client(client *c, uint8_t window, bool clean, bool resume)
{
	uint8_t packet[] = { CMD_CONNECT, 22, 0, 4, 'M', 'Q', 'T', 'T',
	    5, clean ? 2 : 0, 0, 60, 8, RECEIVE_MAXIMUM, 0, window,
	    SESSION_EXPIRY_INTERVAL, 0, 0, 0, resume ? 0 : 60, 0, 1, 'q' };
	uint8_t  reply[128];
	nng_msg *msg;

	nng_stream_dialer_dial(c->dialer, c->aio);
	nng_aio_wait(c->aio);
	NUTS_ASSERT(nng_aio_result(c->aio) == 0);
	c->ws = nng_aio_get_output(c->aio, 0);
	send_packet(c, packet);
	NUTS_ASSERT(nng_recvmsg(c->sock, &msg, 0) == 0);
	NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_CONNACK);
	c->pipe = nng_msg_get_pipe(msg);
	conn_param *cp = nng_msg_get_conn_param(msg);
	broker_send(c, msg);
	conn_param_free(cp);
	receive_packet(c, CMD_CONNACK, reply);
	NUTS_ASSERT(reply[1] >= 2 && reply[2] == resume && reply[3] == 0);
}

static void
stop(client *c)
{
	nng_msg *event;
	nng_stream_free(c->ws);
	NUTS_ASSERT(nng_recvmsg(c->sock, &event, 0) == 0);
	NUTS_ASSERT(nng_msg_cmd_type(event) == CMD_DISCONNECT_EV);
	nng_stream_dialer_free(c->dialer);
	nng_aio_free(c->aio);
	NUTS_CLOSE(c->sock);
	nni_reap_drain();
	// The broker application releases both session and notification refs.
	conn_param *cp = nng_msg_get_conn_param(event);
	NUTS_ASSERT(conn_param_ref(cp) == 2);
	conn_param_free(cp);
	conn_param_free(cp);
	nng_msg_free(event);
}

static void
subscribe(client *c, uint8_t filter, uint8_t qos, uint8_t subid)
{
	uint8_t packet[] = { 0x82, 9, 0, subid, 2, SUBSCRIPTION_IDENTIFIER,
	    subid, 0, 1, filter, qos };
	nng_msg *msg;
	send_packet(c, packet);
	NUTS_ASSERT(nng_recvmsg(c->sock, &msg, 0) == 0);
	NUTS_ASSERT(nng_msg_cmd_type(msg) == CMD_SUBSCRIBE);
	conn_param_free(nng_msg_get_conn_param(msg));
	nng_msg_free(msg);
}

static void
publish(client *c, uint8_t qos, uint8_t payload)
{
	nng_msg *msg = nano_encode_publish_msg(
	    5, qos, false, false, &payload, 1, NULL, "a", NULL);
	NUTS_ASSERT(msg != NULL);
	nni_msg_set_timestamp(msg, nng_clock());
	broker_send(c, msg);
}

static void
publish_expiring(client *c, uint8_t payload)
{
	property *props = property_alloc();
	NUTS_ASSERT(props != NULL);
	property_append(props, property_set_value_u32(MESSAGE_EXPIRY_INTERVAL, 1));
	nng_msg *msg = nano_encode_publish_msg(
	    5, 1, false, false, &payload, 1, props, "a", NULL);
	property_free(props);
	NUTS_ASSERT(msg != NULL);
	nni_msg_set_timestamp(msg, nng_clock());
	broker_send(c, msg);
}

static uint16_t
expect_expiring(client *c, uint8_t header)
{
	uint8_t  packet[128];
	uint16_t id;
	receive_packet(c, header, packet);
	NUTS_ASSERT(packet[1] == 14 && packet[7] == 7);
	NNI_GET16(packet + 5, id);
	NUTS_TRUE(id != 0 && packet[8] == SUBSCRIPTION_IDENTIFIER &&
	    packet[9] == 1 && packet[10] == MESSAGE_EXPIRY_INTERVAL &&
	    packet[15] == 'a');
	return id;
}

static uint16_t
expect_publish(client *c, uint8_t header, uint8_t subid, uint8_t payload)
{
	uint8_t  packet[128];
	uint16_t id = 0;
	size_t   pos = 5;
	receive_packet(c, header, packet);
	NUTS_ASSERT(packet[1] == ((header & 6) ? 9 : 7));
	NUTS_ASSERT(memcmp(packet + 2, "\0\1a", 3) == 0);
	if (header & 6) {
		NNI_GET16(packet + pos, id);
		NUTS_ASSERT(id != 0);
		pos += 2;
	}
	NUTS_TRUE(packet[pos] == 2 && packet[pos + 1] == SUBSCRIPTION_IDENTIFIER);
	NUTS_TRUE(packet[pos + 2] == subid && packet[pos + 3] == payload);
	return id;
}

static void
ack(client *c, uint8_t cmd, uint16_t id)
{
	uint8_t packet[] = { cmd, 2, id >> 8, id & 0xff };
	send_packet(c, packet);
	if (cmd == CMD_PUBREC) {
		uint8_t reply[128];
		receive_packet(c, CMD_PUBREL | 2, reply);
		NUTS_ASSERT(reply[1] == 2 && memcmp(packet + 2, reply + 2, 2) == 0);
	}
}

// A PINGRESP also checks that no unexpected copy precedes it.
static void
ping(client *c)
{
	uint8_t packet[128] = { CMD_PINGREQ, 0 };
	send_packet(c, packet);
	receive_packet(c, CMD_PINGRESP, packet);
	NUTS_TRUE(packet[1] == 0);
}

static void
test_window(void)
{
	client c = { 0 };
	start(&c, false, NULL);
	connect_client(&c, 1, true, false);
	subscribe(&c, 'a', 2, 1);
	publish(&c, 1, 'x');
	uint16_t first = expect_publish(&c, 0x32, 1, 'x');
	publish(&c, 2, 'y');
	ping(&c);
	// Force the allocator to wrap past both a sent and a waiting ID.
	nni_pipe *pipe;
	NUTS_ASSERT(nni_pipe_find(&pipe, c.pipe.id) == 0);
	pipe->packet_id = UINT16_MAX;
	nni_pipe_rele(pipe);
	publish(&c, 1, 'z');
	ack(&c, CMD_PUBCOMP, first + 1); // A waiting ID cannot be acknowledged.
	ping(&c);
	// Batch resend is disabled. The timer must pick up each waiting
	// publication after the preceding delivery is acknowledged.
	ack(&c, CMD_PUBACK, first);
	uint16_t second = expect_publish(&c, 0x34, 1, 'y');
	NUTS_TRUE(second != first);
	ack(&c, CMD_PUBREC, second);
	ack(&c, CMD_PUBACK, first);
	ack(&c, CMD_PUBACK, second);
	ping(&c);
	ack(&c, CMD_PUBCOMP, second);
	uint16_t third = expect_publish(&c, 0x32, 1, 'z');
	NUTS_TRUE(third != second);
	ack(&c, CMD_PUBACK, third);
	ping(&c);
	stop(&c);
}

static void
test_expiry(void)
{
	client c = { 0 };
	start(&c, true, NULL);
	connect_client(&c, 1, false, false);
	subscribe(&c, 'a', 1, 1);
	publish_expiring(&c, 'a');
	uint16_t id = expect_expiring(&c, 0x32);
	publish_expiring(&c, 'b');
	publish(&c, 1, 'c');

	// The first retry is due after expiry. Only A has started delivery.
	NUTS_ASSERT(expect_expiring(&c, 0x3a) == id);
	ping(&c);
	NUTS_PASS(nng_pipe_close(c.pipe));
	nng_stream_free(c.ws);
	connect_client(&c, 1, false, true);
	NUTS_ASSERT(expect_expiring(&c, 0x3a) == id);
	ping(&c);
	ack(&c, CMD_PUBACK, id);
	uint16_t next = expect_publish(&c, 0x32, 1, 'c');
	ack(&c, CMD_PUBACK, next);
	ping(&c);
	stop(&c);
}

static void
test_overlap(void)
{
	client c = { 0 };
	start(&c, true, NULL);
	connect_client(&c, 2, false, false);
	subscribe(&c, '#', 0, 1);
	subscribe(&c, 'a', 1, 2);
	subscribe(&c, '+', 2, 3);
	// Both QoS subscriptions receive QoS 1. Acknowledging the first
	// must leave just the second ID, without another QoS 0 copy.
	publish(&c, 1, 'q');
	expect_publish(&c, 0x30, 1, 'q');
	uint16_t first  = expect_publish(&c, 0x32, 2, 'q');
	uint16_t second = expect_publish(&c, 0x32, 3, 'q');
	NUTS_ASSERT(first != second);
	ack(&c, CMD_PUBACK, first);
	NUTS_TRUE(expect_publish(&c, 0x3a, 3, 'q') == second);
	ping(&c);
	ack(&c, CMD_PUBACK, second);
	ping(&c);

	publish(&c, 2, 'x');
	expect_publish(&c, 0x30, 1, 'x');
	first  = expect_publish(&c, 0x32, 2, 'x');
	second = expect_publish(&c, 0x34, 3, 'x');
	NUTS_ASSERT(first != second);
	ack(&c, CMD_PUBACK, first);
	ping(&c);
	subscribe(&c, '+', 1, 4); // Must not change an outstanding delivery.

	// Only the second packet survives the session handoff. It must keep
	// its original subscription identifier and use just one window slot.
	NUTS_PASS(nng_pipe_close(c.pipe));
	nng_stream_free(c.ws);
	connect_client(&c, 1, false, true);
	NUTS_TRUE(expect_publish(&c, 0x3c, 3, 'x') == second);
	ack(&c, CMD_PUBREC, second);
	ack(&c, CMD_PUBCOMP, second);
	ping(&c);
	stop(&c);
}

#ifdef NNG_TRANSPORT_MQTT_BROKER_TCP
static void
test_tcp_handoff(void)
{
	client       c = { 0 };
	nng_listener tcp;
	char        *url;

	start(&c, true, NULL);
	nng_stream_dialer *ws = c.dialer;
	NUTS_PASS(nng_listener_create(&tcp, c.sock, "nmq-tcp://127.0.0.1:0"));
	NUTS_PASS(nng_listener_set(tcp, NANO_CONF, c.cfg, sizeof(*c.cfg)));
	NUTS_ASSERT(nng_listener_start(tcp, 0) == 0);
	NUTS_PASS(nng_listener_get_string(tcp, NNG_OPT_URL, &url));
	NUTS_PASS(nng_stream_dialer_alloc(&c.dialer, url + strlen("nmq-")));
	nng_strfree(url);
	connect_client(&c, 2, false, false);
	subscribe(&c, 'a', 1, 1);
	publish(&c, 1, 'x');
	uint16_t id = expect_publish(&c, 0x32, 1, 'x');
	NUTS_PASS(nng_pipe_close(c.pipe));
	nng_stream_free(c.ws);
	nng_stream_dialer_free(c.dialer);

	// A fresh publication arrives before the first WebSocket timer tick.
	// The unacknowledged TCP packet must still get the first window slot.
	c.dialer = ws;
	connect_client(&c, 1, false, true);
	publish(&c, 1, 'y');
	NUTS_ASSERT(expect_publish(&c, 0x3a, 1, 'x') == id);
	ping(&c);
	ack(&c, CMD_PUBACK, id);
	uint16_t next = expect_publish(&c, 0x32, 1, 'y');
	NUTS_TRUE(id != next);
	ack(&c, CMD_PUBACK, next);
	ping(&c);
	stop(&c);
}
#endif

#ifdef NNG_SUPP_SQLITE
static void
test_preset(void)
{
	client c = { 0 };
	char   dir[64];
	void  *db;
	snprintf(dir, sizeof(dir), "ws-preset-%08x", nng_random());
	char *path = nni_file_join(dir, "nano_qos_db.db");
	NUTS_ASSERT(path != NULL && nni_make_parent_dirs(path) == 0);
	start(&c, true, dir);
	NUTS_ASSERT(nng_socket_get_ptr(c.sock, NMQ_OPT_MQTT_QOS_DB, &db) == 0);
	c.pipe.id = nanomq_siphash_32("q", 1, NULL);
	nni_qos_db_set_pipe(true, db, c.pipe.id, "q");
	// Route through the broker before the preset client has a pipe.
	publish(&c, 1, 'x');
	uint16_t id = 0;
	nng_msg *msg = nni_qos_db_get_one(true, db, c.pipe.id, &id);
	NUTS_ASSERT(msg != NULL && id != 0);
	nng_msg_free(msg);
	// This row has no matching subscription when the first retry runs.
	// It must not hold up 'y' and should become eligible on SUBSCRIBE.
	c.cfg->sqlite.disk_cache_size = 3;
	msg = nano_encode_publish_msg(5, 1, false, false,
	    (const uint8_t *) "z", 1, NULL, "b", NULL);
	NUTS_ASSERT(msg != NULL);
	nni_msg_set_timestamp(msg, nng_clock());
	broker_send(&c, msg);

	connect_client(&c, 1, true, false);
	subscribe(&c, 'a', 1, 1);
	publish(&c, 1, 'y');
	NUTS_ASSERT(expect_publish(&c, 0x3a, 1, 'x') == id);
	ping(&c);
	ack(&c, CMD_PUBACK, id);
	uint16_t next = expect_publish(&c, 0x32, 1, 'y');
	subscribe(&c, 'b', 1, 2);
	ack(&c, CMD_PUBACK, next);
	uint8_t packet[128];
	receive_packet(&c, 0x3a, packet);
	NUTS_ASSERT(packet[1] == 9 && packet[4] == 'b' &&
	    packet[9] == 2 && packet[10] == 'z');
	uint16_t last;
	NNI_GET16(packet + 5, last);
	NUTS_TRUE(last != id && last != next);
	ack(&c, CMD_PUBACK, last);
	ping(&c);
	stop(&c);
	NUTS_PASS(nni_file_delete(path));
	NUTS_PASS(nni_file_delete(dir));
	nng_strfree(path);
}

static void
test_offline_fanout(void)
{
	client c = { 0 };
	char   dir[64];
	void  *db;
	snprintf(dir, sizeof(dir), "ws-qos-%08x", nng_random());
	char *path = nni_file_join(dir, "nano_qos_db.db");
	NUTS_ASSERT(path != NULL && nni_make_parent_dirs(path) == 0);
	start(&c, true, dir);
	connect_client(&c, 1, false, false);
	subscribe(&c, '#', 1, 1);
	subscribe(&c, 'a', 2, 2);
	ping(&c);

	// Leave exactly one cache row free for this offline publication.
	NUTS_ASSERT(nng_socket_get_ptr(c.sock, NMQ_OPT_MQTT_QOS_DB, &db) == 0);
	uint32_t other = c.pipe.id ^ 1;
	nni_qos_db_set_pipe(true, db, other, "other");
	nng_msg *msg = nano_encode_publish_msg(
	    5, 1, false, false, (const uint8_t *) "x", 1, NULL, "x", NULL);
	NUTS_ASSERT(msg != NULL);
	nni_qos_db_set(true, db, other, 7, msg);
	NUTS_ASSERT(sqlite3_exec(db, "UPDATE t_main SET ts = '2000-01-01'",
	    NULL, NULL, NULL) == SQLITE_OK);
	NUTS_PASS(nng_pipe_close(c.pipe));
	nng_stream_free(c.ws);
	publish(&c, 2, 'y');
	msg = nni_qos_db_get(true, db, other, 7);
	NUTS_TRUE(msg != NULL);
	nng_msg_free(msg);

	// Even if the first ID is acknowledged first, its sibling still
	// has to be delivered and retried with its own QoS and sub ID.
	connect_client(&c, 1, false, true);
	uint16_t first = expect_publish(&c, 0x32, 1, 'y');
	ack(&c, CMD_PUBACK, first);
	uint16_t second = expect_publish(&c, 0x34, 2, 'y');
	NUTS_TRUE(first != second);
	NUTS_TRUE(expect_publish(&c, 0x3c, 2, 'y') == second);
	ack(&c, CMD_PUBREC, second);
	ack(&c, CMD_PUBCOMP, second);
	ping(&c);
	uint16_t id = 1;
	NUTS_TRUE(nni_qos_db_get_one(true, db, c.pipe.id, &id) == NULL);
	stop(&c);
	NUTS_PASS(nni_file_delete(path));
	NUTS_PASS(nni_file_delete(dir));
	nng_strfree(path);
}
#endif

NUTS_TESTS = {
	{ "deferred WebSocket QoS 1 and 2", test_window },
	{ "WebSocket expiry before first delivery only", test_expiry },
	{ "independent WebSocket retries after reconnect", test_overlap },
#ifdef NNG_TRANSPORT_MQTT_BROKER_TCP
	{ "TCP to WebSocket session handoff", test_tcp_handoff },
#endif
#ifdef NNG_SUPP_SQLITE
	{ "preset SQLite rows precede new WebSocket deliveries", test_preset },
	{ "offline WebSocket fanout shares one SQLite row", test_offline_fanout },
#endif
	{ NULL, NULL },
};
