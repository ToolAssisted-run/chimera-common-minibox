/* The exported wbx_* C ABI (BizHawk waterboxhost src/cinterface.rs). Thin wrappers over the
 * host, filling mb_return on success/failure. Byte-compatible with the managed
 * consumer, so the same C# layer drives this host or the Rust one. */
#include "minibox.h"
#include "minibox_internal.h"
#include "minibox_threads.h"   /* the clock's default start and its limit */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

/* host.c */
mb_host *mb_host_new(const uint8_t *image, size_t image_len, const char *module_name,
                     const mb_memory_layout_template *tpl, char *errbuf, size_t errlen);
mb_host *mb_host_new_with(const uint8_t *image, size_t image_len, const char *module_name,
                          const mb_memory_layout_template *tpl, uint64_t clock_start_ns,
                          char *errbuf, size_t errlen);
void      mb_host_destroy(mb_host *h);
void      mb_host_activate(mb_host *h);
void      mb_host_deactivate(mb_host *h);
uintptr_t mb_host_proc_addr(mb_host *h, const char *name);
uintptr_t mb_host_proc_addr_raw(mb_host *h, const char *name);
uintptr_t mb_host_callin_addr(mb_host *h, uintptr_t ptr);
int       mb_host_callback_addr(mb_host *h, mb_external_callback cb, uintptr_t slot, uintptr_t *out);
int       mb_host_seal(mb_host *h, char *errbuf, size_t errlen);
int       mb_host_set_clock_start(mb_host *h, uint64_t unix_seconds, char *errbuf, size_t errlen);
int       mb_host_mount(mb_host *h, const char *name, const uint8_t *data, size_t len, bool writable);
int       mb_host_mount_path(mb_host *h, const char *name, const char *path);
int       mb_host_mount_path_writable(mb_host *h, const char *name, const char *path);
int       mb_host_mount_path_appending(mb_host *h, const char *name, const char *path);
int       mb_host_unmount(mb_host *h, const char *name, uint8_t **out, size_t *outlen);
size_t    mb_host_page_len(mb_host *h);
const uint8_t *mb_host_hash(mb_host *h);
uint8_t   mb_host_page_info(mb_host *h, size_t i);
bool      mb_host_death(mb_host *h, char *out, size_t cap);
int       mb_host_save_state(mb_host *h, mb_write_callback w, uintptr_t ud, char *errbuf, size_t errlen);
size_t    mb_host_state_size(mb_host *h);
size_t    mb_host_state_plan(mb_host *h, uint8_t *dest, size_t size);
size_t    mb_host_state_pages(mb_host *h);
size_t    mb_host_state_fill(mb_host *h, size_t from, size_t to);
int       mb_host_state_finish(mb_host *h);
int       mb_host_load_state(mb_host *h, mb_read_callback r, uintptr_t ud, char *errbuf, size_t errlen);
int       mb_host_epoch_begin(mb_host *h, char *errbuf, size_t errlen);
int       mb_host_delta_save(mb_host *h, bool forward, mb_write_callback w, uintptr_t ud, char *errbuf, size_t errlen);
int       mb_host_delta_apply(mb_host *h, mb_read_callback r, uintptr_t ud, char *errbuf, size_t errlen);
int       mb_host_delta_compose(mb_read_callback a, uintptr_t aud, mb_read_callback b, uintptr_t bud,
                                mb_write_callback w, uintptr_t ud, char *errbuf, size_t errlen);
int       mb_host_delta_compose_mem(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
                                    mb_write_callback w, uintptr_t ud, char *errbuf, size_t errlen);
size_t    mb_host_epoch_page_count(const mb_host *h);

static bool g_always_evict = true;

static void ok(mb_return *ret, uintptr_t data) { ret->error_message[0] = 0; ret->data = data; }
static void err(mb_return *ret, const char *msg) {
	size_t n = strlen(msg); if (n > 1023) n = 1023;
	memcpy(ret->error_message, msg, n); ret->error_message[n] = 0;
}

