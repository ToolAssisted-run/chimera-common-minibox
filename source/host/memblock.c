/* The memory block: guest address space with page-granular dirty tracking
 * against a sealed baseline, and whole-machine savestates. Faithful C port of
 * BizHawk waterboxhost src/memory_block/mod.rs (Linux subset; single-slice, no lazy-evict).
 *
 * Model: the block's backing store is a memfd mapped twice - at the fixed guest
 * address `addr` (protection-managed for dirty tracking) and at an OS-chosen
 * always-RW `mirror`. All host-side reads/writes go through the mirror so they
 * never trip dirty detection. mirror_of(guest_addr) = guest_addr - addr.start +
 * mirror.start.
 */
#include "minibox_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>   /* GetCurrentThreadId: who holds the tracking lock */
#else
#include <pthread.h>   /* pthread_self, likewise */
#include <unistd.h>    /* sysconf: the host page */
#endif

/* Phase 1 is Linux single-slice: at most one block occupies its 4GiB region at
 * a time and stays resident. (The Rust reference supports many blocks sharing a
 * slice via a per-slice mutex + lazy swap; not needed until multi-core hosting.) */

static uintptr_t mirror_addr(const mb_block *b, uintptr_t guest) {
	return guest - b->addr.start + b->mirror.start;
}

/* A page's bytes for reading: the mirror, or zeros where nothing backs the
 * page - a lazy block's page never used, or one in a piece given back to the
 * OS (mb_pal_release). Committing such a page only to read it, as a state or
 * a delta did, made the piece again the frame after it was given back. */
static const uint8_t g_zero_page[MB_PAGESIZE];
static const void *page_bytes(const mb_block *b, size_t i) {
	if (b->pages[i].uncommitted) return g_zero_page;
	return (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
}

static mb_prot status_prot(uint8_t s) {
	switch (s) {
		case MB_ST_NONE: return MB_PROT_NONE;
		case MB_ST_R: return MB_PROT_R;
		case MB_ST_RW: return MB_PROT_RW;
		case MB_ST_RX: return MB_PROT_RX;
		case MB_ST_RWX: return MB_PROT_RWX;
		case MB_ST_RWSTACK: return MB_PROT_RWSTACK;
		default: return MB_PROT_NONE;
	}
}

/* prot -> status byte (inverse of status_prot) */
static uint8_t prot_status(mb_prot prot) {
	switch (prot) {
		case MB_PROT_NONE: return MB_ST_NONE;
		case MB_PROT_R: return MB_ST_R;
		case MB_PROT_RW: return MB_ST_RW;
		case MB_PROT_RX: return MB_ST_RX;
		case MB_PROT_RWX: return MB_ST_RWX;
		case MB_PROT_RWSTACK: return MB_ST_RWSTACK;
	}
	return MB_ST_NONE;
}

/* Effective host protection: clean writable pages map read-only so the first
 * write faults (dirty tracking). RWStack is R-until-written on Linux; on Windows
 * it is plain RW and never clean at all.
 *
 * WHY A STACK IS DIFFERENT ON WINDOWS, AND WHY ONLY A STACK.
 *
 * A read-only page whose write faults is fine right up until the page is the
 * one the stack pointer is in. Windows delivers an exception by pushing a
 * context record onto the faulting thread's own stack, so a write fault on the
 * stack cannot be reported: the kernel's own write fails too and the process
 * dies with no handler having run, no diagnostic, and an access violation as
 * its exit code.
 *
 * A guard page has none of that problem: the kernel clears the guard bit BEFORE
 * it raises the exception, so the page is writable by the time the context
 * record goes onto it. That is why a stack is one.
 *
 * It is TEMPTING to protect every clean page that way and never think about
 * where the guest keeps its stack. It does not work, and the way it fails is
 * the worst kind: a guard bit can also be cleared with no exception delivered
 * at all, and then every later write to that page is invisible and the page is
 * still recorded clean. Measured on Windows with ares: a few hundred pages an
 * epoch lost their guard with no handler ever running for them, and seeking
 * through the history came back with a machine the plain run never had. A
 * read-only page cannot fail that way - nothing but this file makes it
 * writable - so ordinary memory is read-only here exactly as it is on Linux.
 *
 * The price is that a guest MUST SAY WHERE ITS STACKS ARE, with MAP_STACK, and
 * a guest that runs on memory it merely allocated dies on its first frame. ares
 * gave every emulated component a coroutine stack out of malloc and did exactly
 * that; it asks for them with MAP_STACK now. */
mb_prot mb_page_native_prot(const mb_page *p) {
	if (p->status == MB_ST_FREE) return MB_PROT_NONE;
	/* A page a planned state still owes is held whatever else it is - a hot
	 * page included. Hot means "written every frame, so a hold buys a fault
	 * every frame", which is the right trade for an epoch and the wrong one
	 * here: the bytes of a state have to stand still until they are copied,
	 * and that is one fault, once, per page.
	 *
	 * A hold takes away writing and nothing else. It used to make the page
	 * readable whatever the guest had asked for since, so a page the guest
	 * made PROT_NONE while a state was still being filled could be read
	 * without the fault the guest was waiting for (RPCS3's texture cache
	 * watches pages that way), and whether it faulted depended on how far the
	 * copier had got (analysis of 2026-10-18). */
	if (p->plan_hold) {
		const mb_prot asked = status_prot(p->status);
		if (asked == MB_PROT_RWX) return MB_PROT_RX;
		if (asked == MB_PROT_RW || asked == MB_PROT_RWSTACK) return MB_PROT_R;
		return asked;
	}
	/* A hot page is never held: it is written every frame, so the fault a
	 * hold buys would come every frame too. It is compared instead (page_heat). */
	if (p->hot) return status_prot(p->status);
	/* An open epoch holds a page read-only until it is written, exactly as the
	 * baseline tracking does - so one page can be held for either reason, and
	 * the fault that lifts the hold serves both. */
#ifdef _WIN32
	/* a page whose writes are found by comparing it is mapped as asked */
	if (p->compared) return status_prot(p->status);
#endif
	bool clean = !p->dirty || p->held;
	if (p->status == MB_ST_RW && clean) return MB_PROT_R;
	if (p->status == MB_ST_RWX && clean) return MB_PROT_RX;
#ifndef _WIN32
	if (p->status == MB_ST_RWSTACK) return clean ? MB_PROT_R : MB_PROT_RW;
#endif
	return status_prot(p->status);  /* Windows: a stack is plain RW, never clean */
}

/* Snapshot storage, allocated WITHOUT malloc.
 *
 * A page's baseline copy is taken inside the SIGSEGV handler, and malloc is not
 * async-signal-safe: the fault can land in the middle of the host's own
 * allocation - a graphics driver allocates constantly - and the handler then
 * re-enters the allocator on a lock it already holds. It survives while few
 * pages are taken, and stops surviving the moment a core is sealed, because
 * sealing marks every dirty page clean again and thousands of faults arrive at
 * once. (Nine thousand snapshots in, this died with no diagnosis possible: a
 * fault inside the handler is delivered with SIGSEGV blocked, so the process is
 * killed outright and nothing gets to say why.)
 *
 * So the snapshots come from pages this file maps itself, in chunks, and are
 * handed out through a small free list. mmap and munmap are plain syscalls and
 * safe to call from a handler; the spin lock covers the driver threads that can
 * fault at the same time as the guest. */
#define SNAP_CHUNK_PAGES 512
static uint8_t **g_snap_free;      /* stack of free page-sized slots */
static size_t g_snap_free_count, g_snap_free_cap;
static volatile int g_snap_lock;

static void snap_lock(void) { while (__atomic_test_and_set(&g_snap_lock, __ATOMIC_ACQUIRE)) { } }
static void snap_unlock(void) { __atomic_clear(&g_snap_lock, __ATOMIC_RELEASE); }

static size_t g_snap_mapped;       /* slots ever mapped, for the tests */

/* Room in the free list's index for `need` slots; false when no mapping could
 * be had. With the lock held. The index has to hold EVERY slot ever mapped,
 * since all of them can be given back at once: it used to grow only when the
 * list ran empty, which kept it at 1024, and every slot given back past that
 * stayed mapped and was never handed out again - 76 MiB for one session that
 * copied 20,000 pages, again at every reopen. */
static bool snap_index_room(size_t need) {
	if (need <= g_snap_free_cap) return true;
	/* a mapping is the honest way to grow it: this can run in the handler */
	size_t want = (g_snap_free_cap ? g_snap_free_cap * 2 : 1024);
	while (want < need) want *= 2;
	mb_range iin = { 0, want * sizeof(uint8_t *) }, igot;
	if (mb_pal_map_anon(iin, MB_PROT_RW, &igot) != 0) return false;
	uint8_t **ni = (uint8_t **)igot.start;
	for (size_t i = 0; i < g_snap_free_count; i++) ni[i] = g_snap_free[i];
	if (g_snap_free) { mb_range old = { (uintptr_t)g_snap_free, g_snap_free_cap * sizeof(uint8_t *) }; mb_pal_unmap_anon(old); }
	g_snap_free = ni; g_snap_free_cap = want;
	return true;
}

uint8_t *mb_snap_alloc(void) {
	snap_lock();
	if (g_snap_free_count == 0) {
		if (!snap_index_room(g_snap_mapped + SNAP_CHUNK_PAGES)) { snap_unlock(); return NULL; }
		mb_range in = { 0, SNAP_CHUNK_PAGES * MB_PAGESIZE }, got;
		if (mb_pal_map_anon(in, MB_PROT_RW, &got) != 0) { snap_unlock(); return NULL; }
		for (size_t i = 0; i < SNAP_CHUNK_PAGES; i++)
			g_snap_free[g_snap_free_count++] = (uint8_t *)(got.start + i * MB_PAGESIZE);
		g_snap_mapped += SNAP_CHUNK_PAGES;
	}
	uint8_t *r = g_snap_free[--g_snap_free_count];
	snap_unlock();
	return r;
}

void mb_snap_release(uint8_t *p) {
	if (!p) return;
	snap_lock();
	/* (the index holds every slot mapped, so this has room unless a mapping
	 * for the index itself was refused) */
	if (g_snap_free_count < g_snap_free_cap || snap_index_room(g_snap_free_count + 1))
		g_snap_free[g_snap_free_count++] = p;
	snap_unlock();
}

void mb_snap_counts(size_t *free_now, size_t *mapped) {
	snap_lock();
	if (free_now) *free_now = g_snap_free_count;
	if (mapped) *mapped = g_snap_mapped;
	snap_unlock();
}

bool mb_page_maybe_snapshot(mb_page *p, uintptr_t maddr) {
	/* a page nothing has backed yet holds zeros and cannot be read */
	if (p->uncommitted) {
		if (p->snap_kind == MB_SNAP_NONE) p->snap_kind = MB_SNAP_ZERO;
		return true;
	}
	if (p->snap_kind == MB_SNAP_NONE) {
		p->snap_data = mb_snap_alloc();
		if (!p->snap_data) return false;   /* out of room: the caller decides */
		memcpy(p->snap_data, (const void *)maddr, MB_PAGESIZE);
		p->snap_kind = MB_SNAP_DATA;
	}
	return true;
}

static bool epoch_tracks(const mb_page *p);
static void epoch_clear_impl(mb_block *b);
static int plan_finish_impl(mb_block *b);

/* ---- the tracking lock ---------------------------------------------------
 *
 * See the field in minibox_internal.h for what it covers and why. Two rules
 * keep it from deadlocking:
 *
 *   - it is never held across a callback into the caller. save_state,
 *     load_state, delta_save and delta_apply stream through the caller's read
 *     or write callback, and what that callback does is not this file's to
 *     know - it may wait for a thread that is at this moment faulting on a
 *     page of this block, and that fault wants the lock. So those four take it
 *     around their bookkeeping and let it go before the stream. What the
 *     stream then sees is whatever a concurrent fault leaves, which is what it
 *     saw before this lock existed: a machine being saved or loaded is a
 *     machine nothing else may be writing into.
 *
 *   - it is never taken twice by one thread. The one way that could happen is
 *     a fault taken by the holder - a block operation touching the guest view
 *     it just protected, or the handler faulting on its own bookkeeping - and
 *     the handler asks mb_block_track_held_here before it takes the lock, so
 *     such a fault is reported as the handler's own and passed on, rather
 *     than served by a thread waiting for itself.
 *
 * A spin lock with a pause, because one holder is a signal handler, where a
 * mutex is not safe, and the others hold it for microseconds. The exception
 * is a block operation over a long run of pages; a fault that arrives during
 * one waits for it, which is exactly what it should do. */
static uintptr_t self_id(void) {
#ifdef _WIN32
	return (uintptr_t)GetCurrentThreadId();
#else
	return (uintptr_t)pthread_self();
#endif
}

void mb_block_track_lock(mb_block *b) {
	while (__atomic_test_and_set(&b->track_lock, __ATOMIC_ACQUIRE)) {
#if defined(__x86_64__) || defined(__i386__)
		__builtin_ia32_pause();
#elif defined(__aarch64__)
		__asm__ volatile("yield");
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
	}
	b->track_owner = self_id();
}

void mb_block_track_unlock(mb_block *b) {
	b->track_owner = 0;
	__atomic_clear(&b->track_lock, __ATOMIC_RELEASE);
}

bool mb_block_track_held_here(const mb_block *b) {
	return b->track_lock != 0 && b->track_owner == self_id();
}

/* ---- page-index bitmaps -------------------------------------------------
 *
 * Every per-frame path used to walk the page array from end to end. On a two
 * gigabyte arena that is half a million forty-byte structs - twenty-one
 * megabytes of memory traffic - several times per captured frame, to describe
 * a few hundred pages of change. Measured, it cost around nine milliseconds a
 * frame, and it cost the same whether the frame wrote sixteen pages or a
 * thousand: the work was proportional to how big the machine COULD be.
 *
 * So the sets a frame cares about are bitmaps instead: one bit a page, sixty
 * four kilobytes for that same arena, scanned a word at a time and skipping
 * the empty ones. Ascending, which the delta format needs - both its lists are
 * in page order so that composing two deltas is a merge of sorted runs. */
#if defined(_MSC_VER)
#include <intrin.h>
static inline int bits_first(uint64_t x) { unsigned long i; _BitScanForward64(&i, x); return (int)i; }
#else
static inline int bits_first(uint64_t x) { return __builtin_ctzll(x); }
#endif

static inline void bits_set(uint64_t *w, size_t i) { w[i >> 6] |= 1ull << (i & 63); }
static inline void bits_clr(uint64_t *w, size_t i) { w[i >> 6] &= ~(1ull << (i & 63)); }
static inline bool bits_get(const uint64_t *w, size_t i) { return (w[i >> 6] >> (i & 63)) & 1u; }
static inline void bits_none(mb_block *b, uint64_t *w) { memset(w, 0, b->nwords * sizeof(uint64_t)); }

/* A page is "unheld" when it is mapped writable right now, which is exactly
 * the set an epoch has to protect again. Kept where protections are applied,
 * so the bitmap cannot drift from what the OS was actually told. */
static void note_prot(mb_block *b, size_t i, mb_prot prot) {
	bool writable = prot == MB_PROT_RW || prot == MB_PROT_RWX || prot == MB_PROT_RWSTACK;
	/* a hot page is writable and is never to be held, so it is not "unheld";
	 * nor is an invisible one, which no epoch holds - noted, it was given the
	 * protection it already had at every epoch (both guest stacks, always) */
	if (writable && !b->pages[i].hot && !b->pages[i].invisible && !b->pages[i].compared) bits_set(b->unheld_bits, i);
	else bits_clr(b->unheld_bits, i);
	/* and a page that is writable is by definition not held: `held` says
	 * "mapped read-only although dirty" (minibox_internal.h), and this is the
	 * one place that knows what the page was actually mapped as. A hot page,
	 * or a stack on Windows, comes through mb_block_epoch_begin with the flag
	 * set and out of here writable; the flag goes with the protection. */
	if (writable) b->pages[i].held = false;
}

/* From the fault handler, after it made the page writable. A hot page is never
 * to be held (see note_prot above), so a hot page that tripped - one a planned
 * state had protected - is left out. */
void mb_block_note_unheld(mb_block *b, size_t pi) {
	if (!b->pages[pi].hot) bits_set(b->unheld_bits, pi);
}

static void page_cool(mb_block *b, size_t i);

/* Membership of the stack set, which only Windows uses (mb_page_native_prot):
 * a page that stops being a stack gives its shadow back. */
static void note_status(mb_block *b, size_t i, uint8_t status) {
	const uint8_t was = b->pages[i].status;
	if (was != status) {
		if (was == MB_ST_FREE) b->group_free[i >> MB_GROUP_SHIFT]--;
		else if (status == MB_ST_FREE) b->group_free[i >> MB_GROUP_SHIFT]++;
	}
	/* an allocation that moves is a different page, whatever it held */
	if (b->pages[i].hot && b->pages[i].status != status) page_cool(b, i);
	b->pages[i].status = status;
	b->status_map[i] = status;
#ifdef _WIN32
	/* a stack, and with compare_writes any page the guest may write */
	if (status == MB_ST_RWSTACK || (b->compare_writes && (status == MB_ST_RW || status == MB_ST_RWX))) {
		bits_set(b->stack_bits, i);
		b->pages[i].compared = true;
		return;
	}
	if (bits_get(b->stack_bits, i)) {
		bits_clr(b->stack_bits, i);
		b->pages[i].compared = false;
		mb_snap_release(b->pages[i].shadow);
		b->pages[i].shadow = NULL;
	}
#endif
}

/* A page made clean is held for the baseline's sake, so it cannot stay hot:
 * a hot page never faults, and a clean one that never faults would be written
 * without ever becoming dirty again - and every anchor after would omit it.
 * madvise found this: it zeroes a page whose sealed image was zero, calls it
 * clean, and left it hot. Enforced here, where every dirty bit is written. */
static inline void set_dirty(mb_block *b, size_t i, bool dirty) {
	if (!dirty && b->pages[i].hot) page_cool(b, i);
	b->pages[i].dirty = dirty;
	b->dirty_map[i] = dirty;
}

void mb_block_note_dirty(mb_block *b, size_t pi, bool dirty) { set_dirty(b, pi, dirty); }

bool mb_block_maps_consistent(const mb_block *b) {
	size_t hot = 0;
	for (size_t i = 0; i < b->npages; i++) {
		const mb_page *p = &b->pages[i];
		if (b->status_map[i] != p->status || b->dirty_map[i] != (uint8_t)p->dirty) return false;
		if (p->hot != bits_get(b->hot_bits, i)) return false;
		if (p->hot && (!p->dirty || p->shadow == NULL || bits_get(b->unheld_bits, i))) return false;
		/* held is a fact about protection - dirty yet mapped read-only - so it
		 * cannot be true of a page that is writable: a hot one, or one in
		 * unheld_bits */
		if (p->held && (p->hot || bits_get(b->unheld_bits, i))) return false;
		if (!p->hot && p->shadow != NULL && !p->compared) return false;
		hot += p->hot;
	}
	return hot == b->nhot;
}

/* ---- hot pages -------------------------------------------------------------
 *
 * Every write a delta reports costs a fault: the page is read-only until the
 * guest touches it, the handler marks it and makes it writable, and the next
 * epoch protects it again so that the same can happen next frame. That is the
 * right price for a page the machine writes now and then. It is the wrong
 * price for the pages it writes EVERY frame - a framebuffer, the audio ring,
 * the CPU's own registers - which pay a fault and a re-protection each, per
 * frame, forever, to report what was already known. Measured on ares' N64: a
 * frame writes some three hundred pages, most of them the same three hundred
 * as last frame, and the faults were two thirds of what capturing it cost.
 *
 * So a page written a few frames in a row goes hot: it stays writable, and
 * what it did is found by comparing it with a copy taken when the epoch
 * opened. Copying and comparing four kilobytes is a fraction of a microsecond;
 * a fault is several. A hot page that stops changing cools after a few frames
 * and is held again like any other. The comparison is also exact where the
 * fault is not: a page written with the bytes it already held is left out of
 * the delta, which is memory the fault could never save.
 *
 * The invariant is that a hot page's shadow is the page as the epoch opened.
 * Opening an epoch copies every hot page - nothing here can know whether the
 * guest ran since the last delta was saved - and the two operations that
 * rewrite pages from outside the guest, a state loaded and a delta applied,
 * refresh the copy or cool the page as they go. A page whose allocation
 * changes cools (note_status); so does one a state load makes clean, because
 * a clean page is held for the baseline's sake. Windows stacks are never hot:
 * they have a shadow of their own already, kept against the sealed baseline. */
#define HOT_AFTER   3       /* frames written in a row before a page goes hot */
#define COLD_AFTER  8       /* frames unchanged in a row before it cools */
#define HOT_MOST    32768   /* pages - 128MB of shadows - a cap, not a target */

static void page_cool(mb_block *b, size_t i) {
	mb_page *p = &b->pages[i];
	if (!p->hot) return;
	p->hot = false;
	p->heat = 0;
	mb_snap_release(p->shadow);
	p->shadow = NULL;
	bits_clr(b->hot_bits, i);
	b->nhot--;
	/* it is mapped writable - a hot page always is - so the next epoch owes it
	 * a hold, exactly as if a fault had just let a write through */
	bits_set(b->unheld_bits, i);
}

/* A page that has earned it, if it may: tracked, dirty (a written page always
 * is), mapped writable right now (unheld: a hot page stays as it is mapped),
 * and not a stack. */
static void page_heat(mb_block *b, size_t i) {
	mb_page *p = &b->pages[i];
	if (p->hot || p->invisible || p->uncommitted || !p->dirty || p->compared) return;
	if (p->status != MB_ST_RW && p->status != MB_ST_RWX) return;
	if (!bits_get(b->unheld_bits, i) || b->nhot >= HOT_MOST) return;
	uint8_t *shadow = mb_snap_alloc();
	if (!shadow) return;
	memcpy(shadow, (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)), MB_PAGESIZE);
	p->shadow = shadow;
	p->hot = true;
	p->heat = 0;
	bits_set(b->hot_bits, i);
	bits_clr(b->unheld_bits, i);
	b->nhot++;
}

