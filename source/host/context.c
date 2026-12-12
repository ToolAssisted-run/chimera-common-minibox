/* Host<->guest transitions. Maps the fixed interop blob (interop.bin, assembled
 * from BizHawk waterboxhost src/context/interop.s) at MB_ORG and drives entries through it.
 * Faithful C port of BizHawk waterboxhost src/context/{mod.rs,thunks.rs} (Linux path). */
#ifndef _WIN32
#define _GNU_SOURCE
#endif
#include "minibox_internal.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#ifndef _WIN32
#include <sys/syscall.h>
#include <unistd.h>
#include <stddef.h>
#if defined(__linux__)
#include <sys/auxv.h>
#endif
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#define CALL_GUEST_SIMPLE_ADDR (MB_ORG + 0x100)
#define CALL_GUEST_IMPL_ADDR   (MB_ORG + 0x200)
#define EXTCALL_THUNK_ADDR     (MB_ORG + 0x300)
#define RUNTIME_TABLE_ADDR     (MB_ORG + 0x800)

/* guarded.S reads the context by offset; any change to mb_context must move these */
_Static_assert(offsetof(mb_context, thread_area) == 0x000, "guarded.S CTX_THREAD_AREA");
_Static_assert(offsetof(mb_context, host_rsp) == 0x008, "guarded.S CTX_HOST_RSP");
_Static_assert(offsetof(mb_context, guest_rsp) == 0x010, "guarded.S CTX_GUEST_RSP");
_Static_assert(offsetof(mb_context, host_rsp_alt) == 0x018, "guarded.S CTX_HOST_RSP_ALT");
_Static_assert(offsetof(mb_context, guest_rsp_alt) == 0x020, "guarded.S CTX_GUEST_RSP_ALT");
_Static_assert(offsetof(mb_context, host_fs) == 0x238, "guarded.S CTX_HOST_FS");
_Static_assert(offsetof(mb_context, fs_swap) == 0x240, "guarded.S CTX_FS_SWAP");
_Static_assert(offsetof(mb_context, dead) == 0x241, "guarded.S CTX_DEAD");
_Static_assert(offsetof(mb_context, esc_rsp) == 0x248, "guarded.S CTX_ESC_RSP");
_Static_assert(offsetof(mb_context, calls) == 0x250, "guarded.S CTX_CALLS");
_Static_assert(offsetof(mb_context, guest_mxcsr) == 0x258, "guarded.S CTX_GUEST_MXCSR");
_Static_assert(offsetof(mb_context, host_mxcsr) == 0x25c, "guarded.S CTX_HOST_MXCSR");
_Static_assert(offsetof(mb_context, guest_fcw) == 0x260, "guarded.S CTX_GUEST_FCW");
_Static_assert(offsetof(mb_context, host_fcw) == 0x262, "guarded.S CTX_HOST_FCW");
_Static_assert(MB_ORG + 0x200 == 0x35f00000200ull, "guarded.S CALL_GUEST_IMPL");

/* interop.bin lives in the sibling reference tree; embedded at build time. */
extern const unsigned char mb_interop_bin[];
extern const unsigned int  mb_interop_bin_len;

static bool g_interop_ready = false;

/* A range grown to whole HOST pages (mb_host_page_shift): what the OS maps and
 * protects, which on a 16 KiB or 64 KiB host is more than the machine's page. */
static mb_range host_page_expand(mb_range r) {
	const uintptr_t m = ((uintptr_t)1 << mb_host_page_shift) - 1;
	mb_range o; o.start = r.start & ~m; o.size = ((mb_range_end(r) + m) & ~m) - o.start; return o;
}

#if defined(__x86_64__)
/* The wide vector registers, cleared where control passes from the host to
 * the guest (2026-12-12).
 *
 * The blob's three ways into guest code (the guest-entry thunk, the return
 * from a system call, the return from a call out to the host) clear the
 * integer scratch registers and xmm0-15 (interop_bin.c), but not what lies
 * above xmm0-15 (the upper halves of ymm and zmm0-15), the mask registers
 * k0-k7 or zmm16-31. Host code - the C library's string functions - leaves
 * host values there, and the guest's fault trampoline saves every register
 * on a guest stack (guarded.S), which is in every state: two runs of Xenia
 * stored different host pointers that way. Saving less is not the answer,
 * because guest code may use those registers itself (a JIT in the guest picks
 * AVX-512 by CPUID; Xenia's does), and the code a fault interrupted must get
 * them all back. So at each of the three places a call to a short routine
 * written here clears them: vzeroall where the OS turned AVX on (it zeroes
 * ymm0-15 and zmm0-15 whole), and where it turned AVX-512 on also k0-k7
 * (kxorw) and zmm16-31 (vpxord, which zeroes a register's upper bits too).
 * All of these are scratch across a call in the guest's ABI, so no guest
 * can count on them across one, and nothing crossing the boundary is a
 * float. A machine without AVX runs the blob as it is. */
