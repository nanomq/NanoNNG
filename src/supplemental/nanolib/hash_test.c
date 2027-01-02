#include "nng/supplemental/nanolib/hash_table.h"
#include "nng/supplemental/nanolib/mqtt_db.h"
#include "test.h"
#include <nuts.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define TABLE_SZ 8

typedef struct {
	uint32_t pipe;
	uint32_t key;
	char    *topic;
} test_table;

test_table table1[] = { { .pipe = 1, .key = 1, .topic = "test1" },
	{ .pipe = 1, .key = 10, .topic = "test10" },
	{ .pipe = 1, .key = 100, .topic = "test100" },
	{ .pipe = 1, .key = 1000, .topic = "test1000" },
	{ .pipe = 1, .key = 10000, .topic = "test10000" },
	{ .pipe = 1, .key = 100000, .topic = "test100000" },
	{ .pipe = 1, .key = 1000000, .topic = "test1000000" },
	{ .pipe = 1, .key = 10000000, .topic = "test10000000" } };

test_table table2[] = { { .pipe = 2, .key = 1, .topic = "test10000000" },
	{ .pipe = 2, .key = 10, .topic = "test1000000" },
	{ .pipe = 2, .key = 100, .topic = "test100000" },
	{ .pipe = 2, .key = 1000, .topic = "test10000" },
	{ .pipe = 2, .key = 10000, .topic = "test1000" },
	{ .pipe = 2, .key = 100000, .topic = "test100" },
	{ .pipe = 2, .key = 1000000, .topic = "test10" },
	{ .pipe = 2, .key = 10000000, .topic = "test1" }

};

static void
assert_str(const char *s1, const char *s2)
{
	if (strcmp(s1, s2)) {
		printf("Test failed lv: %s, rv: %s", s1, s2);
		exit(0);
	} 
	// else {
	// 	log_debug("FOR OBSERVE: %s, %s", s1, s2);
	// }

	return;
}

/** Checks topic alias lookups on an empty table, after inserting, and after
 * deleting each pipe's queue. Lookups return a copy, freed here. */
static void
test_check_alias_table(void)
{
	char *r = NULL;

	// Make sure delete on an empty table is OK!
	for (int i = 0; i < TABLE_SZ; i++) {
		dbhash_del_atpair_queue(table1[i].pipe);
		r = dbhash_find_atpair(table1[i].pipe, table1[i].key);
		NUTS_TRUE(!r);
	}
	// Check if insert many is OK!
	for (int i = 0; i < TABLE_SZ; i++) {
		dbhash_insert_atpair(
		    table1[i].pipe, table1[i].key, table1[i].topic);
		r = dbhash_find_atpair(table1[i].pipe, table1[i].key);
		NUTS_TRUE(NULL != r);
		assert_str(r, table1[i].topic);
		nng_strfree(r);
	}

	for (int i = 0; i < TABLE_SZ; i++) {
		r = dbhash_find_atpair(table1[i].pipe, table1[i].key);
		NUTS_TRUE(NULL != r);
		assert_str(r, table1[i].topic);
		nng_strfree(r);
	}

	for (int i = 0; i < TABLE_SZ; i++) {
		dbhash_del_atpair_queue(table1[i].pipe);
		r = dbhash_find_atpair(table1[i].pipe, table1[i].key);
		NUTS_TRUE(NULL == r);
	}

	return;
}

/** Inserts, looks up and deletes one topic alias per pipe for both tables,
 * freeing each looked-up copy. */
static void
test_alias_table(void)
{
	for (size_t i = 0; i < TABLE_SZ; i++) {
		dbhash_insert_atpair(
		    table1[i].pipe, table1[i].key, table1[i].topic);
		nng_strfree(dbhash_find_atpair(table1[i].pipe, table1[i].key));
		dbhash_del_atpair_queue(table1[i].pipe);

		dbhash_insert_atpair(
		    table2[i].pipe, table2[i].key, table2[i].topic);
		nng_strfree(dbhash_find_atpair(table2[i].pipe, table2[i].key));
		dbhash_del_atpair_queue(table2[i].pipe);
	}

	return;
}

