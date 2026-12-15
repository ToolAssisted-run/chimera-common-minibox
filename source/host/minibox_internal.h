/* miniBox runtime (C port) - internal types and constants.
 * Phase 1: Linux x86-64, single guest thread, C guests. Faithful to
 * MACHINE-SPEC.md and to the machine spec (docs/MACHINE-SPEC.md); the Rust original is in BizHawk's waterboxhost.
 *
 * Derived from BizHawk's waterboxhost (MIT). See ../LICENSE, ../ATTRIBUTION.md.
 */
#ifndef MINIBOX_INTERNAL_H
#define MINIBOX_INTERNAL_H

#include "minibox.h"
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* The guest ABI's signed word. It has to be 64-bit everywhere: Linux is LP64 so
 * `long` was fine, but Windows is LLP64 where `long` is 32 bits - and a guest
 * address like 0x36f0020b000 passed back through one comes out as 0x20b000. That
 * is not a subtle bug: brk returned a truncated break, the guest computed its
 * next break from it, and the process died inside the first file read. */
typedef intptr_t mb_sword;

/* The guest is Linux, so every error number it sees is a LINUX number - but
 * the host spells errors in its own libc's numbers, and MSVCRT's are not
 * Linux's past ERANGE: ENOSYS is 40 there and 38 here, so a Windows host told
 * a guest ELOOP when it meant "not implemented", EOPNOTSUPP 130 read as
 * EOWNERDEAD, ETIMEDOUT 138 as nothing at all. Every error a guest can see
 * goes through this (serr in host.c and threading.c). Keyed by NAME, so on a
 * Linux host it is the identity and on Windows it translates; the aliases
 * (ENOTSUP/EOPNOTSUPP, EWOULDBLOCK/EAGAIN) are separate numbers on Windows
 * and the same one on Linux, which a table can hold and a switch cannot. A
 * host number not listed passes through unchanged. */
#include <errno.h>
static inline int mb_linux_errno(int host) {
	static const struct { int host, linux_; } map[] = {
		{ EPERM, 1 }, { ENOENT, 2 }, { ESRCH, 3 }, { EINTR, 4 }, { EIO, 5 },
		{ ENXIO, 6 }, { E2BIG, 7 }, { ENOEXEC, 8 }, { EBADF, 9 }, { ECHILD, 10 },
		{ EAGAIN, 11 }, { ENOMEM, 12 }, { EACCES, 13 }, { EFAULT, 14 },
		{ EBUSY, 16 }, { EEXIST, 17 }, { EXDEV, 18 }, { ENODEV, 19 },
		{ ENOTDIR, 20 }, { EISDIR, 21 }, { EINVAL, 22 }, { ENFILE, 23 },
		{ EMFILE, 24 }, { ENOTTY, 25 }, { EFBIG, 27 }, { ENOSPC, 28 },
		{ ESPIPE, 29 }, { EROFS, 30 }, { EMLINK, 31 }, { EPIPE, 32 },
		{ EDOM, 33 }, { ERANGE, 34 }, { EDEADLK, 35 }, { ENAMETOOLONG, 36 },
		{ ENOLCK, 37 }, { ENOSYS, 38 }, { ENOTEMPTY, 39 }, { ELOOP, 40 },
		{ EWOULDBLOCK, 11 }, { EILSEQ, 84 }, { EOVERFLOW, 75 },
		{ ENOTSUP, 95 }, { EOPNOTSUPP, 95 }, { ECANCELED, 125 },
		{ ETIMEDOUT, 110 }, { EAFNOSUPPORT, 97 },
	};
	for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
		if (map[i].host == host) return map[i].linux_;
	return host;
}
/* If this ever fails, every syscall return is silently losing its top half. */
typedef char mb_sword_is_64_bit[sizeof(mb_sword) == 8 ? 1 : -1];


#define MB_PAGESIZE 0x1000u
#define MB_PAGEMASK 0xfffu
#define MB_PAGESHIFT 12

static inline uintptr_t mb_align_down(uintptr_t p) { return p & ~(uintptr_t)MB_PAGEMASK; }
static inline uintptr_t mb_align_up(uintptr_t p)   { return ((p - 1) | MB_PAGEMASK) + 1; }

/* A half-open address range [start, start+size). */
typedef struct { uintptr_t start; uintptr_t size; } mb_range;
static inline uintptr_t mb_range_end(mb_range r) { return r.start + r.size; }
static inline bool mb_range_contains(mb_range r, uintptr_t a) { return a >= r.start && a < mb_range_end(r); }
static inline mb_range mb_range_align_expand(mb_range r) {
	mb_range o; o.start = mb_align_down(r.start); o.size = mb_align_up(mb_range_end(r)) - o.start; return o;
}

/* Memory layout injected into the guest via __wbxsysinfo. Keep in sync with
 * emulibc's __WbxSysLayout and the Rust WbxSysLayout (8 {u64 start,u64 size}). */
typedef struct {
	mb_range elf, main_thread, alt_thread, sbrk, sealed, invis, plain, mmap_arena;
} mb_layout;
static inline mb_range mb_layout_all(const mb_layout *l) {
	mb_range r; r.start = l->elf.start; r.size = mb_range_end(l->mmap_arena) - l->elf.start; return r;
}

/* Host-supplied heap sizes (bytes, page-aligned). Mirrors MemoryLayoutTemplate. */
typedef struct { uintptr_t sbrk_size, sealed_size, invis_size, plain_size, mmap_size; } mb_layout_template;

/* Guest-visible protection of an allocated page. */
typedef enum { MB_PROT_NONE, MB_PROT_R, MB_PROT_RW, MB_PROT_RX, MB_PROT_RWX,
               MB_PROT_RWSTACK } mb_prot;

/* ---- PAL (pal_linux.c / pal_win.c): thin wrappers over the OS. Ranges aligned. ---- */
typedef struct {
	uintptr_t h;   /* memfd (Linux), file mapping HANDLE (Windows), or the
	                  pieces of a lazy Windows block (pal_win.c) */
	bool lazy;     /* Windows, blocks over 4 GiB: the section is reserved, not
	                  committed; memblock commits page runs before first use */
	bool pieces;   /* a lazy Windows block made of a section per piece
	                  (mb_pal_release_unit bytes), each of which can go back to
	                  the OS whole: a view of one section cannot give a page
	                  back (2026-10-18) */
} mb_handle;
int      mb_pal_open_handle(uintptr_t size, mb_handle *out);   /* 0 ok */
void     mb_pal_close_handle(mb_handle h);
/* map_handle: start==0 -> OS chooses; else fixed. Returns actual range, no access. */
int      mb_pal_map_handle(mb_handle h, mb_range in, mb_range *out);
void     mb_pal_unmap_handle(mb_handle h, mb_range addr);
int      mb_pal_map_anon(mb_range in, mb_prot prot, mb_range *out);
void     mb_pal_unmap_anon(mb_range addr);
int      mb_pal_protect(mb_range addr, mb_prot prot);          /* 0 ok */
/* Memory for code the host writes at run time (the thunks): `exec` runs it,
 * `write` is where it is written. One RWX mapping on Linux and Windows
 * (write == exec); on macOS, which refuses a page both writable and
 * executable, two views of the same pages, RX and RW. */
int      mb_pal_map_code(uintptr_t size, mb_range *exec, mb_range *write); /* 0 ok */
void     mb_pal_unmap_code(mb_range exec, mb_range write);
/* Lazy blocks (handle.lazy): back a range of a reserved section with the given
 * protection. On Linux nothing is ever lazy and this is mprotect. */