#define MB_WIDE_CLEAR (MB_ORG + 0xc00ull)
static int cpu_wide_registers(void) {   /* 0: none, 1: AVX, 2: AVX and AVX-512 */
	uint32_t a, b, c, d, lo, hi;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	if (!(c & (1u << 27)) || !(c & (1u << 28))) return 0;   /* OSXSAVE, AVX */
	__asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
	if ((lo & 6) != 6) return 0;                            /* SSE and AVX state */
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0), "c"(0));
	if (a < 7) return 1;
	__asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
	return (b & (1u << 16)) && (lo & 0xe0) == 0xe0 ? 2 : 1; /* AVX512F; opmask, ZMM_Hi256, Hi16_ZMM */
}

static void interop_clear_wide_registers(void) {
	const int wide = cpu_wide_registers();
#ifdef MB_TEST_BREAK_WIDE_CLEAR   /* a test build: the blob as it is */
	return;
#endif
	if (wide == 0) return;
	static const unsigned char avx[] = { 0xc5, 0xfc, 0x77 };   /* vzeroall */
	static const unsigned char avx512[] = {
		0xc5, 0xfc, 0x47, 0xc0, 0xc5, 0xf4, 0x47, 0xc9,   /* kxorw %k0,%k0,%k0; %k1 */
		0xc5, 0xec, 0x47, 0xd2, 0xc5, 0xe4, 0x47, 0xdb,   /* %k2; %k3 */
		0xc5, 0xdc, 0x47, 0xe4, 0xc5, 0xd4, 0x47, 0xed,   /* %k4; %k5 */
		0xc5, 0xcc, 0x47, 0xf6, 0xc5, 0xc4, 0x47, 0xff,   /* %k6; %k7 */
		0x62, 0xa1, 0x7d, 0x00, 0xef, 0xc0, 0x62, 0xa1, 0x75, 0x00, 0xef, 0xc9,   /* vpxord %xmm16..17 */
		0x62, 0xa1, 0x6d, 0x00, 0xef, 0xd2, 0x62, 0xa1, 0x65, 0x00, 0xef, 0xdb,   /* 18..19 */
		0x62, 0xa1, 0x5d, 0x00, 0xef, 0xe4, 0x62, 0xa1, 0x55, 0x00, 0xef, 0xed,   /* 20..21 */
		0x62, 0xa1, 0x4d, 0x00, 0xef, 0xf6, 0x62, 0xa1, 0x45, 0x00, 0xef, 0xff,   /* 22..23 */
		0x62, 0x01, 0x3d, 0x00, 0xef, 0xc0, 0x62, 0x01, 0x35, 0x00, 0xef, 0xc9,   /* 24..25 */
		0x62, 0x01, 0x2d, 0x00, 0xef, 0xd2, 0x62, 0x01, 0x25, 0x00, 0xef, 0xdb,   /* 26..27 */
		0x62, 0x01, 0x1d, 0x00, 0xef, 0xe4, 0x62, 0x01, 0x15, 0x00, 0xef, 0xed,   /* 28..29 */
		0x62, 0x01, 0x0d, 0x00, 0xef, 0xf6, 0x62, 0x01, 0x05, 0x00, 0xef, 0xff,   /* 30..31 */
	};
	unsigned char *at = (unsigned char *)MB_WIDE_CLEAR;
	memcpy(at, avx, sizeof avx);
	at += sizeof avx;
	if (wide == 2) {
		memcpy(at, avx512, sizeof avx512);
		at += sizeof avx512;
	}
	*at = 0xc3;   /* ret */
	/* The three places: each begins with sixteen pxor (66 0f ef c0 is the
	 * first), and the guest-entry one goes on with call *%r11 at +0x48.
	 * Each now calls the routine first; the returns then return, the entry
	 * jumps on to its call *%r11. The guest's stack has room: the guest made
	 * a call to get here, or is about to be called. */
	static const uint32_t sites[3] = { 0x150, 0x790, 0x1a0 };
	for (int i = 0; i < 3; i++) {
		unsigned char *p = (unsigned char *)(uintptr_t)(MB_ORG + sites[i]);
		if (p[0] != 0x66 || p[1] != 0x0f || p[2] != 0xef || p[3] != 0xc0 || (i == 2 && (p[0x48] != 0x41 || p[0x49] != 0xff))) {
			fprintf(stderr, "miniBox: the interop blob is not the one the vector clearing was written for\n");
			abort();
		}
		const int32_t rel = (int32_t)((int64_t)MB_WIDE_CLEAR - (int64_t)(MB_ORG + sites[i] + 5));
		p[0] = 0xe8;   /* call MB_WIDE_CLEAR */
		memcpy(p + 1, &rel, sizeof rel);
		if (i < 2) p[5] = 0xc3;   /* ret */
		else { p[5] = 0xeb; p[6] = 0x48 - 7; }   /* jmp to the call *%r11 */
	}
}
#endif