/* What the hot pages did this epoch, by looking. */
static void get_hot_epoch(mb_block *b) {
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->hot_bits[w];
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			mb_page *p = &b->pages[i];
			const void *live = (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
			if (memcmp(live, p->shadow, MB_PAGESIZE) == 0) {
				if (++p->heat >= COLD_AFTER) page_cool(b, i);
				continue;
			}
			p->heat = 0;
			if (p->epoch_dirty) continue;
			p->epoch_dirty = true;
			bits_set(b->epoch_bits, i);
			b->epoch_ndirty++;
		}
	}
}

/* Pages written this frame that were written last frame too are on their way
 * to hot. Runs after the delta is out, so the shadow a promotion takes is the
 * page as the delta left it. */
static void heat_written_pages(mb_block *b) {
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->epoch_bits[w];
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			mb_page *p = &b->pages[i];
			if (p->hot) continue;
			if (p->seen == (uint16_t)(b->epoch_no - 1)) { if (p->heat < 255) p->heat++; }
			else p->heat = 1;
			p->seen = b->epoch_no;
			if (p->heat >= HOT_AFTER) page_heat(b, i);
		}
	}
}

/* The epoch's half of the same fault: this page has been written, so the frame
 * owes it. Nothing is copied here - a delta is read off the live pages when it
 * is saved - so this runs in the handler and touches two words. */
void mb_block_epoch_capture(mb_block *b, size_t pi, uintptr_t maddr) {
	(void)maddr;
	mb_page *p = &b->pages[pi];
	/* Whether or not an epoch wants this page, the hold is over: the write that
	 * brought us here is about to be let through. */
	p->held = false;
	/* An epoch tracks a page whether or not it was HELD. A page that was
	 * already read-only - clean against the baseline - needed no hold and got
	 * none, and it still belongs in the delta the moment it is written. */
	if (!b->epoch_active || !epoch_tracks(p) || p->epoch_dirty) return;
	p->epoch_dirty = true;
	bits_set(b->epoch_bits, pi);
	b->epoch_ndirty++;
}

/* ---- construction ---- */

/* ---- Windows: writes found by comparing, for a guest that reads its dead stack
 *
 * A fault on Windows is delivered on the faulting thread's own stack: before
 * any handler runs, the kernel writes an exception record, the guest's
 * registers and ntdll's frames below the guest's stack pointer - some two
 * kilobytes of its dead stack. Linux delivers on the alternate signal stack and
 * leaves the guest's memory alone. Dead stack is dead to the ABI, but a guest
 * still reads it: an uninitialised local, a frame's padding, a conservative
 * garbage collector scanning its stack. Where the faults fall depends on when
 * the frontend opens epochs and holds pages for a background state - its
 * greenzone settings, and the timing of its helper threads - so such a guest
 * ran differently on Windows with different settings (Chimera issue 555, where
 * a saved register pinned an object in one run's collector and not the
 * other's).
 *
 * A block made with this on finds every writable page's writes the way it
 * finds a Windows stack's: by comparing the page with its baseline and its
 * epoch shadow (get_stack_dirty, get_stack_epoch). Nothing in it faults to say
 * it was written, so the guest's memory is what Linux makes it. It costs a
 * comparison of every writable page per captured frame, a baseline and a
 * shadow copy of each, and planned states that copy those pages at once
 * instead of in the background - a core asks for it, it is not the default. */
#ifdef _WIN32
static bool g_compare_writes;
#endif

void mb_block_set_compare_writes(bool on) {
#ifdef _WIN32
	g_compare_writes = on;
#else
	(void)on;
#endif
}

/* The 4 GiB boundary came from BizHawk's waterbox, whose blocks shared 4 GiB
 * slices; this host keeps one block resident and nothing in it depends on the
 * boundary. A Linux program linked at a fixed low address (0x400000; a 32-bit
 * one at 0x8048000) needs its block there, so below 4 GiB a block may start
 * on any 64 KiB boundary (what Windows maps a view at) from 64 KiB up (Linux
 * maps nothing lower: vm.mmap_min_addr). On aarch64 a guest reaches its
 * thread pointer slot (MB_TP_SLOT) with adrp, which a low image cannot reach,
 * so the low rule is x86-64's. (2026-12-07; MACHINE-SPEC section 1) */
const char *mb_block_start_refusal(mb_range addr) {
	const uint64_t start = addr.start, end = (uint64_t)addr.start + addr.size;
	if (start >= 0x100000000ull) {
		if (start & 0xffffffffull) return "a block at or above 4 GiB must start on a 4 GiB boundary";
	} else {
#if defined(__aarch64__)
		return "a block below 4 GiB is for x86-64 guests only (an aarch64 guest reaches its thread pointer slot with adrp)";
#elif defined(__APPLE__)
		/* every 64-bit program on macOS has its lowest 4 GiB reserved by the
		 * system (the __PAGEZERO segment), so nothing can be mapped there */
		return "a block below 4 GiB cannot be made on macOS, where the system reserves a program's lowest 4 GiB (__PAGEZERO)";
#else
		if (start < 0x10000ull || (start & 0xffffull)) return "a block below 4 GiB must start on a 64 KiB boundary, at 64 KiB or above";
#endif
	}
	if (end < start) return "a block may not wrap the address space";
	/* Windows maps a page of its own at 0x7ffe0000 in every process
	 * (KUSER_SHARED_DATA), and nothing can be mapped over it. A block over it
	 * could be made on Linux and never on Windows, so it is made nowhere: the
	 * same image runs everywhere or nowhere (measured 2026-12-07 in the
	 * Windows 11 VM: the only thing held below 8 GiB in a fresh chimera-run.exe) */
	if (start < 0x7fff0000ull && end > 0x7ffe0000ull) return "a block may not cover 0x7ffe0000-0x7fff0000, where Windows keeps a page of its own in every process";
	/* the fixed areas: the interop blob (aarch64's slot is 64 KiB past it) and the thread pointer slot */
	if (start < MB_ORG + 0x20000ull && end > MB_ORG) return "a block may not cover the interop area at 0x35f00000000";
#ifdef MB_TP_SLOT
	if (start < MB_TP_SLOT + 0x10000ull && end > MB_TP_SLOT) return "a block may not cover the thread pointer slot at 0x36ef0000000";
#endif
	return NULL;
}

mb_block *mb_block_new(mb_range addr) {
	if (addr.start != mb_align_down(addr.start) || addr.size != mb_align_down(addr.size)) {
		fprintf(stderr, "miniBox: addresses and sizes must be aligned\n");
		return NULL;
	}
	const char *refusal = mb_block_start_refusal(addr);
	if (refusal) {
		fprintf(stderr, "miniBox: %s\n", refusal);
		return NULL;
	}
	mb_host_page_init();
	mb_block *b = (mb_block *)calloc(1, sizeof(mb_block));
	if (!b) return NULL;
	b->npages = addr.size >> MB_PAGESHIFT;
#ifdef _WIN32
	b->compare_writes = g_compare_writes;
#endif
	b->pages = (mb_page *)calloc(b->npages, sizeof(mb_page));
	b->nwords = (b->npages + 63) / 64;
	b->epoch_bits = (uint64_t *)calloc(b->nwords, sizeof(uint64_t));
	b->stat_bits = (uint64_t *)calloc(b->nwords, sizeof(uint64_t));
	b->unheld_bits = (uint64_t *)calloc(b->nwords, sizeof(uint64_t));
	b->stack_bits = (uint64_t *)calloc(b->nwords, sizeof(uint64_t));
	b->hot_bits = (uint64_t *)calloc(b->nwords, sizeof(uint64_t));
	b->epoch_status = (uint8_t *)calloc(b->npages ? b->npages : 1, 1);
	b->status_map = (uint8_t *)calloc(b->npages ? b->npages : 1, 1);
	b->dirty_map = (uint8_t *)calloc(b->npages ? b->npages : 1, 1);
	const size_t ngroups = (b->npages + MB_GROUP_PAGES - 1) >> MB_GROUP_SHIFT;
	b->group_free = (uint32_t *)calloc(ngroups ? ngroups : 1, sizeof(uint32_t));
	if (!b->pages || !b->epoch_bits || !b->stat_bits || !b->unheld_bits || !b->stack_bits || !b->hot_bits
		|| !b->epoch_status || !b->status_map || !b->dirty_map || !b->group_free)
		goto fail;
	/* every page starts Free (below) */
	for (size_t g = 0; g < ngroups; g++) {
		const size_t first = g << MB_GROUP_SHIFT;
		b->group_free[g] = (uint32_t)(b->npages - first < MB_GROUP_PAGES ? b->npages - first : MB_GROUP_PAGES);
	}
	b->addr = addr;
	for (size_t i = 0; i < b->npages; i++) {
		b->pages[i].status = MB_ST_FREE;
		b->pages[i].snap_kind = MB_SNAP_ZERO; /* Free pages read as zero */
	}
	/* (on Windows a section of 4 GiB or less is made fully committed, which
	 * the commit limit can refuse) */
	if (mb_pal_open_handle(addr.size, &b->handle) != 0) goto fail;
	mb_range m_in = { 0, addr.size };
	if (mb_pal_map_handle(b->handle, m_in, &b->mirror) != 0) {
		mb_pal_close_handle(b->handle);
		goto fail;
	}
	if (b->handle.lazy)
		for (size_t i = 0; i < b->npages; i++) b->pages[i].uncommitted = true;
	else
		mb_pal_protect(b->mirror, MB_PROT_RW);
	return b;
fail:
	/* one way out for every failure: the two late ones used to leak all but
	 * the page array */
	free(b->pages); free(b->epoch_bits); free(b->stat_bits);
	free(b->unheld_bits); free(b->stack_bits); free(b->hot_bits); free(b->epoch_status);
	free(b->status_map); free(b->dirty_map); free(b->group_free); free(b);
	return NULL;
}

/* Lazy blocks: back every still-unbacked page of the run in both views
 * before anything touches it (the guest through its protection, the host
 * through the mirror). Committed pages stay committed for the block's life;
 * the guest view gets no access here, refresh_range sets its protection.
 *
 * The OS can refuse: Windows answers ERROR_COMMITMENT_LIMIT when the system
 * is out of memory. Pages it refused stay uncommitted - they used to be
 * marked committed anyway, so the guest's next touch of them faulted as "the
 * core crashed" and nothing ever tried again, and going back to a safe frame
 * crashed the same way (chimera#166). A refused page is committed again on
 * the guest's next fault on it (mb_block_commit_on_fault), and one still
 * refused there is reported as the host being out of memory.
 *
 * 0, or -ENOMEM with the pages from the refused run on left uncommitted. */
static int ensure_committed(mb_block *b, size_t pstart, size_t pcount) {
	if (!b->handle.lazy) return 0;
	size_t i = pstart;
	while (i < pstart + pcount) {
		if (!b->pages[i].uncommitted) { i++; continue; }
		size_t j = i + 1;
		while (j < pstart + pcount && b->pages[j].uncommitted) j++;
		mb_range m = { mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)), (j - i) << MB_PAGESHIFT };
		if (mb_pal_commit(b->handle, m, MB_PROT_RW) != 0) return -ENOMEM;
		if (b->swapped_in) {
			/* a mirror committed without its guest view stays uncommitted: the
			 * next attempt commits the mirror again, which the OS allows */
			mb_range g = { b->addr.start + (i << MB_PAGESHIFT), (j - i) << MB_PAGESHIFT };
			if (mb_pal_commit(b->handle, g, MB_PROT_NONE) != 0) return -ENOMEM;
		}
		for (size_t k = i; k < j; k++) b->pages[k].uncommitted = false;
		i = j;
	}
	return 0;
}

static void refresh_all(mb_block *b);

void mb_block_activate(mb_block *b) {
	if (b->active) return;
	mb_block_track_lock(b);
	if (!b->swapped_in) {
		mb_range in = b->addr, out;
		if (mb_pal_map_handle(b->handle, in, &out) != 0) {
			fprintf(stderr, "miniBox: FATAL failed to map block at %llx (slice busy?)\n",
			        (unsigned long long)b->addr.start);
			abort();
		}
		mb_tripguard_register(b);
		b->swapped_in = true;
		/* pages the host already backed through the mirror (copy_from_external
		 * before activation) need their guest-view backing now */
		if (b->handle.lazy) {
			size_t i = 0;
			while (i < b->npages) {
				if (b->pages[i].uncommitted) { i++; continue; }
				size_t j = i + 1;
				while (j < b->npages && !b->pages[j].uncommitted) j++;
				mb_range g = { b->addr.start + (i << MB_PAGESHIFT), (j - i) << MB_PAGESHIFT };
				mb_pal_commit(b->handle, g, MB_PROT_NONE);
				i = j;
			}
		}
		refresh_all(b);
	}
	b->active = true;
	mb_block_track_unlock(b);
}

void mb_block_deactivate(mb_block *b) {
	if (!b->active) return;
	/* Phase 1: keep resident (Linux, single block). Just drop the active flag;
	 * the mapping stays so mirror math and pointers remain valid. */
	b->active = false;
}

void mb_block_free(mb_block *b) {
	if (!b) return;
	if (b->swapped_in) {
		mb_tripguard_unregister(b);
		mb_pal_unmap_handle(b->handle, b->addr);
		b->swapped_in = false;
	}
	/* The mirror is a VIEW of the block's section (mb_pal_map_handle), so it is
	 * unmapped as one. It used to go through unmap_anon, which on Windows is
	 * VirtualFree - and VirtualFree cannot release a mapped view: it failed,
	 * silently, every time, so each core reboot left a whole arena's view (and
	 * with it the section and its commit) behind until, a few dozen reboots in,
	 * the next block could not be created at all ("failed to create memory
	 * block"). munmap takes either kind, which is why Linux never showed it. */
	mb_pal_unmap_handle(b->handle, b->mirror);
	mb_pal_close_handle(b->handle);
	free(b->read_views);
	for (size_t i = 0; i < b->npages; i++) {
		mb_snap_release(b->pages[i].snap_data);
		mb_snap_release(b->pages[i].shadow);
	}
	free(b->epoch_status);
	free(b->epoch_bits);
	free(b->stat_bits);
	free(b->unheld_bits);
	free(b->stack_bits);
	free(b->hot_bits);
	free(b->status_map);
	free(b->dirty_map);
	free(b->group_free);
	free(b->pages);
	free(b);
}

