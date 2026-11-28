/* MIT license; see COPYING. Regression coverage for json-c backports. */
#include "config.h"
#ifndef _AIX
#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "../json.h"
#include "../printbuf.h"

#define CHECK(x) do { if (!(x)) { \
	fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); \
} } while (0)

/* Inject failures only into printbuf growth, not object construction. */
static int realloc_count;
static int fail_at;
static void *test_realloc(void *ptr, size_t size)
{
	if (++realloc_count == fail_at)
		return NULL;
	return realloc(ptr, size);
}
static int malloc_count;
static int malloc_fail_at;
static void *test_malloc(size_t size)
{
	if (++malloc_count == malloc_fail_at)
		return NULL;
	return malloc(size);
}
#define malloc test_malloc
#define realloc test_realloc
#include "../printbuf.c"
#undef realloc
#undef malloc

static struct fjson_object *document(void)
{
	char key[300], value[1500];
	memset(key, 'k', sizeof(key)-1); key[sizeof(key)-1] = '\0';
	memset(value, '\n', sizeof(value)-1); value[sizeof(value)-1] = '\0';
	struct fjson_object *obj = fjson_object_new_object();
	struct fjson_object *arr = fjson_object_new_array();
	CHECK(obj && arr);
	fjson_object_object_add(obj, key, arr);
	CHECK(fjson_object_array_add(arr, fjson_object_new_string(value)) == 0);
	CHECK(fjson_object_array_add(arr, fjson_object_new_double(123.25)) == 0);
	CHECK(fjson_object_array_add(arr, fjson_object_new_int(123)) == 0);
	return obj;
}

static void test_serialization(void)
{
	for (int pretty = 0; pretty <= 1; ++pretty) {
		int flags = pretty ? FJSON_TO_STRING_PRETTY : FJSON_TO_STRING_PLAIN;
		struct fjson_object *obj = document();
		realloc_count = 0; fail_at = 0;
		const char *str = fjson_object_to_json_string_ext(obj, flags);
		CHECK(str != NULL);
		char *expected = strdup(str);
		CHECK(expected != NULL);
		int grows = realloc_count;
		CHECK(grows > 1);
		fjson_object_put(obj);
		for (int n = 1; n <= grows; ++n) {
			obj = document();
			realloc_count = 0; fail_at = n;
			CHECK(fjson_object_to_json_string_ext(obj, flags) == NULL);
			fail_at = 0;
			str = fjson_object_to_json_string_ext(obj, flags);
			CHECK(str != NULL && strcmp(str, expected) == 0);
			fjson_object_put(obj);
		}
		free(expected);
	}
	/* Every void append path must preserve failure, even after smaller writes. */
	for (int mode = 0; mode < 4; ++mode) {
		struct printbuf *pb = printbuf_new();
		CHECK(pb != NULL);
		realloc_count = 0; fail_at = 1;
		if (mode == 0) {
			char data[80];
			memset(data, 'x', sizeof(data));
			printbuf_memappend_no_nul(pb, data, sizeof(data));
		} else if (mode == 1) {
			pb->bpos = pb->size;
			printbuf_memappend_char(pb, 'x');
		} else if (mode == 2) {
			pb->bpos = pb->size;
			printbuf_terminate_string(pb);
		} else {
			CHECK(printbuf_memset(pb, -1, ' ', 80) == -1);
		}
		CHECK(pb->error);
		int position = pb->bpos;
		printbuf_memappend_fast(pb, "small", 5);
		printbuf_memappend_char(pb, '!');
		CHECK(pb->bpos == position);
		fail_at = 0;
		printbuf_reset(pb);
		CHECK(!pb->error && printbuf_memappend(pb, "ok", 2) == 2);
		CHECK(strcmp(pb->buf, "ok") == 0);
		CHECK(printbuf_memappend(pb, "", INT_MAX) == -1 && pb->error);
		printbuf_free(pb);
	}
}


static struct fjson_object *parse_input(struct fjson_tokener *tok,
                                      const char *input, int chunked)
{
	struct fjson_object *obj = NULL;
	if (!chunked)
		return fjson_tokener_parse_ex(tok, input, -1);
	for (size_t i = 0; i <= strlen(input); ++i) {
		obj = fjson_tokener_parse_ex(tok, input + i, 1);
		if (fjson_tokener_get_error(tok) != fjson_tokener_continue)
			break;
	}
	return obj;
}

static void test_parser_buffer_failure(void)
{
	char text[200], input[500];
	memset(text, 'x', sizeof(text) - 1);
	text[sizeof(text) - 1] = '\0';
	for (int key = 0; key <= 1; ++key) {
		snprintf(input, sizeof(input), key ? "{\"%s\\n%s\":1}" : "[\"%s\\n%s\"]", text, text);
		for (int chunked = 0; chunked <= 1; ++chunked) {
			struct fjson_tokener *tok = fjson_tokener_new();
			CHECK(tok != NULL);
			realloc_count = 0; fail_at = 0;
			struct fjson_object *obj = parse_input(tok, input, chunked);
			CHECK(obj != NULL && fjson_tokener_get_error(tok) == fjson_tokener_success);
			int grows = realloc_count;
			CHECK(grows > 0);
			char *expected = strdup(fjson_object_to_json_string(obj));
			CHECK(expected != NULL);
			fjson_object_put(obj);
			fjson_tokener_free(tok);
			for (int n = 1; n <= grows; ++n) {
				tok = fjson_tokener_new();
				CHECK(tok != NULL);
				realloc_count = 0; fail_at = n;
				obj = parse_input(tok, input, chunked);
				CHECK(obj == NULL);
				CHECK(fjson_tokener_get_error(tok) == fjson_tokener_error_size);
				fail_at = 0;
				fjson_tokener_reset(tok);
				obj = parse_input(tok, input, chunked);
				CHECK(obj != NULL && fjson_tokener_get_error(tok) == fjson_tokener_success);
				CHECK(strcmp(fjson_object_to_json_string(obj), expected) == 0);
				fjson_object_put(obj);
				fjson_tokener_free(tok);
			}
			free(expected);
		}
	}
}

static void test_parser_allocation_failure(void)
{
	for (int n = 1; n <= 2; ++n) {
		malloc_count = 0; malloc_fail_at = n;
		CHECK(fjson_tokener_new() == NULL);
		malloc_count = 0;
		enum fjson_tokener_error error = fjson_tokener_success;
		CHECK(fjson_tokener_parse_verbose("{}", &error) == NULL);
		CHECK(error == fjson_tokener_error_size);
	}
	malloc_fail_at = 0;
	struct fjson_object *obj = fjson_tokener_parse("{}");
	CHECK(obj != NULL);
	fjson_object_put(obj);
}

int main(void)
{
	test_parser_allocation_failure();
	test_serialization();
	test_parser_buffer_failure();
	return 0;
}