static void init_interop_area(void) {
	if (g_interop_ready) return;
	mb_host_page_init();
	mb_range want = { MB_ORG, mb_interop_bin_len };
#if defined(__x86_64__)
	/* room for what is written after the blob: the vector clearing at 0xc00,
	 * the fault handler's return at 0xf00 */
	if (want.size < 0x1000) want.size = 0x1000;
#endif
	mb_range got;
	if (mb_pal_map_anon(host_page_expand(want), MB_PROT_RW, &got) != 0) {
		fprintf(stderr, "miniBox: failed to map interop area at %llx\n", (unsigned long long)MB_ORG);
		abort();
	}
	memcpy((void *)MB_ORG, mb_interop_bin, mb_interop_bin_len);
#if defined(__x86_64__)
	if (mb_interop_bin_len > MB_WIDE_CLEAR - MB_ORG) {
		fprintf(stderr, "miniBox: the interop blob covers the vector clearing at %llx\n", (unsigned long long)MB_WIDE_CLEAR);
		abort();
	}
	interop_clear_wide_registers();
#endif
#if defined(__x86_64__) && !defined(_WIN32)
	/* jmp *0(%rip), then the address it reads: where the guest's fault
	 * handler returns to (MB_FAULT_RETURN, guarded.S) */
	if (mb_interop_bin_len > MB_FAULT_RETURN - MB_ORG) {
		fprintf(stderr, "miniBox: the interop blob covers the fault handler's return at %llx\n", (unsigned long long)MB_FAULT_RETURN);
		abort();
	}
	{
		static const unsigned char jmp[6] = { 0xff, 0x25, 0x00, 0x00, 0x00, 0x00 };
		const uintptr_t to = (uintptr_t)&mb_fault_tramp_guest_return;
		memcpy((void *)MB_FAULT_RETURN, jmp, sizeof jmp);
		memcpy((void *)(MB_FAULT_RETURN + sizeof jmp), &to, sizeof to);
	}
#endif
	mb_pal_protect(host_page_expand(want), MB_PROT_RX);
#ifdef MB_INTEROP_SLOT
	/* the word the aarch64 blob finds the running context in (interop_aarch64.S) */
	mb_range slot = { MB_INTEROP_SLOT, sizeof(uintptr_t) };
	if (mb_pal_map_anon(host_page_expand(slot), MB_PROT_RW, &got) != 0) {
		fprintf(stderr, "miniBox: failed to map the interop slot at %llx\n", (unsigned long long)MB_INTEROP_SLOT);
		abort();
	}
#endif
#ifdef MB_TP_SLOT
	/* the word the guest reads its thread pointer from (minibox_internal.h) */
	mb_range tp = { MB_TP_SLOT, sizeof(uintptr_t) };
	if (mb_pal_map_anon(host_page_expand(tp), MB_PROT_RW, &got) != 0) {
		fprintf(stderr, "miniBox: failed to map the thread pointer slot at %llx\n", (unsigned long long)MB_TP_SLOT);
		abort();
	}
#endif
	/* aarch64 does not keep its instruction cache coherent with stores: code
	 * written as data has to be published before it is run (x86-64: nothing) */
	__builtin___clear_cache((char *)MB_ORG, (char *)(MB_ORG + want.size));
#if defined(_WIN32) && defined(__x86_64__)
	/* register the hand-written unwind info so host SEH can unwind across the
	 * guest stack-switch (the table lives at RUNTIME_TABLE_ADDR in interop.bin;
	 * x86-64's: the aarch64 blob has none yet, so on Windows on arm64 an
	 * exception cannot be unwound through a guest call) */
	if (!RtlAddFunctionTable((PRUNTIME_FUNCTION)RUNTIME_TABLE_ADDR, 2, MB_ORG)) {
		fprintf(stderr, "miniBox: RtlAddFunctionTable failed\n");
		abort();
	}
#endif
	g_interop_ready = true;
}

#if !defined(_WIN32) && (defined(__x86_64__) || defined(__amd64__))
/* Per-host-thread mini-TLS block reached via [gs:0x18] (index 3). Windows uses
 * the TEB's SubSystemTib field at gs:0x18 directly, so no setup is needed.
 * Words 4 to 8 carry a fault to the guest's fault handler (MB_TIB_FAULT_*,
 * tripguard.c): the trampoline that runs it reads them through %gs, the one
 * base that is this thread's whichever %fs is loaded.
 * (aarch64 has no gs: its blob reads the context from MB_INTEROP_SLOT.) */
static __thread uintptr_t g_tib[16];

uintptr_t *mb_thread_block(void) { return g_tib; }
#endif


#if defined(__APPLE__) && defined(__x86_64__)
#include <pthread.h>
/* This thread's gs base as the OS has it: &pthread_self()->tsd[0]. Nothing
 * reads it directly, so it is found the way it is laid out - a pthread key's
 * slot is base + 8 * key, and a value stored under a key is found in the
 * thread's struct (the pthread_t sits at gs:0, 224 bytes before the base on
 * macOS 27, but that is not relied on). */