/* ---- the host's page ------------------------------------------------------
 *
 * See mb_host_page_shift in minibox_internal.h. Asked once, before the first
 * block exists, so the fault handler only ever reads it. A host page smaller
 * than the machine's would be a new kind of computer; it is treated as the
 * machine's, which protects in whole machine pages exactly as before. */
unsigned mb_host_page_shift = MB_PAGESHIFT;
/* The OS's real page, when MB_HOST_PAGE asks for grouping larger than it */
static uintptr_t g_os_page = MB_PAGESIZE;

void mb_host_page_init(void) {
	static bool done = false;
	if (done) return;
	done = true;
#ifdef _WIN32
	SYSTEM_INFO si;
	GetSystemInfo(&si);
	uintptr_t size = si.dwPageSize;
#else
	long got = sysconf(_SC_PAGESIZE);
	uintptr_t size = got > 0 ? (uintptr_t)got : MB_PAGESIZE;
#endif
	g_os_page = size;
#ifdef MB_HOST_PAGE_TESTING
	/* Testing: behave as if the OS page were larger, which any host can do
	 * (protecting a larger aligned range is always possible). This is how a 4
	 * KiB machine runs the 16 and 64 KiB groupings; never smaller than real.
	 * Only in miniBox's own build (source/host/meson.build), which its tests
	 * and the cores' test scripts use: a host a frontend ships builds without
	 * it, so no variable in a player's environment changes how its machine
	 * protects memory. */
	const char *force = getenv("MB_HOST_PAGE");
	if (force != NULL && *force != '\0') {
		const uintptr_t want = (uintptr_t)strtoull(force, NULL, 0);
		if (want > size) size = want;
	}
#endif
	unsigned shift = MB_PAGESHIFT;
	while (((uintptr_t)1 << shift) < size) shift++;
	if (((uintptr_t)1 << shift) != size) {
		fprintf(stderr, "miniBox: the OS page (%llu bytes) is not a power of two; using %u\n",
		        (unsigned long long)size, 1u << shift);
	}
	mb_host_page_shift = shift;
}

static bool prot_writable(mb_prot prot) {
	return prot == MB_PROT_RW || prot == MB_PROT_RWX || prot == MB_PROT_RWSTACK;
}

/* A page tracked for writes: writable to the guest, so the host must hear of
 * its first write (the status test tripguard's trip makes). */
static bool status_tracked(uint8_t s) {
	return s == MB_ST_RW || s == MB_ST_RWX || s == MB_ST_RWSTACK;
}

/* One protection for a whole host page, from what each machine page in it
 * would be given alone (mb_page_native_prot).
 *
 * Read and execute are the UNION: a page that may be read or run must not
 * fault for it, so a neighbour sharing its host page gets the same access.
 * That is the price of a host page larger than the machine's - a guard page,
 * a read-only page or a free page beside readable memory reads without
 * faulting - and only a guest that touches memory it may not ever sees it.
 * Or a guest that WANTS the fault: one that exports GuestFaultHandler watches
 * pages it protected, and on a grouped host a watched page beside open memory
 * is never watched. Such a guest is refused at creation (mb_host_new).
 *
 * Write is NOT a union. A tracked page held read-only (clean against the
 * baseline, held by an epoch, owed to a planned state) must fault on its next
 * write, or the write goes unrecorded and a savestate or a delta misses it.
 * So the host page is writable only when some page in it wants writing and no
 * page in it is held. A write to a page that wants writing then faults even
 * though that page was not held; the handler releases every held page of the
 * group as if each were written (trip in tripguard.c), after which nothing in
 * the group is held and the write goes through. The pages released that way
 * are recorded as written when they may not have been: a savestate or a delta
 * carries them, with exactly the bytes they hold, so nothing is wrong - only
 * larger.
 *
 * With one machine page per host page this is mb_page_native_prot. */
/* A run of host pages as the OS may be asked to protect it: no further than
 * the block's mapping, which the OS rounded up to ITS page. The same range
 * unless MB_HOST_PAGE groups more widely than the OS pages. */
static mb_range group_range(const mb_block *b, size_t first, size_t end) {
	mb_range r = { b->addr.start + (first << MB_PAGESHIFT), (end - first) << MB_PAGESHIFT };
	const uintptr_t mapped = (mb_range_end(b->addr) + g_os_page - 1) & ~(g_os_page - 1);
	if (mb_range_end(r) > mapped) r.size = mapped - r.start;
	return r;
}

static mb_prot group_native_prot(const mb_block *b, size_t first) {
	const size_t n = mb_group_pages();
	if (n == 1) return mb_page_native_prot(&b->pages[first]);
	bool r = false, w = false, x = false, held = false;
	for (size_t k = first; k < first + n && k < b->npages; k++) {
		const mb_page *p = &b->pages[k];
		const mb_prot prot = mb_page_native_prot(p);
		switch (prot) {
			case MB_PROT_NONE: break;
			case MB_PROT_R: r = true; break;
			case MB_PROT_RW: case MB_PROT_RWSTACK: r = w = true; break;
			case MB_PROT_RX: r = x = true; break;
			case MB_PROT_RWX: r = w = x = true; break;
		}
		if (status_tracked(p->status) && !prot_writable(prot)) held = true;
	}
	if (held) w = false;
	if (x) return w ? MB_PROT_RWX : MB_PROT_RX;
	if (w) return MB_PROT_RW;
	return r ? MB_PROT_R : MB_PROT_NONE;
}

/* What the OS is asked for, for the host page that starts at machine page
 * `first`. Everywhere but Apple silicon, the group's protection as it is
 * (an Intel Mac maps RWX as asked). macOS on Apple silicon
 * refuses a page both writable and executable, so one the guest may write and
 * run is mapped for one of the two at a time - for whichever it last faulted
 * for (mb_block_wx_flip) - and a fault for the other flips it. Neither is
 * looser than RWX, so no write tracking depends on the choice: a held page is
 * never RWX in the first place. */
static mb_prot os_prot(const mb_block *b, size_t first, mb_prot prot) {
#if defined(__APPLE__) && defined(__aarch64__)
	if (prot == MB_PROT_RWX) return b->pages[first].wx_exec ? MB_PROT_RX : MB_PROT_RW;
#else
	(void)b; (void)first;
#endif
	return prot;
}

static void protect_refused(mb_block *b, mb_range r, mb_prot prot, size_t first, size_t end);
static void say_protect_refused(mb_block *b, mb_range r);
static void keep_protect_refused(mb_block *b, mb_range r, mb_prot prot, size_t first, size_t end);

/* The grouped refresh: every host page touching [pstart, pstart+pcount),
 * protected for its whole group and coalesced into runs. Linux only in
 * practice (Windows pages are 4 KiB), so a block here is never lazy. */
static void refresh_groups(mb_block *b, size_t pstart, size_t pcount) {
	const size_t n = mb_group_pages();
	size_t first = pstart & ~(n - 1);
	size_t end = (pstart + pcount + n - 1) & ~(n - 1);
	for (size_t k = pstart; k < pstart + pcount; k++) note_prot(b, k, mb_page_native_prot(&b->pages[k]));
	size_t g = first;
	while (g < end) {
		const mb_prot prot = os_prot(b, g, group_native_prot(b, g));
		size_t h = g + n;
		while (h < end && os_prot(b, h, group_native_prot(b, h)) == prot) h += n;
		/* the block's last host page may run past its last machine page; the
		 * OS mapped it whole, so protecting it whole is what it can do */
		const mb_range r = group_range(b, g, h);
		if (mb_pal_protect(r, prot) != 0) {
			/* judged by what each group WANTS, not by what the OS was asked:
			 * on Apple silicon os_prot asks RX of a group that wants RWX and
			 * holds nothing, and a refused RX there loses no write (2026-12-15) */
			say_protect_refused(b, r);
			for (size_t q = g; q < h; q += n) keep_protect_refused(b, r, group_native_prot(b, q), q, q + n);
		}
		g = h;
	}
}

int mb_block_protect_group(mb_block *b, size_t pi) {
	const size_t n = mb_group_pages();
	const size_t first = pi & ~(n - 1);
	return mb_pal_protect(group_range(b, first, first + n), os_prot(b, first, group_native_prot(b, first)));
}

bool mb_block_wx_flip(mb_block *b, uintptr_t addr, bool exec, bool write) {
#if defined(__APPLE__) && defined(__aarch64__)
	if (!b->swapped_in || !mb_range_contains(b->addr, addr) || (!exec && !write)) return false;
	const size_t n = mb_group_pages();
	const size_t first = ((addr - b->addr.start) >> MB_PAGESHIFT) & ~(n - 1);
	mb_block_track_lock(b);
	bool flipped = false;
	/* only a page that is RWX right now, under the lock: the guest may have
	 * changed it, and a held page is not RWX and is trip's to release */
	if (group_native_prot(b, first) == MB_PROT_RWX && b->pages[first].wx_exec != exec) {
		b->pages[first].wx_exec = exec;
		flipped = mb_block_protect_group(b, first) == 0;
	}
	mb_block_track_unlock(b);
	return flipped;
#else
	(void)b; (void)addr; (void)exec; (void)write;
	return false;
#endif
}

/* ---- protection refresh (coalesced) ---- */

/* A protection change the OS refused, said with the OS's reason (what follows
 * from it is protect_refused's, below). On Linux it is
 * vm.max_map_count, which page-level tracking splits a guest's mapping
 * against. Said up to eight times a block, not once: the first used to be a
 * harmless one at start-up (a Windows range with an uncommitted page in it,
 * no longer asked for) and then a real one went unsaid (2026-10-18). */
static void say_protect_refused(mb_block *b, mb_range r) {
#ifdef _WIN32
	const unsigned long why = (unsigned long)GetLastError();
#else
	const unsigned long why = (unsigned long)errno;
#endif
	if (b->said_protect_refused >= 8) return;
	b->said_protect_refused++;
	mb_diag("miniBox: the OS refused a protection change (%zu pages at %p, error %lu)%s; writes there may not be tracked\n",
		(size_t)(r.size >> MB_PAGESHIFT), (void *)r.start, why,
		b->said_protect_refused == 8 ? " - not said again for this block" : "");
}

/* A protection change the OS refused, said (above), and kept when it asked
 * for a protection that is not writable and the run has a page in use (not
 * free, with memory behind it): a page held for an epoch, for a planned state
 * or for its baseline, or one the guest itself made read-only or no-access.
 * The OS may have left such a page writable, and on Linux it may have changed
 * part of the run and not the rest, so which pages are still writable is not
 * known. Their next writes would then go unseen - by the dirty tracking, and
 * by the guest's own fault handler - and a state or a delta would miss them:
 * the block refuses every seal, epoch, planned state, delta, state and load
 * from here on, and the host ends the machine with the reason (owner's rule
 * of 2026-10-18, a broken core ends its machine; applied to holds and to
 * the guest's own read-only changes 2026-12-15). A free page or one with no
 * memory behind it is not counted: nothing is there to be written unseen.
 * A refused change that makes pages writable is not kept here: the page
 * stays read-only, the guest's write faults, and the fault handler ends the
 * machine if it is refused again (tripguard.c, trip). */
static void protect_refused(mb_block *b, mb_range r, mb_prot prot, size_t first, size_t end) {
	say_protect_refused(b, r);
	keep_protect_refused(b, r, prot, first, end);
}

/* The rule alone (above), for pages [first, end) that wanted `prot`. */
static void keep_protect_refused(mb_block *b, mb_range r, mb_prot prot, size_t first, size_t end) {
	if (b->protect_refused.size != 0 || prot_writable(prot)) return;
	for (size_t k = first; k < end && k < b->npages; k++) {
		const mb_page *p = &b->pages[k];
		if (p->status != MB_ST_FREE && !p->uncommitted) { b->protect_refused = r; return; }
	}
}

mb_range mb_block_protect_refused(const mb_block *b) { return b->protect_refused; }

/* A protection change over a run of the guest's view. In a block of pieces
 * each piece is a view of its own, and Windows changes the protection of one
 * view at a time, so the run is split at the pieces' edges. */
static int protect_run(mb_block *b, mb_range r, mb_prot prot) {
	const uintptr_t unit = b->handle.pieces ? mb_pal_release_unit(b->handle) : 0;
	if (unit == 0) return mb_pal_protect(r, prot);
	int bad = 0;
	uintptr_t at = r.start;
	const uintptr_t end = r.start + r.size;
	while (at < end) {
		const uintptr_t edge = b->addr.start + ((at - b->addr.start) / unit + 1) * unit;
		mb_range part = { at, (edge < end ? edge : end) - at };
		if (mb_pal_protect(part, prot) != 0) bad = -1;
		at += part.size;
	}
	return bad;
}

static void refresh_range(mb_block *b, size_t pstart, size_t pcount) {
	if (!b->swapped_in) return;
	if (mb_group_pages() > 1) { refresh_groups(b, pstart, pcount); return; }
	size_t i = pstart;
	while (i < pstart + pcount) {
		mb_prot prot = mb_page_native_prot(&b->pages[i]);
		size_t j = i + 1;
		while (j < pstart + pcount && mb_page_native_prot(&b->pages[j]) == prot) j++;
		mb_range r = { b->addr.start + (i << MB_PAGESHIFT), (j - i) << MB_PAGESHIFT };
		if (prot != MB_PROT_NONE && ensure_committed(b, i, j - i) != 0) {
			/* Refused: the run keeps no access (uncommitted memory has none),
			 * and the guest's first touch of a page of it commits that page
			 * then (mb_block_commit_on_fault). */
			for (size_t k = i; k < j; k++) {
				if (!b->pages[k].uncommitted) {
					mb_range one = { b->addr.start + (k << MB_PAGESHIFT), MB_PAGESIZE };
					if (mb_pal_protect(one, prot) != 0) protect_refused(b, one, prot, k, k + 1);
					note_prot(b, k, prot);
				} else {
					note_prot(b, k, MB_PROT_NONE);
				}
			}
			i = j;
			continue;
		}
		if (b->handle.lazy && prot == MB_PROT_NONE) {
			/* A run of a lazy block given no access: only its committed pages
			 * can be told so - VirtualProtect refuses a range with an
			 * uncommitted page in it and changes NONE of it, which left the
			 * pages the guest gave up accessible (2026-10-18). The uncommitted
			 * ones have no access already. */
			for (size_t k = i; k < j; ) {
				if (b->pages[k].uncommitted) { note_prot(b, k, MB_PROT_NONE); k++; continue; }
				size_t e = k + 1;
				while (e < j && !b->pages[e].uncommitted) e++;
				mb_range sub = { b->addr.start + (k << MB_PAGESHIFT), (e - k) << MB_PAGESHIFT };
				if (protect_run(b, sub, prot) != 0) protect_refused(b, sub, prot, k, e);
				for (size_t m = k; m < e; m++) note_prot(b, m, prot);
				k = e;
			}
			i = j;
			continue;
		}
		if (protect_run(b, r, prot) != 0) protect_refused(b, r, prot, i, j);
		for (size_t k = i; k < j; k++) note_prot(b, k, prot);
		i = j;
	}
}

/* A guest fault on a page of a lazy block that its commit was refused for:
 * commit it now and give it its protection, so the access that faulted runs
 * again (chimera#166). False when the page is not such a page - committed, or
 * one the guest may not touch this way, which are the other handlers' - and
 * false with *oom set when the OS refuses again: the host is out of memory,
 * and the fault is reported as that rather than as the core crashing. */
bool mb_block_commit_on_fault(mb_block *b, uintptr_t addr, bool write, bool *oom) {
	if (!b->handle.lazy || !b->swapped_in || !mb_range_contains(b->addr, addr)) return false;
	const size_t pi = (addr - b->addr.start) >> MB_PAGESHIFT;
	if (!b->pages[pi].uncommitted) return false;   /* a look before the lock */
	mb_block_track_lock(b);
	bool served = false;
	mb_page *p = &b->pages[pi];
	const uint8_t st = p->status;
	const bool allowed = st != MB_ST_FREE && st != MB_ST_NONE
		&& (!write || st == MB_ST_RW || st == MB_ST_RWX || st == MB_ST_RWSTACK);
	if (p->uncommitted && allowed) {
		if (ensure_committed(b, pi, 1) == 0) {
			refresh_range(b, pi, 1);
			served = true;
		} else if (oom) {
			*oom = true;
		}
	}
	mb_block_track_unlock(b);
	return served;
}

static void refresh_all(mb_block *b) { refresh_range(b, 0, b->npages); }

/* Pages whose protection an operation changed, refreshed as runs.
 *
 * A delta's lists come in ascending page order, so consecutive changed pages
 * make one run and the first page that is skipped - or whose protection did
 * not change - closes it. A page whose protection did NOT change is not
 * refreshed at all: the OS already has what mb_page_native_prot says, which
 * is the same invariant load_state relies on. */
typedef struct { size_t start, last; bool open; } prot_run;

static void run_note(mb_block *b, prot_run *run, size_t i) {
	if (run->open && i == run->last + 1) { run->last = i; return; }
	if (run->open) refresh_range(b, run->start, run->last - run->start + 1);
	run->start = run->last = i;
	run->open = true;
}

static void run_close(mb_block *b, prot_run *run) {
	if (run->open) refresh_range(b, run->start, run->last - run->start + 1);
	run->open = false;
}

/* ---- range validation ---- */

/* Returns page index start, or SIZE_MAX on EINVAL. */
static size_t validate(mb_block *b, mb_range addr, size_t *pcount) {
	/* Compared as lengths, never as ends: start + size wraps for a size near
	 * 2^64 (a negative length a core worked out, which musl passes on as it
	 * is), and a wrapped end passed every test here while the page count ran
	 * the loops far off the page arrays - on Windows an access violation in
	 * the host, not a guest death. */
	if (addr.size == 0 || addr.start < b->addr.start
		|| addr.start - b->addr.start > b->addr.size
		|| addr.size > b->addr.size - (addr.start - b->addr.start)
		|| addr.start != mb_align_down(addr.start) || addr.size != mb_align_down(addr.size))
		return (size_t)-1;
	*pcount = addr.size >> MB_PAGESHIFT;
	return (addr.start - b->addr.start) >> MB_PAGESHIFT;
}

