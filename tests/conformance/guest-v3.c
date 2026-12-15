/* miniBox conformance guest for spec v3 (virtual time). Same toolchain as the
 * v2 guest, but declares __wbx_machine_spec = 3 and exercises the clock,
 * timed waits, save/load across a wait, mremap moves, hints and O_TRUNC.
 * Every export returns 1 on pass, 0 on fail; the runner CHECKs each, and
 * orchestrates the save/load dance around SetupWaiter/ExpireStep. Raw
 * syscall() throughout: libc wrappers would add their own retries and hide
 * exact returns. */
#define _GNU_SOURCE
#include <emulibc.h>
#include <stdint.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#ifdef SPEC_LOCAL_ONLY
/* check-wbx's test: the version declared by a symbol the host cannot see */
__attribute__((used)) static const uint32_t __wbx_machine_spec = 3;
#else
__attribute__((visibility("default"))) __attribute__((used))
const uint32_t __wbx_machine_spec = 3;
#endif

ECL_EXPORT int Init(void) { return 1; }

#define BASE_SEC 1495889068ll
#define TICK_NS 1000ull
#define ETIMEDOUT_LINUX 110

static long raw_clock(struct timespec *ts) { return syscall(SYS_clock_gettime, 0, ts); }
static uint64_t vnow(void) { struct timespec ts; raw_clock(&ts); return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec; }

/* The second the clock reads, whatever start the host gave it (chimera#366). */
ECL_EXPORT uint64_t V3ClockSeconds(void) { struct timespec ts; raw_clock(&ts); return (uint64_t)ts.tv_sec; }
/* The second the clock read while the guest started, in a static constructor,
 * as a game's start-up code may (2026-12-15): the start the host was made
 * with, not one told to it afterwards. */
static uint64_t g_clock_at_start;
__attribute__((constructor)) static void clock_at_start(void) { struct timespec ts; raw_clock(&ts); g_clock_at_start = (uint64_t)ts.tv_sec; }
ECL_EXPORT uint64_t V3ClockSecondsAtStart(void) { return g_clock_at_start; }

/* An absolute sleep to 1 ms past now, on whatever start the clock has: it
 * wakes 1 ms later (and the reads' ticks), not a lifetime later. */
ECL_EXPORT uint64_t V3AbsoluteSleepOneMs(void) {
	const uint64_t now = vnow(), target = now + 1000000ull;
	struct timespec t = { (time_t)(target / 1000000000ull), (long)(target % 1000000000ull) };
	syscall(SYS_clock_nanosleep, 0, 1 /*TIMER_ABSTIME*/, &t, NULL);
	return vnow() - now;
}

/* successive reads tick exactly 1 us (no absolute base asserted: Init may
 * have ticked before the first export runs) */
ECL_EXPORT int V3ClockTicks(void) {
	uint64_t a = vnow(), b = vnow(), c = vnow();
	struct timespec ts; raw_clock(&ts);
	if (ts.tv_sec != BASE_SEC) return 0;
	if (b - a != TICK_NS || c - b != TICK_NS) return 0;
	return 1;
}

/* nanosleep advances by exactly the request (+ the check reads' ticks);
 * clock_nanosleep relative, absolute future and absolute past */
/* ---- guest kit revision 2 ----
 * Each answers 1 when the revision-2 rule held and 0 when the old one did. */

/* A thread that only yields, alone with one parked on a 50 us timeout and
 * never reading the clock: from revision 2 each yield costs a tick, so the
 * waiter is due after 50 of them; before, the clock stood still. */
static int lone_fut;
static volatile int lone_woke;
static void *lone_waiter(void *arg) {
	(void)arg;
	struct timespec to = { 0, 50000 };
	syscall(SYS_futex, &lone_fut, 0 /*WAIT*/, 0, &to, NULL, 0);
	lone_woke = 1;
	return 0;
}
ECL_EXPORT int V3LoneYield(void) {
	pthread_t t;
	lone_woke = 0;
	if (pthread_create(&t, 0, lone_waiter, 0) != 0) return -1;
	syscall(SYS_sched_yield);   /* it runs, and parks */
	for (int i = 0; i < 1000 && !lone_woke; i++) syscall(SYS_sched_yield);
	const int woke = lone_woke;
	while (!lone_woke) vnow();  /* a clock read ticks under either rule */
	pthread_join(t, 0);
	return woke;
}