static pthread_key_t gs_key;
static void make_gs_key(void) { pthread_key_create(&gs_key, NULL); }
static uintptr_t os_gs_base(void) {
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, make_gs_key);
	const pthread_key_t key = gs_key;
	const uintptr_t magic = 0x6d625f6773626173ull;
	pthread_setspecific(key, (void *)magic);
	const uintptr_t *p = (const uintptr_t *)pthread_self();
	uintptr_t base = 0;
	for (int i = 0; i < 4096 && base == 0; i++)
		if (p[i] == magic) base = (uintptr_t)&p[i] - (uintptr_t)key * 8;
	pthread_setspecific(key, NULL);
	return base;
}

/* This thread's block, made if it has not been. */
static void make_thread_block(void) {
	if (g_tib[0] == MB_GS_MAGIC) return;
	g_tib[MB_TIB_SELF] = (uintptr_t)g_tib;
	g_tib[MB_TIB_HOST_GS] = os_gs_base();
	if (g_tib[MB_TIB_HOST_GS] == 0) {
		fprintf(stderr, "miniBox: cannot find this thread's gs base\n");
		abort();
	}
	g_tib[0] = MB_GS_MAGIC;   /* last: it is what says the rest is there */
}

/* for guarded.S, on the OS's gs: the block this thread's guest runs on. A thread
 * that enters a guest without having been prepared is made one here, since the
 * swap back to the OS's gs is told by the block's magic, and a thread left on a
 * block that has none would run host code on it. */
MB_HIDDEN uintptr_t mb_gs_block_c(void) { make_thread_block(); return (uintptr_t)g_tib; }
#endif

void mb_prepare_thread(void) {
	init_interop_area();
#if defined(__APPLE__) && (defined(__x86_64__) || defined(__amd64__))
	make_thread_block();
#elif !defined(_WIN32) && (defined(__x86_64__) || defined(__amd64__))
	uintptr_t gs = 0;
	if (syscall(SYS_arch_prctl, 0x1004 /*ARCH_GET_GS*/, &gs) == 0 && gs == 0) {
		syscall(SYS_arch_prctl, 0x1001 /*ARCH_SET_GS*/, (uintptr_t)&g_tib[0]);
	}
#endif
}

#ifdef MB_HAVE_FSBASE
/* A thread pointer for the guest's first instructions.
 *
 * The guest only gets its own %fs once musl has built its TLS block and called
 * __set_thread_area - but musl's own startup reaches for a thread local before
 * that, and so does anything the compiler inlined ahead of it. Until then %fs
 * is whatever the host left there, and what the host leaves there differs:
 * on Linux it is glibc's TCB, so the reads land on real memory and the guest
 * gets away with nonsense; on Windows nothing uses %fs and its base is 0, so
 * the first thread-local read dereferences -8 and the guest is dead before it
 * can install the pointer that would have saved it.
 *
 * So it starts with one: a zeroed host page, pointed at from the middle so
 * that the negative offsets a TLS block uses stay inside it. Nothing durable
 * lives here - musl overwrites thread_area with the real block within the
 * first call - and it is never read again afterwards. */
uintptr_t mb_early_tp = 0;   /* the audit knows to forgive this one */
static uintptr_t mb_early_thread_pointer(void) {
	uintptr_t p = mb_early_tp;
	if (p == 0) {
		mb_range want = { 0, MB_PAGESIZE * 2 }, got;
		if (mb_pal_map_anon(want, MB_PROT_RW, &got) == 0)
			p = mb_early_tp = got.start + MB_PAGESIZE;
	}
	return p;
}
#endif

void mb_context_init(mb_context *c, uintptr_t guest_rsp, uintptr_t guest_rsp_alt, mb_syscall_cb dispatch) {
	memset(c, 0, sizeof(*c));
	c->guest_rsp = guest_rsp;
	c->guest_rsp_alt = guest_rsp_alt;
	c->dispatch_syscall = dispatch;
	c->guest_fcw = MB_GUEST_FCW_START;
	c->guest_mxcsr = MB_GUEST_MXCSR_START;
	mb_fpu_get(&c->host_fcw, &c->host_mxcsr);
#ifdef MB_HAVE_FSBASE
	/* Replaced by the guest's own the moment musl installs it. */
	c->thread_area = mb_early_thread_pointer();
#endif
}

typedef uintptr_t (MB_SYSV *call_guest_simple_fn)(uintptr_t entry, mb_context *c);

#ifdef MB_HAVE_FSBASE
/* Whether %fs swapping is on, as a PLAIN GLOBAL. The syscall dispatcher has to
 * restore the host's %fs as its very first instruction - it is entered with the
 * guest's %fs, and any libc call made before the swap (getenv, even one that
 * only reads errno) would run against guest TLS and corrupt it. So the decision
 * cannot involve a function call there; it is made once, here, in host context. */
bool mb_fs_swap = false;
mb_context *mb_guest_ctx = NULL;

/* Does the OS let userspace use rdfsbase/wrfsbase? They fault when it does not,
 * so this is asked once and never guessed. Each platform is asked the way it
 * documents: Linux advertises it in AT_HWCAP2, Windows answers
 * IsProcessorFeaturePresent. A fault probe would be at the mercy of whatever
 * debugger happens to intercept the signal first. */
