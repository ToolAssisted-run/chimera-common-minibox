/* The functions kit (waterbox_functions.h) in a guest: a core's own Lua
 * functions, as Chimera calls them (Chimera issue 711). Built as a C core
 * built with -std=c11, and run by run_guest --functions, which writes
 * requests as Chimera does and reads the answers. `counter` is ordinary
 * memory, in every savestate: the functions that only read leave the state
 * as it was, and bump changes it. */
#define WBX_FUNCTIONS_IMPLEMENTATION
#include <waterbox_functions.h>
#include <emulibc.h>
#include <stdint.h>
#include <string.h>

static int64_t counter = 5;

static int fn_add(wbx_fn_call *c)
{
	wbx_fn_put_int(c, wbx_fn_int(c, 0) + wbx_fn_int(c, 1));
	return 0;
}

/* every argument given back as it came, then how many there were */
static int fn_echo(wbx_fn_call *c)
{
	for (int i = 0; i < wbx_fn_count(c); i++)
	{
		uint32_t n = 0;
		const uint8_t *d = wbx_fn_data(c, i, &n);
		switch (wbx_fn_type(c, i))
		{
		case WBX_FN_INT: wbx_fn_put_int(c, wbx_fn_int(c, i)); break;
		case WBX_FN_NUMBER: wbx_fn_put_number(c, wbx_fn_number(c, i)); break;
		case WBX_FN_BOOL: wbx_fn_put_bool(c, wbx_fn_bool(c, i)); break;
		case WBX_FN_TEXT: wbx_fn_put_text_n(c, (const char *)d, n); break;
		case WBX_FN_BYTES: wbx_fn_put_bytes(c, d, n); break;
		default: wbx_fn_put_nil(c); break;
		}
	}
	wbx_fn_put_int(c, wbx_fn_count(c));
	return 0;
}

static int fn_refuse(wbx_fn_call *c) { return wbx_fn_refuse(c, "kit.test_refused\x1f" "7"); }

/* a bytes value of n bytes, each 0xAB: more than the answer holds does not fit */
static int fn_big(wbx_fn_call *c)
{
	const uint32_t n = (uint32_t)wbx_fn_int(c, 0);
	uint8_t *p = wbx_fn_put_space(c, n);
	if (p) memset(p, 0xAB, n);
	return 0;
}

/* the machine's counter, changed by its argument: a function that writes */
static int fn_bump(wbx_fn_call *c)
{
	counter += wbx_fn_int(c, 0);
	wbx_fn_put_int(c, counter);
	return 0;
}

static int fn_peek(wbx_fn_call *c)
{
	wbx_fn_put_int(c, counter);
	wbx_fn_put_text(c, "counter");
	return 0;
}

ECL_EXPORT int Init(void)
{
	wbx_functions_add("add", fn_add);
	wbx_functions_add("echo", fn_echo);
	wbx_functions_add("refuse", fn_refuse);
	wbx_functions_add("big", fn_big);
	wbx_functions_add("bump", fn_bump);
	wbx_functions_add("peek", fn_peek);
	return 1;
}
