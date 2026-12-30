#
# Jaylin EMQ
# https://opensource.org/licenses/MIT.
#
nng_directory(mqtt)

if (NNG_PROTO_MQTT_BROKER)
    nng_sources_if(NNG_PROTO_MQTT_BROKER mqtt_parser.c nmq_mqtt.c auth_http.c)
    nng_headers_if(NNG_PROTO_MQTT_BROKER nng/protocol/mqtt/mqtt_parser.h nng/protocol/mqtt/nmq_mqtt.h)
    nng_defines_if(NNG_PROTO_MQTT_BROKER NNG_HAVE_MQTT_BROKER)
elseif (NNG_PROTO_MQTT_CLIENT)
    # Client transports also decode remaining lengths and CONNECT fields.
    nng_sources(mqtt_parser.c)
endif ()

if (NNG_PROTO_MQTT_BROKER OR NNG_PROTO_MQTT_CLIENT)
    nng_test(mqtt_parser_test)
endif ()
nng_test_if(NNG_PROTO_MQTT_BROKER mqtt_subinfo_test)
nng_test_if(NNG_PROTO_MQTT_BROKER mqtt_unsubinfo_bounds_test)
nng_test_if(NNG_PROTO_MQTT_BROKER auth_http_test)
if (TARGET auth_http_test)
    target_compile_definitions(auth_http_test PRIVATE
        NANOMQ_TEST_CONF_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../../supplemental/nanolib/test_conf")
endif ()