/* A wait whose timeout has already passed, spun on while another thread is
 * runnable: from revision 2 it gives way, as a clock read does, so the other
 * runs; before, it never did. */
static volatile int spin_ran;
static void *spin_setter(void *arg) { (void)arg; spin_ran = 1; return 0; }
ECL_EXPORT int V3ExpiredWaitYields(void) {
	static int word = 0;
	pthread_t t;
	spin_ran = 0;
	if (pthread_create(&t, 0, spin_setter, 0) != 0) return -1;
	const struct timespec zero = { 0, 0 };
	for (int i = 0; i < 100 && !spin_ran; i++) syscall(SYS_futex, &word, 0 /*WAIT*/, 0, &zero, NULL, 0);
	const int ran = spin_ran;
	pthread_join(t, 0);
	return ran;
}

/* A sleep of the largest time there is: from revision 2 the clock saturates;
 * before, the nanoseconds wrapped and it went back a second. */
ECL_EXPORT int V3HugeSleep(void) {
	const uint64_t a = vnow();
	const struct timespec req = { INT64_MAX, 0 };
	syscall(SYS_nanosleep, &req, NULL);
	const uint64_t b = vnow();
	return b >= a;
}

ECL_EXPORT int V3NanosleepExact(void) {
	struct timespec req, rem;
	uint64_t a = vnow();
	req.tv_sec = 0; req.tv_nsec = 2500;
	if (syscall(SYS_nanosleep, &req, NULL) != 0) return 0;
	uint64_t b = vnow();
	if (b - a != 2500 + TICK_NS) return 0;
	uint64_t c = vnow();
	req.tv_sec = 0; req.tv_nsec = 1500;
	if (syscall(SYS_clock_nanosleep, 0, 0, &req, &rem) != 0) return 0;
	if (rem.tv_sec != 0 || rem.tv_nsec != 0) return 0;
	uint64_t d = vnow();
	if (d - c != 1500 + TICK_NS) return 0;
	uint64_t e = vnow();
	uint64_t target = e + 2000;
	req.tv_sec = target / 1000000000ull; req.tv_nsec = target % 1000000000ull;
	if (syscall(SYS_clock_nanosleep, 0, 1 /*TIMER_ABSTIME*/, &req, NULL) != 0) return 0;
	uint64_t f = vnow();
	if (f - e != 2000 + TICK_NS) return 0;
	uint64_t past = f - 5000;
	req.tv_sec = past / 1000000000ull; req.tv_nsec = past % 1000000000ull;
	if (syscall(SYS_clock_nanosleep, 0, 1, &req, NULL) != 0) return 0;
	uint64_t g = vnow();
	if (g - f != TICK_NS) return 0;
	return 1;
}

/* WAIT_BITSET absolute: a past deadline expires at once (one tick, no jump);
 * a future one fast-forwards the clock to itself */
ECL_EXPORT int V3WaitBitset(void) {
	static int atom = 0;
	struct timespec to;
	uint64_t a = vnow();
	uint64_t p = a - 5000;
	to.tv_sec = p / 1000000000ull; to.tv_nsec = p % 1000000000ull;
	errno = 0;
	if (syscall(SYS_futex, &atom, 9 | 128 /*WAIT_BITSET|PRIVATE*/, 0, &to, NULL, 0xFFFFFFFF) != -1
	    || errno != ETIMEDOUT_LINUX) return 0;
	uint64_t b = vnow();
	if (b - a != 2 * TICK_NS) return 0;
	uint64_t t = b + 5000;
	to.tv_sec = t / 1000000000ull; to.tv_nsec = t % 1000000000ull;
	errno = 0;
	if (syscall(SYS_futex, &atom, 9 | 128, 0, &to, NULL, 0xFFFFFFFF) != -1
	    || errno != ETIMEDOUT_LINUX) return 0;
	uint64_t c = vnow();
	if (c - b != 5000 + TICK_NS) return 0;
	return 1;
}

/* one waiter, no waker: fast-forward wakes it at its deadline, the clock
 * stands exactly there (+ this read's tick), and the answer is ETIMEDOUT */
ECL_EXPORT int V3TimedWaitExpires(void) {
	static int atom = 0;
	struct timespec to = { 0, 5000 };
	uint64_t a = vnow();
	errno = 0;
	long r = syscall(SYS_futex, &atom, 0 /*WAIT*/, 0, &to, NULL, 0);
	int e = errno;
	uint64_t b = vnow();
	if (r != -1 || e != ETIMEDOUT_LINUX) return 0;
	if (b - a != 5000 + TICK_NS) return 0;
	return 1;
}

