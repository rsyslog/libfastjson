/* JSON serialization to user-supplied write callbacks.
 *
 * This module implements the fjson_object_dump*(), fjson_object_size*()
 * and fjson_object_write*() APIs. Its output is byte-for-byte identical
 * to fjson_object_to_json_string_ext() for the same flags, but it does
 * not need to build the whole string in memory first.
 *
 * Design notes:
 * - Output is collected in a caller- or stack-supplied buffer and handed
 *   to the write callback in as few calls as possible. Data that does
 *   not fit into the buffer is passed through without an extra copy.
 * - The object tree is walked iteratively with an explicit stack, so
 *   deeply nested objects cannot exhaust the C call stack.
 * - Size calculation runs the same walker in counting mode; no bytes
 *   are copied in that case.
 * - Once the callback accepts fewer bytes than offered, output stops.
 *   The return value then is the number of bytes the callback accepted,
 *   which always is a prefix of the full JSON text. Callers can detect
 *   truncation by comparing it with fjson_object_size_ext().
 *
 * Copyright (c) 2026 Rainer Gerhards and Adiscon GmbH.
 *
 * This library is free software; you can redistribute it and/or modify
 * it under the terms of the MIT license. See COPYING for details.
 */
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>

#include "json_object.h"
#include "json_object_private.h"
#include "json_object_iterator.h"
#include "arraylist.h"

/* size of the stack buffer used by the non-"buffered" dump functions */
#define FJ_PRINT_DEFAULT_BUFSIZE 1024
/* container nesting handled without heap allocation */
#define FJ_PRINT_INLINE_DEPTH 32

/* ---------------------------------------------------------------------
 * output sink
 * ------------------------------------------------------------------ */

struct fj_sink {
	fjson_write_fn *func;	/* NULL: count only */
	void *ptr;
	char *buf;		/* may be NULL if cap == 0 */
	size_t cap;
	size_t used;
	size_t total;		/* bytes accepted by func (or counted) */
	int stopped;		/* short write or internal error */
};

static void
sink_deliver(struct fj_sink *const s, const char *const data, const size_t len)
{
	size_t accepted;

	if (len == 0 || s->stopped)
		return;
	accepted = s->func(s->ptr, data, len);
	if (accepted >= len) {
		s->total += len;
	} else {
		s->total += accepted;
		s->stopped = 1;
	}
}

static void
sink_flush(struct fj_sink *const s)
{
	if (s->used > 0) {
		const size_t n = s->used;
		s->used = 0;
		sink_deliver(s, s->buf, n);
	}
}

static void
sink_put(struct fj_sink *const s, const char *const data, const size_t len)
{
	if (s->stopped)
		return;
	if (s->func == NULL) {
		s->total += len;
		return;
	}
	if (len <= s->cap - s->used) {
		memcpy(s->buf + s->used, data, len);
		s->used += len;
		return;
	}
	sink_flush(s);
	if (len < s->cap) {
		memcpy(s->buf, data, len);
		s->used = len;
	} else {
		sink_deliver(s, data, len);
	}
}

static inline void
sink_putc(struct fj_sink *const s, const char c)
{
	if (s->func != NULL && !s->stopped && s->used < s->cap) {
		s->buf[s->used++] = c;
	} else {
		sink_put(s, &c, 1);
	}
}

#define SINK_PUTS(s, lit) sink_put((s), (lit), sizeof(lit) - 1)

/* ---------------------------------------------------------------------
 * scalar formatting
 * ------------------------------------------------------------------ */

/* 1 for every byte that must not appear verbatim inside a JSON string.
 * Matches the escaping done by fjson_object_to_json_string_ext(),
 * which also escapes the forward slash. */
static const unsigned char esc_class[256] = {
	['\0'] = 1, [0x01] = 1, [0x02] = 1, [0x03] = 1, [0x04] = 1, [0x05] = 1,
	[0x06] = 1, [0x07] = 1, [0x08] = 1, [0x09] = 1, [0x0a] = 1, [0x0b] = 1,
	[0x0c] = 1, [0x0d] = 1, [0x0e] = 1, [0x0f] = 1, [0x10] = 1, [0x11] = 1,
	[0x12] = 1, [0x13] = 1, [0x14] = 1, [0x15] = 1, [0x16] = 1, [0x17] = 1,
	[0x18] = 1, [0x19] = 1, [0x1a] = 1, [0x1b] = 1, [0x1c] = 1, [0x1d] = 1,
	[0x1e] = 1, [0x1f] = 1, ['"'] = 1, ['\\'] = 1, ['/'] = 1
};