/* A page whose ALLOCATION changes inside an epoch has to enter that epoch's
 * delta exactly as a written one does.
 *
 * A write is not the only way a page stops holding what the epoch began with.
 * mmap hands the guest a page that was free, munmap takes one away and ZEROES
 * it on the way out, mprotect turns a read-only page writable - and none of
 * those goes through the fault handler, so none of them lifted the epoch's hold
 * or copied a pre-image. The status list already said what the allocation map
 * DID; without this the delta carries the new shape of the machine and not the
 * bytes that came with it.
 *
 * The one that bites is munmap. A guest's heap gives pages back and takes them
 * again all day, and musl hands fresh anonymous memory to malloc on the promise
 * that it reads as zero. Replay a delta that only recorded the page moving and
 * it comes back holding what it held BEFORE it was freed - which the guest then
 * hands out as fresh memory. That is a seek backwards on a big core dying a
 * hundred frames later inside somebody's std::map, with nothing to connect the
 * two.
 *
 * The pre-image depends on what the page WAS. One the epoch tracks is captured
 * the way a write would capture it. A free page reads as zero and that is its
 * pre-image. One that is mapped but untracked (read-only, executable) holds
 * real bytes that nothing else will copy, so they are copied here. */
static void epoch_note_status_change(mb_block *b, size_t i, uint8_t to) {
	mb_page *p = &b->pages[i];
	if (!b->epoch_active || p->status == to) return;
	/* The allocation map's half of the delta. Recorded as it happens rather
	 * than found by comparing the whole map against a copy of it taken when the
	 * epoch opened - that copy was half a megabyte a frame on a big machine,
	 * and the comparison was another pass over every page there is. */
	if (!bits_get(b->stat_bits, i)) {
		bits_set(b->stat_bits, i);
		b->epoch_status[i] = p->status;
		b->epoch_nstat++;
	}
	if (p->invisible) return;
	if (epoch_tracks(p)) {
		mb_block_epoch_capture(b, i, mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)));
		return;
	}
	if (p->epoch_dirty) return;              /* already spoken for this epoch */
	p->epoch_dirty = true;
	bits_set(b->epoch_bits, i);
	b->epoch_ndirty++;
}

/* apply a uniform status to a page range and refresh */
static void set_protections(mb_block *b, size_t pstart, size_t pcount, uint8_t status) {
	for (size_t i = pstart; i < pstart + pcount; i++) epoch_note_status_change(b, i, status);
	for (size_t i = pstart; i < pstart + pcount; i++) note_status(b, i, status);
	refresh_range(b, pstart, pcount);
#ifdef _WIN32
	/* A Windows stack reports nothing, so what it did is found by comparing it
	 * with what it held - and that has to be kept now, while the content still
	 * IS the baseline. See get_stack_dirty. */
	for (size_t i = pstart; i < pstart + pcount; i++)
		if (b->pages[i].compared)
			mb_page_maybe_snapshot(&b->pages[i], mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)));
#endif
}

/* ---- Windows: a stack, read rather than watched ----------------------------
 *
 * Every other page reports its own first write, by faulting. A stack cannot -
 * see mb_page_native_prot - so what a stack did is found by looking at it.
 *
 * The alternative was to call a stack written whether or not it was, which is
 * correct and costs everything: ares gives a Game Boy nineteen coroutines a
 * stack of their own, 2.6MB of them, and all of it went into every delta. Seven
 * hundred frames of history was 268MB where Linux made 110MB, and capturing a
 * frame cost 74% of the run where Linux paid 20%. Almost none of those pages had
 * changed. Reading a few megabytes is nothing beside writing them.
 *
 * Two comparisons, against two baselines. `dirty` means "differs from the
 * sealed image", which is the snapshot taken when the page became a stack.
 * `epoch_dirty` means "changed since the last frame was described", which is
 * the shadow. Both are exact, and both are more honest than a fault bit, which
 * stays set when a page is written and then put back. */
#ifdef _WIN32
static bool stack_page_is_baseline(const mb_page *p, const void *live) {
	if (p->snap_kind == MB_SNAP_DATA) return memcmp(live, p->snap_data, MB_PAGESIZE) == 0;
	if (p->snap_kind == MB_SNAP_ZERO) {
		const uint64_t *w = (const uint64_t *)live;
		for (size_t k = 0; k < MB_PAGESIZE / sizeof(uint64_t); k++) if (w[k]) return false;
		return true;
	}
	return false;  /* no baseline to be equal to */
}
#endif

/* What every stack differs from the baseline in. Must run before anything that
 * READS a page's dirtiness - a savestate, a seal - and before anything that
 * changes a stack page's status, since a page that stops being a stack has to
 * carry the truth out with it. The range form is for those last: a guest
 * allocates constantly and none of it needs the whole set compared. No-op on
 * Linux, where a stack faults like everything else. */
#ifdef _WIN32
static void stack_dirty_page(mb_block *b, size_t i) {
	mb_page *p = &b->pages[i];
	if (p->invisible || p->uncommitted) return;
	set_dirty(b, i, !stack_page_is_baseline(
		p, (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT))));
}
#endif

static void get_stack_dirty_range(mb_block *b, size_t ps, size_t pcount) {
#ifdef _WIN32
	if (!b->swapped_in) return;
	for (size_t i = ps; i < ps + pcount; i++)
		if (bits_get(b->stack_bits, i)) stack_dirty_page(b, i);
#else
	(void)b; (void)ps; (void)pcount;
#endif
}

static void get_stack_dirty(mb_block *b) {
#ifdef _WIN32
	if (!b->swapped_in) return;
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->stack_bits[w];
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			stack_dirty_page(b, i);
		}
	}
#else
	(void)b;
#endif
}

/* Every stack page's shadow is what it held when the epoch OPENED - exactly
 * as a hot page's is (mb_block_epoch_begin) - so the comparison when the
 * delta is saved is the end of the frame against its start and nothing else.
 *
 * It used to be only what the page held when the last DELTA was written, on the
 * reasoning that a stale shadow is a frame behind and a frame behind costs a
 * page too many, never a page too few. That is wrong whenever the stale bytes
 * EQUAL the new ones, and determinism makes that common rather than rare: a
 * frame captured as an anchor, a state loaded, a delta applied, an epoch given
 * up - each leaves the shadow describing an earlier moment, and a stack that
 * returns to that moment's bytes is called unchanged. The delta leaves out a
 * page that changed, and the next restore pairs a stack from one moment with a
 * heap from another. ares met it on Windows as a coroutine resumed at its entry
 * point after the heap had struck it from the thread list (ThreadNotFound), and
 * as jumps into data (issue #64); test_delta pins both shapes.
 *
 * Compared before it is copied, so a stack page nobody touched costs one
 * comparison here as it does at the end of the frame. No-op on Linux, where a
 * stack faults like everything else. */
static void stack_shadows_describe_now(mb_block *b) {
#ifdef _WIN32
	if (!b->swapped_in) return;
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->stack_bits[w];
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			mb_page *p = &b->pages[i];
			if (!p->shadow || p->invisible || p->uncommitted) continue;
			const void *live = (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
			if (memcmp(live, p->shadow, MB_PAGESIZE) != 0) memcpy(p->shadow, live, MB_PAGESIZE);
		}
	}
#else
	(void)b;
#endif
}

/* And what each of them did since the epoch opened, which is what this delta
 * owes. The shadow was set when the epoch opened (stack_shadows_describe_now),
 * so this is the end of the frame against its start. It is rewritten only where
 * it differs, so a stack page nobody touched costs one comparison and no
 * copying at all - and most of a coroutine stack is never touched. */
static void get_stack_epoch(mb_block *b) {
#ifdef _WIN32
	if (!b->swapped_in || !b->epoch_active) return;
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->stack_bits[w];
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			mb_page *p = &b->pages[i];
			if (!epoch_tracks(p) || p->uncommitted) continue;
			const void *live = (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
			/* No shadow means nothing has ever compared this page - it was
			 * mapped since - so everything in it is owed. */
			if (p->shadow && memcmp(live, p->shadow, MB_PAGESIZE) == 0) continue;
			if (!p->shadow) p->shadow = mb_snap_alloc();
			if (p->shadow) memcpy(p->shadow, live, MB_PAGESIZE);
			if (p->epoch_dirty) continue;
			p->epoch_dirty = true;
			bits_set(b->epoch_bits, i);
			b->epoch_ndirty++;
		}
	}
#else
	(void)b;
#endif
}

/* ---- allocation ops ---- */

static void free_pages(mb_block *b, size_t ps, size_t pcount, bool advise_only);

/* zero_overlap (spec v3 MAP_FIXED): pages already allocated in the range come
 * back zero-filled, as a fresh mapping would - the same zeroing and dirty
 * bookkeeping as MADV_DONTNEED, run by allocated stretch. Without it (v2, brk,
 * the loader) the overlap keeps its bytes and only its protection changes. */
static int mmap_fixed_impl(mb_block *b, mb_range addr, mb_prot prot, bool no_replace, bool zero_overlap) {
	size_t pcount, ps = validate(b, addr, &pcount);
	if (ps == (size_t)-1) return -EINVAL;
	if (no_replace)
		for (size_t i = ps; i < ps + pcount; i++)
			if (b->pages[i].status != MB_ST_FREE) return -EEXIST;
	if (zero_overlap) {
		get_stack_dirty_range(b, ps, pcount);
		for (size_t i = ps; i < ps + pcount;) {
			if (b->pages[i].status == MB_ST_FREE) { i++; continue; }
			size_t j = i;
			while (j < ps + pcount && b->pages[j].status != MB_ST_FREE) j++;
			free_pages(b, i, j - i, true);
			i = j;
		}
	}
	set_protections(b, ps, pcount, prot_status(prot));
	return 0;
}

int mb_block_mmap_fixed(mb_block *b, mb_range addr, mb_prot prot, bool no_replace) {
	mb_block_track_lock(b);
	const int r = mmap_fixed_impl(b, addr, prot, no_replace, false);
	mb_block_track_unlock(b);
	return r;
}

/* Whether a whole range is Free (and inside the block): the v3 mmap hint
 * check. Unaligned or out-of-block hints are not free - the caller then
 * places best-fit instead. */
bool mb_block_host_can(mb_block *b, uintptr_t addr, uintptr_t len, bool write, bool guest_asks) {
	if (len == 0) return true;
	if (addr < b->addr.start || addr - b->addr.start >= b->addr.size
		|| len > b->addr.size - (addr - b->addr.start)) return false;
	const size_t first = (addr - b->addr.start) >> MB_PAGESHIFT;
	const size_t last = (addr - b->addr.start + len - 1) >> MB_PAGESHIFT;
	for (size_t i = first; i <= last; i++) {
		const uint8_t s = b->pages[i].status;
		if (s == MB_ST_FREE) return false;
		const bool can = write ? (s == MB_ST_RW || s == MB_ST_RWX || s == MB_ST_RWSTACK)
		                       : (s == MB_ST_R || s == MB_ST_RW || s == MB_ST_RX || s == MB_ST_RWX || s == MB_ST_RWSTACK);
		if (!can && !guest_asks) return false;
	}
	return true;
}

/* For host code that only reads the guest's bytes - a frontend's memory
 * tools, between frames. Read through the guest's own view, a page the guest
 * made no-access faults, and the fault is passed to the guest's handler
 * (MACHINE-SPEC, "Guest fault forwarding"): RPCS3's texture cache watches
 * pages that way, and its handler writes the picture back into memory, so a
 * RAM search open or closed made a movie play differently (engine analysis,
 * 2026-10-18). The mirror shows the same bytes and never faults, whatever the
 * guest asked for. A page the guest gave back reads as zeros there, as it was
 * zeroed (zero_run).
 *
 * A lazy block (Windows, over 4 GiB) backs a page only when the guest first
 * maps it, and an unbacked page cannot be read through either view. Such
 * pages get memory in the mirror alone, which reads zero, as the guest's view
 * would once it had any; they stay marked uncommitted, so the guest's first
 * use commits them as before (committing a committed mirror page again is
 * allowed). Committed pages stay committed for the block's life, so the
 * pointer stays good until the block is freed. */
const void *mb_block_read_view(mb_block *b, uintptr_t addr, uintptr_t len) {
	if (len == 0 || addr < b->addr.start || addr - b->addr.start >= b->addr.size
		|| len > b->addr.size - (addr - b->addr.start)) return NULL;
	if (b->handle.lazy) {
		mb_block_track_lock(b);
		const size_t first = (addr - b->addr.start) >> MB_PAGESHIFT;
		const size_t last = (addr - b->addr.start + len - 1) >> MB_PAGESHIFT;
		size_t i = first;
		bool backed = true;
		while (backed && i <= last) {
			if (!b->pages[i].uncommitted) { i++; continue; }
			size_t j = i + 1;
			while (j <= last && b->pages[j].uncommitted) j++;
			mb_range m = { mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)), (j - i) << MB_PAGESHIFT };
			if (mb_pal_commit(b->handle, m, MB_PROT_RW) != 0) backed = false;
			i = j;
		}
		mb_block_track_unlock(b);
		if (!backed) return NULL;
	}
	if (b->handle.pieces) {
		/* remembered, so no piece under it is given back */
		const size_t first = (addr - b->addr.start) >> MB_PAGESHIFT;
		const size_t end = ((addr - b->addr.start + len - 1) >> MB_PAGESHIFT) + 1;
		mb_block_track_lock(b);
		const bool known = mb_read_views_note(&b->read_views, &b->nread_views, first, end);
		mb_block_track_unlock(b);
		if (!known) return NULL;   /* not remembered: its pieces could go */
	}
	return (const void *)mirror_addr(b, addr);
}

/* Records the pages [first, end) in a list of read views, merged with every
 * view it overlaps or touches, so that the list stays as short as the ranges
 * read allow: a memory tool reading address after address, each one a new
 * entry before, made a list that every free walked (2026-12-15). A merge
 * pins exactly the pages its parts did. False when there was no memory to
 * grow the list, which is left as it was. */
bool mb_read_views_note(size_t (**views)[2], size_t *n, size_t first, size_t end) {
	size_t lo = first, hi = end;
	size_t merged = 0;
	for (size_t v = 0; v < *n; ) {
		size_t *r = (*views)[v];
		if (merged == 0 && r[0] <= lo && hi <= r[1]) return true;   /* already there whole */
		if (r[0] <= hi && lo <= r[1]) {
			/* overlaps or touches: take it in, and drop it from the list */
			if (r[0] < lo) lo = r[0];
			if (r[1] > hi) hi = r[1];
			(*views)[v][0] = (*views)[*n - 1][0];
			(*views)[v][1] = (*views)[*n - 1][1];
			(*n)--;
			merged++;
			v = 0;   /* the wider range may now touch one already passed */
			continue;
		}
		v++;
	}
	if (merged == 0) {
		size_t (*grown)[2] = realloc(*views, (*n + 1) * sizeof *grown);
		if (grown == NULL) return false;
		*views = grown;
	}
	/* a merge freed at least one slot, so there is room without growing */
	(*views)[*n][0] = lo;
	(*views)[*n][1] = hi;
	(*n)++;
	return true;
}

/* For host code that only COPIES the guest's bytes out - a frontend's memory
 * tools, Lua, RAM Watch - and keeps no pointer: the bytes [addr, addr+len)
 * into dst, through the mirror as mb_block_read_view reads them, so a page
 * the guest protected does not fault. Unlike a read view it gives memory to
 * nothing and remembers nothing: a page of a lazy block with no memory behind
 * it reads as zeros (page_bytes) and stays without any, and no piece is kept
 * from being given back afterwards (2026-12-15). -EINVAL outside the block. */
int mb_block_read_copy(mb_block *b, uintptr_t addr, uintptr_t len, void *dst) {
	if (len == 0 || addr < b->addr.start || addr - b->addr.start >= b->addr.size
		|| len > b->addr.size - (addr - b->addr.start)) return -EINVAL;
	uint8_t *out = (uint8_t *)dst;
	if (!b->handle.lazy) {
		/* every page has memory behind it for the block's life */
		memcpy(out, (const void *)mirror_addr(b, addr), len);
		return 0;
	}
	/* A lazy block's pages gain and lose memory as the guest maps and frees
	 * them, so each run is copied under the lock that changes them, a
	 * megabyte at a time so a long copy does not keep the guest's fault
	 * handler waiting. */
	const uintptr_t chunk = (uintptr_t)256 << MB_PAGESHIFT;
	uintptr_t at = addr;
	const uintptr_t end = addr + len;
	while (at < end) {
		const uintptr_t stop = end - at > chunk ? at + chunk : end;
		mb_block_track_lock(b);
		while (at < stop) {
			const size_t i = (at - b->addr.start) >> MB_PAGESHIFT;
			const uintptr_t page_end = b->addr.start + ((uintptr_t)(i + 1) << MB_PAGESHIFT);
			const uintptr_t n = (page_end < stop ? page_end : stop) - at;
			memcpy(out, (const uint8_t *)page_bytes(b, i) + (at & (MB_PAGESIZE - 1)), n);
			out += n;
			at += n;
		}
		mb_block_track_unlock(b);
	}
	return 0;
}

bool mb_block_range_is_free(mb_block *b, mb_range addr) {
	mb_block_track_lock(b);
	size_t pcount, ps = validate(b, addr, &pcount);
	bool free = ps != (size_t)-1;
	for (size_t i = ps; free && i < ps + pcount; i++)
		if (b->pages[i].status != MB_ST_FREE) free = false;
	mb_block_track_unlock(b);
	return free;
}


/* A big request is served from the TOP of the arena, a small one from the
 * bottom. Best fit alone is not enough over a long run: a machine that
 * compiles code takes a few hundred megabytes, gives them back, and takes
 * them again a hundred times, between thousands of small allocations. The
 * small ones eventually land inside a returned big hole, and from then on no
 * big request fits although gigabytes are free. Keeping the two ends apart
 * costs nothing and keeps the large holes whole.
 *
 * "Big" is a size no ordinary allocation reaches; the arena has room for many
 * of them either way. */
#define MB_BIG_REQUEST_PAGES (4096) /* 16 MiB */