#if defined(__aarch64__)
/* The thread pointer is a word of memory (MB_TP_SLOT): always there, on
 * every OS. */
bool mb_fsbase_ok(void) {
	mb_fs_swap = true;
	return true;
}
#elif defined(_WIN32)
#ifndef PF_RDWRFSGSBASE_AVAILABLE
#define PF_RDWRFSGSBASE_AVAILABLE 22
#endif
bool mb_fsbase_ok(void) {
	static int cached = -1;
	if (cached >= 0) return cached != 0;
	cached = IsProcessorFeaturePresent(PF_RDWRFSGSBASE_AVAILABLE) ? 1 : 0;
	if (!cached && getenv("MB_FORCE_FS_SWAP")) cached = 1;  /* testing only */
	if (getenv("MB_NO_FSGSBASE")) cached = 0;   /* testing only: probe off */
	mb_fs_swap = cached != 0;
	return cached != 0;
}
#elif defined(__x86_64__)
#ifndef HWCAP2_FSGSBASE
#define HWCAP2_FSGSBASE (1u << 1)
#endif
bool mb_fsbase_ok(void) {
	static int cached = -1;
	if (cached >= 0) return cached != 0;
#ifdef __APPLE__
	/* macOS gives userspace no rdfsbase/wrfsbase (they are SIGILL, Rosetta
	 * included), so a guest with %fs-direct TLS cannot be hosted here. */
	cached = 0;
#else
	cached = (getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE) != 0;
	if (!cached && getenv("MB_FORCE_FS_SWAP")) cached = 1;  /* testing only */
#endif
	if (getenv("MB_NO_FSGSBASE")) cached = 0;   /* testing only: probe off */
	mb_fs_swap = cached != 0;
	return cached != 0;
}
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
#endif

static uintptr_t call_guest_simple_fs(uintptr_t entry, mb_context *c);

/* The guest's floating-point control words in, the host's back after: the
 * same as guarded.S does for an exported call (see mb_context). */
uintptr_t mb_call_guest_simple(uintptr_t entry, mb_context *c) {
	const uint16_t prev_fcw = c->host_fcw;
	const uint32_t prev_mxcsr = c->host_mxcsr;
	mb_fpu_get(&c->host_fcw, &c->host_mxcsr);
	mb_fpu_set(&c->guest_fcw, &c->guest_mxcsr);
	const uintptr_t r = call_guest_simple_fs(entry, c);
	mb_fpu_get(&c->guest_fcw, &c->guest_mxcsr);
	mb_fpu_set(&c->host_fcw, &c->host_mxcsr);
	c->host_fcw = prev_fcw;
	c->host_mxcsr = prev_mxcsr;
	return r;
}

static uintptr_t call_guest_simple_fs(uintptr_t entry, mb_context *c) {
	/* The blob's address goes through an empty asm so the compiler cannot
	 * see it as a constant: GCC's inliner, handed a constant that is not a
	 * function, turns the call into "unreachable" and drops it - with -O3
	 * the guest's _start was never called (2026-10-18). */
	uintptr_t blob = CALL_GUEST_SIMPLE_ADDR;
	__asm__("" : "+r"(blob));
	call_guest_simple_fn f = (call_guest_simple_fn)blob;
	/* the context the fault handlers judge a fault against is the one running
	 * now - for every guest, as the entry thunks set it */
	mb_guest_ctx = c;
#if defined(__APPLE__) && defined(__x86_64__)
	/* the guest runs on its own gs (minibox_internal.h): in for the call,
	 * and the OS's back before any host code */
	mb_gs_to_guest();
	const uintptr_t gs_result = f(entry, c);
	mb_gs_to_host();
	return gs_result;
#endif
#ifdef MB_HAVE_FSBASE
	/* Guest code may use %fs-direct TLS (Rust does); give it its own thread
	 * pointer and put the host's %fs back afterwards. On the very first entry
	 * (_start) thread_area is still 0 - musl sets it during that call - so
	 * leave %fs alone until it exists; the guest uses %gs until then.
	 * The host's base is parked (and put back) whenever the probe says the
	 * instructions exist, even for a guest that never swaps: a repair may
	 * have installed the guest's thread pointer meanwhile. */
	if (mb_fs_swap) {
		c->host_fs = mb_rdfsbase();
		if (c->fs_swap) {
			if (c->thread_area) mb_wrfsbase(c->thread_area);
			uintptr_t r = f(entry, c);
			mb_wrfsbase(c->host_fs);
			return r;
		}
		uintptr_t r = f(entry, c);
		mb_wrfsbase(c->host_fs);
		return r;
	}
#endif
	return f(entry, c);
}

uintptr_t mb_get_callback_ptr(uintptr_t slot) {
	return EXTCALL_THUNK_ADDR + slot * 16;
}