/* ---- deadline order across threads ----
 * B (short deadline) must expire while A (long deadline) stays parked through
 * the same advance; A woken explicitly must answer 0, not ETIMEDOUT. Then a
 * same-deadline pair must both expire. Join is the rendezvous: a joined
 * waiter ran to completion, so no interleaving can leak into the asserts. */
static int fut_a, fut_b, fut_c, fut_d;
static volatile int ready_a, ready_b;
static long ret_a, ret_b, ret_c, ret_d;
static int err_b, err_c, err_d, err_w;
static uint64_t obs_b, dl_b;

/* each waiter records its own park-time deadline: immune to whatever the
 * spawner's libc ticked between the spawner's clock read and the park */
static void *waiter_short(void *arg) {
	(void)arg;
	struct timespec to = { 0, 20000 };
	dl_b = vnow() + 20000;
	ready_b = 1;
	errno = 0;
	ret_b = syscall(SYS_futex, &fut_b, 0 /*WAIT*/, 0, &to, NULL, 0);
	err_b = errno;
	obs_b = vnow();
	return 0;
}
static void *waiter_long(void *arg) {
	(void)arg;
	struct timespec to = { 0, 100000 };
	ready_a = 1;
	ret_a = syscall(SYS_futex, &fut_a, 0 /*WAIT*/, 0, &to, NULL, 0);
	return 0;
}
static void *waiter_tie(void *arg) {
	int *fut = arg;
	struct timespec to = { 0, 30000 };
	errno = 0;
	long r = syscall(SYS_futex, fut, 0 /*WAIT*/, 0, &to, NULL, 0);
	if (fut == &fut_c) { ret_c = r; err_c = errno; } else { ret_d = r; err_d = errno; }
	return 0;
}

ECL_EXPORT int V3WaitOrder(void) {
	pthread_t ta, tb, tc, td;
	if (pthread_create(&tb, 0, waiter_short, 0) != 0) return 0;
	pthread_join(tb, 0);
	if (ret_b != -1 || err_b != ETIMEDOUT_LINUX) return 0;
	if (obs_b != dl_b + TICK_NS) return 0;
	if (pthread_create(&ta, 0, waiter_long, 0) != 0) return 0;
	while (!ready_a) syscall(SYS_sched_yield);   /* yields don't tick */
	struct timespec sl = { 0, 50000 };
	syscall(SYS_nanosleep, &sl, NULL);           /* past B's scale, short of A's */
	long w = syscall(SYS_futex, &fut_a, 1 /*WAKE*/, 1, NULL, NULL, 0);
	if (w != 1) return 0;                        /* A was still parked */
	pthread_join(ta, 0);
	if (ret_a != 0) return 0;                    /* woken, not expired */
	if (pthread_create(&tc, 0, waiter_tie, &fut_c) != 0) return 0;
	if (pthread_create(&td, 0, waiter_tie, &fut_d) != 0) return 0;
	struct timespec sl2 = { 0, 100000 };
	syscall(SYS_nanosleep, &sl2, NULL);
	pthread_join(tc, 0); pthread_join(td, 0);
	if (ret_c != -1 || err_c != ETIMEDOUT_LINUX || ret_d != -1 || err_d != ETIMEDOUT_LINUX) return 0;
	return 1;
}

/* ---- a waiter that timed out leaves its queue ----
 * E's timed wait expires and E exits. F then waits on the same word with no
 * deadline, and one FUTEX_WAKE must reach F. The expired waiter used to stay
 * queued: the wake went to it (one woken, though E was gone), F slept on, and
 * the join below found every thread waiting. */
