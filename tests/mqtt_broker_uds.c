// SPDX-License-Identifier: MIT
// MQTT packets over a Unix byte stream, using the broker and client APIs.
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <stdio.h>
#include <string.h>

#include <nng/mqtt/mqtt_client.h>
#include <nng/nng.h>
#include <nng/protocol/mqtt/mqtt.h>
#include <nng/protocol/mqtt/mqtt_parser.h>
#include <nng/protocol/mqtt/nmq_mqtt.h>
#ifdef NNG_HAVE_PAIR0
#include <nng/protocol/pair0/pair.h>
#endif
#include <nng/supplemental/nanolib/conf.h>
#include <nng/supplemental/nanolib/hash_table.h>
#include <nng/supplemental/nanolib/mqtt_db.h>
#include <nng/supplemental/util/options.h>
#include <nng/supplemental/util/platform.h>
#include <nng/transport/ipc/ipc.h>

#include "core/nng_impl.h"
#include "convey.h"

static void
uds_test_roundtrip(const char *path, int perms, mode_t expected_mode, uint8_t ver)
{
	char         broker_url[256];
	char         client_url[256];
	conf        *cfg     = nng_zalloc(sizeof(conf));
	dbtree      *db      = NULL;
	nng_socket   bsock   = NNG_SOCKET_INITIALIZER;
	nng_socket   csock   = NNG_SOCKET_INITIALIZER;
	nng_listener l       = NNG_LISTENER_INITIALIZER;
	nng_dialer   d       = NNG_DIALER_INITIALIZER;
	struct stat  st;
	nng_msg     *connmsg = NULL;
	nng_msg     *cmsg    = NULL;
	nng_msg     *pubmsg  = NULL;
	nng_msg     *rcvmsg  = NULL;
	conn_param  *cp      = NULL;
	conn_param  *rcp     = NULL;
	nng_pipe     pipe;
	nng_ctx      bctx    = NNG_CTX_INITIALIZER;
	nng_aio     *aio     = NULL;
	char        *url_out = NULL;
	const char  *topic   = "uds/test";
	const char  *payload = "hello-uds";

	So(cfg != NULL);
	conf_init_default(cfg);
	So(conf_init_late(cfg) == 0);
	dbtree_create(&db);
	dbhash_init_cached_table();
	dbhash_init_pipe_table();
	dbhash_init_alias_table();
	cfg->db_root = db;

	snprintf(broker_url, sizeof(broker_url), "nmq-uds://%s", path);
	snprintf(client_url, sizeof(client_url), "mqtt-uds://%s", path);

	bsock.data = cfg;
	So(nng_nmq_tcp0_open(&bsock) == 0);
	So(nng_ctx_open(&bctx, bsock) == 0);
	So(nng_aio_alloc(&aio, NULL, NULL) == 0);
	nng_aio_set_timeout(aio, 2000);
	So(nng_listener_create(&l, bsock, broker_url) == 0);
	So(nng_listener_set(l, NANO_CONF, cfg, sizeof(conf)) == 0);
	So(nng_listener_set_int(l, NNG_OPT_IPC_PERMISSIONS, perms) == 0);
	So(nng_listener_start(l, 0) == 0);

	So(nng_listener_get_string(l, NNG_OPT_URL, &url_out) == 0);
	So(strcmp(url_out, broker_url) == 0);
	nng_strfree(url_out);

	So(stat(path, &st) == 0);
	So((st.st_mode & 0777) == expected_mode);

	// Start non-blocking client dial over mqtt-uds://.
	if (ver == MQTT_PROTOCOL_VERSION_v5) {
		So(nng_mqttv5_client_open(&csock) == 0);
	} else {
		So(nng_mqtt_client_open(&csock) == 0);
	}
	So(nng_socket_set_ms(csock, NNG_OPT_RECVTIMEO, 2000) == 0);
	So(nng_dialer_create(&d, csock, client_url) == 0);
	So(nng_mqtt_msg_alloc(&connmsg, 0) == 0);
	nng_mqtt_msg_set_packet_type(connmsg, NNG_MQTT_CONNECT);
	nng_mqtt_msg_set_connect_proto_version(connmsg, ver);
	nng_mqtt_msg_set_connect_keep_alive(connmsg, 60);
	nng_mqtt_msg_set_connect_clean_session(connmsg, true);
	nng_mqtt_msg_set_connect_client_id(connmsg, "uds-test-cli");
	So(nng_dialer_set_ptr(d, NNG_OPT_MQTT_CONNMSG, connmsg) == 0);
	So(nng_dialer_start(d, NNG_FLAG_NONBLOCK) == 0);

	So(nng_dialer_get_string(d, NNG_OPT_URL, &url_out) == 0);
	So(strcmp(url_out, client_url) == 0);
	nng_strfree(url_out);

	// Broker receives CONNECT and verifies UDS remote address is "uds".
	nng_ctx_recv(bctx, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	rcvmsg = nng_aio_get_msg(aio);
	So(rcvmsg != NULL);
	cp = nng_msg_get_conn_param(rcvmsg);
	So(cp != NULL);
	So(conn_param_get_protover(cp) == ver);
	So(strcmp((const char *) conn_param_get_ip_addr_v4(cp), "uds") == 0);

	// REST enumerates the same UDS session through the broker snapshot.
	pipe = nng_msg_get_pipe(rcvmsg);
	nng_mqtt_pipe_snapshot snapshot = { 0 };
	size_t                 size     = sizeof(snapshot);
	So(nng_socket_get(bsock, NMQ_OPT_MQTT_PIPE_SNAPSHOT, &snapshot,
	       &size) == 0);
	So(snapshot.count == 1 && snapshot.ids[0] == pipe.id);
	nng_mqtt_pipe_snapshot_free(&snapshot);

	// The broker send hands the message to the transport synchronously.
	nng_aio_set_msg(aio, rcvmsg);
	nng_aio_set_prov_data(aio, &pipe.id);
	nng_ctx_send(bctx, aio);
	So(nng_aio_get_msg(aio) == NULL);
	// In SDV the broker finishes the batch after handing off CONNACK.
	nng_aio_finish(aio, 0);
	nng_aio_wait(aio);
	conn_param_free(cp);

	// Client receives CONNACK.
	So(nng_recvmsg(csock, &cmsg, 0) == 0);
	So(nng_mqtt_msg_get_packet_type(cmsg) == NNG_MQTT_CONNACK);
	rcp = nng_msg_get_conn_param(cmsg);

	// Client sends PUBLISH, broker receives CMD_PUBLISH over nmq-uds.
	So(nng_mqtt_msg_alloc(&pubmsg, 0) == 0);
	nng_mqtt_msg_set_packet_type(pubmsg, NNG_MQTT_PUBLISH);
	nng_mqtt_msg_set_publish_dup(pubmsg, 0);
	nng_mqtt_msg_set_publish_qos(pubmsg, 0);
	nng_mqtt_msg_set_publish_retain(pubmsg, 0);
	nng_mqtt_msg_set_publish_topic(pubmsg, topic);
	nng_mqtt_msg_set_publish_payload(
	    pubmsg, (uint8_t *) payload, (uint32_t) strlen(payload));
	So(nng_sendmsg(csock, pubmsg, 0) == 0);

	nng_ctx_recv(bctx, aio);
	nng_aio_wait(aio);
	So(nng_aio_result(aio) == 0);
	rcvmsg = nng_aio_get_msg(aio);
	So(rcvmsg != NULL);
	So(nng_msg_get_type(rcvmsg) == CMD_PUBLISH);
	So(nng_msg_get_conn_param(rcvmsg) == cp);
	conn_param_free(cp);
	nng_msg_free(rcvmsg);

	// Undelivered disconnect notifications belong to the broker.
	So(nng_ctx_close(bctx) == 0);
	nng_aio_free(aio);
	So(nng_close(bsock) == 0);
	if (rcp != NULL) {
		conn_param_free(rcp);
	}
	nng_msg_free(cmsg);
	So(nng_close(csock) == 0);
	dbtree_destory(db);
}

#ifdef NNG_HAVE_PAIR0
static void
uds_test_pair0_exchange(const char *path)
{
	char         url[256];
	nng_socket   srv, cli;
	nng_listener listener;
	struct stat  st;
	char         payload[] = "exchange-uds-ping";
	char         received[sizeof(payload)];
	size_t       size = sizeof(received);

	snprintf(url, sizeof(url), "ipc://%s", path);
	So(nng_pair0_open(&srv) == 0);
	So(nng_listener_create(&listener, srv, url) == 0);
	So(nng_listener_set_size(listener, NNG_OPT_RECVMAXSZ, UINT32_MAX) == 0);
	So(nng_listener_set_int(listener, NNG_OPT_IPC_PERMISSIONS, 0666) == 0);
	So(nng_listener_start(listener, 0) == 0);
	So(stat(path, &st) == 0);
	So((st.st_mode & 0777) == 0666);

	So(nng_pair0_open(&cli) == 0);
	So(nng_socket_set_ms(cli, NNG_OPT_SENDTIMEO, 2000) == 0);
	So(nng_socket_set_ms(srv, NNG_OPT_RECVTIMEO, 2000) == 0);
	So(nng_dial(cli, url, NULL, 0) == 0);
	So(nng_send(cli, payload, sizeof(payload), 0) == 0);
	So(nng_recv(srv, received, &size, 0) == 0);
	So(size == sizeof(payload));
	So(memcmp(received, payload, sizeof(payload)) == 0);
	So(nng_close(cli) == 0);
	So(nng_close(srv) == 0);
}
#endif

TestMain("Broker-MQTT-UDS Transport", {
	Convey("Round trip with MQTT 3.1.1 and MQTT 5", {
		char dir[] = "/tmp/nng-uds-XXXXXX";
		char path[128];
		So(mkdtemp(dir) != NULL);
		snprintf(path, sizeof(path), "%s/mqtt.sock", dir);
		uds_test_roundtrip(path, 0600, 0600, MQTT_PROTOCOL_VERSION_v311);
		uds_test_roundtrip(path, 0660, 0660, MQTT_PROTOCOL_VERSION_v311);
		uds_test_roundtrip(path, 0666, 0666, MQTT_PROTOCOL_VERSION_v311);
		uds_test_roundtrip(path, 0660, 0660, MQTT_PROTOCOL_VERSION_v5);
		So(rmdir(dir) == 0);
	});
#ifdef NNG_HAVE_PAIR0
	Convey("Exchange pair0 permissions and receive limit over IPC", {
		char dir[] = "/tmp/nng-exchange-XXXXXX";
		char path[128];
		So(mkdtemp(dir) != NULL);
		snprintf(path, sizeof(path), "%s/exchange.sock", dir);
		uds_test_pair0_exchange(path);
		So(rmdir(dir) == 0);
	});
#endif
})