/* ---- thunk manager (thunks.rs) ---- */
/* 32 was enough for the bare stack-switch jump; the %fs swap a Rust guest needs
 * (see mb_thunks_get) brings one thunk to 71 bytes.
 *
 * ONE PAGE WAS NOT ENOUGH. A page holds 32 thunks, shared between entry points
 * and extcall wrappers, and a core with the full optional tooling wants more
 * than that: quickerNES asks for 45 and silently got 32 - mb_thunks_get
 * answered 0 for the rest, which mb_host_proc_addr reports exactly the way it
 * reports a symbol that is not there, so the host read a full pool as "this
 * core exports no trace logger and no save data". Found 2026-09-20 building
 * Chimera's memory callbacks, which were the exports that fell off the end.
 *
 * 16 pages is 512 thunks, which is 64 KiB of address space per instance and
 * more than any core has exports. And exhaustion is no longer silent. */
#define THUNK_SIZE 128
#define THUNK_ARENA (16u * MB_PAGESIZE)
#define THUNK_CAP (THUNK_ARENA / THUNK_SIZE)
struct mb_thunks {
	mb_range mem;      /* where the thunks run */
	mb_range wmem;     /* where they are written: mem itself, or (macOS, which
	                      maps nothing writable and executable at once) a
	                      writable view of the same pages */
	uintptr_t entries[THUNK_CAP];
	uintptr_t ptrs[THUNK_CAP];
	size_t count;
	/* callbacks pointing the other way (guest -> host) get their own wrappers */
	uintptr_t ext_entries[THUNK_CAP];
	uintptr_t ext_ptrs[THUNK_CAP];
	size_t ext_count;
};

mb_thunks *mb_thunks_new(void) {
	mb_thunks *t = (mb_thunks *)calloc(1, sizeof(mb_thunks));
	if (mb_pal_map_code(THUNK_ARENA, &t->mem, &t->wmem) != 0) { free(t); return NULL; }
	return t;
}

void mb_thunks_free(mb_thunks *t) {
	if (!t) return;
	mb_pal_unmap_code(t->mem, t->wmem);
	free(t);
}

static void emit8(uint8_t **p, uint8_t v) { *(*p)++ = v; }
static void emit32(uint8_t **p, uint32_t v) { memcpy(*p, &v, 4); *p += 4; }
static void emit64(uint8_t **p, uintptr_t v) { memcpy(*p, &v, 8); *p += 8; }

#if defined(__aarch64__)
/* The few aarch64 instructions the thunks are made of. Literals are loaded
 * pc-relative from the end of the thunk, so a thunk needs no relocation. */
static uint32_t a64_ldr_lit(unsigned rt, int32_t off) { return 0x58000000u | (((uint32_t)(off / 4) & 0x7ffffu) << 5) | rt; }
static uint32_t a64_str(unsigned rt, unsigned rn, uint32_t off) { return 0xf9000000u | ((off / 8) << 10) | (rn << 5) | rt; }
static uint32_t a64_br(unsigned rn) { return 0xd61f0000u | (rn << 5); }
static void emit32le(uint8_t **p, uint32_t v) { memcpy(*p, &v, 4); *p += 4; }
#endif

uintptr_t mb_thunks_get(mb_thunks *t, uintptr_t guest_entry, mb_context *c) {
	for (size_t i = 0; i < t->count; i++)
		if (t->entries[i] == guest_entry) return t->ptrs[i];
	if ((t->count + t->ext_count + 1) * THUNK_SIZE > t->mem.size) {
		/* Never silently: a full pool used to be indistinguishable from an
		 * export that is not there, and a host read it as a core with no
		 * tooling. Say it once, loudly, naming the number. */
		static bool said = false;
		if (!said) { said = true; fprintf(stderr,
			"miniBox: the thunk pool is full (%zu entry points + %zu callbacks, cap %u) - "
			"further exports cannot be called and will look absent\n",
			t->count, t->ext_count, (unsigned)THUNK_CAP); }
		return 0;
	}
	uintptr_t addr = t->mem.start + t->count * THUNK_SIZE;
	uint8_t *const wbase = (uint8_t *)(addr - t->mem.start + t->wmem.start);
	uint8_t *p = wbase;
	/* The thunk only says which call this is. Everything a call needs - the %fs
	 * swap a Rust guest wants, the escape record a guest that dies returns
	 * through - is one routine in guarded.S, entered with r10 = context and
	 * r11 = the guest function, the arguments untouched. The context also goes
	 * where the fault handlers read it: to repair %fs, and to find that record. */
#if defined(__aarch64__)
	/* The same, with the context in x9 and the guest function in x10
	 * (guarded_aarch64.S); a branch, so x30 stays the caller's. */
	emit32le(&p, a64_ldr_lit(9, 24));                         /*  0: ldr x9, ctx */
	emit32le(&p, a64_ldr_lit(10, 28));                        /*  4: ldr x10, entry */
	emit32le(&p, a64_ldr_lit(11, 32));                        /*  8: ldr x11, &mb_guest_ctx */
	emit32le(&p, a64_str(9, 11, 0));                          /* 12: str x9, [x11] */
	emit32le(&p, a64_ldr_lit(11, 32));                        /* 16: ldr x11, guarded */
	emit32le(&p, a64_br(11));                                 /* 20: br x11 */
	emit64(&p, (uintptr_t)c);                                 /* 24 */
	emit64(&p, guest_entry);                                  /* 32 */
	emit64(&p, (uintptr_t)&mb_guest_ctx);                     /* 40 */
	emit64(&p, (uintptr_t)&mb_guarded_call);                  /* 48 */
#elif defined(__x86_64__)
	emit8(&p, 0x49); emit8(&p, 0xba); emit64(&p, (uintptr_t)c);            /* mov r10, ctx */
	emit8(&p, 0x49); emit8(&p, 0xbb); emit64(&p, guest_entry);              /* mov r11, entry */
	emit8(&p, 0x4c); emit8(&p, 0x89); emit8(&p, 0xd0);                      /* mov rax, r10 */
	emit8(&p, 0x48); emit8(&p, 0xa3); emit64(&p, (uintptr_t)&mb_guest_ctx); /* mov [abs], rax */
	emit8(&p, 0x48); emit8(&p, 0xb8); emit64(&p, (uintptr_t)&mb_guarded_call); /* mov rax, guarded */
	emit8(&p, 0xff); emit8(&p, 0xe0);                                       /* jmp rax */
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
	if ((size_t)(p - wbase) > THUNK_SIZE) {
		/* Silent overflow here writes over the NEXT thunk, which shows up much
		 * later as a call into the middle of an instruction. */
		fprintf(stderr, "miniBox: thunk of %zu bytes does not fit THUNK_SIZE %d\n",
		        (size_t)(p - wbase), THUNK_SIZE);
		abort();
	}
	__builtin___clear_cache((char *)addr, (char *)addr + (p - wbase));   /* aarch64: publish the code */
	t->entries[t->count] = guest_entry;
	t->ptrs[t->count] = addr;
	t->count++;
	return addr;
}