/* Read the whole guest/file stream from a reader into a malloc'd buffer. */
static uint8_t *read_all(mb_read_callback cb, uintptr_t ud, size_t *out_len) {
	size_t cap = 1 << 16, len = 0;
	uint8_t *buf = (uint8_t *)malloc(cap);
	if (!buf) return NULL;
	for (;;) {
		if (len == cap) {
			/* a failed grow fails the load: a core is hundreds of megabytes,
			 * and the old pointer is the only one to the bytes read so far */
			uint8_t *grown = (uint8_t *)realloc(buf, cap * 2);
			if (!grown) { free(buf); return NULL; }
			buf = grown;
			cap *= 2;
		}
		intptr_t got = cb(ud, buf + len, cap - len);
		if (got < 0) { free(buf); return NULL; }
		if (got == 0) break;
		len += (size_t)got;
	}
	*out_len = len;
	return buf;
}

void wbx_create_host(const mb_memory_layout_template *layout, const char *module_name,
                     mb_read_callback cb, uintptr_t userdata, mb_return *ret) {
	size_t len = 0;
	uint8_t *image = read_all(cb, userdata, &len);
	if (!image) { err(ret, "failed to read guest image (or out of memory)"); return; }
	char e[256]; e[0] = 0;
	mb_host *h = mb_host_new(image, len, module_name ? module_name : "guest", layout, e, sizeof(e));
	free(image);
	if (!h) { err(ret, e[0] ? e : "wbx_create_host failed"); return; }
	ok(ret, (uintptr_t)h);
}

void wbx_create_host_with(const mb_memory_layout_template *layout, const char *module_name,
                          mb_read_callback cb, uintptr_t userdata, const mb_host_options *options,
                          mb_return *ret) {
	/* the options first: a machine this host cannot make as asked is not
	 * made, and its image is not even read */
	uint64_t clock_start_ns = MB_V3_BASE_NS;
	if (options != NULL) {
		mb_host_options o;
		memset(&o, 0, sizeof o);
		const size_t known = options->size < sizeof o ? options->size : sizeof o;
		if (known < offsetof(mb_host_options, flags) + sizeof o.flags) { err(ret, "the machine's options are too short to read"); return; }
		memcpy(&o, options, known);
		if (o.flags & ~MB_HOST_CLOCK_START) { err(ret, "the machine's options ask for something this miniBox does not know"); return; }
		if (o.flags & MB_HOST_CLOCK_START) {
			if (known < offsetof(mb_host_options, clock_start) + sizeof o.clock_start) { err(ret, "the machine's options name a clock start they do not hold"); return; }
			if (o.clock_start > MB_CLOCK_START_MAX_SEC) { err(ret, "the clock cannot start later than 2200-01-01"); return; }
			clock_start_ns = o.clock_start * 1000000000ull;
		}
	}
	size_t len = 0;
	uint8_t *image = read_all(cb, userdata, &len);
	if (!image) { err(ret, "failed to read guest image (or out of memory)"); return; }
	char e[256]; e[0] = 0;
	mb_host *h = mb_host_new_with(image, len, module_name ? module_name : "guest", layout, clock_start_ns, e, sizeof(e));
	free(image);
	if (!h) { err(ret, e[0] ? e : "wbx_create_host_with failed"); return; }
	ok(ret, (uintptr_t)h);
}

/* What built this host, as JSON. The frontend records it: a run is only reproducible
 * if every binary in the path can say where it came from, and this is the sandbox. */
const char *wbx_build_info(void) { return mb_build_info(); }

void wbx_destroy_host(mb_host *obj, mb_return *ret) { mb_host_destroy(obj); ok(ret, 0); }
void wbx_activate_host(mb_host *obj, mb_return *ret) { mb_host_activate(obj); ok(ret, 0); }
void wbx_deactivate_host(mb_host *obj, mb_return *ret) { mb_host_deactivate(obj); ok(ret, 0); }