/* Whether group g (whole, and inside [lo, hi)) is all taken / all Free. */
static bool group_taken(const mb_block *b, size_t first, size_t lo, size_t hi) {
	return (first & MB_GROUP_MASK) == 0 && first >= lo && first + MB_GROUP_PAGES <= hi
		&& b->group_free[first >> MB_GROUP_SHIFT] == 0;
}
static bool group_all_free(const mb_block *b, size_t first, size_t lo, size_t hi) {
	return (first & MB_GROUP_MASK) == 0 && first >= lo && first + MB_GROUP_PAGES <= hi
		&& b->group_free[first >> MB_GROUP_SHIFT] == MB_GROUP_PAGES;
}

/* best-fit free run inside an arena; returns start page index or SIZE_MAX.
 * The answer is exactly the page-by-page walk's (where a guest's memory lands
 * is part of the machine, so it must never move): group_free only lets the
 * walk cross a whole group it already knows the answer for in one step. */
/* (status_map holds each page's status packed, a byte a page against the
 * 40-byte page record: the same answer for a fortieth of the reading) */
static size_t find_free_pages(mb_block *b, size_t arena_start, size_t arena_count, size_t npages) {
	size_t end = arena_start + arena_count;
	if (npages >= MB_BIG_REQUEST_PAGES) {
		/* the highest run that fits, so the low end stays free for the rest */
		size_t i = end, run_end = end;
		while (i > arena_start) {
			if (i >= MB_GROUP_PAGES && group_taken(b, i - MB_GROUP_PAGES, arena_start, end)) {
				i -= MB_GROUP_PAGES; /* every page of it taken: the run ends below it */
				run_end = i;
				continue;
			}
			if (i >= MB_GROUP_PAGES && run_end - (i - MB_GROUP_PAGES) < npages
				&& group_all_free(b, i - MB_GROUP_PAGES, arena_start, end)) {
				i -= MB_GROUP_PAGES; /* all Free, and the run still too short within it */
				continue;
			}
			i--;
			if (b->status_map[i] != MB_ST_FREE) { run_end = i; continue; }
			if (run_end - i >= npages) return run_end - npages;
		}
		return (size_t)-1;
	}
	size_t best = (size_t)-1, best_len = (size_t)-1;
	size_t i = arena_start;
	while (i < end) {
		if (b->status_map[i] == MB_ST_FREE) {
			size_t j = i;
			while (j < end && b->status_map[j] == MB_ST_FREE) {
				if (group_all_free(b, j, arena_start, end)) j += MB_GROUP_PAGES;
				else j++;
			}
			size_t len = j - i;
			if (len >= npages && len < best_len) { best = i; best_len = len; }
			i = j;
		} else if (group_taken(b, i, arena_start, end)) i += MB_GROUP_PAGES;
		else i++;
	}
	return best;
}

static mb_sword mmap_impl(mb_block *b, mb_range addr, mb_prot prot, mb_range arena, bool no_replace, bool zero_overlap) {
	if (addr.size == 0) return -EINVAL;
	if (addr.start == 0) {
		if (addr.size != mb_align_down(addr.size)) return -EINVAL;
		size_t acount, as = validate(b, arena, &acount);
		if (as == (size_t)-1) return -EINVAL;
		size_t ps = find_free_pages(b, as, acount, addr.size >> MB_PAGESHIFT);
		if (ps == (size_t)-1) {
			/* A refusal here is a machine dying for want of address space, and
			 * "out of memory" alone never says whether the arena is full or
			 * merely in pieces. Say which. */
			size_t freeP = 0, run = 0, best = 0;
			for (size_t i = as; i < as + acount; i++) {
				if (b->pages[i].status == MB_ST_FREE) { freeP++; run++; if (run > best) best = run; }
				else run = 0;
			}
			mb_diag_banner("arena exhausted");
			mb_diag("[mmap] %zu MiB wanted; arena %zu MiB, %zu MiB free, largest run %zu MiB\n",
			        (size_t)(addr.size >> 20), (size_t)((acount << MB_PAGESHIFT) >> 20),
			        (size_t)((freeP << MB_PAGESHIFT) >> 20), (size_t)((best << MB_PAGESHIFT) >> 20));
			/* and what is holding it: the largest occupied runs, which is
			 * usually one or two structures a core reserved and never gave back */
			for (int shown = 0; shown < 6; shown++) {
				size_t bs = 0, bl = 0, i = as;
				static size_t reported[6]; /* skip the ones already named */
				while (i < as + acount) {
					if (b->pages[i].status == MB_ST_FREE) { i++; continue; }
					size_t j = i;
					while (j < as + acount && b->pages[j].status != MB_ST_FREE) j++;
					bool seen = false;
					for (int k = 0; k < shown; k++) if (reported[k] == i) seen = true;
					if (!seen && j - i > bl) { bl = j - i; bs = i; }
					i = j;
				}
				if (bl == 0) break;
				reported[shown] = bs;
				mb_diag("[mmap]   %zu MiB at +%zu MiB\n", (size_t)((bl << MB_PAGESHIFT) >> 20),
				        (size_t)(((bs - as) << MB_PAGESHIFT) >> 20));
			}
			return -ENOMEM;
		}
		set_protections(b, ps, addr.size >> MB_PAGESHIFT, prot_status(prot));
		return (mb_sword)(b->addr.start + (ps << MB_PAGESHIFT));
	} else {
		int r = mmap_fixed_impl(b, addr, prot, no_replace, zero_overlap);
		return r != 0 ? r : (mb_sword)addr.start;
	}
}

mb_sword mb_block_mmap(mb_block *b, mb_range addr, mb_prot prot, mb_range arena, bool no_replace, bool zero_overlap) {
	mb_block_track_lock(b);
	const mb_sword r = mmap_impl(b, addr, prot, arena, no_replace, zero_overlap);
	mb_block_track_unlock(b);
	return r;
}

static int mprotect_impl(mb_block *b, mb_range addr, mb_prot prot) {
	size_t pcount, ps = validate(b, addr, &pcount);
	if (ps == (size_t)-1) return -EINVAL;
	get_stack_dirty_range(b, ps, pcount);
	for (size_t i = ps; i < ps + pcount; i++)
		if (b->pages[i].status == MB_ST_FREE) return -ENOMEM;
	set_protections(b, ps, pcount, prot_status(prot));
	return 0;
}

int mb_block_mprotect(mb_block *b, mb_range addr, mb_prot prot) {
	mb_block_track_lock(b);
	const int r = mprotect_impl(b, addr, prot);
	mb_block_track_unlock(b);
	return r;
}

/* Zeros over a run of pages. A long run goes back to the OS instead, which
 * reads back as zeros in both views (Linux: a hole punched in the block's
 * memfd): memory the guest gave up is given up. A short run, and one the OS
 * will not take back (Windows), is written over. */
#define RELEASE_MIN_PAGES 16
static void zero_run(mb_block *b, size_t start, size_t count) {
	if (count == 0) return;
	if (count >= RELEASE_MIN_PAGES && !b->handle.pieces
		&& mb_pal_release(b->handle, start << MB_PAGESHIFT, count << MB_PAGESHIFT) == 0) return;
	memset((void *)mirror_addr(b, b->addr.start + (start << MB_PAGESHIFT)), 0, count << MB_PAGESHIFT);
}

/* A block of pieces (pal_win.c) gives a piece back to the OS when every page
 * in it is Free: unmapped from both views, its section closed, its pages
 * uncommitted again and read as zeros (page_bytes) until the guest maps
 * there and they are committed afresh. Not a piece with a hot page (it is
 * compared through the mirror every frame) or an invisible one, nor one a
 * read view points into (mb_block_read_view promised that pointer). Before,
 * a lazy block kept every page the guest had ever used until it was freed
 * whole (2026-10-18). */
static void release_free_pieces(mb_block *b, size_t ps, size_t pcount) {
	const size_t per = (size_t)(mb_pal_release_unit(b->handle) >> MB_PAGESHIFT);
	if (per == 0 || pcount == 0) return;
	for (size_t k = ps / per; k * per < ps + pcount && k * per < b->npages; k++) {
		const size_t first = k * per, end = first + per < b->npages ? first + per : b->npages;
		bool give = false;
		for (size_t i = first; i < end; i++) {
			const mb_page *p = &b->pages[i];
			if (p->status != MB_ST_FREE || p->hot || p->invisible) { give = false; break; }
			if (!p->uncommitted) give = true;
		}
		for (size_t v = 0; give && v < b->nread_views; v++)
			if (b->read_views[v][0] < end && first < b->read_views[v][1]) give = false;
		if (!give) continue;
		if (mb_pal_release(b->handle, first << MB_PAGESHIFT, (end - first) << MB_PAGESHIFT) != 0) continue;
		for (size_t i = first; i < end; i++) {
			b->pages[i].uncommitted = true;
			note_prot(b, i, MB_PROT_NONE);
		}
	}
}

/* zero + free (munmap) or keep-allocated (madvise dontneed) */
static void free_pages(mb_block *b, size_t ps, size_t pcount, bool advise_only) {
	size_t run_start = ps, run = 0;   /* pages still to be zeroed, in a row */
	for (size_t i = ps; i < ps + pcount; i++) {
		uintptr_t maddr = mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
		/* the zeroing below goes through the mirror and never faults, so a state
		 * being taken in the background would keep the zeros - munmap and
		 * MADV_DONTNEED are how malloc gives memory back */
		mb_block_plan_capture(b, i);
		mb_page_maybe_snapshot(&b->pages[i], maddr);
		/* before the zeroing below, not after: an open epoch's pre-image of
		 * this page is what it held while the guest still had it */
		epoch_note_status_change(b, i, MB_ST_FREE);
		/* A page that still holds the zeros it was sealed with (clean, with a
		 * zero baseline) is zero already. Writing zeros over it gave memory to
		 * pages nothing had touched: RPCS3 gives back 4 GiB of untouched
		 * reservation at boot, and that wrote 4 GiB (2026-10-18). */
		const mb_page *p = &b->pages[i];
		const bool zero_already = p->uncommitted
			|| (!p->dirty && !p->invisible && p->snap_kind == MB_SNAP_ZERO);
		if (zero_already) { zero_run(b, run_start, run); run = 0; }
		else { if (run == 0) run_start = i; run++; }
		/* undirty pages whose sealed baseline was already zero */
		set_dirty(b, i, !b->pages[i].invisible && b->pages[i].snap_kind != MB_SNAP_ZERO);
	}
	zero_run(b, run_start, run);
	if (advise_only) refresh_range(b, ps, pcount);
	else {
		set_protections(b, ps, pcount, MB_ST_FREE);
		if (b->handle.pieces) release_free_pieces(b, ps, pcount);
	}
}

static int munmap_impl(mb_block *b, mb_range addr, bool advise_only) {
	size_t pcount, ps = validate(b, addr, &pcount);
	if (ps == (size_t)-1) return -EINVAL;
	get_stack_dirty_range(b, ps, pcount);
	for (size_t i = ps; i < ps + pcount; i++)
		if (b->pages[i].status == MB_ST_FREE) return -EINVAL;
	free_pages(b, ps, pcount, advise_only);
	return 0;
}

int mb_block_munmap(mb_block *b, mb_range addr) {
	mb_block_track_lock(b);
	const int r = munmap_impl(b, addr, false);
	mb_block_track_unlock(b);
	return r;
}

int mb_block_madvise_dontneed(mb_block *b, mb_range addr) {
	mb_block_track_lock(b);
	const int r = munmap_impl(b, addr, true);
	mb_block_track_unlock(b);
	return r;
}

/* in-place mremap only (grow needs following pages free; shrink munmaps tail) */
static mb_sword mremap_impl(mb_block *b, mb_range addr, uintptr_t new_size, mb_range arena) {
	(void)arena;
	if (addr.size == 0 || new_size == 0) return -EINVAL;
	if (addr.start == 0) return -ENOSYS; /* move path unreachable in the reference */
	size_t pcount, ps = validate(b, addr, &pcount);
	if (ps == (size_t)-1) return -EINVAL;
	if (new_size > addr.size) {
		mb_range full = { addr.start, new_size };
		size_t fcount, fs = validate(b, full, &fcount);
		if (fs == (size_t)-1) return -EINVAL;
		for (size_t i = ps; i < ps + pcount; i++)
			if (b->pages[i].status == MB_ST_FREE) return -EINVAL;
		for (size_t i = ps + pcount; i < fs + fcount; i++)
			if (b->pages[i].status != MB_ST_FREE) return -EEXIST;
		set_protections(b, ps + pcount, fcount - pcount, b->pages[ps].status);
		return (mb_sword)addr.start;
	} else {
		for (size_t i = ps; i < ps + pcount; i++)
			if (b->pages[i].status == MB_ST_FREE) return -EINVAL;
		mb_range tail = { addr.start + new_size, addr.size - new_size };
		int r = munmap_impl(b, tail, false);
		return r != 0 ? r : (mb_sword)addr.start;
	}
}

mb_sword mb_block_mremap(mb_block *b, mb_range addr, uintptr_t new_size, mb_range arena) {
	mb_block_track_lock(b);
	const mb_sword r = mremap_impl(b, addr, new_size, arena);
	mb_block_track_unlock(b);
	return r;
}

/* v3 MAYMOVE grow: relocate to a best-fit free range when growing in place is
 * blocked. Contents move with their per-page protection; the new pages are
 * marked dirty (a write through the mirror notifies a pending plan, so this
 * tells it, exactly as copy_from_external does); invisibility moves with the
 * page. The old range is freed. Shrink never moves (handled above). */
static mb_sword mremap_move_impl(mb_block *b, mb_range addr, uintptr_t new_size, mb_range arena) {
	size_t pcount, ps = validate(b, addr, &pcount);
	if (ps == (size_t)-1 || addr.size == 0 || new_size == 0) return -EINVAL;
	if (new_size != mb_align_down(new_size)) return -EINVAL;   /* as the grow path's validate demands */
	for (size_t i = ps; i < ps + pcount; i++)
		if (b->pages[i].status == MB_ST_FREE) return -EINVAL;
	size_t acount, as = validate(b, arena, &acount);
	if (as == (size_t)-1) return -EINVAL;
	size_t nps = find_free_pages(b, as, acount, new_size >> MB_PAGESHIFT);
	if (nps == (size_t)-1) return -ENOMEM;
	/* A commit Windows refuses (chimera#166) leaves the pages uncommitted on
	 * purpose; the copy below is the HOST writing them, not a guest access the
	 * fault path would commit on demand, so a refusal must stop the move here,
	 * with nothing changed. */
	if (ensure_committed(b, nps, new_size >> MB_PAGESHIFT) != 0) return -ENOMEM;
	for (size_t k = 0; k < (new_size >> MB_PAGESHIFT); k++) {
		size_t si = (k < pcount) ? ps + k : ps + pcount - 1;
		uint8_t st = b->pages[si].status;
		set_protections(b, nps + k, 1, st);
		b->pages[nps + k].invisible = b->pages[si].invisible;
		mb_block_plan_capture(b, nps + k); set_dirty(b, nps + k, true); page_cool(b, nps + k);
		void *dst = (void *)mirror_addr(b, b->addr.start + ((nps + k) << MB_PAGESHIFT));
		/* an uncommitted page reads back zero with nothing behind its mirror */
		if (k < pcount && !b->pages[ps + k].uncommitted)
			memcpy(dst, (const void *)mirror_addr(b, b->addr.start + ((ps + k) << MB_PAGESHIFT)), MB_PAGESIZE);
		else
			memset(dst, 0, MB_PAGESIZE);
	}
	munmap_impl(b, addr, false);
	return (mb_sword)(b->addr.start + (nps << MB_PAGESHIFT));
}

mb_sword mb_block_mremap_maymove(mb_block *b, mb_range addr, uintptr_t new_size, mb_range arena, bool maymove) {
	mb_block_track_lock(b);
	mb_sword r;
	if (!maymove || new_size <= addr.size) {
		r = mremap_impl(b, addr, new_size, arena);
	} else {
		/* grow with a move allowed: in place when it fits (same answer as
		 * v2), relocate when blocked */
		r = mremap_impl(b, addr, new_size, arena);
		if (r == -EEXIST) r = mremap_move_impl(b, addr, new_size, arena);
	}
	mb_block_track_unlock(b);
	return r;
}

static int mark_invisible_impl(mb_block *b, mb_range addr) {
	if (b->sealed) { fprintf(stderr, "miniBox: mark_invisible after seal\n"); return -EINVAL; }
	size_t pcount, ps = validate(b, addr, &pcount);
	if (ps == (size_t)-1) return -EINVAL;
	for (size_t i = ps; i < ps + pcount; i++) { set_dirty(b, i, true); b->pages[i].invisible = true; }
	refresh_range(b, ps, pcount);
	return 0;
}

int mb_block_mark_invisible(mb_block *b, mb_range addr) {
	mb_block_track_lock(b);
	const int r = mark_invisible_impl(b, addr);
	mb_block_track_unlock(b);
	return r;
}

static int copy_from_external_impl(mb_block *b, const uint8_t *src, uintptr_t start, uintptr_t len) {
	mb_range r = { start, len };
	mb_range e = mb_range_align_expand(r);
	size_t pcount, ps = validate(b, e, &pcount);
	if (ps == (size_t)-1) return -EINVAL;
	if (ensure_committed(b, ps, pcount) != 0) return -ENOMEM;
	/* a write through the mirror: no fault tells a pending plan, so tell it */
	for (size_t i = ps; i < ps + pcount; i++) { mb_block_plan_capture(b, i); set_dirty(b, i, true); page_cool(b, i); }
	memcpy((void *)mirror_addr(b, start), src, len);
	return 0;
}

int mb_block_copy_from_external(mb_block *b, const uint8_t *src, uintptr_t start, uintptr_t len) {
	mb_block_track_lock(b);
	const int r = copy_from_external_impl(b, src, start, len);
	mb_block_track_unlock(b);
	return r;
}

/* Whether a page whose baseline is live memory reads back as zeros. The seal's
 * identity is what a CLEAN page gives a state load, and zeros written by the
 * guest are indistinguishable from a page never written - see mb_block_seal. */
