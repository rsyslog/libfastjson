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

static void test_strict(void)
{
	const char *inputs[] = {"{'a':1}", "{\"a\":1,'b':2}", "{\"a\":{'b':2}}"};
	for (size_t i = 0; i < sizeof(inputs)/sizeof(inputs[0]); ++i) {
		for (int strict = 0; strict <= 1; ++strict) {
			for (int chunked = 0; chunked <= 1; ++chunked) {
				struct fjson_tokener *tok = fjson_tokener_new();
				struct fjson_object *obj = NULL;
				CHECK(tok != NULL);
				fjson_tokener_set_flags(tok, strict ? FJSON_TOKENER_STRICT : 0);
				if (chunked) {
					for (size_t j = 0; j <= strlen(inputs[i]); ++j) {
						obj = fjson_tokener_parse_ex(tok, inputs[i] + j, 1);
						if (fjson_tokener_get_error(tok) != fjson_tokener_continue)
							break;
					}
				} else {
					obj = fjson_tokener_parse_ex(tok, inputs[i], -1);
				}
				CHECK(fjson_tokener_get_error(tok) == (strict ?
					fjson_tokener_error_parse_object_key_name : fjson_tokener_success));
				fjson_object_put(obj);
				fjson_tokener_free(tok);
			}
		}
	}
	struct fjson_tokener *tok = fjson_tokener_new();
	fjson_tokener_set_flags(tok, FJSON_TOKENER_STRICT);
	struct fjson_object *obj = fjson_tokener_parse_ex(tok, "{\"a\":1,\"b\":2}", -1);
	CHECK(obj != NULL && fjson_tokener_get_error(tok) == fjson_tokener_success);
	fjson_object_put(obj);
	fjson_tokener_free(tok);
}

int main(void)
{
	test_strict();
	return 0;
}