/* Emit the escaped form of a string. Like the string serializer in
 * json_object.c, output ends at the first NUL byte; len bounds the
 * scan so that a missing terminator cannot cause an overread. */
static void
put_escaped(struct fj_sink *const s, const char *const str, const size_t len)
{
	static const char hex[] = "0123456789abcdef";
	const unsigned char *p = (const unsigned char *)str;
	const unsigned char *const end = p + len;
	const unsigned char *run = p;

	while (p < end) {
		const unsigned char c = *p;
		if (!esc_class[c]) {
			++p;
			continue;
		}
		if (p != run)
			sink_put(s, (const char *)run, (size_t)(p - run));
		if (c == '\0')
			return;
		switch (c) {
		case '"':  SINK_PUTS(s, "\\\""); break;
		case '\\': SINK_PUTS(s, "\\\\"); break;
		case '/':  SINK_PUTS(s, "\\/"); break;
		case '\b': SINK_PUTS(s, "\\b"); break;
		case '\f': SINK_PUTS(s, "\\f"); break;
		case '\n': SINK_PUTS(s, "\\n"); break;
		case '\r': SINK_PUTS(s, "\\r"); break;
		case '\t': SINK_PUTS(s, "\\t"); break;
		default: {
			char u[6] = { '\\', 'u', '0', '0', hex[c >> 4], hex[c & 0x0f] };
			sink_put(s, u, sizeof(u));
			break;
		}
		}
		run = ++p;
	}
	if (p != run)
		sink_put(s, (const char *)run, (size_t)(p - run));
}

static void
put_string(struct fj_sink *const s, struct fjson_object *const jso)
{
	const int len = jso->o.c_string.len;
	const char *const str = (len < LEN_DIRECT_STRING_DATA) ?
		jso->o.c_string.str.data : jso->o.c_string.str.ptr;

	sink_putc(s, '"');
	if (len > 0 && str != NULL)
		put_escaped(s, str, (size_t)len);
	sink_putc(s, '"');
}

static void
put_int(struct fj_sink *const s, const int64_t v)
{
	char digits[24];
	char *p = digits + sizeof(digits);
	/* negate in unsigned arithmetic: well-defined for INT64_MIN */
	uint64_t u = (v < 0) ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;

	do {
		*--p = (char)('0' + (u % 10));
		u /= 10;
	} while (u != 0);
	if (v < 0)
		*--p = '-';
	sink_put(s, p, (size_t)(digits + sizeof(digits) - p));
}

/* Must produce exactly what fjson_object_double_to_json_string() does. */
static void
put_double(struct fj_sink *const s, struct fjson_object *const jso, const int flags)
{
	const double d = jso->o.c_double.value;
	char buf[128];
	char *dot;
	int len;

	if (jso->o.c_double.source != NULL) {
		sink_put(s, jso->o.c_double.source, strlen(jso->o.c_double.source));
		return;
	}
	if (isnan(d)) {
		SINK_PUTS(s, "NaN");
		return;
	}
	if (isinf(d)) {
		if (d > 0)
			SINK_PUTS(s, "Infinity");
		else
			SINK_PUTS(s, "-Infinity");
		return;
	}

	{
		double ipart;
		len = snprintf(buf, sizeof(buf),
			(modf(d, &ipart) == 0) ? "%.17g.0" : "%.17g", d);
	}
	if (len < 0)
		return;
	if ((size_t)len >= sizeof(buf))
		len = (int)sizeof(buf) - 1;

	/* some locales use a decimal comma; JSON requires a dot */
	dot = memchr(buf, ',', (size_t)len);
	if (dot != NULL)
		*dot = '.';
	else
		dot = memchr(buf, '.', (size_t)len);

	if (dot != NULL && (flags & FJSON_TO_STRING_NOZERO)) {
		/* drop trailing zeros, but keep at least one digit after
		 * the dot */
		char *last = dot + 1;
		char *q;
		for (q = dot + 1; q < buf + len; ++q) {
			if (*q != '0')
				last = q;
		}
		len = (int)(last + 1 - buf);
	}
	sink_put(s, buf, (size_t)len);
}

/* ---------------------------------------------------------------------
 * layout helpers
 * ------------------------------------------------------------------ */

