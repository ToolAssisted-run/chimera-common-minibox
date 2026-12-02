/* waterbox_functions.h - miniBox guest kit: Lua functions of a core's own.
 *
 * A core may offer Chimera's Lua scripts functions of its own (Chimera issue
 * 711, user-decided 2026-12-02): its package declares them under
 * "luaFunctions" in waterbox.config (their names, the types of their
 * arguments and of what they return, and a help text for each), and scripts
 * call them as core.<name>(...). Chimera knows nothing of what any of them
 * does. It checks every call against the declaration, writes it into the
 * core's memory and calls the core; the core answers with values. This kit
 * is that answer: it is the core's FunctionRequestBuffer and FunctionRequest,
 * and a core adds its functions with wbx_functions_add.
 *
 * Use: in ONE C or C++ file of the core,
 *     #define WBX_FUNCTIONS_IMPLEMENTATION
 *     #include <waterbox_functions.h>
 * then, in Init, wbx_functions_add("read_virtual", read_virtual) for each.
 *
 * A function is called between frames, on the guest's main stack, never
 * part way through a frame. It reads its arguments with wbx_fn_int and the
 * others, writes what it returns with wbx_fn_put_int and the others, in the
 * order its declaration lists them, and returns 0; or it refuses with
 * wbx_fn_refuse(call, "<key of the package's tables>") and returns -1. A
 * function declared as one that does not change the machine ("writes":
 * false) must leave the machine exactly as it was: a savestate taken before
 * and after it is the same, byte for byte. So it keeps nothing in the
 * machine's memory - no allocation on its heap, no cache flushed into it -
 * and its answer depends on the machine and its arguments alone. Everything
 * this kit keeps is invisible memory, in no savestate.
 *
 * The request and the answer, little-endian (format 1):
 *   request  u8 format (1), u16 name length, the name, u8 argument count,
 *            the values
 *   answer   u32 its whole length, u8 status, u8 value count, the values
 *   a value  u8 type, then: nothing (nil); 8 bytes, a whole number (int) or a
 *            double (number); 1 byte, 0 or 1 (bool); u32 length and the
 *            bytes (text, bytes)
 *   status   0 the values the function returned; 1 refused, one text value:
 *            a key of the package's tables, its arguments after 0x1F bytes;
 *            2 a request the kit could not read (a format it does not know);
 *            3 no such function; 4 the answer did not fit the kit's buffer
 */
#ifndef WATERBOX_FUNCTIONS_H
#define WATERBOX_FUNCTIONS_H

#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* the types of values, as they are written */
enum
{
	WBX_FN_NIL = 0,
	WBX_FN_INT = 1,
	WBX_FN_NUMBER = 2,
	WBX_FN_BOOL = 3,
	WBX_FN_TEXT = 4,
	WBX_FN_BYTES = 5
};

/* the answer statuses */
enum
{
	WBX_FN_ANSWERED = 0,
	WBX_FN_REFUSED = 1,
	WBX_FN_UNREADABLE = 2,
	WBX_FN_NO_SUCH_FUNCTION = 3,
	WBX_FN_TOO_LARGE = 4
};

#define WBX_FN_FORMAT 1
#define WBX_FN_MAX_VALUES 16
#define WBX_FN_MAX_NAME 64

/* A call being answered */
typedef struct wbx_fn_call
{
	int count;                          /* the arguments given */
	uint8_t type[WBX_FN_MAX_VALUES];    /* each one's WBX_FN_ type */
	const uint8_t *at[WBX_FN_MAX_VALUES]; /* where its data starts */
	uint32_t len[WBX_FN_MAX_VALUES];    /* a text's or bytes' length */
	uint8_t *out;                       /* the answer being written */
	uint32_t used, cap;
	int values, full;
	const char *refusal;
} wbx_fn_call;

typedef int (*wbx_function)(wbx_fn_call *call);

/* adds a function (up to 64), by its declared name */
void wbx_functions_add(const char *name, wbx_function fn);