static int fut_e;
static volatile int ready_f;
static long ret_e = 1, ret_f = 1;
static void *waiter_expires(void *arg) {
	(void)arg;
	struct timespec to = { 0, 20000 };
	ret_e = syscall(SYS_futex, &fut_e, 0 /*WAIT*/, 0, &to, NULL, 0);
	return 0;
}
static void *waiter_forever(void *arg) {
	(void)arg;
	ready_f = 1;
	ret_f = syscall(SYS_futex, &fut_e, 0 /*WAIT*/, 0, NULL, NULL, 0);
	return 0;
}
ECL_EXPORT int V3ExpiredWaiterLeavesTheQueue(void) {
	pthread_t te, tf;
	if (pthread_create(&te, 0, waiter_expires, 0) != 0) return 0;
	pthread_join(te, 0);
	if (ret_e != -1) return 0;                   /* it timed out */
	if (pthread_create(&tf, 0, waiter_forever, 0) != 0) return 0;
	while (!ready_f) syscall(SYS_sched_yield);   /* F runs until it parks */
	long w = syscall(SYS_futex, &fut_e, 1 /*WAKE*/, 1, NULL, NULL, 0);
	if (w != 1) return 0;
	pthread_join(tf, 0);                         /* F was the one woken */
	return ret_f == 0;
}

/* ---- a thread exits while every other thread is in a timed wait ----
 * X (detached, so nobody joins it) waits for the flag main sets just before
 * it parks with a deadline, then exits. At X's exit the only other thread
 * is parked with a deadline: the clock must fast-forward to it and main
 * must answer ETIMEDOUT exactly there, not have the machine declared dead
 * because the exiting thread was the last one runnable. */
static volatile int go_x, done_x;
static int fut_m;
static void *exiter(void *arg) {
	(void)arg;
	while (!go_x) syscall(SYS_sched_yield);   /* yields don't tick */
	done_x = 1;
	return 0;
}

ECL_EXPORT int V3ExitDuringTimedWait(void) {
	pthread_attr_t at;
	pthread_t tx;
	pthread_attr_init(&at);
	pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&tx, &at, exiter, 0) != 0) return 0;
	pthread_attr_destroy(&at);
	struct timespec to = { 0, 1000000 };
	uint64_t dl = vnow() + 1000000;
	go_x = 1;
	errno = 0;
	long r = syscall(SYS_futex, &fut_m, 0 /*WAIT*/, 0, &to, NULL, 0);
	int e = errno;
	uint64_t obs = vnow();
	if (r != -1 || e != ETIMEDOUT_LINUX) return 0;
	if (!done_x) return 0;                    /* X ran to its exit meanwhile */
	if (obs != dl + TICK_NS) return 0;        /* woke exactly at the deadline */
	return 1;
}

/* ---- save/load in the middle of a timed wait (runner-orchestrated) ----
 * SetupWaiter parks W (deadline recorded for the runner); ExpireStep advances
 * past it, joins, and reports the clock W saw. The runner saves between the
 * two calls, loads, and repeats: both runs must expire at the same time. The
 * one yield is a deterministic rendezvous (two threads, ascending tids): W
 * runs exactly once and parks; ready==0 would fail loudly, not silently. */
static int fut_w;
static volatile int ready_w;
static pthread_t tw;
static long ret_w;
static uint64_t obs_w, deadline_w;

static void *waiter_saved(void *arg) {
	(void)arg;
	struct timespec to = { 0, 50000 };
	deadline_w = vnow() + 50000;
	ready_w = 1;
	errno = 0;
	ret_w = syscall(SYS_futex, &fut_w, 0 /*WAIT*/, 0, &to, NULL, 0);
	err_w = errno;
	obs_w = vnow();
	return 0;
}
ECL_EXPORT int SetupWaiter(void) {
	ready_w = 0;
	pthread_t tw2;
	if (pthread_create(&tw2, 0, waiter_saved, 0) != 0) return 0;
	tw = tw2;
	/* a loop, not one yield: W's own clock read yields back here before it
	 * parks, so one handoff is never enough. Yields don't tick, so the count
	 * is unobservable. */
	for (int i = 0; i < 100 && !ready_w; i++) syscall(SYS_sched_yield);
	if (!ready_w) return 0;
	return 1;
}
ECL_EXPORT uint64_t GetDeadline(void) { return deadline_w; }
ECL_EXPORT uint64_t ExpireStep(void) {
	/* advance to exactly the deadline (not past it): the wake then lands
	 * on deadline+tick, identically with and without a save/load between */
	uint64_t c = vnow();
	uint64_t ns = (deadline_w > c) ? deadline_w - c : 0;
	struct timespec sl = { (long)(ns / 1000000000ull), (long)(ns % 1000000000ull) };
	syscall(SYS_nanosleep, &sl, NULL);
	pthread_join(tw, 0);
	if (ret_w != -1 || err_w != ETIMEDOUT_LINUX) return 0;
	return obs_w;
}