static void
put_indent(struct fj_sink *const s, const int level, const int flags)
{
	static const char spaces[] = "                                ";
	static const char tabs[] = "\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t\t";
	const char *fill;
	size_t chunk;
	size_t n;

	if (!(flags & FJSON_TO_STRING_PRETTY) || level <= 0)
		return;
	if (flags & FJSON_TO_STRING_PRETTY_TAB) {
		fill = tabs;
		chunk = sizeof(tabs) - 1;
		n = (size_t)level;
	} else {
		fill = spaces;
		chunk = sizeof(spaces) - 1;
		n = (size_t)level * 2;
	}
	while (n > 0 && !s->stopped) {
		const size_t k = (n < chunk) ? n : chunk;
		sink_put(s, fill, k);
		n -= k;
	}
}

/* ---------------------------------------------------------------------
 * tree walker
 * ------------------------------------------------------------------ */

struct fj_frame {
	struct fjson_object *jso;
	int is_object;
	int had_children;
	union {
		struct {
			struct fjson_object_iterator it;
			struct fjson_object_iterator end;
		} obj;
		int idx;
	} pos;
};

struct fj_stack {
	struct fj_frame *frames;
	size_t depth;
	size_t cap;
	struct fj_frame inline_frames[FJ_PRINT_INLINE_DEPTH];
};

static struct fj_frame *
stack_push(struct fj_stack *const st)
{
	if (st->depth == st->cap) {
		const size_t ncap = st->cap * 2;
		struct fj_frame *nf;

		if (ncap <= st->cap || ncap > SIZE_MAX / sizeof(*nf))
			return NULL;
		if (st->frames == st->inline_frames) {
			nf = malloc(ncap * sizeof(*nf));
			if (nf != NULL)
				memcpy(nf, st->frames, st->depth * sizeof(*nf));
		} else {
			nf = realloc(st->frames, ncap * sizeof(*nf));
		}
		if (nf == NULL)
			return NULL;
		st->frames = nf;
		st->cap = ncap;
	}
	return &st->frames[st->depth++];
}

/* Opens a container: writes its opening bracket and pushes a frame.
 * Returns 0 on success, -1 if the frame could not be allocated. */
static int
open_container(struct fj_sink *const s, struct fj_stack *const st,
	struct fjson_object *const jso, const int flags)
{
	struct fj_frame *const f = stack_push(st);

	if (f == NULL)
		return -1;
	f->jso = jso;
	f->had_children = 0;
	if (jso->o_type == fjson_type_object) {
		f->is_object = 1;
		f->pos.obj.it = fjson_object_iter_begin(jso);
		f->pos.obj.end = fjson_object_iter_end(jso);
		sink_putc(s, '{');
	} else {
		f->is_object = 0;
		f->pos.idx = 0;
		sink_putc(s, '[');
	}
	if (flags & FJSON_TO_STRING_PRETTY)
		sink_putc(s, '\n');
	return 0;
}

/* Writes a value. Containers are opened and left on the stack for the
 * main loop; returns -1 on allocation failure. */
static int
put_value(struct fj_sink *const s, struct fj_stack *const st,
	struct fjson_object *const jso, const int flags)
{
	if (jso == NULL) {
		SINK_PUTS(s, "null");
		return 0;
	}
	switch (jso->o_type) {
	case fjson_type_null:
		SINK_PUTS(s, "null");
		break;
	case fjson_type_boolean:
		if (jso->o.c_boolean)
			SINK_PUTS(s, "true");
		else
			SINK_PUTS(s, "false");
		break;
	case fjson_type_int:
		put_int(s, jso->o.c_int64);
		break;
	case fjson_type_double:
		put_double(s, jso, flags);
		break;
	case fjson_type_string:
		put_string(s, jso);
		break;
	case fjson_type_object:
	case fjson_type_array:
		return open_container(s, st, jso, flags);
	default:
		SINK_PUTS(s, "null");
		break;
	}
	return 0;
}