/* the arguments: how many were given (an optional one left out at the end
 * is not counted), each one's type, and its value. A wrong type or a number
 * past the count reads as 0, empty or null. A text or bytes is not ended by
 * a zero byte: its length is in *len. */
int wbx_fn_count(const wbx_fn_call *c);
int wbx_fn_type(const wbx_fn_call *c, int i);
int64_t wbx_fn_int(const wbx_fn_call *c, int i);
double wbx_fn_number(const wbx_fn_call *c, int i);
int wbx_fn_bool(const wbx_fn_call *c, int i);
const uint8_t *wbx_fn_data(const wbx_fn_call *c, int i, uint32_t *len);

/* what it returns, in the declared order */
void wbx_fn_put_nil(wbx_fn_call *c);
void wbx_fn_put_int(wbx_fn_call *c, int64_t v);
void wbx_fn_put_number(wbx_fn_call *c, double v);
void wbx_fn_put_bool(wbx_fn_call *c, int v);
void wbx_fn_put_text(wbx_fn_call *c, const char *text);
void wbx_fn_put_text_n(wbx_fn_call *c, const char *text, uint32_t len);
void wbx_fn_put_bytes(wbx_fn_call *c, const void *data, uint32_t len);
/* room for a bytes value of len bytes, to be filled where it is (a memory
 * read): null when the answer would not fit */
uint8_t *wbx_fn_put_space(wbx_fn_call *c, uint32_t len);
/* refuses the call with a key of the package's tables (its arguments after
 * 0x1F bytes); returns -1, for `return wbx_fn_refuse(c, "...")` */
int wbx_fn_refuse(wbx_fn_call *c, const char *key);

#ifdef __cplusplus
}
#endif

/* ------------------------------------------------------------------------ */
#ifdef WBX_FUNCTIONS_IMPLEMENTATION

#include <emulibc.h>

/* the buffers' sizes; a core that answers more defines bigger ones first */
#ifndef WBX_FUNCTIONS_IN
#define WBX_FUNCTIONS_IN (64 * 1024)
#endif
#ifndef WBX_FUNCTIONS_OUT
#define WBX_FUNCTIONS_OUT (1024 * 1024)
#endif
#define WBX_FN_MAX_FUNCTIONS 64