int      mb_pal_commit(mb_handle h, mb_range addr, mb_prot prot);   /* 0 ok */
/* Give the memory behind [offset, offset + len) of the handle back to the OS,
 * reading back as zeros in every view: what munmap and MADV_DONTNEED want.
 * Linux punches a hole in the memfd, any page. Windows cannot give back a
 * page of a view of a section (VirtualFree refuses it, error 87): a block
 * made of pieces gives back whole pieces (offset and len multiples of the
 * unit; the pages are then uncommitted in every view), and any other answers
 * -1, where the caller writes zeros. 0 ok. */
int      mb_pal_release(mb_handle h, uintptr_t offset, uintptr_t len);
/* what mb_pal_release gives back at a time: a page (Linux), a piece (a
 * Windows block of pieces), or 0 (nothing) */
uintptr_t mb_pal_release_unit(mb_handle h);
/* ---- sha256.c ---- */
typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t fill; } mb_sha256;
void mb_sha256_init(mb_sha256 *c);
void mb_sha256_update(mb_sha256 *c, const void *data, size_t n);
void mb_sha256_final(mb_sha256 *c, uint8_t out[32]);

/* ---- Stream callbacks (match the wbx ReadCallback/WriteCallback ABI) ---- */
typedef intptr_t (*mb_read_cb)(uintptr_t userdata, uint8_t *data, uintptr_t size);
typedef int32_t  (*mb_write_cb)(uintptr_t userdata, const uint8_t *data, uintptr_t size);

/* ---- Memory block (memblock.c) ---- */
typedef enum { MB_SNAP_NONE, MB_SNAP_ZERO, MB_SNAP_DATA } mb_snap_kind;
typedef struct {
	uint8_t status;      /* MB_ST_* below (Free) or MB_ST_ALLOC | (prot+1) */
	bool dirty;
	bool invisible;
	mb_snap_kind snap_kind;
	uint8_t *snap_data;  /* MB_PAGESIZE bytes when snap_kind==DATA, else NULL */
	bool uncommitted;    /* lazy blocks only: neither view is backed yet (reads as zero) */
	/* macOS only, and read for the first page of a host page: a host page
	 * the guest may both write and run is mapped RX when set, RW when not -
	 * whichever access it last faulted for (mb_block_wx_flip). */
	bool wx_exec;
	/* ---- epochs (see mb_block_epoch_begin) ----
	 * dirty says "changed since the baseline", which only ever grows.
	 * epoch_dirty says "changed since a MOMENT", so a caller can ask what one
	 * frame did rather than what the whole run did; it belongs to the open
	 * epoch and is cleared when the epoch is forgotten.
	 *
	 * held does NOT belong to the epoch, and used to be named as if it did
	 * (epoch_hold). It is a fact about the page's PROTECTION: dirty, yet
	 * mapped read-only, because an epoch protected it and nothing has written
	 * it since. An epoch holds the pages that are writable when it opens so
	 * that their next write faults; a page nobody writes that frame is still
	 * read-only when the frame ends, and stays so - that is the economy of the
	 * scheme, one fault per page per burst of writes rather than one
	 * re-protection per page per frame. mb_page_native_prot, the one reader,
	 * has to keep describing that page as read-only for as long as it is, or
	 * the next refresh over it (a planned state finishing, a neighbouring
	 * mprotect) would make it writable with no fault left to record the write
	 * that follows. So the flag outlives the epoch by design, and is lifted by
	 * the write that faults (mb_block_epoch_capture) or by any refresh that
	 * maps the page writable (note_prot) - never by the end of an epoch. The
	 * invariant, checked by mb_block_maps_consistent: held is never true on a
	 * page that is writable, which is to say on a hot page or one in
	 * unheld_bits.
	 *
	 * There is no pre-image here. An epoch used to copy a page's content the
	 * first time a frame wrote it, so that the frame could be described
	 * BACKWARDS as well as forwards - a page copy inside the fault handler for
	 * every page every frame, paid whether or not anybody ever stepped back. A
	 * frame is rebuilt by loading an anchor and applying the deltas since it,
	 * so nothing ever asked. */
	bool held;
	bool epoch_dirty;
	/* ---- hot pages (see page_heat in memblock.c) ----
	 * A page written frame after frame is left writable and compared instead
	 * of faulted. hot says so; heat counts frames written in a row (while
	 * cold) or frames unchanged in a row (while hot); seen is the epoch that
	 * last wrote it, so that "in a row" costs nothing on the frames between. */
	bool hot;
	uint8_t heat;
	uint16_t seen;
	/* The page as the epoch found it, for a page whose writes nothing reports:
	 * a hot page on every platform, and a stack on Windows (see
	 * mb_page_native_prot). What it did is discovered by comparing bytes. NULL
	 * for everything else. */
	uint8_t *shadow;
	/* Windows only: this page's writes are found by comparing it, never by a
	 * fault - a stack, always (mb_page_native_prot), and every writable page
	 * of a block that compares writes (mb_block.compare_writes). Such a page
	 * is in stack_bits, is never held, never hot and never planned. */
	bool compared;
	/* ---- a planned whole-machine save (see mb_block_state_plan) ----
	 *
	 * hold says this page is part of a state being filled in the background
	 * and has not been copied yet: it is write-protected like an epoch's hold,
	 * and whoever gets there first - the copier, or the fault the guest's next
	 * write raises - copies it and clears this. It is claimed with an atomic
	 * exchange because those two are different threads, and it is the ONLY
	 * thing in this struct that is. slot says where in the state's buffer the
	 * page goes, so the handler can copy one page without knowing the plan. */
	unsigned char plan_hold;
	uint32_t plan_slot;
} mb_page;

/* status byte encoding (also what page_info reports, minus dirty/invis bits) */
#define MB_ST_FREE      0x00
/* find_free_pages' stride (see mb_block.group_free): 512 pages, 2 MiB */
#define MB_GROUP_SHIFT  9
#define MB_GROUP_PAGES  ((size_t)1 << MB_GROUP_SHIFT)
#define MB_GROUP_MASK   (MB_GROUP_PAGES - 1)
#define MB_ST_NONE      0x20  /* allocated, no access (guard) */
#define MB_ST_R         0x01
#define MB_ST_RW        0x03
#define MB_ST_RX        0x05
#define MB_ST_RWX       0x07
#define MB_ST_RWSTACK   0x13

