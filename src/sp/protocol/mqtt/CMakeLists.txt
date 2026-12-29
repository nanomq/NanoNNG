#
# Jaylin EMQ
# https://opensource.org/licenses/MIT.
#
nng_directory(mqtt)

if (NNG_PROTO_MQTT_BROKER)
    nng_sources_if(NNG_PROTO_MQTT_BROKER mqtt_parser.c nmq_mqtt.c auth_http.c)
    nng_headers_if(NNG_PROTO_MQTT_BROKER nng/protocol/mqtt/mqtt_parser.h nng/protocol/mqtt/nmq_mqtt.h)
    nng_defines_if(NNG_PROTO_MQTT_BROKER NNG_HAVE_MQTT_BROKER)
endif ()

nng_test(mqtt_parser_test)
nng_test_if(NNG_PROTO_MQTT_BROKER mqtt_subinfo_test)
nng_test_if(NNG_PROTO_MQTT_BROKER mqtt_unsubinfo_bounds_test)
if (NNG_TESTS AND NNG_PROTO_MQTT_BROKER AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
    AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  # Inject close and session handoff in the static test library only.
  nng_test(nmq_recv_test)
  target_link_options(nmq_recv_test PRIVATE
    "LINKER:--wrap=nni_mtx_lock" "LINKER:--wrap=nni_sleep_aio")
endif ()
nng_test(auth_http_test)
if (TARGET auth_http_test)
  target_compile_definitions(auth_http_test PRIVATE
    NANOMQ_TEST_CONF_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../../supplemental/nanolib/test_conf")
endif ()