void wbx_get_proc_addr(mb_host *obj, const char *name, mb_return *ret) { ok(ret, mb_host_proc_addr(obj, name)); }
void wbx_get_death(mb_host *obj, char *out, uintptr_t cap, mb_return *ret) {
	ok(ret, mb_host_death(obj, out, cap) ? 1 : 0);
}
void mb_host_stop_from_here(mb_host *h);
int  mb_host_stop(mb_host *h, const char *why);
void mb_host_stop_cancel(mb_host *h);
void wbx_stop_from_here(mb_host *obj, mb_return *ret) { mb_host_stop_from_here(obj); ok(ret, 0); }
void wbx_stop_guest(mb_host *obj, const char *why, mb_return *ret) { ok(ret, (uintptr_t)mb_host_stop(obj, why)); }
void wbx_stop_cancel(mb_host *obj, mb_return *ret) { mb_host_stop_cancel(obj); ok(ret, 0); }
uint64_t mb_host_activity(mb_host *h);
void wbx_guest_activity(mb_host *obj, mb_return *ret) { ok(ret, (uintptr_t)mb_host_activity(obj)); }
void mb_host_count_work_from(mb_host *h, const uint64_t *counter);
void wbx_count_work_from(mb_host *obj, const uint64_t *counter, mb_return *ret) { mb_host_count_work_from(obj, counter); ok(ret, 0); }
void wbx_get_proc_addr_raw(mb_host *obj, const char *name, mb_return *ret) { ok(ret, mb_host_proc_addr_raw(obj, name)); }
void wbx_get_callin_addr(mb_host *obj, uintptr_t ptr, mb_return *ret) { ok(ret, mb_host_callin_addr(obj, ptr)); }

void wbx_get_callback_addr(mb_host *obj, mb_external_callback cb, uintptr_t slot, mb_return *ret) {
	uintptr_t out;
	if (mb_host_callback_addr(obj, cb, slot, &out) != 0) { err(ret, "slot must be < 64"); return; }
	ok(ret, out);
}