static void
test_check_pipe_table()
{

	for (int i = 0; i < TABLE_SZ; i++) {
		dbhash_insert_topic(table1[i].key, table1[i].topic, 0);
		dbhash_insert_topic(table2[i].key, table2[i].topic, 0);
	}

	dbhash_ptpair_t **pt = dbhash_get_ptpair_all();

	size_t s = cvector_size(pt);
	for (size_t i = 0; i < s; i++) {
		for (size_t j = 0; j < TABLE_SZ; j++) {
			if (pt[i]->pipe == table1[j].key) {
				NUTS_PASS(
				    strcmp(pt[i]->topic, table1[j].topic));
			}
		}

		dbhash_ptpair_free(pt[i]);
	}
	cvector_free(pt);

	for (size_t i = 0; i < TABLE_SZ; i++) {
		NUTS_TRUE(dbhash_check_topic(table1[i].key, table1[i].topic));
		NUTS_TRUE(dbhash_check_topic(table2[i].key, table2[i].topic));
		NUTS_TRUE(dbhash_check_id(table1[i].key));
	}

	topic_queue *tq = NULL;
	for (size_t i = 0; i < TABLE_SZ; i++) {
		tq = dbhash_get_topic_queue(table1[i].key);
		NUTS_TRUE(NULL != tq);
		assert_str(tq->topic, table1[i].topic);
		assert_str(tq->next->topic, table2[i].topic);
	}

	for (size_t i = 0; i < TABLE_SZ / 2; i++) {
		dbhash_del_topic(table1[i].key, table1[i].topic);
		dbhash_del_topic(table1[i].key, table2[i].topic);
		NUTS_TRUE(false ==
		    dbhash_check_topic(table1[i].key, table1[i].topic));
		NUTS_TRUE(false ==
		    dbhash_check_topic(table1[i].key, table2[i].topic));
	}

	for (size_t i = TABLE_SZ / 2; i < TABLE_SZ; i++) {
		dbhash_del_topic_queue(table1[i].key, NULL, NULL);
		NUTS_TRUE(false == dbhash_check_id(table1[i].key));
		NUTS_TRUE(false ==
		    dbhash_check_topic(table1[i].key, table1[i].topic));
		NUTS_TRUE(false ==
		    dbhash_check_topic(table2[i].key, table2[i].topic));
	}

	return;
}

static void
test_pipe_table()
{

	for (size_t i = 0; i < TABLE_SZ; i++) {
		dbhash_insert_topic(table1[i].key, table1[i].topic, 0);
		dbhash_insert_topic(table2[i].key, table2[i].topic, 0);

		dbhash_check_topic(table1[i].key, table1[i].topic);
		dbhash_check_topic(table2[i].key, table2[i].topic);

		dbhash_get_topic_queue(table1[i].key);

		dbhash_del_topic(table1[i].key, table1[i].topic);
		dbhash_del_topic(table2[i].key, table2[i].topic);
		dbhash_check_id(table1[i].key);

		dbhash_check_topic(table1[i].key, table1[i].topic);
		dbhash_check_topic(table2[i].key, table2[i].topic);

		dbhash_insert_topic(table1[i].key, table1[i].topic, 0);
		dbhash_insert_topic(table2[i].key, table2[i].topic, 0);

		char *first_topic = dbhash_get_first_topic(table1[i].key);
		// dbhash_get_first_topic() returns an nni_strdup() copy;
		// release it with the matching str-free, not nng_free() and a
		// strlen() the allocator never used.
		nng_strfree(first_topic);
		dbhash_del_topic_queue(table1[i].key, NULL, NULL);
	}

	return;
}