typedef struct mb_block {
	mb_page *pages;
	size_t npages;
	mb_range addr;       /* fixed guest address range */
	mb_range mirror;     /* always-RW second mapping, OS-chosen */
	/* ranges handed out by mb_block_read_view, as page indices [first, end):
	 * a piece under one is never given back, so the pointer stays good */
	size_t (*read_views)[2];
	size_t nread_views;
	bool sealed;
	/* the last load or delta got as far as changing pages: when it failed,
	 * the machine is a mix of two (mb_host_load_state poisons it) */
	bool load_touched;
	bool swapped_in;
	uint8_t said_protect_refused;   /* times refresh_range told the log (at most 8) */
	/* The first run of pages the OS refused a protection that is not
	 * writable, with a page in use in it (size 0: none): a hold, or the
	 * guest's own read-only or no-access change. Such a page may stay
	 * writable, so its next write is never seen; from then on the block gives
	 * no seal, epoch, planned state, state size, delta or state, and takes no
	 * load or delta (memblock.c, protect_refused; mb_block_protect_refused). */
	mb_range protect_refused;
	bool active;
	uint8_t hash[32];
	mb_handle handle;
	bool epoch_active;      /* an epoch is open; pages carry epoch_* above */

	/* ---- what a frame touched, as bitmaps (see mb_block_epoch_begin) ----
	 *
	 * One bit a page. Every per-frame path reads these instead of walking the
	 * page array, which is what keeps a captured frame proportional to what the
	 * machine DID rather than to how big it could be. Iteration is ascending,
	 * which the delta format needs: both its lists are in page order so that
	 * composing two deltas is a merge of sorted runs. */
	size_t nwords;          /* (npages + 63) / 64 */
	uint64_t *epoch_bits;   /* pages written during this epoch */
	uint64_t *stat_bits;    /* pages whose status changed during this epoch */
	uint64_t *unheld_bits;  /* pages mapped writable now: what an epoch must hold */
	uint64_t *stack_bits;   /* pages Windows compares by hand: stacks, and with compare_writes every writable page */
	/* Windows only: no page of this block faults to report a write; every
	 * writable one is compared, as a stack is (issue 555 of Chimera). Set at
	 * creation from wbx_set_compare_writes. */
	bool compare_writes;
	uint64_t *hot_bits;     /* pages that are hot: compared every frame, never held */
	size_t nhot;            /* set bits in hot_bits */
	uint16_t epoch_no;      /* counts epochs opened, for mb_page.seen */
	size_t epoch_ndirty;    /* set bits in epoch_bits */
	size_t epoch_nstat;     /* set bits in stat_bits */
	uint8_t *epoch_status;  /* what a stat_bits page's status WAS, npages bytes */

	/* ---- two facts about every page, packed (see mb_block_load_state) ----
	 *
	 * Loading a state compares the machine's allocation and dirty maps with the
	 * state's to find the pages that differ, and the page array is forty bytes a
	 * page: walking it costs more than the load on a big arena. These are the
	 * same two facts kept the way a state carries them, one byte a page, so the
	 * comparison is a word at a time over a megabyte instead of a struct at a
	 * time over twenty. Written wherever status or dirty is, and nowhere else. */
	uint8_t *status_map;    /* pages[i].status */
	uint8_t *dirty_map;     /* pages[i].dirty, as 0 or 1 */
	/* How many pages of each MB_GROUP_PAGES group are Free, kept by
	 * note_status like status_map. Only for find_free_pages, which steps
	 * over a group that is all taken or all free instead of page by page:
	 * an arena with a 4 GiB reservation in it otherwise costs every small
	 * mmap a walk over a million pages. */
	uint32_t *group_free;

	/* ---- the tracking lock (see mb_block_track_lock in memblock.c) ----
	 *
	 * Everything above that is per FRAME rather than per page - the bitmaps,
	 * epoch_ndirty, nhot - is a word shared by sixty-four pages, and the fault
	 * handler writes those words from whichever thread faulted. One guest
	 * thread was the only writer for a long time; a frontend has a GPU driver
	 * thread writing into guest memory beside the guest, and two faults on two
	 * pages of one word are two read-modify-writes of it. A plain |= loses one:
	 * the delta is short a page and a later seek rebuilds a machine that never
	 * existed. So the handler's bookkeeping, and every path outside it that
	 * writes the same words, runs under this. A spin lock, because one holder
	 * is a signal handler and nothing else is safe there; the owner is recorded
	 * so that a fault taken by the holder itself is recognised as the holder's
	 * own and not served, which would otherwise be a thread waiting for itself. */
	volatile unsigned char track_lock;
	volatile uintptr_t track_owner;

	/* ---- a state being filled while the machine runs ----
	 *
	 * Taking a whole machine is the largest stall the history has: 95 to 98% of
	 * it is the COPY, which measured 40 to 180 ms for a 257 MB machine and 150
	 * to 700 for a gigabyte one, once every anchor. None of that copy needs the
	 * machine to stand still - it needs the BYTES to stand still - so the pages
	 * are held read-only and the copy happens wherever there is a thread for
	 * it; a guest write to a page nobody has copied yet faults, and the handler
	 * copies that one page before letting the write through. That is the same
	 * mechanism the baseline snapshot has used since the beginning, pointed at
	 * a different buffer.
	 *
	 * plan_dest belongs to the CALLER and must outlive the plan. */
	bool plan_active;
	uint8_t *plan_dest;
	size_t plan_data_at;    /* where page data starts in plan_dest */
	size_t plan_count;      /* pages in the plan */
	size_t *plan_list;      /* their indices, ascending */
} mb_block;

/* Where a block may start (MACHINE-SPEC section 1, "Memory below 4 GiB"): on
 * a 4 GiB boundary, or below 4 GiB on a 64 KiB boundary no lower than 64 KiB
 * (x86-64 only); and over none of the fixed areas (MB_ORG, MB_TP_SLOT). NULL
 * when it may, else why not. */
const char *mb_block_start_refusal(mb_range addr);
mb_block *mb_block_new(mb_range addr);
/* kept.c: address ranges kept for a block from the process's start
 * (wbx_keep_range). mb_keep_range: 0 kept, else why not in why. A block
 * mapped over a kept range lets it go first (mb_kept_let_go) and it is taken
 * back when the block is gone (mb_kept_take_back). mb_range_holders: 1 when
 * the range can be had for a block (free, or kept by this process), else 0
 * and what holds it in out. */
int  mb_keep_range(mb_range r, char *why, size_t n);
void mb_kept_let_go(mb_range in);
void mb_kept_take_back(void);
bool mb_kept_holds(uintptr_t addr);
int  mb_range_holders(mb_range r, char *out, size_t n);
/* the platform's part: a plain reservation of exactly r (0 made), its end,
 * taking over one this process was given already (0 taken: Windows, a
 * parent's reservation in a child it started suspended), and what holds any
 * of r besides the kept ranges (1 nothing; 0 and a line in out) */
int  mb_pal_reserve(mb_range r);
void mb_pal_unreserve(mb_range r);
int  mb_pal_adopt(mb_range r);
int  mb_pal_describe(mb_range r, char *out, size_t n);
/* host.c: the range a guest image's block takes with a layout, as
 * mb_host_new makes it (0, or -1 and why) */
int  mb_layout_of(const uint8_t *image, size_t image_len, const mb_layout_template *tpl, mb_layout *out, char *why, size_t n);
/* Whether blocks made from now on compare writes instead of faulting for
 * them (mb_block.compare_writes); Windows only, a no-op elsewhere. */
void mb_block_set_compare_writes(bool on);
void      mb_block_free(mb_block *b);
void      mb_block_activate(mb_block *b);
void      mb_block_deactivate(mb_block *b);

/* syscall-shaped memory ops; return 0 on success or -errno. */
int  mb_block_mmap_fixed(mb_block *b, mb_range addr, mb_prot prot, bool no_replace);
/* zero_overlap: a fixed request zero-fills pages it overlaps that are already
 * allocated (spec v3 MAP_FIXED); false keeps their bytes (v2). */
mb_sword mb_block_mmap(mb_block *b, mb_range addr, mb_prot prot, mb_range arena, bool no_replace, bool zero_overlap); /* addr or -errno */
int  mb_block_mprotect(mb_block *b, mb_range addr, mb_prot prot);
int  mb_block_munmap(mb_block *b, mb_range addr);
int  mb_block_madvise_dontneed(mb_block *b, mb_range addr);
mb_sword mb_block_mremap(mb_block *b, mb_range addr, uintptr_t new_size, mb_range arena);
mb_sword mb_block_mremap_maymove(mb_block *b, mb_range addr, uintptr_t new_size, mb_range arena, bool maymove);
bool mb_block_range_is_free(mb_block *b, mb_range addr);
/* Whether host code may read (write false) or write the bytes [addr, addr+len)
 * of the guest: inside the block, every page allocated, and with the access the
 * guest gave it - or less, when guest_asks says a fault there goes to the
 * guest's own handler (MACHINE-SPEC, "Guest fault forwarding"). len 0 is true. */
bool mb_block_host_can(mb_block *b, uintptr_t addr, uintptr_t len, bool write, bool guest_asks);
/* the same for a whole machine, its fault handler counted (host.c) */
typedef struct mb_host mb_host;
bool mb_host_guest_can(mb_host *h, uintptr_t addr, uintptr_t len, bool write);
/* A pointer through which host code may READ the bytes [addr, addr+len) of the
 * guest without a fault: the block's mirror. NULL when the range is not inside
 * the block, or a lazy block's page has no memory and the OS gives it none. */