static bool page_reads_back_zero(const mb_block *b, size_t i) {
	if (b->pages[i].uncommitted) return true;   /* nothing backs it; it reads zero */
	const uint64_t *w = (const uint64_t *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
	for (size_t k = 0; k < MB_PAGESIZE / sizeof(uint64_t); k++) if (w[k]) return false;
	return true;
}

/* ---- seal ---- */

static int seal_impl(mb_block *b) {
	if (b->sealed) { fprintf(stderr, "miniBox: already sealed\n"); return -EINVAL; }
	get_stack_dirty(b);
	/* the baseline is about to become the live image, so any epoch measured
	 * against the old one is meaningless */
	epoch_clear_impl(b);
	for (size_t i = 0; i < b->npages; i++) {
		if (b->pages[i].dirty && !b->pages[i].invisible) {
			page_cool(b, i);
			set_dirty(b, i, false);
			mb_snap_release(b->pages[i].snap_data);
			b->pages[i].snap_data = NULL;
			b->pages[i].snap_kind = MB_SNAP_NONE; /* live memory is the baseline */
#ifdef _WIN32
			/* except a Windows stack, which keeps a baseline of its own: nothing
			 * will report its writes, so they are found by comparing against it
			 * (as in set_protections) */
			if (b->pages[i].compared)
				mb_page_maybe_snapshot(&b->pages[i], mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)));
#endif
			/* A baseline that reads back as zeros IS a zero page, and saying so is
			 * not bookkeeping: NONE and ZERO are reverted differently. A state that
			 * has this page clean while the machine has it dirty is restored by
			 * memset for ZERO, and REFUSES THE WHOLE LOAD for NONE ("missing
			 * snapshot for dirty region"). Leaving a zero-filled page as NONE was
			 * therefore both a false difference between machines and a load that
			 * could not be undone.
			 *
			 * It made two boots of one core in one process disagree: Ruffle sealed
			 * 3 pages of 232,774 as ZERO in one boot and NONE in the other - an
			 * allocator had touched them with zeros on its way past - and those
			 * three tags changed the machine hash, so a 246 MB greenzone that had
			 * just restored 195 states restored 1 (chimera, 2026-09-16). */
			if (b->pages[i].snap_kind == MB_SNAP_NONE && page_reads_back_zero(b, i))
				b->pages[i].snap_kind = MB_SNAP_ZERO;
		}
	}
	refresh_all(b);
	/* a baseline whose pages may not all fault on their first write is no
	 * baseline: the machine cannot open (protect_refused) */
	if (b->protect_refused.size != 0) return -ENOMEM;
	b->sealed = true;

	mb_sha256 sh;
	mb_sha256_init(&sh);
	mb_sha256_update(&sh, &b->addr, sizeof(b->addr));
	for (size_t i = 0; i < b->npages; i++) {
		int32_t tag;
		switch (b->pages[i].snap_kind) {
			case MB_SNAP_NONE: tag = 1; mb_sha256_update(&sh, &tag, sizeof(tag)); break;
			case MB_SNAP_ZERO: tag = 2; mb_sha256_update(&sh, &tag, sizeof(tag)); break;
			case MB_SNAP_DATA:
				/* A Windows stack's snapshot is there to find its writes (above),
				 * not to name the machine. What sits in it at seal is whatever the
				 * boot left below the stack pointer - PPSSPP's is timer readings,
				 * different in every process - and hashing it made a state saved
				 * in one session refused in the next (issue #80). Such a page is
				 * hashed as the live-baseline page it is on every other host. */
				if (b->pages[i].compared) {
					tag = 1; mb_sha256_update(&sh, &tag, sizeof(tag));
				} else {
					mb_sha256_update(&sh, b->pages[i].snap_data, MB_PAGESIZE);
				}
				break;
		}
	}
	mb_sha256_final(&sh, b->hash);

	/* MB_SEAL_DUMP=<file>: what the hash above was taken over, page by page -
	 * address, status and snapshot kind, and the bytes of a DATA page and of a
	 * live page that does not read back zero - appended, so two seals that
	 * disagree can be compared, and two that agree compared byte for byte (the
	 * hash names a live page by a tag, not by its bytes). A diagnostic; off
	 * unless set. */
	const char *seal_dump = getenv("MB_SEAL_DUMP");
	if (seal_dump != NULL && *seal_dump) {
		FILE *df = fopen(seal_dump, "ab");
		if (df != NULL) {
			for (size_t i = 0; i < b->npages; i++) {
				/* The fourth word is what the page READS BACK AS, which the tag
				 * alone does not say: a NONE page whose live bytes are all zero is
				 * indistinguishable from a ZERO one to any state load, and telling
				 * those apart is the whole question when two seals disagree. */
				uint64_t rec[4] = { (uint64_t)(b->addr.start + (i << MB_PAGESHIFT)),
				                    (uint64_t)b->pages[i].status, (uint64_t)b->pages[i].snap_kind,
				                    (uint64_t)(page_reads_back_zero(b, i) ? 1 : 0) };
				fwrite(rec, sizeof(rec), 1, df);
				if (b->pages[i].snap_kind == MB_SNAP_DATA) fwrite(b->pages[i].snap_data, MB_PAGESIZE, 1, df);
				else if (b->pages[i].snap_kind == MB_SNAP_NONE && rec[3] == 0)
					fwrite((const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)), MB_PAGESIZE, 1, df);
			}
			fclose(df);
		}
	}
	return 0;
}

int mb_block_seal(mb_block *b) {
	mb_block_track_lock(b);
	const int r = seal_impl(b);
	mb_block_track_unlock(b);
	return r;
}

/* ---- introspection ---- */

size_t mb_block_page_len(const mb_block *b) { return b->npages; }

/* The sealed baseline's identity: what every clean page reads back as. Two
 * machines that disagree here cannot exchange states, however alike their
 * configuration looks - which is why anything CACHING states across sessions
 * has to key them on this and not on the core's name and settings. */
const uint8_t *mb_block_hash(const mb_block *b) { return b->hash; }

static uint8_t page_info_impl(mb_block *b, size_t i) {
	/* A Windows stack reports nothing, so the answer is only true once this has
	 * looked - and an introspection call that can be stale is worse than a page
	 * compared. One page, not the whole set. */
	get_stack_dirty_range(b, i, 1);
	const mb_page *p = &b->pages[i];
	uint8_t res = p->status; /* status bytes already match page_info's low bits */
	if (p->dirty) res |= 0x80;
	if (p->invisible) res |= 0x40;
	return res;
}

uint8_t mb_block_page_info(mb_block *b, size_t i) {
	mb_block_track_lock(b);
	const uint8_t r = page_info_impl(b, i);
	mb_block_track_unlock(b);
	return r;
}

/* ---- savestate (see docs/docs/MACHINE-SPEC.md section 6) ---- */

static const char MAGIC[] = "ActivatedMemoryBlock";

static int wr(mb_write_cb w, uintptr_t ud, const void *data, uintptr_t n) {
	return w(ud, (const uint8_t *)data, n) < 0 ? -EIO : 0;
}
static int rd(mb_read_cb r, uintptr_t ud, void *data, uintptr_t n) {
	uint8_t *p = (uint8_t *)data;
	while (n) {
		intptr_t got = r(ud, p, n);
		if (got <= 0) return -EIO;
		p += got; n -= (uintptr_t)got;
	}
	return 0;
}

int mb_block_save_state(mb_block *b, mb_write_cb w, uintptr_t ud) {
	if (!b->sealed) return -EINVAL;
	if (b->protect_refused.size != 0) return -ENOMEM;   /* it may miss a write */
	/* the one thing this writes; the stream below runs outside the lock (see
	 * mb_block_track_lock: never across the caller's callback) */
	mb_block_track_lock(b);
	get_stack_dirty(b);
	mb_block_track_unlock(b);
	if (wr(w, ud, MAGIC, sizeof(MAGIC) - 1)) return -EIO;
	if (wr(w, ud, b->hash, 32)) return -EIO;
	if (wr(w, ud, &b->addr, sizeof(b->addr))) return -EIO;
	/* The status and dirty arrays go out as two blocks, not two callbacks per
	 * page. The write callback crosses into the host language (a managed delegate
	 * for the C# frontend), so a per-byte loop over a 272MB layout is ~139,000
	 * marshalled calls per state - which, with rewind taking a state every frame,
	 * cost more than the emulation itself. The bytes on the wire are unchanged, so
	 * existing savestates still load (the reader already reads them in bulk). */
	if (wr(w, ud, b->status_map, b->npages)) return -EIO;
	if (wr(w, ud, b->dirty_map, b->npages)) return -EIO;
	for (size_t i = 0; i < b->npages; i++) {
		if (!b->pages[i].invisible && b->pages[i].dirty) {
			if (wr(w, ud, page_bytes(b, i), MB_PAGESIZE)) return -EIO;
		}
	}
	return 0;
}

/* ---- a whole machine, taken while it runs --------------------------------
 *
 * mb_block_save_state writes the machine through a callback, and 95 to 98% of
 * what that costs is the page copy: 40 to 180 ms for a 257 MB machine, 150 to
 * 700 for a gigabyte one, measured, once per anchor. The walk that decides
 * WHICH pages is 2 to 8 ms of it.
 *
 * The copy does not need the machine to stand still, it needs the BYTES to
 * stand still, and this file has held bytes still since the beginning: a page
 * held read-only faults on its first write, and the handler runs before the
 * write lands. So a planned state protects the pages it is going to copy and
 * hands the list to whoever has a thread going spare; a guest write to a page
 * that has not been copied yet copies that one page in the handler and carries
 * on. Whoever gets there first wins the page with one atomic exchange - there
 * is no lock anywhere in this, which matters because one of the two racers is
 * a signal handler.
 *
 * Holding the pages costs one mprotect per RUN of them, which is what makes
 * this worth doing at all: a 256 MB machine measured 0.76 ms held in one call
 * and 1.08 ms held a megabyte at a time, against 40 to 180 to copy it.
 */

/* Whether a page may be held read-only until somebody copies it.
 *
 * Everything may, except a guest stack on Windows: a fault delivered on the
 * stack's own page has nowhere to build its exception frame, and the machine
 * dies where it stands rather than faulting (miniBox 9f1c533, and the ares
 * crash that found it). Those pages are copied at plan time instead - there are
 * a few hundred of them against tens of thousands that can wait. */
static bool plan_can_hold(const mb_page *p) {
#ifdef _WIN32
	/* nor any page whose writes are compared: held, its next write would fault
	 * after all, with its frame on the guest's stack (Chimera issue 555) */
	if (p->compared) return false;
#endif
	return p->status == MB_ST_RW || p->status == MB_ST_RWX || p->status == MB_ST_RWSTACK;
}

/* The next page from i on that a state carries (dirty and not invisible), or
 * npages. Found through the dirty map, a byte a page read eight at a time, and
 * not through the 40-byte page records: an anchor of the PS3 core's 5.2
 * million pages walked those four times, 32 ms a walk (2026-10-18). Invisible
 * pages are dirty too (mb_block_mark_invisible), so a dirty byte still asks
 * its page. */
static size_t next_state_page(const mb_block *b, size_t i) {
	while (i < b->npages) {
		if ((i & 7) == 0 && b->npages - i >= 8) {
			uint64_t w;
			memcpy(&w, b->dirty_map + i, 8);
			if (w == 0) { i += 8; continue; }
		}
		if (b->dirty_map[i] && !b->pages[i].invisible) return i;
		i++;
	}
	return b->npages;
}

static size_t count_state_pages(const mb_block *b) {
	size_t n = 0;
	for (size_t i = next_state_page(b, 0); i < b->npages; i = next_state_page(b, i + 1)) n++;
	return n;
}

static size_t state_header_size(const mb_block *b) {
	return sizeof(MAGIC) - 1 + 32 + sizeof(b->addr) + b->npages * 2;
}

/* What mb_block_save_state would write, to the byte. */
static size_t state_size_impl(mb_block *b) {
	/* a block that may have missed a write gives no state (protect_refused) */
	if (!b->sealed || b->protect_refused.size != 0) return 0;
	get_stack_dirty(b);
	return state_header_size(b) + count_state_pages(b) * MB_PAGESIZE;
}

size_t mb_block_state_size(mb_block *b) {
	mb_block_track_lock(b);
	const size_t r = state_size_impl(b);
	mb_block_track_unlock(b);
	return r;
}

/* Writes everything but the page data into `dest`, holds the pages the data
 * will come from, and records where each one goes. Returns the offset page data
 * starts at, or 0 on failure. */
static size_t state_plan_impl(mb_block *b, uint8_t *dest, size_t capacity) {
	if (!b->sealed || b->plan_active || dest == NULL) return 0;
	/* a block that may have missed a write gives no state, and holds and
	 * copies nothing to find that out (protect_refused) */
	if (b->protect_refused.size != 0) return 0;
	get_stack_dirty(b);

	const size_t count = count_state_pages(b);
	if (state_header_size(b) + count * MB_PAGESIZE > capacity) return 0;
	b->plan_list = (size_t *)calloc(count ? count : 1, sizeof(size_t));
	if (!b->plan_list) return 0;

	size_t at = 0;
	memcpy(dest + at, MAGIC, sizeof(MAGIC) - 1); at += sizeof(MAGIC) - 1;
	memcpy(dest + at, b->hash, 32); at += 32;
	memcpy(dest + at, &b->addr, sizeof(b->addr)); at += sizeof(b->addr);
	memcpy(dest + at, b->status_map, b->npages); at += b->npages;
	memcpy(dest + at, b->dirty_map, b->npages); at += b->npages;

	b->plan_dest = dest;
	b->plan_data_at = at;
	b->plan_count = 0;
	b->plan_active = true;

	/* Hold every page the state will carry. A page already held for an epoch
	 * or a baseline is held for this too - one fault serves all three - and a
	 * HOT page, which is never held for an epoch because it is written every
	 * frame, is held for this one: its bytes have to stand still exactly like
	 * everything else's, and it gets its heat back the moment the plan ends. */
	size_t run_start = (size_t)-1, run_last = 0;
	for (size_t i = next_state_page(b, 0); i < b->npages; i = next_state_page(b, i + 1)) {
		mb_page *p = &b->pages[i];
		p->plan_slot = (uint32_t)b->plan_count;
		b->plan_list[b->plan_count++] = i;
		if (p->uncommitted || !plan_can_hold(p)) {
			/* A page that cannot be held has to be copied now, while nothing
			 * is running: there are a few hundred of them (two guest stacks)
			 * against tens of thousands that can wait. A page nothing backs
			 * (one freed in a piece given back) is zeros, copied now too. */
			memcpy(b->plan_dest + b->plan_data_at + (size_t)p->plan_slot * MB_PAGESIZE, page_bytes(b, i), MB_PAGESIZE);
			continue;
		}
		__atomic_store_n(&p->plan_hold, 1, __ATOMIC_RELEASE);
		/* ...and it is HELD, in the sense every epoch means: dirty, and mapped
		 * read-only from here until its next write. It has to be said, because
		 * the refresh below is about to take the page off the list the next
		 * epoch makes its holds from (note_prot: not writable, so not
		 * "unheld"), and a history plans its anchor BEFORE it opens the next
		 * frame's epoch. Unsaid, the page was owed to nobody once its copy was
		 * made: the first thing that worked its protection out again - a guest
		 * giving a range the protection it already had, or this plan finishing
		 * in the middle of an epoch - mapped it writable, and what the guest
		 * then wrote there was in no delta. RPCS3 re-protects its video memory
		 * all day; a greenzone restore of Dead or Alive 5 through such an
		 * anchor came back with four pages stale and a PPU thread at address
		 * zero (chimera#190). Not a hot page: that one is compared, never held,
		 * and gets its heat back when the plan lets go. */
		if (!p->hot) p->held = true;
		if (run_start == (size_t)-1) { run_start = run_last = i; }
		else if (i == run_last + 1) { run_last = i; }
		else { refresh_range(b, run_start, run_last - run_start + 1); run_start = run_last = i; }
	}
	if (run_start != (size_t)-1) refresh_range(b, run_start, run_last - run_start + 1);
	/* a hold the OS refused just now: a page may change before it is copied
	 * (protect_refused). The plan is finished at once, which copies every
	 * page and lifts the holds, and no state is given. */
	if (b->protect_refused.size != 0) { plan_finish_impl(b); return 0; }
	return at;
}

size_t mb_block_state_plan_within(mb_block *b, uint8_t *dest, size_t capacity) {
	mb_block_track_lock(b);
	const size_t r = state_plan_impl(b, dest, capacity);
	mb_block_track_unlock(b);
	return r;
}

size_t mb_block_state_plan(mb_block *b, uint8_t *dest) { return mb_block_state_plan_within(b, dest, SIZE_MAX); }

/* Who copies a held page, and when it is safe to change it.
 *
 * plan_hold is 1 while the plan still owes the page, 2 while somebody is COPYING
 * it, and 0 once the copy is done. Whoever moves it from 1 to 2 owns the copy.
 * It used to be a plain exchange from 1 to 0 - taken, then copied - and the
 * loser did nothing. The loser is the fault handler about to let a write
 * through, or a host write through the mirror, and "nothing" meant the write
 * landed while the winner was still halfway through its memcpy of that very
 * page: the state kept a page that was half the moment it was asked for and
 * half later. A background anchor came out torn that way often enough to
 * restore a heap whose malloc headers and free lists disagreed (chimera issue
 * #68: two restores of one stored frame differed by 4.7 MB, and a game crashed
 * inside malloc minutes later). So a writer that finds the page being copied
 * waits - the copy is one page, microseconds - and only then changes it.
 *
 * Lock-free because one side is a signal handler; the wait is a pause loop. */
static void plan_copy_page(mb_block *b, mb_page *p, size_t pi) {
	memcpy(b->plan_dest + b->plan_data_at + (size_t)p->plan_slot * MB_PAGESIZE,
	       (const void *)mirror_addr(b, b->addr.start + (pi << MB_PAGESHIFT)), MB_PAGESIZE);
}