static void
test_check_cached_table()
{
	dbhash_insert_topic(table1[0].key, table1[0].topic, 0);
	dbhash_insert_topic(table1[0].key, table2[0].topic, 0);

	dbhash_insert_topic(table1[1].key, table1[1].topic, 0);
	dbhash_insert_topic(table1[1].key, table2[1].topic, 0);

	dbhash_cache_topic_all(table1[0].key, table1[0].key);
	dbhash_cache_topic_all(table1[1].key, table1[1].key);

	topic_queue *tq1 = dbhash_get_cached_topic(table1[0].key);
	topic_queue *tq2 = dbhash_get_cached_topic(table1[1].key);

	NUTS_TRUE(NULL != tq1);
	NUTS_TRUE(NULL != tq2);
	assert_str(tq1->topic, table1[0].topic);
	assert_str(tq1->next->topic, table2[0].topic);
	assert_str(tq2->topic, table1[1].topic);
	assert_str(tq2->next->topic, table2[1].topic);

	tq1 = dbhash_get_topic_queue(table1[0].key);
	tq2 = dbhash_get_topic_queue(table1[1].key);
	NUTS_TRUE(!tq1);
	NUTS_TRUE(!tq2);

	dbhash_restore_topic_all(table1[0].key, table1[0].key);
	dbhash_restore_topic_all(table1[1].key, table1[1].key);
	tq1 = dbhash_get_cached_topic(table1[0].key);
	tq2 = dbhash_get_cached_topic(table1[1].key);

	NUTS_TRUE(!tq1);
	NUTS_TRUE(!tq2);

	tq1 = dbhash_get_topic_queue(table1[0].key);
	tq2 = dbhash_get_topic_queue(table1[1].key);
	NUTS_TRUE(NULL != tq1);
	NUTS_TRUE(NULL != tq2);
	assert_str(tq1->topic, table1[0].topic);
	assert_str(tq1->next->topic, table2[0].topic);
	assert_str(tq2->topic, table1[1].topic);
	assert_str(tq2->next->topic, table2[1].topic);

	dbhash_cache_topic_all(table1[0].key, table1[0].key);
	dbhash_cache_topic_all(table1[1].key, table1[1].key);

	NUTS_TRUE(dbhash_cached_check_id(table1[0].key));
	NUTS_TRUE(dbhash_cached_check_id(table1[1].key));

	dbhash_del_cached_topic_all(table1[0].key);
	dbhash_del_cached_topic_all(table1[1].key);

	tq1 = dbhash_get_cached_topic(table1[0].key);
	tq2 = dbhash_get_cached_topic(table1[1].key);

	NUTS_TRUE(!tq1);
	NUTS_TRUE(!tq2);
	return;
}

static void
test_cached_table()
{

	for (size_t i = 0; i < TABLE_SZ; i++) {
		dbhash_insert_topic(table1[i].key, table1[i].topic, 0);
		dbhash_insert_topic(table2[i].key, table2[i].topic, 0);

		dbhash_check_topic(table1[i].key, table1[i].topic);
		dbhash_check_topic(table2[i].key, table2[i].topic);

		dbhash_cache_topic_all(table1[i].key, table1[i].key);

		topic_queue *tq = dbhash_get_cached_topic(table1[i].key);

		tq = dbhash_get_topic_queue(table1[i].key);
		
		tq = dbhash_get_cached_topic(table1[i].key);

		(void) tq;
	}

	return;
}

static void
test_check(void)
{
	test_check_alias_table();
	test_check_pipe_table();
	test_check_cached_table();
}

static void *
test_single_thread(void *args)
{
	(void) args;

	for (size_t i = 0; i < TEST_LOOP; i++) {
		test_alias_table();
		test_pipe_table();
		test_cached_table();
	}

	return NULL;
}

/** Runs the alias, pipe and cached-topic table checks, then verifies that no
 * alias or topic queue is left and that each cached topic is still present. */