const void *mb_block_read_view(mb_block *b, uintptr_t addr, uintptr_t len);
const void *mb_host_read_view(mb_host *h, uintptr_t addr, uintptr_t len);
/* The same bytes COPIED into dst, for host code that keeps no pointer: no
 * memory is given to anything and nothing is remembered, so no piece is kept
 * from going back to the OS (memblock.c). 0, or -EINVAL when the range is not
 * the block's (the guest's, for the host's). */
int mb_block_read_copy(mb_block *b, uintptr_t addr, uintptr_t len, void *dst);
int mb_host_read_copy(mb_host *h, uintptr_t addr, uintptr_t len, void *dst);
/* A read view's pages [first, end), noted in a list kept merged (memblock.c);
 * here so the tests can reach it on every system. */
bool mb_read_views_note(size_t (**views)[2], size_t *n, size_t first, size_t end);
int  mb_block_mark_invisible(mb_block *b, mb_range addr);
int  mb_block_copy_from_external(mb_block *b, const uint8_t *src, uintptr_t start, uintptr_t len);
int  mb_block_seal(mb_block *b);

size_t  mb_block_page_len(const mb_block *b);
uint8_t mb_block_page_info(mb_block *b, size_t index);
const uint8_t *mb_block_hash(const mb_block *b);  /* 32 bytes; valid once sealed */

/* Savestate (structure per docs/docs/MACHINE-SPEC.md section 6). Return 0 on success. */
/* A guest fault on a lazy block's page whose commit the OS refused: commit it
 * now (memblock.c). *oom is set when the OS refuses again. */
bool mb_block_commit_on_fault(mb_block *b, uintptr_t addr, bool write, bool *oom);
#ifdef _WIN32
extern int mb_pal_commit_refusals;   /* tests: commits to refuse (pal_win.c) */
#endif
extern int mb_pal_protect_refusals;  /* tests: protection changes to refuse (each pal_*.c) */

int mb_block_save_state(mb_block *b, mb_write_cb w, uintptr_t ud);
int mb_block_load_state(mb_block *b, mb_read_cb r, uintptr_t ud);

/* ---- epochs and deltas ----
 *
 * A savestate carries every page dirtied since the baseline, which for a long
 * run is the whole machine every time. An EPOCH asks a smaller question: what
 * changed since this moment. Beginning one re-protects the writable pages so
 * the next write to each faults again, and the fault captures what the page
 * held before that write.
 *
 * That yields two deltas over the same page set:
 *   forward - the pages as they are NOW. Apply to the machine as it was at the
 *             epoch's start and you have the machine as it is now.
 *   reverse - the pages as they were at the epoch's START. Apply to the machine
 *             as it is now and you have the machine as it was then.
 *
 * A delta says what a page HOLDS at the epoch's end, and also whether the run
 * that made it left the page dirty. The two are not the same thing: a page
 * written and then given back (munmap, MADV_DONTNEED) holds its zero baseline
 * again and is clean, and a machine rebuilt from the delta must be clean there
 * too, or a state taken from it carries pages a machine that ran the frames
 * does not (DELTA_IDX_CLEAN in memblock.c; found on a PS3, 100 pages in a
 * 55-delta restore, zeros every one).
 *
 * None of this is observable by the guest: it is protection bookkeeping, the
 * same trick the baseline tracking already plays, so the machine spec is
 * untouched. Return 0 on success. */
int mb_block_epoch_begin(mb_block *b);
int mb_block_delta_save(mb_block *b, bool forward, mb_write_cb w, uintptr_t ud);
int mb_block_delta_apply(mb_block *b, mb_read_cb r, uintptr_t ud);

/* Two forward block deltas, one after the other, written as a single delta
 * that does what applying both in order does: the touched set is the union,
 * and where both touched a page the LATER one wins - for the page's contents
 * and for its allocation status alike.
 *
 * It needs no block and no running machine, being a transform on the bytes.
 * That is the point: a history thins itself by merging adjacent deltas, and it
 * must be able to do that to states it is only storing, long after the machine
 * that made them has moved on. */
/* The same, for two deltas already in memory: walked where they lie, nothing
 * allocated, a third of the memory traffic. This is the one the history uses
 * every frame; the streaming version below is for a delta coming off a disk. */
int mb_block_delta_compose_mem(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen,
                               mb_write_cb w, uintptr_t ud, size_t *b_used);

int mb_block_delta_compose(mb_read_cb ra, uintptr_t uda, mb_read_cb rb, uintptr_t udb,
                           mb_write_cb w, uintptr_t ud);
/* Drops the open epoch and everything it remembered. Anything that moves the
 * machine underneath an epoch (a state load, a seal) calls this: the epoch
 * described a machine that is no longer the one here. */
void mb_block_epoch_clear(mb_block *b);
/* how many pages the open epoch has touched (for budgeting and for tests) */
size_t mb_block_epoch_page_count(const mb_block *b);
/* The run of pages the OS refused a protection that is not writable, with a
 * page in use in it (a hold, or the guest's own read-only or no-access
 * change), or size 0. Once it is set, the writes to those pages may go
 * unseen, so mb_block_seal, mb_block_epoch_begin, mb_block_state_size (0),
 * mb_block_state_plan, mb_block_delta_save, mb_block_save_state,
 * mb_block_load_state and mb_block_delta_apply fail, and the host ends the
 * machine with the reason - in the guest's own system call when that made
 * the change (MACHINE-SPEC, "A broken guest ends the machine"). */
mb_range mb_block_protect_refused(const mb_block *b);

/* ---- tripguard.c ---- */
void mb_tripguard_register(mb_block *b);
/* GuestFaultHandler(addr, is_write) -> nonzero when handled; see tripguard.c */
/* Called at its RAW guest address in the guest ABI, on the guest's own
 * thread, from inside the fault handler: the host-to-guest adapter is for a
 * host thread entering the guest, and this thread is already in it. */
typedef int (MB_GUEST_ABI *mb_guest_fault_fn)(uint64_t addr, uint64_t is_write);
void mb_tripguard_set_guest_fault_handler(mb_guest_fault_fn fn);
/* the same handler as a guest-entry thunk, for faults taken in host code */
void mb_tripguard_set_guest_fault_entry(mb_guest_fault_fn fn);
#ifndef _WIN32
void mb_tripguard_ensure_altstack(void);  /* per-thread; see tripguard.c */
#endif
void mb_tripguard_unregister(mb_block *b);
/* Whether a host page may be read right now (guard pages: no). Raw syscalls
 * only, no stdio or allocation: this runs inside the fault handler (see
 * tripguard.c). */
bool mb_page_readable(uintptr_t p);
/* The guest stack at rsp, as a fault report prints it: words inside the ELF,
 * ready for addr2line. For a death that is not a fault (host.c). */
void mb_tripguard_say_guest_stack(uintptr_t rsp);
/* The live machine's layout, so an unhandled fault can name the region it
 * landed in rather than a page number somebody has to work out by hand. */
void mb_tripguard_set_layout(const mb_layout *l);
/* And give it back when the machine that owns it goes away: the pointer names
 * memory inside the mb_host, so a host that is freed leaves the fault handler
 * reading a dead heap chunk the next time anything at all faults. */
void mb_tripguard_forget_layout(const mb_layout *l);
/* What the handler would name regions with right now (NULL when no machine is
 * up). Here so a test can ask; nothing in the host reads it. */
const mb_layout *mb_tripguard_layout(void);

/* ---- context.c: host<->guest transitions (interop.bin at 0x35f00000000) ---- */
#define MB_ORG            0x35f00000000ull
#define MB_CALLBACK_SLOTS 64
#if defined(__aarch64__)
/* aarch64: the one word the interop blob reads the running context from, in
 * place of x86-64's gs:0x18 (interop_aarch64.S). 64 KiB past MB_ORG, so it is
 * a page of its own on every host the blob's code page is not. */
