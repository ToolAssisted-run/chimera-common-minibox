/* Address ranges kept for a guest's memory from the process's start.
 *
 * A guest whose memory must start low (a Linux program linked at a fixed
 * address: MACHINE-SPEC, "Memory below 4 GiB") needs that range free in the
 * process that hosts it. On Windows heaps, thread stacks and mappings may be
 * put anywhere, so a frontend can keep the range from its first moments
 * (wbx_keep_range): a plain reservation of the range, which nothing else in
 * the process can then be given. A block made later inside a kept range is
 * given it: the reservation is let go just before the block is mapped there,
 * and taken back once the block is gone.
 *
 * A range may also be kept by the process that started this one: Windows
 * lets a parent reserve memory in a child it started suspended, before any
 * of the child's code runs. Keeping a range that is exactly one reservation
 * already is taking that one over.
 *
 * wbx_range_holders says whether a range can be had for a block, and if not,
 * what holds it. (Chimera docs/fixed-addresses.md, user-decided 2026-12-08.)
 *
 * Not part of the machine: nothing here is visible to a guest. */
#include "minibox_internal.h"
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#define MB_KEPT_MAX 8
static struct { mb_range r; bool held; } g_kept[MB_KEPT_MAX];
static int g_nkept;
/* blocks are made and freed on more than one thread (a frontend may open two
 * sessions at once) */
static atomic_flag g_kept_lock = ATOMIC_FLAG_INIT;
static void lock(void) { while (atomic_flag_test_and_set_explicit(&g_kept_lock, memory_order_acquire)) { } }
static void unlock(void) { atomic_flag_clear_explicit(&g_kept_lock, memory_order_release); }

static bool overlaps(mb_range a, mb_range b) { return a.start < mb_range_end(b) && b.start < mb_range_end(a); }

int mb_keep_range(mb_range r, char *why, size_t n) {
	if (r.size == 0 || (r.start & 0xffffu) || (r.size & (MB_PAGESIZE - 1)) || mb_range_end(r) < r.start) {
		snprintf(why, n, "0x%llx-0x%llx cannot be kept: a range starts on a 64 KiB boundary and is whole pages",
		         (unsigned long long)r.start, (unsigned long long)mb_range_end(r));
		return -1;
	}
	lock();
	for (int i = 0; i < g_nkept; i++)
		if (overlaps(g_kept[i].r, r)) {
			unlock();
			snprintf(why, n, "0x%llx-0x%llx overlaps a range kept already", (unsigned long long)r.start,
			         (unsigned long long)mb_range_end(r));
			return -1;
		}
	if (g_nkept >= MB_KEPT_MAX) {
		unlock();
		snprintf(why, n, "no more than %d ranges are kept", MB_KEPT_MAX);
		return -1;
	}
	if (mb_pal_reserve(r) != 0 && mb_pal_adopt(r) != 0) {
		unlock();
		char held[640];
		if (mb_pal_describe(r, held, sizeof held)) snprintf(held, sizeof held, "this system does not let it be kept");
		snprintf(why, n, "0x%llx-0x%llx cannot be kept: %s", (unsigned long long)r.start,
		         (unsigned long long)mb_range_end(r), held);
		return -1;
	}
	g_kept[g_nkept].r = r;
	g_kept[g_nkept].held = true;
	g_nkept++;
	unlock();
	return 0;
}

void mb_kept_let_go(mb_range in) {
	lock();
	for (int i = 0; i < g_nkept; i++)
		if (g_kept[i].held && overlaps(g_kept[i].r, in)) {
			mb_pal_unreserve(g_kept[i].r);
			g_kept[i].held = false;
		}
	unlock();
}

void mb_kept_take_back(void) {
	lock();
	for (int i = 0; i < g_nkept; i++)
		if (!g_kept[i].held) g_kept[i].held = mb_pal_reserve(g_kept[i].r) == 0;
	unlock();
}

bool mb_kept_holds(uintptr_t a) {
	/* (called by mb_pal_describe, under the lock or not: a read of a table
	 * that only grows, by the thread that asks) */
	for (int i = 0; i < g_nkept; i++)
		if (g_kept[i].held && mb_range_contains(g_kept[i].r, a)) return true;
	return false;
}

int mb_range_holders(mb_range r, char *out, size_t n) {
	if (n) out[0] = 0;
	return mb_pal_describe(r, out, n);
}