void
hash_test(void)
{
	dbhash_init_alias_table();
	dbhash_init_pipe_table();
	dbhash_init_cached_table();
	test_check();
	// test_concurrent(test_single_thread);
	test_single_thread(NULL);

	for (size_t i = 0; i < TABLE_SZ; i++) {
		char *r =
		    dbhash_find_atpair(table1[i].pipe, table1[i].key);
		NUTS_TRUE(!r);
		r = dbhash_find_atpair(table2[i].pipe, table2[i].key);
		NUTS_TRUE(!r);
	}

	for (size_t j = 0; j < TABLE_SZ; j++) {
		topic_queue *tq = dbhash_get_topic_queue(table1[j].key);
		NUTS_TRUE(NULL == tq);
		tq = dbhash_get_cached_topic(table1[j].key);
		dbhash_del_cached_topic_all(table1[j].key);
		NUTS_TRUE(NULL != tq);
	}

	dbhash_destroy_alias_table();
	dbhash_destroy_pipe_table();
	dbhash_destroy_cached_table();

	return;
}

#ifdef TEST_SUBSCRIPTION_ALLOC
// Limit failure injection to the test thread, during the subscription call.
static __thread unsigned fail_at;
static __thread size_t   fail_size;
extern void *__real_nni_alloc(size_t);
extern void *__real_nni_zalloc(size_t);
extern char *__real_nni_strdup(const char *);
extern void *__real_realloc(void *, size_t);

static bool
fail_allocation(void)
{
	return fail_at != 0 && --fail_at == 0;
}

void *
__wrap_nni_alloc(size_t size)
{
	if (fail_size != 0 && size == fail_size) {
		fail_size = 0;
		return NULL;
	}
	return fail_allocation() ? NULL : __real_nni_alloc(size);
}

void *
__wrap_nni_zalloc(size_t size)
{
	return fail_allocation() ? NULL : __real_nni_zalloc(size);
}

char *
__wrap_nni_strdup(const char *s)
{
	return fail_allocation() ? NULL : __real_nni_strdup(s);
}

void *
__wrap_realloc(void *ptr, size_t size)
{
	return fail_allocation() ? NULL : __real_realloc(ptr, size);
}

static void
test_subscription_rollback(void)
{
	char    topic[] = "a/b/c/d/e/f/g/h/i";
	bool    existed;
	dbtree *db;
	dbhash_init_pipe_table();
	dbtree_create(&db);

	// Nine levels force the path allocation after the first queue entry.
	fail_size = 10 * sizeof(char *) + sizeof(topic);
	int rv = dbhash_subscribe(db, 42, NULL, topic, 1, &existed);
	NUTS_ASSERT(fail_size == 0);
	NUTS_TRUE(rv == NNG_ENOMEM && !dbhash_check_id(42));
	NUTS_NULL(dbtree_find_clients(db, topic));

	// Keep a sibling and force failures at successive allocations, including
	// the final link into the existing parent. A retry must install the route.
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "a/keep", 0, &existed));
	// An existing leaf can also fail while growing its client list.
	fail_at = 1;
	rv = dbtree_insert_client_checked(db, "a/keep", 43);
	fail_at = 0;
	NUTS_TRUE(rv == NNG_ENOMEM);
	uint32_t *original = dbtree_find_clients(db, "a/keep");
	NUTS_TRUE(cvector_size(original) == 1 && original[0] == 42);
	cvector_free(original);

	for (unsigned i = 1; i <= 100; i++) {
		fail_at = i;
		rv = dbhash_subscribe(db, 42, NULL, topic, 1, &existed);
		fail_at = 0;
		NUTS_TRUE(!existed);
		if (rv == 0) {
			break;
		}
		NUTS_TRUE(rv == NNG_ENOMEM);
		NUTS_TRUE(!dbhash_check_topic(42, topic));
		NUTS_NULL(dbtree_find_clients(db, topic));
		uint32_t *keep = dbtree_find_clients(db, "a/keep");
		NUTS_TRUE(cvector_size(keep) == 1 && keep[0] == 42);
		cvector_free(keep);
	}
	NUTS_PASS(rv);
	NUTS_TRUE(dbhash_check_topic(42, topic));
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, topic, 2, &existed));
	NUTS_TRUE(existed);
	uint32_t *ids = dbtree_find_clients(db, topic);
	NUTS_TRUE(cvector_size(ids) == 1 && ids[0] == 42);
	cvector_free(ids);
	dbhash_retire_subscriptions(db, 42, NULL);
	dbtree_destory(db);
	dbhash_destroy_pipe_table();
}
#endif