/* The mirror image of mb_thunks_get, for the other direction.
 *
 * A guest calling out to the host arrives through the interop blob, which
 * switches stacks but knows nothing about %fs - so the host's callback would
 * run with the GUEST's thread pointer still loaded. With a C guest that is
 * invisible (it uses %gs); with a Rust one, every host function that touches a
 * thread local - errno, a driver's context, anything in glibc - reads and
 * writes the guest's TLS block instead of its own. It survives only as long as
 * the callback does nothing real, which stops being true the moment the host
 * end drives a GPU.
 *
 * So the callback the guest is handed is not the host's function but this
 * wrapper: put the host's %fs back (the entry thunk parked it in ctx->host_fs
 * on the way in), call, and restore the guest's on the way out. It has to be
 * instructions rather than C for the same reason the syscall dispatcher does:
 * anything that runs before the swap runs on the wrong TLS.
 *
 * Swapping guests only: for the rest the ambient base is whatever guest and
 * host share, and changing it around every callback would flap what %fs
 * reads return. (A repair may still have installed the thread pointer
 * meanwhile; a host callback that touches thread locals in that window reads
 * the guest's block instead of its own - unobserved to date, and the window
 * closes at the next boundary.) */
uintptr_t mb_thunks_get_extcall(mb_thunks *t, uintptr_t cb, mb_context *c) {
#if defined(MB_TP_IN_MEMORY)
	/* aarch64: no host code reads the guest's thread pointer, so a callback
	 * has no base to be given back */
	(void)t; (void)c;
	return cb;
#elif defined(__x86_64__)
	for (size_t i = 0; i < t->ext_count; i++)
		if (t->ext_entries[i] == cb) return t->ext_ptrs[i];
	/* Entry thunks grow from the bottom of the page and these from the top,
	 * so a thunk taken out later cannot land on a wrapper handed out earlier
	 * (which is what happens if both count from the same end). */
	if ((t->count + t->ext_count + 1) * THUNK_SIZE > t->mem.size) {
		static bool said = false;
		if (!said) { said = true; fprintf(stderr,
			"miniBox: the thunk pool is full (%zu entry points + %zu callbacks, cap %u) - "
			"this callback cannot be given to the guest\n",
			t->count, t->ext_count, (unsigned)THUNK_CAP); }
		return 0;
	}
	uintptr_t addr = t->mem.start + t->mem.size - (t->ext_count + 1) * THUNK_SIZE;
	/* written through the thunks' writable view (mb_pal_map_code) */
	uint8_t *const w = (uint8_t *)(addr - t->mem.start + t->wmem.start);
	uint8_t *p = w;
	/* Every guest's callbacks are wrapped for the floating-point control
	 * words (see mb_context): the guest's are kept in the context and the
	 * host's loaded for the callback, then the guest's loaded again - a host
	 * callback (a GL driver among them) does not compute with the guest's
	 * rounding, and the guest does not get the callback's.
	 * A swapping guest's %fs is put back to the host's around the call too.
	 * The guest's %fs is read back from the context on the way out rather
	 * than saved from the register on the way in: the context is the live
	 * answer, and a host that lost the base while the callback ran (Windows
	 * drops it across a fault, and a GL callback takes plenty) would
	 * otherwise have the loss faithfully restored. Stack: entry rsp%16==8,
	 * push -> 0, call -> the callee sees 8. r10 is caller-saved, hence the
	 * push rather than a reload. */
	const uint32_t guest_fcw = (uint32_t)offsetof(mb_context, guest_fcw);
	const uint32_t guest_mxcsr = (uint32_t)offsetof(mb_context, guest_mxcsr);
	const uint32_t host_fcw = (uint32_t)offsetof(mb_context, host_fcw);
	const uint32_t host_mxcsr = (uint32_t)offsetof(mb_context, host_mxcsr);
	const bool swap_fs = mb_fs_swap && c->fs_swap;
	emit8(&p, 0x49); emit8(&p, 0xba); emit64(&p, (uintptr_t)c);        /* mov r10, ctx */
	emit8(&p, 0x41); emit8(&p, 0x52);                                  /* push r10 */
#if defined(__APPLE__) && defined(__x86_64__)
	/* the callback runs on the OS's gs (minibox_internal.h); mb_gs_to_host
	 * keeps every register, the arguments among them */
	emit8(&p, 0x49); emit8(&p, 0xbb); emit64(&p, (uintptr_t)&mb_gs_to_host); /* mov r11, mb_gs_to_host */
	emit8(&p, 0x41); emit8(&p, 0xff); emit8(&p, 0xd3);                 /* call r11 */
#endif
	emit8(&p, 0x41); emit8(&p, 0xd9); emit8(&p, 0xba); emit32(&p, guest_fcw);   /* fnstcw [r10+guest_fcw] */
	emit8(&p, 0x41); emit8(&p, 0x0f); emit8(&p, 0xae); emit8(&p, 0x9a); emit32(&p, guest_mxcsr); /* stmxcsr [r10+guest_mxcsr] */
	emit8(&p, 0x41); emit8(&p, 0xd9); emit8(&p, 0xaa); emit32(&p, host_fcw);    /* fldcw [r10+host_fcw] */
	emit8(&p, 0x41); emit8(&p, 0x0f); emit8(&p, 0xae); emit8(&p, 0x92); emit32(&p, host_mxcsr);  /* ldmxcsr [r10+host_mxcsr] */
	if (swap_fs) {
		emit8(&p, 0x49); emit8(&p, 0x8b); emit8(&p, 0x82);
		emit32(&p, (uint32_t)offsetof(mb_context, host_fs));           /* mov rax, [r10+host_fs] */
		emit8(&p, 0xf3); emit8(&p, 0x48); emit8(&p, 0x0f); emit8(&p, 0xae); emit8(&p, 0xd0); /* wrfsbase rax */
	}
	emit8(&p, 0x48); emit8(&p, 0xb8); emit64(&p, cb);                  /* mov rax, cb */
	emit8(&p, 0xff); emit8(&p, 0xd0);                                  /* call rax */
	emit8(&p, 0x49); emit8(&p, 0x89); emit8(&p, 0xc3);                 /* mov r11, rax */
	emit8(&p, 0x41); emit8(&p, 0x5a);                                  /* pop r10 */
	emit8(&p, 0x41); emit8(&p, 0xd9); emit8(&p, 0xaa); emit32(&p, guest_fcw);   /* fldcw [r10+guest_fcw] */
	emit8(&p, 0x41); emit8(&p, 0x0f); emit8(&p, 0xae); emit8(&p, 0x92); emit32(&p, guest_mxcsr); /* ldmxcsr [r10+guest_mxcsr] */
	if (swap_fs) {
		emit8(&p, 0x49); emit8(&p, 0x8b); emit8(&p, 0x02);             /* mov rax, [r10] (thread_area, live) */
		emit8(&p, 0xf3); emit8(&p, 0x48); emit8(&p, 0x0f); emit8(&p, 0xae); emit8(&p, 0xd0); /* wrfsbase rax */
	}
#if defined(__APPLE__) && defined(__x86_64__)
	/* back on the guest's gs, with the callback's result (r11) kept */
	emit8(&p, 0x41); emit8(&p, 0x53);                                  /* push r11: the result, across the call */
	emit8(&p, 0x49); emit8(&p, 0xbb); emit64(&p, (uintptr_t)&mb_gs_to_guest); /* mov r11, mb_gs_to_guest */
	emit8(&p, 0x41); emit8(&p, 0xff); emit8(&p, 0xd3);                 /* call r11 */
	emit8(&p, 0x58);                                                   /* pop rax */
#else
	emit8(&p, 0x4c); emit8(&p, 0x89); emit8(&p, 0xd8);                 /* mov rax, r11 */
#endif
	emit8(&p, 0xc3);                                                   /* ret */
	if ((size_t)(p - w) > THUNK_SIZE) abort();                         /* the size was checked above for THUNK_SIZE */
	t->ext_entries[t->ext_count] = cb;
	t->ext_ptrs[t->ext_count] = addr;
	t->ext_count++;
	return addr;
#else
#error "miniBox runs on x86-64 and aarch64 only"
#endif
}