#define MB_INTEROP_SLOT   (MB_ORG + 0x10000ull)
/* aarch64: the guest's thread pointer, one word at a fixed address (MACHINE-
 * SPEC, "aarch64"). Not TPIDR_EL0: macOS writes the CPU number there at every
 * context switch, so no value of the guest's survives in it. Guest code reads
 * this word instead - musl directly, and every `mrs xN, tpidr_el0` the
 * compiler emitted through the trampolines wbx-tp-rewrite.py links in - and
 * only the host writes it. 256 MiB below the guest's link base, so an adrp in
 * the first 3.75 GiB of the image reaches it; 64 KiB-aligned, so it is a page
 * of its own on every host. */
#define MB_TP_SLOT        0x36ef0000000ull
#endif

/* The interop blob and the guest are ALWAYS sysv64, whatever the host is. On a
 * Windows host, every function pointer that the blob calls, or that calls into
 * the blob, therefore has to be declared sysv64 explicitly - the compiler would
 * otherwise use the win64 ABI and pass arguments in the wrong registers, which
 * shows up as a page fault the first time a guest actually runs. On Linux this
 * expands to nothing, since sysv64 is already the default. */
#ifdef _WIN32
#define MB_SYSV __attribute__((sysv_abi))
#else
#define MB_SYSV
#endif
/* Layout synced with BizHawk waterboxhost src/context/interop.s (struc Context). */
typedef uintptr_t (MB_SYSV *mb_syscall_cb)(uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                   uintptr_t a5, uintptr_t a6, uintptr_t nr, void *host);
typedef struct {
	uintptr_t thread_area, host_rsp, guest_rsp, host_rsp_alt, guest_rsp_alt;
	mb_syscall_cb dispatch_syscall;
	uintptr_t host_ptr;
	mb_external_callback extcall_slots[MB_CALLBACK_SLOTS];
	/* The host thread's real %fs (glibc TLS base), stored by the guest-entry
	 * paths so the syscall dispatcher can restore it. A Rust guest uses
	 * %fs-direct TLS, so %fs holds the GUEST thread pointer (thread_area) while
	 * guest code runs and must be swapped back to host_fs for host C at the
	 * syscall boundary. Trailing field: the interop blob only knows the fields
	 * above it, so appending here changes no interop offset. */
	uintptr_t host_fs;
	/* Swap %fs around guest execution? Only for a guest that carries PT_TLS,
	 * i.e. one whose toolchain emits %fs-relative TLS (Rust). C/C++ guests on
	 * the waterbox musl reach their thread pointer through %gs and must be left
	 * strictly alone - swapping for them would buy nothing and would put host
	 * callbacks on the guest's %fs (see docs: the extcall path is NOT covered).
	 * Read by the syscall dispatcher as a plain load, before any call. */
	bool fs_swap;
	/* The guest died (mb_host_guest_death): every call into it returns 0 at
	 * once, until a state load revives it. Read by guarded.S. */
	uint8_t dead;
	/* The innermost escape record of a call in progress, or 0 outside one:
	 * where a guest that dies sends control back to (guarded.S). */
	uintptr_t esc_rsp;
	/* Calls made into the guest, counted by guarded.S: which call some output
	 * belongs to, so a death quotes what the dying call said and not what an
	 * earlier one did. */
	uint64_t calls;
	/* The floating-point control words: the x87 control word and MXCSR. The
	 * guest's are part of the machine, 0x037F and 0x1F80 from the start
	 * (what musl and the x86-64 ABI assume), loaded on every way into guest
	 * code and taken back on every way out, so the host thread that calls in
	 * (Windows starts its threads at 53-bit x87 precision, Linux at
	 * 64-bit) changes nothing in the guest, and what the guest sets stays in
	 * the guest. The host's are what the host had when the current call
	 * came in: syscalls and host callbacks run with them (user-decided,
	 * 2026-10-18). Read by guarded.S and the callback wrappers. */
	uint32_t guest_mxcsr, host_mxcsr;
	uint16_t guest_fcw, host_fcw;
	/* A stop asked for from another thread (wbx_stop_guest, 2026-10-19): the
	 * guest dies at its next system call, or at once while it runs its own
	 * code (tripguard.c). 0 when none is asked for. */
	volatile int stop_pending;
	/* Faults being handled for this machine right now (Windows): a stop from
	 * another thread waits until there are none, or until every one of them is
	 * the guest's own fault handler running guest code (guest_handlers). */
	volatile long handling;
	/* Calls into the guest's own fault handler in progress for a fault its
	 * code took (Windows, where that handler runs inside the host's). A guest
	 * can loop forever in there - RPCS3's texture cache waits in it for its
	 * renderer (chimera#363) - and is stopped there like anywhere in its own
	 * code. */
	volatile long guest_handlers;
	/* The guest's working system calls (all but yields, sleeps, clock reads,
	 * futexes and thread ids), and a count of the frontend's own work for it
	 * (wbx_count_work_from: a GPU driver call, a compile cache) added on top:
	 * what a frontend's watchdog reads as a sign of life. A pending stop is
	 * carried out only while the total stands where it stood when the stop was
	 * asked for (stop_activity): a guest that worked since is not stuck - a
	 * driver call that took long came back. */
	volatile uint64_t activity;
	uint64_t stop_activity;
	const uint64_t *extra_work;
} mb_context;

static inline uint64_t mb_work(const mb_context *c) {
	uint64_t n = __atomic_load_n(&c->activity, __ATOMIC_RELAXED);
	if (c->extra_work != NULL) n += __atomic_load_n(c->extra_work, __ATOMIC_RELAXED);
	return n;
}

/* Whether a pending stop is to be carried out now. A stop the guest worked
 * past is dropped (the watchdog asks again if it gets stuck after all). */
static inline int mb_stop_due(mb_context *c) {
	if (!c->stop_pending || c->esc_rsp == 0) return 0;
	if (mb_work(c) != __atomic_load_n(&c->stop_activity, __ATOMIC_RELAXED)) {
		c->stop_pending = 0;
		return 0;
	}
	return 1;
}

#if defined(__x86_64__)
#define MB_GUEST_FCW_START   0x037F
#define MB_GUEST_MXCSR_START 0x1F80

/* the live control words, read and set; inline asm only, so they may run
 * before anything else in a boundary function */
static inline void mb_fpu_get(uint16_t *fcw, uint32_t *mxcsr) {
	__asm__ volatile("fnstcw %0\n\tstmxcsr %1" : "=m"(*fcw), "=m"(*mxcsr));
}
static inline void mb_fpu_set(const uint16_t *fcw, const uint32_t *mxcsr) {
	__asm__ volatile("fldcw %0\n\tldmxcsr %1" : : "m"(*fcw), "m"(*mxcsr));
}
#elif defined(__aarch64__)
/* aarch64 keeps its control in FPCR (rounding, flush-to-zero, default NaN;
 * its upper half is reserved), kept in the MXCSR field, and its cumulative
 * exception flags in FPSR, which x86-64 keeps in MXCSR itself. The flags go
 * in the x87 word field, packed: FPSR bits 0-7 (IOC, DZC, OFC, UFC, IXC and
 * IDC; 5 and 6 are reserved) as they are, and QC (bit 27, the saturation
 * flag) as bit 8. The rest of FPSR is reserved on aarch64. So the guest's
 * flags are its own, as on x86-64: what host code raises never reaches it,
 * and what it raised is in its states. A guest starts at 0 in both: round to
 * nearest, no flushing, no flags - what Linux gives a new process and what
 * musl assumes. The same packing is in guarded_aarch64.S and
 * interop_aarch64.S. */
#define MB_GUEST_FCW_START   0
#define MB_GUEST_MXCSR_START 0

