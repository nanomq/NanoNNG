#
# Copyright 2021 Staysail Systems, Inc. <info@staystail.tech>
#
# This software is supplied under the terms of the MIT License, a copy of which
# should be located in the distribution where this file was obtained
# (LICENSE.txt).  A copy of the license may also be found online at
# https://opensource.org/licenses/MIT.
#

nng_sources(
  base64.c
  cJSON.c
  cmd.c
  rule.c
  acl_conf.c
  conf.c
  conf_ver2.c
  env.c
  file.c
  hash_table.c
  mqtt_db.c
  scanner.c
  parser.c
  hocon.c
  log.c
  utils.c
  md5.c
  topics.c
  )


nng_test(hash_test)
nng_test(md5_test)
nng_test(dbtree_test)
nng_test(cmd_test)
nng_test(conf_test)
nng_test(hocon_test)
get_directory_property(nanolib_defs COMPILE_DEFINITIONS)
if (UNIX AND "SUPP_SYSLOG" IN_LIST nanolib_defs)
  nng_test(syslog_test)
endif ()
if (TARGET conf_test)
  target_compile_definitions(conf_test PRIVATE
    NANOMQ_TEST_CONF_DIR="${CMAKE_CURRENT_SOURCE_DIR}/test_conf")
endif ()
nng_test(env_test)
if (TARGET env_test)
  set_tests_properties(${NNG_TEST_PREFIX}.env_test PROPERTIES
    ENVIRONMENT "NANOMQ_NUM_TASKQ_THREAD=3;NANOMQ_MAX_TASKQ_THREAD=5")
endif ()
nng_test(rule_test)
nng_test(lib_base64_test)
nng_test(nmq_base64_test)
nng_test(topics_test)

if (SUPP_RULE_ENGINE)
  nng_sources(rule.c)
  nng_test(rule_test)
endif (SUPP_RULE_ENGINE)

add_subdirectory(linkedlist)
add_subdirectory(ringbuffer)
add_subdirectory(parquet)
add_subdirectory(blf)
add_subdirectory(stream)