void wbx_set_clock_start(mb_host *obj, uint64_t unix_seconds, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_set_clock_start(obj, unix_seconds, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

void wbx_seal(mb_host *obj, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_seal(obj, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

void wbx_mount_file(mb_host *obj, const char *name, mb_read_callback cb, uintptr_t userdata, bool writable, mb_return *ret) {
	size_t len = 0;
	uint8_t *data = read_all(cb, userdata, &len);
	if (!data) { err(ret, "failed to read file (or out of memory)"); return; }
	int rc = mb_host_mount(obj, name, data, len, writable);
	free(data);
	if (rc != 0) { err(ret, "mount failed (already mounted?)"); return; }
	ok(ret, 0);
}

void wbx_mount_file_path(mb_host *obj, const char *name, const char *host_path, mb_return *ret) {
	int rc = mb_host_mount_path(obj, name, host_path);
	if (rc == -EEXIST) { err(ret, "mount failed (already mounted?)"); return; }
	if (rc != 0) { err(ret, "cannot open the file to mount"); return; }
	ok(ret, 0);
}

void wbx_mount_file_path_writable(mb_host *obj, const char *name, const char *host_path, mb_return *ret) {
	int rc = mb_host_mount_path_writable(obj, name, host_path);
	if (rc == -EEXIST) { err(ret, "mount failed (already mounted?)"); return; }
	if (rc != 0) { err(ret, "cannot create the file to mount"); return; }
	ok(ret, 0);
}

void wbx_mount_file_path_appending(mb_host *obj, const char *name, const char *host_path, mb_return *ret) {
	int rc = mb_host_mount_path_appending(obj, name, host_path);
	if (rc == -EEXIST) { err(ret, "mount failed (already mounted?)"); return; }
	if (rc != 0) { err(ret, "cannot open the file to mount"); return; }
	ok(ret, 0);
}

void wbx_unmount_file(mb_host *obj, const char *name, mb_write_callback cb, uintptr_t userdata, mb_return *ret) {
	uint8_t *data = NULL; size_t len = 0;
	int rc = mb_host_unmount(obj, name, cb ? &data : NULL, &len);
	if (rc == -EIO) { err(ret, "the file written on the disk could not be finished (is the disk full?)"); return; }
	if (rc != 0) { err(ret, "unmount failed"); return; }
	/* the file is gone from the machine by now: a failed hand-over is said */
	const int32_t wrote = (cb && data) ? cb(userdata, data, len) : 0;
	free(data);
	if (wrote < 0) { err(ret, "the unmounted file's contents could not be written out"); return; }
	ok(ret, 0);
}

void wbx_save_state(mb_host *obj, mb_write_callback cb, uintptr_t userdata, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_save_state(obj, cb, userdata, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

/* ---- a whole machine, taken while it runs (docs/state-manager.md) ----
 *
 * The copy is 95 to 98% of what a state costs and none of it needs the machine
 * to stand still, only the bytes: the pages are held read-only and filled by
 * whoever has a thread going spare, and a guest write to a page nobody has
 * copied yet is copied by the fault handler before the write lands.
 *
 *   size  -> what the state will weigh; 0 if it cannot be planned
 *   plan  -> writes the surround into the caller's buffer and holds the pages
 *   pages -> how many pages the plan has
 *   fill  -> copies pages [from, to); safe on any thread, returns how many
 *   finish-> copies the rest and lifts the holds
 *
 * The buffer belongs to the caller and must outlive the plan. */
void wbx_state_size(mb_host *obj, mb_return *ret) {
	ok(ret, (uintptr_t)mb_host_state_size(obj));
}

void wbx_state_plan(mb_host *obj, uint8_t *dest, uint64_t size, mb_return *ret) {
	const size_t n = mb_host_state_plan(obj, dest, (size_t)size);
	if (n == 0) { err(ret, "the machine could not be planned for a state"); return; }
	ok(ret, (uintptr_t)n);
}

void wbx_state_pages(mb_host *obj, mb_return *ret) {
	ok(ret, (uintptr_t)mb_host_state_pages(obj));
}

void wbx_state_fill(mb_host *obj, uint64_t from, uint64_t to, mb_return *ret) {
	ok(ret, (uintptr_t)mb_host_state_fill(obj, (size_t)from, (size_t)to));
}

void wbx_state_finish(mb_host *obj, mb_return *ret) {
	if (mb_host_state_finish(obj) != 0) { err(ret, "no state was being taken"); return; }
	ok(ret, 0);
}

void wbx_load_state(mb_host *obj, mb_read_callback cb, uintptr_t userdata, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_load_state(obj, cb, userdata, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

void wbx_epoch_begin(mb_host *obj, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_epoch_begin(obj, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

void wbx_save_delta(mb_host *obj, bool forward, mb_write_callback cb, uintptr_t userdata, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_delta_save(obj, forward, cb, userdata, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

void wbx_load_delta(mb_host *obj, mb_read_callback cb, uintptr_t userdata, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_delta_apply(obj, cb, userdata, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

void wbx_compose_delta(mb_read_callback a, uintptr_t a_userdata,
                       mb_read_callback b, uintptr_t b_userdata,
                       mb_write_callback out, uintptr_t out_userdata, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_delta_compose(a, a_userdata, b, b_userdata, out, out_userdata, e, sizeof(e)) != 0) { err(ret, e); return; }
	ok(ret, 0);
}

/* Composing two deltas the caller already holds in memory, which is what the
 * history does every frame. The same answer as wbx_compose_delta for a third of
 * the memory traffic; a frontend that does not find this export falls back to
 * that one. */
void wbx_compose_delta_mem(const uint8_t *a, uintptr_t a_len, const uint8_t *b, uintptr_t b_len,
                           mb_write_callback out, uintptr_t out_userdata, mb_return *ret) {
	char e[256]; e[0] = 0;
	if (mb_host_delta_compose_mem(a, (size_t)a_len, b, (size_t)b_len, out, out_userdata, e, sizeof(e)) != 0) {
		err(ret, e); return;
	}
	ok(ret, 0);
}

void wbx_get_epoch_page_count(mb_host *obj, mb_return *ret) { ok(ret, mb_host_epoch_page_count(obj)); }

void wbx_set_always_evict_blocks(bool val) { g_always_evict = val; (void)g_always_evict; }
void wbx_set_compare_writes(bool on) { mb_block_set_compare_writes(on); }

void wbx_keep_range(uintptr_t start, uintptr_t size, mb_return *ret) {
	char why[1000] = "";
	mb_range r = { start, size };
	if (mb_keep_range(r, why, sizeof why) != 0) { err(ret, why); ret->data = 0; return; }
	ok(ret, 1);
}

void wbx_range_holders(uintptr_t start, uintptr_t size, char *out, uintptr_t outsz, mb_return *ret) {
	mb_range r = { start, size };
	char none[1];
	ok(ret, (uintptr_t)mb_range_holders(r, out && outsz ? out : none, out && outsz ? (size_t)outsz : sizeof none));
}

void wbx_layout_range(const uint8_t *image, uintptr_t len, const mb_memory_layout_template *layout,
                      uintptr_t *start, uintptr_t *size, mb_return *ret) {
	char why[256] = "";
	mb_layout L;
	mb_layout_template tpl = { layout->sbrk_size, layout->sealed_size, layout->invis_size, layout->plain_size, layout->mmap_size };
	if (mb_layout_of(image, (size_t)len, &tpl, &L, why, sizeof why) != 0) { err(ret, why); ret->data = 0; return; }
	const mb_range all = mb_layout_all(&L);
	if (start) *start = all.start;
	if (size) *size = all.size;
	ok(ret, 1);
}

/* The core log: everything any guest writes to stdout/stderr is also appended
 * to this file (a UTF-8 path) until it is called again with NULL or "". It
 * is the host's copy of what the guest said and changes nothing the guest
 * sees. */
void wbx_set_output_file(const char *path, mb_return *ret) {
	const int e = mb_set_output_file(path);
	if (e != 0) { char m[96]; snprintf(m, sizeof m, "cannot open the core log file (errno %d)", -e); err(ret, m); return; }
	ok(ret, 0);
}

void wbx_get_page_len(mb_host *obj, mb_return *ret) { ok(ret, mb_host_page_len(obj)); }
void wbx_guest_range_ok(mb_host *obj, uintptr_t addr, uintptr_t len, bool write, mb_return *ret) {
	ok(ret, mb_host_guest_can(obj, addr, len, write) ? 1 : 0);
}
void wbx_guest_read_view(mb_host *obj, uintptr_t addr, uintptr_t len, mb_return *ret) {
	const void *view = mb_host_read_view(obj, addr, len);
	if (view == NULL) { err(ret, "not the guest's memory, or no memory could be given to it"); return; }
	ok(ret, (uintptr_t)view);
}
void wbx_guest_read_copy(mb_host *obj, uintptr_t addr, uintptr_t len, void *dest, mb_return *ret) {
	if (mb_host_read_copy(obj, addr, len, dest) != 0) { err(ret, "not the guest's memory"); return; }
	ok(ret, len);
}

/* The sealed machine's identity, 32 bytes, copied into the caller's buffer.
 * A caller that CACHES states across sessions needs this: two boots of one core
 * with one configuration can still seal differently - they touched different
 * pages getting there - and states do not cross that line. Without it the only
 * warning is a refused load somewhere far from where the cache was trusted. */
void wbx_machine_hash(mb_host *obj, uint8_t *out, mb_return *ret) {
	if (out == NULL) { err(ret, "no buffer"); return; }
	memcpy(out, mb_host_hash(obj), 32);
	ok(ret, 32);
}
void wbx_get_page_data(mb_host *obj, uintptr_t index, mb_return *ret) {
	if (index >= mb_host_page_len(obj)) { err(ret, "Index out of range"); return; }
	ok(ret, mb_host_page_info(obj, index));
}