static inline uint16_t mb_a64_fpsr_pack(uint64_t fpsr) {
	return (uint16_t)((fpsr & 0xff) | ((fpsr >> 27) & 1) << 8);
}
static inline uint64_t mb_a64_fpsr_unpack(uint16_t word) {
	return (uint64_t)(word & 0xff) | (uint64_t)((word >> 8) & 1) << 27;
}
static inline void mb_fpu_get(uint16_t *fcw, uint32_t *mxcsr) {
	uint64_t cr, sr;
	__asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(cr), "=r"(sr));
	*fcw = mb_a64_fpsr_pack(sr);
	*mxcsr = (uint32_t)cr;
}
static inline void mb_fpu_set(const uint16_t *fcw, const uint32_t *mxcsr) {
	__asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1"
	                 : : "r"((uint64_t)*mxcsr), "r"(mb_a64_fpsr_unpack(*fcw)));
}
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif

/* guarded.S: the one way into the guest for an exported call, and the two ways
 * out of it for a guest that dies - from host C, or from a fault handler that
 * points the interrupted context at mb_guarded_escape with rsp = esc_rsp. */
void mb_guarded_call(void);
void mb_guarded_escape(void);
/* mb_guarded_call for host C, for a call that has no thunk (host.c,
 * call_guest_guarded): the guest function and its context as a thunk would
 * pass them. The caller sets mb_guest_ctx first, as a thunk does. */
uintptr_t mb_guarded_call_c(uintptr_t entry, mb_context *c);
MB_SYSV __attribute__((noreturn)) void mb_guarded_escape_now(mb_context *c);

/* host.c: the guest cannot go on. Says so in the diagnostic log, keeps the
 * reason for wbx_get_death, marks the machine dead - and, inside a guarded
 * call, leaves for its escape record. Outside one (the guest's _start, a seal)
 * there is nothing to return to, and it traps as it always did. */
__attribute__((noreturn, format(printf, 2, 3)))
void mb_host_guest_death(mb_context *c, const char *fmt, ...);
/* The same decision, for a fault handler: records the death and answers whether
 * there is an escape record to send the interrupted context to. Never leaves
 * by itself - the handler does, by rewriting the context. */
__attribute__((format(printf, 2, 3)))
bool mb_host_guest_death_in_handler(mb_context *c, const char *fmt, ...);
/* why a stop was asked for (wbx_stop_guest), for the death it becomes */
const char *mb_host_stop_reason(const mb_context *c);
/* A stop from another thread (host.c's wbx_stop_guest), tripguard.c's half.
 * Linux: the signal that carries it, installed once; the thread it is sent to
 * dies there when it is running guest code. Windows: the thread is suspended
 * and, when it is running guest code, sent to the escape; 1 when it was. */
#ifdef _WIN32
int  mb_tripguard_stop_thread(void *thread);
#else
#ifdef __APPLE__
#define MB_STOP_SIGNAL SIGUSR2   /* macOS has no real-time signals */
#else
#define MB_STOP_SIGNAL (SIGRTMAX - 3)
#endif
void mb_tripguard_stop_signal_install(void);
#endif

/* Single-instruction %fs swaps (FSGSBASE). The guest and host share the CPU
 * thread; a Rust guest needs %fs = its thread pointer (mb_context.thread_area)
 * while host C needs %fs = mb_context.host_fs.
 *
 * x86-64, and only where the OS exposes FSGSBASE to userspace - the
 * instructions fault otherwise, which would break every C/C++ guest too, so
 * everything is gated on the one-time probe (mb_fsbase_ok).
 *
 * Windows is the easier of the two, not the harder: its own thread block is at
 * %gs (the TEB), so %fs is nobody's there and the swap cannot tread on the
 * host's toes. The probe is still required, because whether user mode may run
 * rdfsbase at all is the OS's decision. */
#if defined(__x86_64__) || defined(__amd64__)
#define MB_HAVE_FSBASE 1
/* The "memory" clobber is load-bearing, not decoration: without it the compiler
 * may sink or hoist the swap across the calls it is meant to bracket, and host
 * glibc running for even one call against the guest's TLS corrupts guest memory
 * (it shows up much later as the guest's own malloc returning a bad pointer). */
static inline uintptr_t mb_rdfsbase(void) { uintptr_t v; __asm__ volatile("rdfsbase %0" : "=r"(v) :: "memory"); return v; }
static inline void mb_wrfsbase(uintptr_t v) { __asm__ volatile("wrfsbase %0" :: "r"(v) : "memory"); }
#elif defined(__aarch64__)
/* aarch64's guest thread pointer is the word at MB_TP_SLOT, and "%fs" below
 * means that word. EVERY aarch64 guest is a swapping guest - fs_swap is always
 * on - and the probe always says yes. Unlike x86-64's %fs it is nobody else's:
 * the host's own thread pointer (TPIDR_EL0 on Linux, TPIDRRO_EL0 on macOS) is
 * never touched, so host code is safe whatever the word holds, and swapping
 * it back around host code only keeps the bookkeeping the x86-64 path shares.
 * It is also one word for the process, not one per thread: only the thread
 * running the guest may write it (one machine is entered at a time, as the
 * interop slot already assumes). */
#define MB_HAVE_FSBASE 1
#define MB_TP_IN_MEMORY 1
static inline uintptr_t mb_rdfsbase(void) { return *(volatile uintptr_t *)MB_TP_SLOT; }
static inline void mb_wrfsbase(uintptr_t v) { __asm__ volatile("" ::: "memory"); *(volatile uintptr_t *)MB_TP_SLOT = v; __asm__ volatile("" ::: "memory"); }
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
#ifdef MB_HAVE_FSBASE
bool mb_fsbase_ok(void);
/* Plain global, not a call: the dispatcher must decide whether to swap BEFORE
 * it may safely call anything (it is entered on the guest's %fs). */
extern bool mb_fs_swap;
/* The two %fs values that bracket a guest call, as PLAIN globals: the fault
 * handler needs them before it may touch anything at all, and a thread-local
 * could only be reached through the very register that is wrong.
 *
 * BOTH are needed, and the guest one is what makes this safe. A fault can
 * arrive on any thread in the process - a frontend has many, and .NET raises
 * exceptions as a matter of course - and a handler that swapped whenever a
 * guest call was merely in progress would corrupt the %fs of every OTHER
 * thread that faulted meanwhile. So the handler swaps only when the faulting
 * thread is running on the GUEST's thread pointer, which no other thread ever
 * is. Both are cleared when the guest call returns. */
/* The context of the guest currently entered, published by the guest-entry
 * paths and never cleared. The fault handlers need two things from it - which
 * thread pointer the guest is on, and which one the host is on - and both have
 * to be read at the moment of the fault rather than remembered at entry:
 * thread_area moves when the guest's own scheduler switches green threads, and
 * a remembered copy is wrong for the rest of the call. Not clearing it on the
 * way out is deliberate too: a nested guest call would otherwise clear the flag
 * the OUTER call still needs. Nothing reads it without first establishing, from
 * the faulting rip, that guest code is what we are returning to. */
extern mb_context *mb_guest_ctx;
/* Whether the FSGSBASE instructions exist at all (the mb_fsbase_ok probe).
 * Every rdfsbase/wrfsbase in the host is behind this at runtime: on a host
 * without them (old kernels, some VMs) any one of them is SIGILL. Separate
 * from per-context fs_swap, which is whether THIS guest wants its own base. */
extern bool mb_fs_swap;

/* The stand-in thread pointer the guest starts on, until musl installs its
 * own. The one %fs mismatch that is not a symptom: musl swaps thread_area in
 * userspace, so %fs still holds this at the next host boundary. */
extern uintptr_t mb_early_tp;
#endif