/* ---- mremap moves, hints, O_TRUNC ---- */
ECL_EXPORT int V3MremapMoves(void) {
	uint8_t *p1 = (uint8_t *)syscall(SYS_mmap, 0, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p1 == MAP_FAILED) return 0;
	for (int i = 0; i < 8192; i++) p1[i] = (uint8_t)(i & 0xFF);
	/* block the in-place grow however the arena lies: a NOREPLACE probe at
	 * p1+8192 either maps it (occupied now) or finds it taken (EEXIST) */
	uint8_t *fill = (uint8_t *)syscall(SYS_mmap, p1 + 8192, 8192, PROT_READ | PROT_WRITE,
	                                   MAP_PRIVATE | MAP_ANONYMOUS | 0x100000 /*NOREPLACE*/, -1, 0);
	if (fill == MAP_FAILED && errno != EEXIST) return 0;
	(void)fill;
	long r = syscall(SYS_mremap, p1, 8192, 16384, 0);
	if (r != -1 || errno != 17 /*EEXIST*/) return 0;
	uint8_t *p2 = (uint8_t *)syscall(SYS_mremap, p1, 8192, 16384, 1 /*MAYMOVE*/);
	if (p2 == MAP_FAILED || p2 == p1) return 0;
	for (int i = 0; i < 8192; i++) if (p2[i] != (uint8_t)(i & 0xFF)) return 0;
	r = syscall(SYS_mremap, p2, 16384, 8192, 0);
	if ((uint8_t *)r != p2) return 0;        /* shrink never moves */
	r = syscall(SYS_mremap, p2, 8192, 16384, 1 | 2 /*MAYMOVE|FIXED*/);
	if (r != -1 || errno != 22 /*EINVAL*/) return 0;
	return 1;
}

ECL_EXPORT int V3HintHonored(void) {
	uint8_t *h1 = (uint8_t *)syscall(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (h1 == MAP_FAILED) return 0;
	uint8_t *h2 = (uint8_t *)syscall(SYS_mmap, h1, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (h2 == MAP_FAILED || h2 == h1) return 0;   /* occupied: placed elsewhere */
	h2[0] = 0xAB;                                  /* ...and valid */
	uint8_t *h3 = (uint8_t *)syscall(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (h3 == MAP_FAILED) return 0;
	if (syscall(SYS_munmap, h3, 4096) != 0) return 0;
	uint8_t *h4 = (uint8_t *)syscall(SYS_mmap, h3, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (h4 != h3) return 0;                        /* freed: honoured */
	/* MAP_FIXED is not a hint: it maps at the address, discarding overlap */
	uint8_t *f1 = (uint8_t *)syscall(SYS_mmap, 0, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (f1 == MAP_FAILED) return 0;
	f1[0] = 0x11;
	uint8_t *f2 = (uint8_t *)syscall(SYS_mmap, f1, 4096, PROT_READ | PROT_WRITE,
	                                 MAP_PRIVATE | MAP_ANONYMOUS | 0x10 /*FIXED*/, -1, 0);
	if (f2 != f1) return 0;
	if (f2[0] != 0) return 0;                      /* discarded: zero-filled */
	/* decommit/recommit (PROT_NONE then RW, both MAP_FIXED) zero-fills too */
	f2[0] = 0x22;
	if (f1[0] != 0x22) return 0;
	if ((uint8_t *)syscall(SYS_mmap, f1, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | 0x10, -1, 0) != f1) return 0;
	if ((uint8_t *)syscall(SYS_mmap, f1, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | 0x10, -1, 0) != f1) return 0;
	if (f1[0] != 0) return 0;
	(void)h1;
	return 1;
}

ECL_EXPORT int V3OTrunc(void) {
	int fd = open("scratch", O_RDWR);
	if (fd < 0) return 0;
	if (write(fd, "hello", 5) != 5) return 0;
	close(fd);
	fd = open("scratch", O_RDWR | O_TRUNC);
	if (fd < 0) return 0;
	char buf[8];
	if (read(fd, buf, sizeof buf) != 0) return 0;  /* truncated */
	close(fd);
	if (open("scratch", O_RDONLY | O_TRUNC) >= 0) return 0;  /* needs write access */
	if (errno != EACCES) return 0;
	int so = open("/dev/stdout", O_WRONLY | O_TRUNC);
	if (so < 0) return 0;                          /* streams: ignored, not an error */
	close(so);
	return 1;
}