static bool plan_take(mb_block *b, size_t pi, bool wait) {
	mb_page *p = &b->pages[pi];
	for (;;) {
		unsigned char held = 1;
		if (__atomic_compare_exchange_n(&p->plan_hold, &held, 2, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			plan_copy_page(b, p, pi);
			__atomic_store_n(&p->plan_hold, 0, __ATOMIC_RELEASE);
			return true;
		}
		/* 0: nothing owed. 2: somebody else is copying it right now */
		if (held == 0 || !wait) return false;
#if defined(__x86_64__) || defined(__i386__)
		__builtin_ia32_pause();
#elif defined(__aarch64__)
		__asm__ volatile("yield");
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
	}
}

/* The fault handler's half, and every host write's: this page is about to
 * change, so if the plan still owes it, it is copied first - and if somebody is
 * copying it already, that copy is waited out before the change is allowed. */
void mb_block_plan_capture(mb_block *b, size_t pi) {
	if (!b->plan_active) return;
	plan_take(b, pi, true);
}

/* The copier's half: pages [from, to) of the plan, whichever of them nobody has
 * taken yet. Safe on any thread; returns how many it actually copied. */
size_t mb_block_plan_fill(mb_block *b, size_t from, size_t to) {
	if (!b->plan_active) return 0;
	if (to > b->plan_count) to = b->plan_count;
	size_t done = 0;
	for (size_t k = from; k < to; k++) {
		/* a page somebody else is copying is theirs; the finish below waits for it */
		if (plan_take(b, b->plan_list[k], false)) done++;
	}
	return done;
}

size_t mb_block_plan_count(const mb_block *b) { return b->plan_active ? b->plan_count : 0; }

/* Copies whatever is left, ends the plan, and gives the pages their ordinary
 * protection back. After this the buffer is a state and the machine is as it
 * was, minus the holds. */
static int plan_finish_impl(mb_block *b) {
	if (!b->plan_active) return -EINVAL;
	/* every page copied, including one another thread was still copying: the
	 * buffer is the caller's the moment this returns */
	for (size_t k = 0; k < b->plan_count; k++) plan_take(b, b->plan_list[k], true);
	b->plan_active = false;
	b->plan_dest = NULL;

	size_t run_start = (size_t)-1, run_last = 0;
	for (size_t k = 0; k < b->plan_count; k++) {
		const size_t i = b->plan_list[k];
		if (run_start == (size_t)-1) { run_start = run_last = i; }
		else if (i == run_last + 1) { run_last = i; }
		else { refresh_range(b, run_start, run_last - run_start + 1); run_start = run_last = i; }
	}
	if (run_start != (size_t)-1) refresh_range(b, run_start, run_last - run_start + 1);

	free(b->plan_list);
	b->plan_list = NULL;
	b->plan_count = 0;
	b->plan_data_at = 0;
	return 0;
}

int mb_block_plan_finish(mb_block *b) {
	mb_block_track_lock(b);
	const int r = plan_finish_impl(b);
	mb_block_track_unlock(b);
	return r;
}

int mb_block_load_state(mb_block *b, mb_read_cb r, uintptr_t ud) {
	if (!b->sealed) return -EINVAL;
	b->load_touched = false;
	/* A block that may have missed a write is not loaded onto: which of its
	 * pages the OS left writable is not known, so a page the guest wrote
	 * unseen would be taken for clean and keep its bytes where the state's
	 * baseline belongs (protect_refused). Refused before anything is touched. */
	if (b->protect_refused.size != 0) return -ENOMEM;
	/* A load replaces the machine the plan is describing, so the plan is
	 * finished first - the caller is meant to have done that, and doing it here
	 * as well is the difference between a stale state and a corrupt one. */
	mb_block_track_lock(b);
	if (b->plan_active) plan_finish_impl(b);
	get_stack_dirty(b);
	/* the load replaces the machine, so an open epoch no longer describes it */
	epoch_clear_impl(b);
	/* The page loop below runs OUTSIDE the lock: it reads through the caller's
	 * callback (see mb_block_track_lock). A load replaces the machine, and a
	 * machine being replaced is one nothing else may be writing into. */
	mb_block_track_unlock(b);
	char magic[sizeof(MAGIC) - 1];
	if (rd(r, ud, magic, sizeof(magic))) return -EIO;
	if (memcmp(magic, MAGIC, sizeof(magic)) != 0) return -EINVAL;
	uint8_t hash[32];
	if (rd(r, ud, hash, 32)) return -EIO;
	if (memcmp(hash, b->hash, 32) != 0) {
		/* This state was made by a different machine. It used to say so and
		 * load it anyway, which cannot work and does not fail where it happens:
		 * a savestate carries only the DIRTY pages and every clean one is read
		 * back from the sealed baseline, so a state from another baseline
		 * assembles a machine out of two different ones. It runs. It crashes
		 * later, somewhere unrelated - measured on PS2 as a null dereference
		 * inside std::_Rb_tree_rebalance_for_erase, sixty frames after the load
		 * and with nothing left to connect the two.
		 *
		 * So it is refused. A caller whose states are a CACHE (Chimera's
		 * greenzone) should be throwing them away at this point, and a refusal
		 * is what tells it to. */
		mb_diag_banner("state hash mismatch");
		mb_diag("[state] refused: this state was made by another machine\n[state]   state ");
		for (int i = 0; i < 8; i++) mb_diag("%02x", hash[i]);
		mb_diag("\n[state]   block ");
		for (int i = 0; i < 8; i++) mb_diag("%02x", b->hash[i]);
		mb_diag("\n");
		return -EINVAL;
	}
	mb_range addr;
	if (rd(r, ud, &addr, sizeof(addr))) return -EIO;
	if (addr.start != b->addr.start || addr.size != b->addr.size) return -EINVAL;

	uint8_t *statii = (uint8_t *)malloc(b->npages);
	uint8_t *dirtii = (uint8_t *)malloc(b->npages);
	if (!statii || !dirtii) { free(statii); free(dirtii); return -ENOMEM; }
	if (rd(r, ud, statii, b->npages) || rd(r, ud, dirtii, b->npages)) { free(statii); free(dirtii); return -EIO; }

	/* Proportional to what the load CHANGES, not to the arena.
	 *
	 * Two things used to be proportional to the arena. Re-protecting every page
	 * after the load: a 272MB layout is 69,632 pages, walked and re-protected
	 * per frame under rewind or a rerecord replay, so now only the pages whose
	 * protection actually changes get a syscall, in runs. And finding those
	 * pages: the walk that compared the state's maps against the page array
	 * read forty bytes a page to learn that the page was clean in both and had
	 * not moved, which on the ares arena was half a million pages and three
	 * milliseconds an anchor, most of the anchor's cost. The packed maps make
	 * that comparison a word at a time, so a run of eight such pages costs two
	 * loads and nothing else. */
	/* One exit, for the reason mb_block_delta_apply has one: a load that fails
	 * half way still has to leave every page it touched protected as its state
	 * now says, or writes to it go unrecorded. */
	int rc = 0;
	prot_run run = { 0, 0, false };
	b->load_touched = true;   /* every refusal that leaves the machine as it was is above */
	size_t i = 0;
	while (i < b->npages) {
		if ((i & 7) == 0 && i + 8 <= b->npages) {
			uint64_t ds, dm, ss, sm;
			memcpy(&ds, dirtii + i, sizeof ds);
			memcpy(&dm, b->dirty_map + i, sizeof dm);
			memcpy(&ss, statii + i, sizeof ss);
			memcpy(&sm, b->status_map + i, sizeof sm);
			if ((ds | dm) == 0 && ss == sm) { i += 8; continue; }
		}
		if (dirtii[i] == 0 && b->dirty_map[i] == 0 && statii[i] == b->status_map[i]) { i++; continue; }
		mb_page *p = &b->pages[i];
		mb_prot prot_before = mb_page_native_prot(p);
		/* A page backed here for the first time is mapped with no access until
		 * it is refreshed (ensure_committed), whatever its protection is said
		 * to be - so it is refreshed below whether or not that changed. */
		const bool was_uncommitted = p->uncommitted;
		if (!p->invisible) {
			bool old_d = p->dirty, new_d = dirtii[i] != 0;
			uintptr_t maddr = mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT));
			if ((old_d || new_d) && ensure_committed(b, i, 1) != 0) { rc = -ENOMEM; goto done; }
			if (!old_d && new_d) {
				mb_page_maybe_snapshot(p, maddr);
				if (rd(r, ud, (void *)maddr, MB_PAGESIZE)) { set_dirty(b, i, true); rc = -EIO; goto done; }
			} else if (old_d && !new_d) {
				if (p->snap_kind == MB_SNAP_ZERO) memset((void *)maddr, 0, MB_PAGESIZE);
				else if (p->snap_kind == MB_SNAP_DATA) memcpy((void *)maddr, p->snap_data, MB_PAGESIZE);
				else { fprintf(stderr, "miniBox: missing snapshot for dirty region\n"); rc = -EINVAL; goto done; }
			} else if (old_d && new_d) {
				if (rd(r, ud, (void *)maddr, MB_PAGESIZE)) { rc = -EIO; goto done; }
			}
			set_dirty(b, i, new_d);
			/* a hot page just rewritten keeps its shadow true; one made clean
			 * cools, because a clean page is held for the baseline's sake */
			if (p->hot) {
				if (new_d) memcpy(p->shadow, (const void *)maddr, MB_PAGESIZE);
				else page_cool(b, i);
			}
		}
		note_status(b, i, statii[i]);
		if (mb_page_native_prot(p) != prot_before || (was_uncommitted && !p->uncommitted)) run_note(b, &run, i);
		i++;
	}
done:
	run_close(b, &run);
	free(statii); free(dirtii);
	/* the load's own refreshes, holding again the pages it made clean, may be
	 * what the OS refused: then it did not work */
	if (rc == 0 && b->protect_refused.size != 0) rc = -ENOMEM;
	return rc;
}

/* ---- epochs and deltas (see minibox_internal.h) ---- */

static const char DELTA_MAGIC[] = "MiniBoxDelta1";

/* A data entry's index carries one flag in its top bit: the page was written
 * during the epoch and then GIVEN BACK (munmap, MADV_DONTNEED), so it ends the
 * epoch holding its baseline again and CLEAN - free_pages undirties a page
 * whose baseline is zero. Without the flag, applying the delta wrote the zeros
 * and marked the page dirty, so a machine rebuilt from deltas carried pages a
 * machine that ran the same frames did not: identical bytes, a bigger state,
 * and a byte-exact comparison of the two that could never pass (measured on a
 * PS3: 100 such pages after a 55-delta restore). The flag rides in the index
 * because every reader compares indices and the format's counts come first;
 * a page index is nowhere near 2^63. */
#define DELTA_IDX_CLEAN (UINT64_C(1) << 63)
static uint64_t delta_page(uint64_t idx) { return idx & ~DELTA_IDX_CLEAN; }

/* Forget what an epoch knew about one page.
 *
 * Only epoch_dirty: `held` is not the epoch's to clear. It says the page is
 * mapped read-only although dirty, and it stays true for exactly as long as
 * that is - until the write that faults. This used to clear it too, for the
 * pages the epoch wrote, which was a no-op (the write had cleared it) that
 * read as if the epoch owned the flag and had merely forgotten to clear it on
 * the pages it did not write. Clearing it there is a real defect: a page
 * held read-only and unwritten would read as writable, and the next refresh
 * over it - a planned state finishing during the next frame, say - would MAP
 * it writable, so the write that followed would fault nowhere and the frame's
 * delta would be short a page (test_a_hold_survives_a_planned_state). */
static void epoch_clear_page(mb_page *p) {
	p->epoch_dirty = false;
}

/* Forgets the whole of the last epoch, visiting only the pages it touched. The
 * pages it held and nobody wrote are not touched, and are still held. */
static void epoch_forget(mb_block *b) {
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->epoch_bits[w];
		while (m) {
			epoch_clear_page(&b->pages[(w << 6) + (size_t)bits_first(m)]);
			m &= m - 1;
		}
	}
	bits_none(b, b->epoch_bits);
	bits_none(b, b->stat_bits);
	b->epoch_ndirty = 0;
	b->epoch_nstat = 0;
}

static void epoch_clear_impl(mb_block *b) {
	epoch_forget(b);
	b->epoch_active = false;
}

void mb_block_epoch_clear(mb_block *b) {
	mb_block_track_lock(b);
	epoch_clear_impl(b);
	mb_block_track_unlock(b);
}

/* Is this a page an epoch tracks at all? Invisible pages are excluded for the
 * same reason savestates exclude them - they are not machine state - and a free
 * page has nothing to say. */
static bool epoch_tracks(const mb_page *p) {
	return !p->invisible
		&& (p->status == MB_ST_RW || p->status == MB_ST_RWX || p->status == MB_ST_RWSTACK);
}

/* Opens an epoch: from here, what changed is answerable per frame.
 *
 * Two things have to happen and neither may walk the arena. The last epoch's
 * per-page state is forgotten, which touches only the pages it wrote. And the
 * pages that are mapped WRITABLE are protected again so their next write
 * faults - which is only ever the pages written since the last epoch opened,
 * because everything else is still protected from that one. The old version
 * set a flag on every tracked page and then re-protected every page that had
 * ever been written, both proportional to the arena and most of the cost of a
 * captured frame.
 *
 * A clean page needs neither: it is already read-only for the baseline's sake,
 * its write already faults, and that fault records the epoch's pre-image too.
 * The hold exists only to make a DIRTY page - one already mapped writable -
 * fault once more. */
static int epoch_begin_impl(mb_block *b) {
	if (!b->sealed) return -EINVAL;
	if (b->protect_refused.size != 0) return -ENOMEM;   /* already refused: no walk (protect_refused) */
	epoch_forget(b);
	b->epoch_active = true;   /* before the refresh below: it reads the holds */
	b->epoch_no++;
	/* the stacks as this epoch finds them, on Windows, for the same reason */
	stack_shadows_describe_now(b);
	/* the hot pages as this epoch finds them, for the comparison at its end */
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->hot_bits[w];
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			memcpy(b->pages[i].shadow, (const void *)mirror_addr(b, b->addr.start + (i << MB_PAGESHIFT)), MB_PAGESIZE);
		}
	}

	size_t run_start = (size_t)-1, run_last = 0;
	for (size_t w = 0; w < b->nwords; w++) {
		uint64_t m = b->unheld_bits[w];
		if (!m) continue;
		/* Taken now, because refreshing a run below re-records what it applied
		 * and may legitimately set bits in this word again. */
		b->unheld_bits[w] = 0;
		while (m) {
			size_t i = (w << 6) + (size_t)bits_first(m);
			m &= m - 1;
			mb_page *p = &b->pages[i];
			/* held from here until its next write, whether or not that write
			 * lands in this epoch (see `held` in minibox_internal.h); the
			 * refresh below takes the flag back off a page that comes out
			 * writable anyway - a hot one, or a stack on Windows */
			if (epoch_tracks(p)) p->held = true;
			/* maximal runs, so the syscalls are as few as the pages allow */
			if (run_start == (size_t)-1) { run_start = run_last = i; }
			else if (i == run_last + 1) { run_last = i; }
			else { refresh_range(b, run_start, run_last - run_start + 1); run_start = run_last = i; }
		}
	}
	if (run_start != (size_t)-1) refresh_range(b, run_start, run_last - run_start + 1);
	/* a hold the OS refused, now or since the seal: this epoch may miss a
	 * write (protect_refused) */
	return b->protect_refused.size != 0 ? -ENOMEM : 0;
}

int mb_block_epoch_begin(mb_block *b) {
	mb_block_track_lock(b);
	const int r = epoch_begin_impl(b);
	mb_block_track_unlock(b);
	return r;
}

size_t mb_block_epoch_page_count(const mb_block *b) { return b->epoch_ndirty; }

int mb_block_delta_save(mb_block *b, bool forward, mb_write_cb w, uintptr_t ud) {
	if (!b->epoch_active) return -EINVAL;
	if (b->protect_refused.size != 0) return -ENOMEM;   /* it may miss a write */
	/* the words this writes are written under the lock; the stream through the
	 * caller's callback below is not (see mb_block_track_lock) */
	mb_block_track_lock(b);
	get_stack_epoch(b);
	get_hot_epoch(b);
	mb_block_track_unlock(b);

	/* What the allocation map did, so applying a delta lands on the same shape
	 * of machine and not merely the same bytes. */
	/* Forwards only. A delta used to be saveable backwards as well, so that a
	 * frontend could step back a frame by undoing it; keeping that possible
	 * meant copying every page a frame wrote, inside the fault handler, for
	 * every frame - and nothing asked, because a frame is reached by loading an
	 * anchor and applying the deltas since it. Refused rather than quietly
	 * answered with zeros. */
	if (!forward) return -ENOTSUP;

	uint64_t nstatus = b->epoch_nstat;
	uint64_t npages64 = b->npages, ndata = b->epoch_ndirty;
	if (wr(w, ud, DELTA_MAGIC, sizeof(DELTA_MAGIC) - 1)) return -EIO;
	if (wr(w, ud, &npages64, sizeof(npages64))) return -EIO;
	if (wr(w, ud, &nstatus, sizeof(nstatus))) return -EIO;
	for (size_t bw = 0; bw < b->nwords; bw++) {
		uint64_t m = b->stat_bits[bw];
		while (m) {
			size_t i = (bw << 6) + (size_t)bits_first(m);
			m &= m - 1;
			uint64_t idx = i;
			uint8_t st = b->pages[i].status;
			if (wr(w, ud, &idx, sizeof(idx)) || wr(w, ud, &st, 1)) return -EIO;
		}
	}

	if (wr(w, ud, &ndata, sizeof(ndata))) return -EIO;
	for (size_t bw = 0; bw < b->nwords; bw++) {
		uint64_t m = b->epoch_bits[bw];
		while (m) {
			size_t i = (bw << 6) + (size_t)bits_first(m);
			m &= m - 1;
			uint64_t idx = i;
			if (!b->pages[i].dirty) idx |= DELTA_IDX_CLEAN;   /* given back: baseline again, and clean */
			if (wr(w, ud, &idx, sizeof(idx))) return -EIO;
			if (wr(w, ud, page_bytes(b, i), MB_PAGESIZE)) return -EIO;   /* the live page, as the frame left it */
		}
	}
	mb_block_track_lock(b);
	heat_written_pages(b);
	mb_block_track_unlock(b);
	static int trace_delta = -1;
	if (trace_delta < 0) trace_delta = getenv("MB_TRACE_DELTA") != NULL;
	if (trace_delta) {
		/* What a frame's delta is MADE of, which is the difference between a
		 * machine that writes a lot and a guest whose allocator churns. */
		size_t zero = 0, moved = 0, freed = 0, hot = 0, total = 0;
		for (size_t bw = 0; bw < b->nwords; bw++) {
			uint64_t m = b->epoch_bits[bw];
			while (m) {
				size_t i = (bw << 6) + (size_t)bits_first(m);
				m &= m - 1;
				total++;
				if (bits_get(b->stat_bits, i)) {
					moved++;
					if (b->pages[i].status == MB_ST_FREE) freed++;
				}
				if (b->pages[i].hot) hot++;
				const uint64_t *p = (const uint64_t *)page_bytes(b, i);
				size_t k = 0;
				while (k < MB_PAGESIZE / 8 && p[k] == 0) k++;
				if (k == MB_PAGESIZE / 8) zero++;
			}
		}
		fprintf(stderr, "[delta] %zu pages (%zu KB): %zu all-zero, %zu whose allocation moved"
			" (%zu now free), %zu hot\n",
			total, total * 4, zero, moved, freed, hot);
		fflush(stderr);
	}
	return 0;
}