#if defined(__APPLE__) && defined(__x86_64__)
/* ---- %gs on macOS ------------------------------------------------------
 *
 * The guest reaches its context through [gs:0x18] (and the blob keeps its
 * stack bounds at gs:0x8 and gs:0x10). On Linux the host never uses %gs and
 * points it at a per-thread block for good; on Windows it is the TEB. On
 * macOS %gs is the OS's: libc finds the thread's data through it (gs:0 is the
 * pthread_t, gs:0x18 the Mach thread port), and no userspace instruction
 * can set it (rdgsbase and wrgsbase are SIGILL, Rosetta included).
 *
 * So the thread's gs base is SWAPPED at every boundary: the guest's block
 * while guest code runs, the OS's whenever host C does. The one way to set it
 * is the system call libsystem makes for _thread_set_tsd_base. Everything that
 * runs between a swap to the guest and the swap back must avoid libc and
 * thread locals; the places are the entry (guarded.S), the syscall
 * dispatcher, the callback wrappers and the signal handlers.
 *
 * The block's word 0 holds MB_GS_MAGIC (the OS's holds a pthread_t, which can
 * never be it), so any code can tell which it is running on; word 12 is the
 * block's own address and word 13 is the OS's base for this thread. */
#define MB_GS_MAGIC     0x4d4247534d414731ull
#define MB_TIB_SELF     12
#define MB_TIB_HOST_GS  13
/* Word 9 is the guest's thread pointer, for a guest with thread locals.
 * x86-64 compilers reach thread locals through %fs, which macOS gives a
 * program no way to set. So each `mov %fs:0x0, reg` (the load of the thread
 * pointer) that the guest toolchain lists (wbx-tp-rewrite.py, the section
 * .wbx_fs_sites) is patched as the image loads into `mov %gs:0x48, reg`
 * (elf.c), and this word holds what %fs:0 would have: the context's
 * thread_area. It is copied in whenever the thread goes back to guest code:
 * mb_gs_to_guest, and the way back from a system call (host.c), where the
 * guest thread that runs on may be another one. */
#define MB_TIB_GUEST_TP 9
/* The thread's gs base. Inline asm, so it may be the first thing a function
 * does; "memory" because it moves what thread locals and errno mean. */
static inline void mb_gs_set(uintptr_t base) {
	uintptr_t r;
	__asm__ volatile("movl $0x3000003, %%eax\n\tsyscall"
	                 : "=&a"(r), "+D"(base) :: "rcx", "r11", "memory", "cc");
}
static inline bool mb_gs_in_guest(void) {
	uintptr_t v;
	__asm__ volatile("movq %%gs:0, %0" : "=r"(v));
	return v == MB_GS_MAGIC;
}
/* guest block's [self], read through gs: valid only while mb_gs_in_guest() */
static inline uintptr_t mb_gs_block_now(void) {
	uintptr_t v;
	__asm__ volatile("movq %%gs:%c1, %0" : "=r"(v) : "i"(MB_TIB_SELF * 8));
	return v;
}
static inline uintptr_t mb_gs_host_now(void) {
	uintptr_t v;
	__asm__ volatile("movq %%gs:%c1, %0" : "=r"(v) : "i"(MB_TIB_HOST_GS * 8));
	return v;
}
/* guarded.S: swap this thread to its guest block / back to the OS's; each
 * keeps every register and is a no-op when already there (the second) */
void mb_gs_to_guest(void);
void mb_gs_to_host(void);
#endif

void      mb_context_init(mb_context *c, uintptr_t guest_rsp, uintptr_t guest_rsp_alt, mb_syscall_cb dispatch);
void      mb_prepare_thread(void);              /* install gs base once per host thread */
#ifndef _WIN32
#define MB_HIDDEN __attribute__((visibility("hidden")))
/* the trampolines that run the guest's fault handler on the faulting thread's
 * own stack (guarded.S, guarded_aarch64.S; tripguard.c) */
MB_HIDDEN void mb_fault_tramp_guest(void), mb_fault_tramp_guest_end(void);
MB_HIDDEN void mb_fault_tramp_host(void), mb_fault_tramp_host_end(void);
#if defined(__x86_64__)
/* this host thread's block at the gs base (context.c), and the words in it
 * that hand a fault to the trampoline */
uintptr_t *mb_thread_block(void);
#define MB_TIB_FAULT_FN       4   /* the function to call (guest ABI) */
#define MB_TIB_FAULT_RIP      5   /* the interrupted rip, rdi and rsi */
#define MB_TIB_FAULT_RDI      6
#define MB_TIB_FAULT_RSI      7
#define MB_TIB_FAULT_DECLINED 8   /* the address the handler did not claim */
/* what the trampoline saves the vector state with (tripguard.c) */
MB_HIDDEN extern uint64_t mb_xsave_size, mb_xsave_mask;
#if !defined(_WIN32)
/* Where the guest's handler returns to from the guest's trampoline: a jump,
 * at a fixed place in the interop area (context.c), to
 * mb_fault_tramp_guest_return. The return address the handler leaves on the
 * guest's stack is then the same in every process (guarded.S). */
#define MB_FAULT_RETURN (MB_ORG + 0xf00ull)
MB_HIDDEN void mb_fault_tramp_guest_return(void);
#endif
#elif defined(__aarch64__)
/* where each trampoline's udf is: the SIGILL that puts the registers back */
MB_HIDDEN void mb_fault_tramp_guest_resume(void), mb_fault_tramp_host_resume(void);
#define MB_FAULT_RECORD_WORDS 34   /* x0-x30, sp, pc, pstate */
#define MB_FAULT_TRAMP_FRAME  816  /* the trampoline's own frame (guarded_aarch64.S) */
#define MB_FAULT_TRAMP_ADDR   36   /* its word that holds the fault's address */
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
#endif
uintptr_t mb_get_callback_ptr(uintptr_t slot); /* fixed extcall thunk address */

/* thunk manager: RWX stubs wrapping guest entries with the stack-switch call-in */
typedef struct mb_thunks mb_thunks;
mb_thunks *mb_thunks_new(void);
void       mb_thunks_free(mb_thunks *t);
uintptr_t  mb_thunks_get(mb_thunks *t, uintptr_t guest_entry, mb_context *c);
/* A host callback the guest may call, wrapped so the host's %fs is back in
 * place before any host code runs. Returns cb unchanged when no swap is on. */
uintptr_t  mb_thunks_get_extcall(mb_thunks *t, uintptr_t cb, mb_context *c);

/* ---- elf.c ---- */
typedef struct mb_elf mb_elf;
/* parse+load the guest image into b; fills *out. Returns 0 on success. */
int       mb_elf_load(const uint8_t *image, size_t image_len, const char *module_name,
                      const mb_layout *layout, mb_block *b, mb_elf **out);
void      mb_elf_free(mb_elf *e);
uintptr_t mb_elf_entry(const mb_elf *e);
bool      mb_elf_has_tls(const mb_elf *e); /* guest carries PT_TLS -> needs %fs swapping */
/* why this host cannot run the image (an Intel Mac: thread locals it cannot
 * reach), or NULL; and how many thread-pointer loads were patched (elf.c) */
const char *mb_elf_refusal(const mb_elf *e);
size_t    mb_elf_tp_patched(const mb_elf *e);
uintptr_t mb_elf_proc_addr(const mb_elf *e, const char *name); /* 0 if absent */
void      mb_elf_seal(mb_elf *e, mb_block *b);   /* mprotect RO sections */
const uint8_t *mb_elf_hash(const mb_elf *e);     /* 32 bytes */
mb_range  mb_elf_span(const uint8_t *image, size_t image_len); /* PT_LOAD span */
/* every offset and count the two above follow lies inside the image; false
 * (and why) for a damaged or cut-short one. Called before either. */
bool      mb_elf_check(const uint8_t *image, size_t image_len, char *why, size_t whylen);