static bool
revoke_filter(uint32_t id, char *topic, void *arg)
{
	if (strcmp(topic, "sensor/1") != 0) {
		return false;
	}
	dbtree_delete_client(arg, topic, id);
	return true;
}

static void
test_subscription_refresh(void)
{
	dbtree *db;
	bool    existed;
	char    topic[32];

	dbhash_init_pipe_table();
	dbhash_init_cached_table();
	dbtree_create(&db);
	for (int pass = 0; pass < 3; pass++) {
		for (int i = 0; i < 64; i++) {
			snprintf(topic, sizeof(topic), "sensor/%d", i);
			NUTS_PASS(dbhash_subscribe(db, 42, NULL, topic,
			    (uint8_t) pass, &existed));
			NUTS_TRUE(existed == (pass != 0));
		}
	}
	topic_queue *copy = dbhash_copy_topic_queue(42);
	int count = 0;
	for (topic_queue *q = copy; q != NULL; q = q->next) {
		NUTS_TRUE(q->qos == 2);
		count++;
	}
	NUTS_TRUE(count == 64);
	topic_queue_release(copy);

#ifdef TEST_SUBSCRIPTION_ALLOC
	// A failed insertion must also remove borrowed keys from a warm index.
	char deep[] = "a/b/c/d/e/f/g/h/i";
	fail_size = 10 * sizeof(char *) + sizeof(deep);
	int rv = dbhash_subscribe(db, 42, NULL, deep, 1, &existed);
	NUTS_ASSERT(fail_size == 0);
	NUTS_TRUE(rv == NNG_ENOMEM && !dbhash_check_topic(42, deep));
	NUTS_NULL(dbtree_find_clients(db, deep));
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, deep, 1, &existed));
	NUTS_TRUE(!existed);
	uint32_t *ids = dbtree_find_clients(db, deep);
	NUTS_TRUE(cvector_size(ids) == 1 && ids[0] == 42);
	cvector_free(ids);
	// Rebuild the index before revocation.
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "sensor/1", 1, &existed));
	NUTS_TRUE(existed);
#endif

	// ACL revocation and explicit removal both invalidate borrowed keys.
	dbhash_del_topic_if(revoke_filter, db);
	NUTS_TRUE(!dbhash_check_topic(42, "sensor/1"));
	NUTS_NULL(dbtree_find_clients(db, "sensor/1"));
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "sensor/2", 1, &existed));
	NUTS_TRUE(existed);
	NUTS_PASS(dbhash_unsubscribe(db, 42, NULL, "sensor/2"));
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "sensor/2", 0, &existed));
	NUTS_TRUE(!existed);
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "sensor/3", 1, &existed));
	NUTS_TRUE(existed);
	dbhash_cache_topic_all(42, 7);
	NUTS_TRUE(!dbhash_check_id(42));
	dbhash_restore_topic_all(7, 42);
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "sensor/3", 0, &existed));
	NUTS_TRUE(existed);
	NUTS_PASS(dbhash_subscribe(db, 42, NULL, "sensor/1", 1, &existed));
	NUTS_TRUE(!existed && dbhash_check_topic(42, "sensor/1"));
	dbhash_retire_subscriptions(db, 42, NULL);
	NUTS_TRUE(!dbhash_check_id(42));
	NUTS_NULL(dbtree_find_clients(db, "sensor/2"));
	dbtree_destory(db);
	dbhash_destroy_cached_table();
	dbhash_destroy_pipe_table();
}

NUTS_TESTS = {
	{ "dbhash_test", hash_test },
#ifdef TEST_SUBSCRIPTION_ALLOC
	{ "subscription rollback", test_subscription_rollback },
#endif
	{ "subscription refresh", test_subscription_refresh },
	{ NULL, NULL },
};