/* ---- composing two deltas ----
 *
 * A delta's two lists are written in ascending page order (both loops above
 * walk the block), so composing is a merge of sorted runs. Held in memory
 * rather than streamed because the counts are written before the entries and a
 * write callback cannot be seeked back to; a delta is the frame's churn, which
 * is megabytes, not the machine.
 */

typedef struct {
	uint64_t npages;
	uint64_t nstatus;
	uint64_t *sidx;
	uint8_t *sval;
	uint64_t ndata;
	uint64_t *didx;
	uint8_t *data;   /* ndata * MB_PAGESIZE */
} delta_parts;

static void parts_free(delta_parts *d) {
	free(d->sidx); free(d->sval); free(d->didx); free(d->data);
	memset(d, 0, sizeof(*d));
}

static int parts_read(mb_read_cb r, uintptr_t ud, delta_parts *d) {
	memset(d, 0, sizeof(*d));
	char magic[sizeof(DELTA_MAGIC) - 1];
	if (rd(r, ud, magic, sizeof(magic))) return -EIO;
	if (memcmp(magic, DELTA_MAGIC, sizeof(magic)) != 0) return -EINVAL;
	if (rd(r, ud, &d->npages, sizeof(d->npages))) return -EIO;
	/* every count below is bounded by this one, and multiplied by a page:
	 * a count from a damaged stream must not wrap that product */
	if (d->npages > SIZE_MAX / MB_PAGESIZE) return -EINVAL;
	if (rd(r, ud, &d->nstatus, sizeof(d->nstatus))) return -EIO;
	if (d->nstatus > d->npages) return -EINVAL;
	if (d->nstatus) {
		d->sidx = malloc(d->nstatus * sizeof(uint64_t));
		d->sval = malloc(d->nstatus);
		if (!d->sidx || !d->sval) { parts_free(d); return -ENOMEM; }
	}
	for (uint64_t k = 0; k < d->nstatus; k++) {
		if (rd(r, ud, &d->sidx[k], sizeof(uint64_t)) || rd(r, ud, &d->sval[k], 1)) { parts_free(d); return -EIO; }
		if (d->sidx[k] >= d->npages) { parts_free(d); return -EINVAL; }
	}
	if (rd(r, ud, &d->ndata, sizeof(d->ndata))) { parts_free(d); return -EIO; }
	if (d->ndata > d->npages) { parts_free(d); return -EINVAL; }
	if (d->ndata) {
		d->didx = malloc(d->ndata * sizeof(uint64_t));
		d->data = malloc(d->ndata * MB_PAGESIZE);
		if (!d->didx || !d->data) { parts_free(d); return -ENOMEM; }
	}
	for (uint64_t k = 0; k < d->ndata; k++) {
		if (rd(r, ud, &d->didx[k], sizeof(uint64_t))
			|| rd(r, ud, d->data + k * MB_PAGESIZE, MB_PAGESIZE)) { parts_free(d); return -EIO; }
		if (delta_page(d->didx[k]) >= d->npages) { parts_free(d); return -EINVAL; }
	}
	return 0;
}

/* how many entries a merge of two ascending index runs produces */
static uint64_t merged_count(const uint64_t *a, uint64_t na, const uint64_t *b, uint64_t nb) {
	uint64_t i = 0, j = 0, n = 0;
	while (i < na && j < nb) {
		if (delta_page(a[i]) < delta_page(b[j])) i++;
		else if (delta_page(b[j]) < delta_page(a[i])) j++;
		else { i++; j++; }
		n++;
	}
	return n + (na - i) + (nb - j);
}

/* ---- composing two deltas that are already in memory --------------------
 *
 * The streaming version above reads both deltas into buffers of its own before
 * it can merge them, because a count is written before its list and a write
 * callback cannot be seeked back to. That is the right shape for a delta coming
 * off a disk. It is the wrong shape for the caller that actually does this
 * every frame: the history holds both deltas as contiguous bytes already, so
 * reading them in means copying two megabytes to look at two megabytes.
 *
 * This walks them where they lie. Nothing is allocated, each byte of input is
 * read once, and each byte of output is written once - a third of the memory
 * traffic for the same answer.
 */
typedef struct {
	uint64_t npages, nstatus, ndata;
	const uint8_t *status;   /* nstatus entries: u64 index, u8 value */
	const uint8_t *data;     /* ndata entries: u64 index, MB_PAGESIZE bytes */
} delta_view;

#define DELTA_STATUS_STRIDE (sizeof(uint64_t) + 1)
#define DELTA_DATA_STRIDE   (sizeof(uint64_t) + MB_PAGESIZE)

static uint64_t view_idx(const uint8_t *entry) {
	uint64_t v;
	memcpy(&v, entry, sizeof v);
	return delta_page(v);   /* the page: the clean flag stays in the entry, and travels with it */
}

/* Bounds-checked because a delta can come from a file somebody edited. */
static int view_open(const uint8_t *buf, size_t len, delta_view *v) {
	const size_t head = sizeof(DELTA_MAGIC) - 1;
	if (len < head + 3 * sizeof(uint64_t)) return -EINVAL;
	if (memcmp(buf, DELTA_MAGIC, head) != 0) return -EINVAL;
	const uint8_t *p = buf + head;
	memcpy(&v->npages, p, sizeof(uint64_t)); p += sizeof(uint64_t);
	memcpy(&v->nstatus, p, sizeof(uint64_t)); p += sizeof(uint64_t);
	if (v->nstatus > v->npages) return -EINVAL;
	size_t left = len - (size_t)(p - buf);
	if (v->nstatus > left / DELTA_STATUS_STRIDE) return -EINVAL;
	v->status = p;
	p += (size_t)v->nstatus * DELTA_STATUS_STRIDE;
	if ((size_t)(p - buf) + sizeof(uint64_t) > len) return -EINVAL;
	memcpy(&v->ndata, p, sizeof(uint64_t)); p += sizeof(uint64_t);
	if (v->ndata > v->npages) return -EINVAL;
	left = len - (size_t)(p - buf);
	if (v->ndata > left / DELTA_DATA_STRIDE) return -EINVAL;
	v->data = p;
	return 0;
}

/* How many entries a sorted merge of two index lists produces. */
static uint64_t view_merged(const uint8_t *a, uint64_t na, const uint8_t *b, uint64_t nb, size_t stride) {
	uint64_t n = 0, i = 0, j = 0;
	while (i < na || j < nb) {
		if (i >= na) { j++; }
		else if (j >= nb) { i++; }
		else {
			uint64_t ia = view_idx(a + i * stride), ib = view_idx(b + j * stride);
			if (ia == ib) { i++; j++; }
			else if (ia < ib) i++;
			else j++;
		}
		n++;
	}
	return n;
}

int mb_block_delta_compose_mem(const uint8_t *abuf, size_t alen, const uint8_t *bbuf, size_t blen,
                               mb_write_cb w, uintptr_t ud, size_t *b_used) {
	delta_view a, b;
	int rc = view_open(abuf, alen, &a);
	if (rc) return rc;
	rc = view_open(bbuf, blen, &b);
	if (rc) return rc;
	if (a.npages != b.npages) return -EINVAL;

	uint64_t nstatus = view_merged(a.status, a.nstatus, b.status, b.nstatus, DELTA_STATUS_STRIDE);
	uint64_t ndata = view_merged(a.data, a.ndata, b.data, b.ndata, DELTA_DATA_STRIDE);
	if (wr(w, ud, DELTA_MAGIC, sizeof(DELTA_MAGIC) - 1)) return -EIO;
	if (wr(w, ud, &a.npages, sizeof(a.npages))) return -EIO;

	if (wr(w, ud, &nstatus, sizeof(nstatus))) return -EIO;
	for (uint64_t i = 0, j = 0; i < a.nstatus || j < b.nstatus; ) {
		/* where both moved the same page, the later allocation map is the one
		 * the composed delta has to land on */
		bool takeB = i >= a.nstatus
			|| (j < b.nstatus && view_idx(b.status + j * DELTA_STATUS_STRIDE) <= view_idx(a.status + i * DELTA_STATUS_STRIDE));
		const uint8_t *e = takeB ? b.status + j * DELTA_STATUS_STRIDE : a.status + i * DELTA_STATUS_STRIDE;
		uint64_t idx = view_idx(e);
		if (takeB) { if (i < a.nstatus && view_idx(a.status + i * DELTA_STATUS_STRIDE) == idx) i++; j++; } else i++;
		if (wr(w, ud, e, DELTA_STATUS_STRIDE)) return -EIO;
	}

	if (wr(w, ud, &ndata, sizeof(ndata))) return -EIO;
	for (uint64_t i = 0, j = 0; i < a.ndata || j < b.ndata; ) {
		bool takeB = i >= a.ndata
			|| (j < b.ndata && view_idx(b.data + j * DELTA_DATA_STRIDE) <= view_idx(a.data + i * DELTA_DATA_STRIDE));
		const uint8_t *e = takeB ? b.data + j * DELTA_DATA_STRIDE : a.data + i * DELTA_DATA_STRIDE;
		uint64_t idx = view_idx(e);
		if (takeB) { if (i < a.ndata && view_idx(a.data + i * DELTA_DATA_STRIDE) == idx) i++; j++; } else i++;
		/* index and page in one write: they are already adjacent in the source */
		if (wr(w, ud, e, DELTA_DATA_STRIDE)) return -EIO;
	}
	/* Where the later delta's own bytes end - what follows them belongs to
	 * whoever wrapped it, and is theirs to pass through. */
	if (b_used != NULL) *b_used = (size_t)(b.data - bbuf) + (size_t)b.ndata * DELTA_DATA_STRIDE;
	return 0;
}

int mb_block_delta_compose(mb_read_cb ra, uintptr_t uda, mb_read_cb rb, uintptr_t udb,
                           mb_write_cb w, uintptr_t ud) {
	delta_parts a, b;
	int rc = parts_read(ra, uda, &a);
	if (rc) return rc;
	rc = parts_read(rb, udb, &b);
	if (rc) { parts_free(&a); return rc; }
	if (a.npages != b.npages) { parts_free(&a); parts_free(&b); return -EINVAL; }

	rc = -EIO;
	uint64_t nstatus = merged_count(a.sidx, a.nstatus, b.sidx, b.nstatus);
	uint64_t ndata = merged_count(a.didx, a.ndata, b.didx, b.ndata);
	if (wr(w, ud, DELTA_MAGIC, sizeof(DELTA_MAGIC) - 1)) goto done;
	if (wr(w, ud, &a.npages, sizeof(a.npages))) goto done;

	if (wr(w, ud, &nstatus, sizeof(nstatus))) goto done;
	for (uint64_t i = 0, j = 0; i < a.nstatus || j < b.nstatus; ) {
		/* where both moved the same page, the later allocation map is the one
		 * the composed delta has to land on */
		bool takeB = i >= a.nstatus || (j < b.nstatus && b.sidx[j] <= a.sidx[i]);
		uint64_t idx = takeB ? b.sidx[j] : a.sidx[i];
		uint8_t s = takeB ? b.sval[j] : a.sval[i];
		if (takeB) { if (i < a.nstatus && a.sidx[i] == idx) i++; j++; } else i++;
		if (wr(w, ud, &idx, sizeof(idx)) || wr(w, ud, &s, 1)) goto done;
	}

	if (wr(w, ud, &ndata, sizeof(ndata))) goto done;
	for (uint64_t i = 0, j = 0; i < a.ndata || j < b.ndata; ) {
		bool takeB = i >= a.ndata || (j < b.ndata && delta_page(b.didx[j]) <= delta_page(a.didx[i]));
		uint64_t idx = takeB ? b.didx[j] : a.didx[i];   /* the later entry's flag with it */
		const uint8_t *page = takeB ? b.data + j * MB_PAGESIZE : a.data + i * MB_PAGESIZE;
		if (takeB) { if (i < a.ndata && delta_page(a.didx[i]) == delta_page(idx)) i++; j++; } else i++;
		if (wr(w, ud, &idx, sizeof(idx)) || wr(w, ud, page, MB_PAGESIZE)) goto done;
	}
	rc = 0;
done:
	parts_free(&a);
	parts_free(&b);
	return rc;
}

/* Applies one frame's delta on top of the machine as it stands.
 *
 * Proportional to the delta, not to the arena. This used to end by
 * re-protecting every page there is, which on a 2GB arena was half a million
 * protection lookups and however many syscalls the map coalesced to - measured
 * at 2.3ms for a delta of sixteen pages, and paid once per delta in a chain, so
 * a seek that applied thirty of them spent seventy milliseconds refreshing
 * pages the deltas never mentioned. Only the pages in the two lists can have
 * changed protection, so only those are looked at, and only the ones whose
 * protection actually moved are told to the OS. */
int mb_block_delta_apply(mb_block *b, mb_read_cb r, uintptr_t ud) {
	if (!b->sealed) return -EINVAL;
	b->load_touched = false;
	/* as mb_block_load_state: not onto a block that may have missed a write */
	if (b->protect_refused.size != 0) return -ENOMEM;
	char magic[sizeof(DELTA_MAGIC) - 1];
	if (rd(r, ud, magic, sizeof(magic))) return -EIO;
	if (memcmp(magic, DELTA_MAGIC, sizeof(magic)) != 0) return -EINVAL;

	uint64_t npages64 = 0, nstatus = 0, ndata = 0;
	if (rd(r, ud, &npages64, sizeof(npages64))) return -EIO;
	if (npages64 != b->npages) return -EINVAL;  /* a delta of another machine */
	if (rd(r, ud, &nstatus, sizeof(nstatus))) return -EIO;
	/* A delta that fails half way leaves a machine nobody should keep - but it
	 * must still be left SAFE: every page this got as far as touching has to
	 * carry the protection its state now implies, or a page left writable that
	 * should be watched takes writes nothing records, and the next delta is
	 * short of them. The caller throws the machine away; until it does, the
	 * tracker's word about it stays true. Hence the single exit. */
	int rc = -EIO;
	prot_run run = { 0, 0, false };
	b->load_touched = true;   /* every refusal that leaves the machine as it was is above */
	for (uint64_t k = 0; k < nstatus; k++) {
		uint64_t idx = 0; uint8_t s = 0;
		if (rd(r, ud, &idx, sizeof(idx)) || rd(r, ud, &s, 1)) goto done;
		if (idx >= b->npages) { rc = -EINVAL; goto done; }
		mb_page *p = &b->pages[idx];
		const mb_prot before = mb_page_native_prot(p);
		note_status(b, (size_t)idx, s);
		if (mb_page_native_prot(p) != before) run_note(b, &run, (size_t)idx);
	}
	run_close(b, &run);

	if (rd(r, ud, &ndata, sizeof(ndata))) goto done;
	for (uint64_t k = 0; k < ndata; k++) {
		uint64_t idx = 0;
		if (rd(r, ud, &idx, sizeof(idx))) goto done;
		const bool clean = (idx & DELTA_IDX_CLEAN) != 0;
		idx = delta_page(idx);
		if (idx >= b->npages) { rc = -EINVAL; goto done; }
		mb_page *p = &b->pages[idx];
		const mb_prot before = mb_page_native_prot(p);
		const bool was_uncommitted = p->uncommitted;   /* backed below: mapped with no access until refreshed */
		const uintptr_t maddr = mirror_addr(b, b->addr.start + (idx << MB_PAGESHIFT));
		if (ensure_committed(b, (size_t)idx, 1) != 0) { rc = -ENOMEM; goto done; }
		/* The baseline copy BEFORE the page is overwritten, as the fault handler
		 * and load_state take it. Taken after, a page this process had never
		 * written - one from a history file, applied to a machine that had not
		 * reached that frame itself - would keep the delta's bytes as its
		 * baseline, and every later return to a frame where the page was clean
		 * would put those bytes back instead of the sealed ones. */
		mb_page_maybe_snapshot(p, maddr);
		if (rd(r, ud, (void *)maddr, MB_PAGESIZE)) {
			/* the page holds whatever arrived before the stream ended, which is
			 * not the baseline's - so it counts as written, and is protected as
			 * such by the close below */
			set_dirty(b, (size_t)idx, true);
			if (mb_page_native_prot(p) != before || was_uncommitted) run_note(b, &run, (size_t)idx);
			goto done;
		}
		/* the content is no longer the baseline's, so a full state must carry it
		 * - unless the frame gave the page back, in which case it IS the
		 * baseline's and the page is as clean as the run that made the delta
		 * left it (and a hot one cools, as load_state cools one made clean) */
		if (clean && !p->invisible) {
			set_dirty(b, (size_t)idx, false);
			if (p->hot) page_cool(b, (size_t)idx);
		} else {
			set_dirty(b, (size_t)idx, true);
			if (p->hot) memcpy(p->shadow, (const void *)maddr, MB_PAGESIZE);
		}
		if (mb_page_native_prot(p) != before || was_uncommitted) run_note(b, &run, (size_t)idx);
	}
	rc = 0;
done:
	run_close(b, &run);

	/* A delta moves the machine, so whatever epoch was open no longer describes
	 * anything. The caller opens the next one when it wants it. Forgetting it
	 * touches only the pages it wrote, and none of them changes protection by
	 * being forgotten: a written page had its hold lifted by the write. */
	mb_block_track_lock(b);
	epoch_clear_impl(b);
	mb_block_track_unlock(b);
	/* its own refreshes refused (protect_refused): it did not work */
	if (rc == 0 && b->protect_refused.size != 0) rc = -ENOMEM;
	return rc;
}