/* ---- fs.c ---- */
typedef struct mb_fs mb_fs;
mb_fs *mb_fs_new(void);
/* guest kit revision 2's answers (see struct mb_fs) */
void mb_fs_set_linux_answers(mb_fs *fs, bool on);
void   mb_fs_free(mb_fs *fs);
int    mb_fs_mount(mb_fs *fs, const char *name, const uint8_t *data, size_t len, bool writable);
/* read-only, read on demand from the host's disk; nothing is copied */
int    mb_fs_mount_path(mb_fs *fs, const char *name, const char *path);
int    mb_fs_mount_path_writable(mb_fs *fs, const char *name, const char *path);
int    mb_fs_mount_path_appending(mb_fs *fs, const char *name, const char *path);
int    mb_fs_unmount(mb_fs *fs, const char *name, uint8_t **out_data, size_t *out_len); /* caller frees */
/* syscall-shaped ops: return value or -errno */
mb_sword mb_fs_open(mb_fs *fs, const char *name, int flags);
mb_sword mb_fs_close(mb_fs *fs, int fd);
mb_sword mb_fs_dup(mb_fs *fs, int fd);
mb_sword mb_fs_read(mb_fs *fs, int fd, uint8_t *buf, size_t n);
mb_sword mb_fs_write(mb_fs *fs, int fd, const uint8_t *buf, size_t n);
mb_sword mb_fs_pwrite(mb_fs *fs, int fd, const uint8_t *buf, size_t n, mb_sword offset);
mb_sword mb_fs_seek(mb_fs *fs, int fd, mb_sword offset, int whence);
mb_sword mb_fs_stat_name(mb_fs *fs, const char *name, void *kstat);
bool     mb_fs_exists(mb_fs *fs, const char *name);
mb_sword mb_fs_stat_fd(mb_fs *fs, int fd, void *kstat);
mb_sword mb_fs_truncate_name(mb_fs *fs, const char *name, mb_sword size);
mb_sword mb_fs_truncate_fd(mb_fs *fs, int fd, mb_sword size);
mb_sword mb_fs_sync_fd(mb_fs *fs, int fd);
size_t   mb_fs_sysout_tail(const mb_fs *fs, char *out, size_t cap);
size_t   mb_fs_read_avail(mb_fs *fs, int fd, size_t n);   /* bytes a read of n will write */
/* the open descriptors, for states and deltas (fs.c, 2026-10-18) */
int      mb_fs_save_handles(const mb_fs *fs, mb_write_cb w, uintptr_t ud);
int      mb_fs_load_handles(mb_fs *fs, mb_read_cb r, uintptr_t ud);
/* The core log: copy every guest stdout/stderr write into this file (UTF-8
 * path, appended), or stop with NULL. 0 or -errno. */
int      mb_set_output_file(const char *path);
/* bytes ever written to stdout/stderr, and the newest of those written since a
 * count of them (at most cap, and at most what the ring still holds) */
uint64_t mb_fs_sysout_total(const mb_fs *fs);
size_t mb_fs_sysout_since(const mb_fs *fs, uint64_t mark, char *out, size_t cap); /* newest console bytes, oldest first */

/* Internal helpers shared with tripguard (memblock.c). */
mb_prot mb_page_native_prot(const mb_page *p);
/* false only when a copy was needed and no memory could be had for it */
bool    mb_page_maybe_snapshot(mb_page *p, uintptr_t mirror_addr);
/* The pool of page-sized slots the copies above come from (baseline copies,
 * hot-page shadows, Windows stack shadows). Safe in the fault handler. */
uint8_t *mb_snap_alloc(void);
void    mb_snap_release(uint8_t *p);
/* for the tests: slots on the free list now, and slots ever mapped */
void    mb_snap_counts(size_t *free_now, size_t *mapped);
/* The plan's half of a write fault: this page is about to change, so if a
 * planned state still owes it, copy it first. Two words and a page copy, and
 * only while a plan is open. */
void    mb_block_plan_capture(mb_block *b, size_t pi);

/* ---- a whole machine, taken while it runs (see memblock.c) ----
 *
 * state_size says what the state will weigh; state_plan writes everything but
 * the page data into a buffer of that size, holds the pages the data will come
 * from and returns where the data starts; plan_fill copies a range of those
 * pages on any thread; plan_finish copies whatever is left and gives the pages
 * their ordinary protection back. Between plan and finish the machine may run:
 * a write to a page nobody has copied yet is copied by the fault handler. */
size_t  mb_block_state_size(mb_block *b);
size_t  mb_block_state_plan(mb_block *b, uint8_t *dest);
/* the same, refusing (0) when the state would not fit in `capacity` bytes */
size_t  mb_block_state_plan_within(mb_block *b, uint8_t *dest, size_t capacity);
size_t  mb_block_plan_fill(mb_block *b, size_t from, size_t to);
size_t  mb_block_plan_count(const mb_block *b);
int     mb_block_plan_finish(mb_block *b);
void    mb_block_epoch_capture(mb_block *b, size_t pi, uintptr_t mirror_addr);

/* One page just became writable, so an epoch has to hold it again next time.
 * Called from the fault handler, which is why it only sets a bit. */
void    mb_block_note_unheld(mb_block *b, size_t pi);
/* The tracking lock. Taken by the fault handler around its bookkeeping and by
 * every block operation that writes the per-frame words (see mb_block). Never
 * held across a callback into the caller, and never taken twice by one thread:
 * held_here is how the handler finds out that the fault it is looking at was
 * taken by the thread that holds the lock, i.e. by a block operation or by the
 * handler itself, in which case serving it would wait for ever. */
void    mb_block_track_lock(mb_block *b);
void    mb_block_track_unlock(mb_block *b);
bool    mb_block_track_held_here(const mb_block *b);
/* One page's dirty bit, and the packed copy of it, together. */
void    mb_block_note_dirty(mb_block *b, size_t pi, bool dirty);
/* Do the packed maps say what the page array says? For tests. */
bool    mb_block_maps_consistent(const mb_block *b);

/* ---- the host's page (memblock.c) ----
 *
 * MB_PAGESIZE is the MACHINE's page, which the guest sees and which the spec
 * fixes at 4 KiB on every host. The host's own page - the smallest thing the
 * OS will protect - is asked of the OS at runtime and may be larger: 16 KiB on
 * Apple silicon, 64 KiB on some aarch64 kernels. Then one host page holds a
 * GROUP of machine pages that share one protection, and memblock protects by
 * group (see group_native_prot). On a 4 KiB host a group is one page and every
 * path is exactly what it was. mb_host_page_init runs at the first block's
 * creation, outside any handler; afterwards these are plain reads. */
extern unsigned mb_host_page_shift;   /* log2 of the host page, >= MB_PAGESHIFT */
void    mb_host_page_init(void);
static inline size_t mb_group_pages(void) { return (size_t)1 << (mb_host_page_shift - MB_PAGESHIFT); }
/* Give the host page holding machine page pi the protection its whole group
 * calls for. What the fault handler does after letting a write through. 0 ok. */
int     mb_block_protect_group(mb_block *b, size_t pi);
/* macOS, which maps nothing writable and executable at once: a fault on a
 * host page the guest may both write and run, for the access its mapping
 * does not allow right now. Remaps it for that access and answers true; false
 * for every other fault. Elsewhere always false. From the fault handler. */
bool    mb_block_wx_flip(mb_block *b, uintptr_t addr, bool exec, bool write);

/* ---- diagnostics (diag.c) ----
 * For the last words of a dying sandbox. Goes to stderr AND to a file, because a
 * host loaded into a GUI process has no stderr and "it vanished" is not a bug
 * report. Fatal paths only: no file is written during a healthy run. */
void    mb_diag(const char *fmt, ...);

/// JSON describing what built this library (see diag.c). Exported as wbx_build_info.
const char *mb_build_info(void);
void    mb_diag_banner(const char *what);
/* the guest's last stdout/stderr, into the diagnostic log; for fatal paths */
typedef struct mb_host mb_host;
void    mb_host_diag_guest_output(mb_host *h);

#endif