static void
serialize(struct fj_sink *const s, struct fjson_object *const root, const int flags)
{
	struct fj_stack st;

	st.frames = st.inline_frames;
	st.depth = 0;
	st.cap = FJ_PRINT_INLINE_DEPTH;

	if (put_value(s, &st, root, flags) != 0)
		s->stopped = 1;

	while (st.depth > 0 && !s->stopped) {
		struct fj_frame *const f = &st.frames[st.depth - 1];
		/* level of the container; its children are one deeper */
		const int level = (int)st.depth - 1;
		struct fjson_object *child = NULL;
		const char *key = NULL;
		int have_child = 0;

		if (f->is_object) {
			if (!fjson_object_iter_equal(&f->pos.obj.it, &f->pos.obj.end)) {
				key = fjson_object_iter_peek_name(&f->pos.obj.it);
				child = fjson_object_iter_peek_value(&f->pos.obj.it);
				fjson_object_iter_next(&f->pos.obj.it);
				have_child = 1;
			}
		} else {
			const struct array_list *const arr = f->jso->o.c_array;
			if (arr != NULL && f->pos.idx < arr->length) {
				child = (struct fjson_object *)arr->array[f->pos.idx++];
				have_child = 1;
			}
		}

		if (!have_child) {
			const int is_object = f->is_object;
			if (flags & FJSON_TO_STRING_PRETTY) {
				if (f->had_children)
					sink_putc(s, '\n');
				put_indent(s, level, flags);
			}
			if (flags & FJSON_TO_STRING_SPACED)
				sink_putc(s, ' ');
			sink_putc(s, is_object ? '}' : ']');
			--st.depth;
			continue;
		}

		if (f->had_children) {
			sink_putc(s, ',');
			if (flags & FJSON_TO_STRING_PRETTY)
				sink_putc(s, '\n');
		}
		f->had_children = 1;
		if (flags & FJSON_TO_STRING_SPACED)
			sink_putc(s, ' ');
		put_indent(s, level + 1, flags);
		if (f->is_object) {
			sink_putc(s, '"');
			if (key != NULL)
				put_escaped(s, key, strlen(key));
			if (flags & FJSON_TO_STRING_SPACED)
				SINK_PUTS(s, "\": ");
			else
				SINK_PUTS(s, "\":");
		}
		/* note: f may be invalidated by a push inside put_value */
		if (put_value(s, &st, child, flags) != 0)
			s->stopped = 1;
	}

	if (st.frames != st.inline_frames)
		free(st.frames);
}

/* ---------------------------------------------------------------------
 * public API
 * ------------------------------------------------------------------ */

size_t
fjson_object_dump_buffered(struct fjson_object *const obj, const int flags,
	char *const temp, const size_t size, fjson_write_fn *const func, void *const ptr)
{
	struct fj_sink s;

	if (func == NULL)
		return 0;
	s.func = func;
	s.ptr = ptr;
	s.buf = (temp != NULL) ? temp : NULL;
	s.cap = (temp != NULL) ? size : 0;
	s.used = 0;
	s.total = 0;
	s.stopped = 0;

	serialize(&s, obj, flags);
	sink_flush(&s);
	return s.total;
}

size_t
fjson_object_dump_ext(struct fjson_object *const obj, const int flags,
	fjson_write_fn *const func, void *const ptr)
{
	char buf[FJ_PRINT_DEFAULT_BUFSIZE];
	return fjson_object_dump_buffered(obj, flags, buf, sizeof(buf), func, ptr);
}

size_t
fjson_object_dump(struct fjson_object *const obj, fjson_write_fn *const func, void *const ptr)
{
	return fjson_object_dump_ext(obj, FJSON_TO_STRING_SPACED, func, ptr);
}

size_t
fjson_object_size_ext(struct fjson_object *const obj, const int flags)
{
	struct fj_sink s;

	s.func = NULL;
	s.ptr = NULL;
	s.buf = NULL;
	s.cap = 0;
	s.used = 0;
	s.total = 0;
	s.stopped = 0;
	serialize(&s, obj, flags);
	return s.total;
}

size_t
fjson_object_size(struct fjson_object *const obj)
{
	return fjson_object_size_ext(obj, FJSON_TO_STRING_SPACED);
}

static size_t
file_write_cb(void *const ptr, const char *const data, const size_t len)
{
	return fwrite(data, 1, len, (FILE *)ptr);
}

size_t
fjson_object_write_ext(struct fjson_object *const obj, const int flags, FILE *const fp)
{
	if (fp == NULL)
		return 0;
	return fjson_object_dump_ext(obj, flags, file_write_cb, fp);
}

size_t
fjson_object_write(struct fjson_object *const obj, FILE *const fp)
{
	return fjson_object_write_ext(obj, FJSON_TO_STRING_SPACED, fp);
}