#ifdef __cplusplus
extern "C" {
#endif

ECL_EXPORT uintptr_t FunctionRequestBuffer(int32_t size);
ECL_EXPORT uintptr_t FunctionRequest(int32_t length);

ECL_INVISIBLE static uint8_t wbx_fn_in[WBX_FUNCTIONS_IN];
ECL_INVISIBLE static uint8_t wbx_fn_out[WBX_FUNCTIONS_OUT];
ECL_INVISIBLE static const char *wbx_fn_names[WBX_FN_MAX_FUNCTIONS];
ECL_INVISIBLE static wbx_function wbx_fn_list[WBX_FN_MAX_FUNCTIONS];
ECL_INVISIBLE static int wbx_fn_total;

void wbx_functions_add(const char *name, wbx_function fn)
{
	for (int i = 0; i < wbx_fn_total; i++)
		if (strcmp(wbx_fn_names[i], name) == 0)
		{
			wbx_fn_list[i] = fn;
			return;
		}
	if (wbx_fn_total < WBX_FN_MAX_FUNCTIONS)
	{
		wbx_fn_names[wbx_fn_total] = name;
		wbx_fn_list[wbx_fn_total++] = fn;
	}
}

static uint32_t wbx_fn_u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t wbx_fn_u64(const uint8_t *p) { return (uint64_t)wbx_fn_u32(p) | (uint64_t)wbx_fn_u32(p + 4) << 32; }
static void wbx_fn_w32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static void wbx_fn_w64(uint8_t *p, uint64_t v) { wbx_fn_w32(p, (uint32_t)v); wbx_fn_w32(p + 4, (uint32_t)(v >> 32)); }

int wbx_fn_count(const wbx_fn_call *c) { return c->count; }
int wbx_fn_type(const wbx_fn_call *c, int i) { return i >= 0 && i < c->count ? (int)c->type[i] : (int)WBX_FN_NIL; }

int64_t wbx_fn_int(const wbx_fn_call *c, int i)
{
	if (wbx_fn_type(c, i) == WBX_FN_INT) return (int64_t)wbx_fn_u64(c->at[i]);
	if (wbx_fn_type(c, i) == WBX_FN_NUMBER) return (int64_t)wbx_fn_number(c, i);
	return 0;
}

double wbx_fn_number(const wbx_fn_call *c, int i)
{
	if (wbx_fn_type(c, i) == WBX_FN_INT) return (double)(int64_t)wbx_fn_u64(c->at[i]);
	if (wbx_fn_type(c, i) != WBX_FN_NUMBER) return 0;
	const uint64_t bits = wbx_fn_u64(c->at[i]);
	double d;
	memcpy(&d, &bits, sizeof d);
	return d;
}

int wbx_fn_bool(const wbx_fn_call *c, int i) { return wbx_fn_type(c, i) == WBX_FN_BOOL ? c->at[i][0] != 0 : 0; }

const uint8_t *wbx_fn_data(const wbx_fn_call *c, int i, uint32_t *len)
{
	const int t = wbx_fn_type(c, i);
	if (t != WBX_FN_TEXT && t != WBX_FN_BYTES)
	{
		if (len) *len = 0;
		return (const uint8_t *)"";
	}
	if (len) *len = c->len[i];
	return c->at[i];
}

/* room for one more value of n bytes: its start, null when it would not fit */
static uint8_t *wbx_fn_room(wbx_fn_call *c, uint32_t n)
{
	if (c->full || c->values >= 255 || n > c->cap - c->used)
	{
		c->full = 1;
		return 0;
	}
	uint8_t *p = c->out + c->used;
	c->used += n;
	c->values++;
	return p;
}

void wbx_fn_put_nil(wbx_fn_call *c)
{
	uint8_t *p = wbx_fn_room(c, 1);
	if (p) p[0] = WBX_FN_NIL;
}

void wbx_fn_put_int(wbx_fn_call *c, int64_t v)
{
	uint8_t *p = wbx_fn_room(c, 9);
	if (!p) return;
	p[0] = WBX_FN_INT;
	wbx_fn_w64(p + 1, (uint64_t)v);
}

void wbx_fn_put_number(wbx_fn_call *c, double v)
{
	uint8_t *p = wbx_fn_room(c, 9);
	if (!p) return;
	uint64_t bits;
	memcpy(&bits, &v, sizeof bits);
	p[0] = WBX_FN_NUMBER;
	wbx_fn_w64(p + 1, bits);
}

void wbx_fn_put_bool(wbx_fn_call *c, int v)
{
	uint8_t *p = wbx_fn_room(c, 2);
	if (!p) return;
	p[0] = WBX_FN_BOOL;
	p[1] = v != 0;
}

static uint8_t *wbx_fn_put_data(wbx_fn_call *c, int type, uint32_t len)
{
	if (len > 0xFFFFFFFFu - 5) { c->full = 1; return 0; }
	uint8_t *p = wbx_fn_room(c, 5 + len);
	if (!p) return 0;
	p[0] = (uint8_t)type;
	wbx_fn_w32(p + 1, len);
	return p + 5;
}

void wbx_fn_put_text_n(wbx_fn_call *c, const char *text, uint32_t len)
{
	uint8_t *p = wbx_fn_put_data(c, WBX_FN_TEXT, len);
	if (p && len) memcpy(p, text, len);
}

void wbx_fn_put_text(wbx_fn_call *c, const char *text) { wbx_fn_put_text_n(c, text, text ? (uint32_t)strlen(text) : 0); }

void wbx_fn_put_bytes(wbx_fn_call *c, const void *data, uint32_t len)
{
	uint8_t *p = wbx_fn_put_data(c, WBX_FN_BYTES, len);
	if (p && len) memcpy(p, data, len);
}

uint8_t *wbx_fn_put_space(wbx_fn_call *c, uint32_t len) { return wbx_fn_put_data(c, WBX_FN_BYTES, len); }

int wbx_fn_refuse(wbx_fn_call *c, const char *key)
{
	c->refusal = key ? key : "";
	return -1;
}

/* the answer: a status and the values written after its header */
static uintptr_t wbx_fn_answer(wbx_fn_call *c, int status)
{
	if (status != WBX_FN_ANSWERED)
	{
		c->used = 6;
		c->values = 0;
		c->full = 0;
		if (status == WBX_FN_REFUSED) wbx_fn_put_text(c, c->refusal);
	}
	wbx_fn_w32(c->out, c->used);
	c->out[4] = (uint8_t)status;
	c->out[5] = (uint8_t)c->values;
	return (uintptr_t)c->out;
}

ECL_EXPORT uintptr_t FunctionRequestBuffer(int32_t size)
{
	return size >= 0 && size <= WBX_FUNCTIONS_IN ? (uintptr_t)wbx_fn_in : 0;
}

ECL_EXPORT uintptr_t FunctionRequest(int32_t length)
{
	wbx_fn_call c;
	memset(&c, 0, sizeof c);
	c.out = wbx_fn_out;
	c.cap = WBX_FUNCTIONS_OUT;
	c.used = 6;
	if (length < 0 || length > WBX_FUNCTIONS_IN) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
	const uint8_t *p = wbx_fn_in, *end = wbx_fn_in + length;
	/* the format, the name, the arguments: all there, nothing after them */
	if (end - p < 3 || p[0] != WBX_FN_FORMAT) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
	const uint32_t nameLen = (uint32_t)p[1] | (uint32_t)p[2] << 8;
	p += 3;
	if (nameLen == 0 || nameLen > WBX_FN_MAX_NAME || (uint32_t)(end - p) < nameLen + 1) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
	char name[WBX_FN_MAX_NAME + 1];
	memcpy(name, p, nameLen);
	name[nameLen] = 0;
	p += nameLen;
	c.count = *p++;
	if (c.count > WBX_FN_MAX_VALUES) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
	for (int i = 0; i < c.count; i++)
	{
		if (p >= end) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
		c.type[i] = *p++;
		c.at[i] = p;
		uint32_t n;
		switch (c.type[i])
		{
		case WBX_FN_NIL: n = 0; break;
		case WBX_FN_INT:
		case WBX_FN_NUMBER: n = 8; break;
		case WBX_FN_BOOL:
			n = 1;
			if (p < end && *p > 1) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
			break;
		case WBX_FN_TEXT:
		case WBX_FN_BYTES:
			if (end - p < 4) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
			c.len[i] = wbx_fn_u32(p);
			p += 4;
			c.at[i] = p;
			n = c.len[i];
			break;
		default: return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
		}
		if ((uint64_t)(end - p) < n) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
		p += n;
	}
	if (p != end) return wbx_fn_answer(&c, WBX_FN_UNREADABLE);
	/* nils left at the end are arguments not given */
	while (c.count > 0 && c.type[c.count - 1] == WBX_FN_NIL) c.count--;
	wbx_function fn = 0;
	for (int i = 0; i < wbx_fn_total; i++)
		if (strcmp(wbx_fn_names[i], name) == 0) fn = wbx_fn_list[i];
	if (!fn) return wbx_fn_answer(&c, WBX_FN_NO_SUCH_FUNCTION);
	const int r = fn(&c);
	if (r != 0 || c.refusal) return wbx_fn_answer(&c, WBX_FN_REFUSED);
	return wbx_fn_answer(&c, c.full ? WBX_FN_TOO_LARGE : WBX_FN_ANSWERED);
}

#ifdef __cplusplus
}
#endif

#endif /* WBX_FUNCTIONS_IMPLEMENTATION */
#endif /* WATERBOX_FUNCTIONS_H */
