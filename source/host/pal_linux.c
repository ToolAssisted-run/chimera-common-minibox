/* Platform abstraction layer, Linux x86-64. Mirrors BizHawk waterboxhost src/memory_block/pal.rs
 * (the nix module). Not meant for general consumption - minimal checking. */
#if !defined(_WIN32) && !defined(__APPLE__)
#define _GNU_SOURCE
#include "minibox_internal.h"
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1U
#endif
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static int prot_to_native(mb_prot prot) {
	switch (prot) {
		case MB_PROT_NONE:    return PROT_NONE;
		case MB_PROT_R:       return PROT_READ;
		case MB_PROT_RW:      return PROT_READ | PROT_WRITE;
		case MB_PROT_RX:      return PROT_READ | PROT_EXEC;
		case MB_PROT_RWX:     return PROT_READ | PROT_WRITE | PROT_EXEC;
		case MB_PROT_RWSTACK: return PROT_READ | PROT_WRITE; /* linux: RWStack resolved to R/RW before here */
	}
	return PROT_NONE;
}

int mb_pal_open_handle(uintptr_t size, mb_handle *out) {
	int fd = (int)syscall(SYS_memfd_create, "MiniBoxBlock", MFD_CLOEXEC);
	if (fd == -1) return -1;
	if (ftruncate(fd, (off_t)size) != 0) { close(fd); return -1; }
	out->h = (uintptr_t)fd;
	out->lazy = false;
	return 0;
}

void mb_pal_close_handle(mb_handle h) { if ((int)h.h >= 0) close((int)h.h); }

int mb_pal_map_handle(mb_handle h, mb_range in, mb_range *out) {
	int flags = MAP_SHARED;
	if (in.start != 0) { flags |= MAP_FIXED | MAP_FIXED_NOREPLACE; mb_kept_let_go(in); }
	void *p = mmap((void *)in.start, in.size, PROT_NONE, flags, (int)h.h, 0);
	if (p == MAP_FAILED) { if (in.start != 0) mb_kept_take_back(); return -1; }
	out->start = (uintptr_t)p;
	out->size = in.size;
	return 0;
}

void mb_pal_unmap_handle(mb_handle h, mb_range addr) { (void)h; munmap((void *)addr.start, addr.size); mb_kept_take_back(); }

/* ---- ranges kept for a block (kept.c) ---- */
int mb_pal_reserve(mb_range r) {
	void *p = mmap((void *)r.start, r.size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (p == MAP_FAILED) return -1;
	if ((uintptr_t)p != r.start) { munmap(p, r.size); return -1; }   /* a kernel that took it as a hint */
	return 0;
}
void mb_pal_unreserve(mb_range r) { munmap((void *)r.start, r.size); }
/* Linux starts a program with nothing of its parent's: nothing to take over */
int mb_pal_adopt(mb_range r) { (void)r; return -1; }
/* /proc/self/maps: each mapping over r that is not a kept range */
int mb_pal_describe(mb_range r, char *out, size_t n) {
	FILE *f = fopen("/proc/self/maps", "r");
	if (!f) { snprintf(out, n, "this process's maps could not be read"); return 0; }
	char line[600];
	size_t at = 0;
	int free_ = 1;
	while (fgets(line, sizeof line, f)) {
		unsigned long long a = 0, b = 0;
		char path[512] = "";
		if (sscanf(line, "%llx-%llx %*s %*s %*s %*s %511[^\n]", &a, &b, path) < 2) continue;
		if (b <= r.start || a >= mb_range_end(r)) continue;
		if (mb_kept_holds((uintptr_t)(a > r.start ? a : r.start))) continue;
		free_ = 0;
		if (at + 80 < n) at += (size_t)snprintf(out + at, n - at, "%s0x%llx-0x%llx %s", at ? "; " : "", a, b,
		                                         path[0] ? path : "(anonymous memory)");
	}
	fclose(f);
	return free_;
}

int mb_pal_map_anon(mb_range in, mb_prot prot, mb_range *out) {
	int flags = MAP_PRIVATE | MAP_ANONYMOUS;
	if (in.start != 0) flags |= MAP_FIXED | MAP_FIXED_NOREPLACE;
	void *p = mmap((void *)in.start, in.size, prot_to_native(prot), flags, -1, 0);
	if (p == MAP_FAILED) return -1;
	out->start = (uintptr_t)p;
	out->size = in.size;
	return 0;
}

void mb_pal_unmap_anon(mb_range addr) { munmap((void *)addr.start, addr.size); }

/* Tests: how many protection changes to refuse, as the kernel refuses one past
 * vm.max_map_count (every page with a protection of its own costs maps). */
int mb_pal_protect_refusals = 0;

int mb_pal_protect(mb_range addr, mb_prot prot) {
	if (mb_pal_protect_refusals > 0) { mb_pal_protect_refusals--; errno = ENOMEM; return -1; }
	return mprotect((void *)addr.start, addr.size, prot_to_native(prot));
}

int mb_pal_commit(mb_handle h, mb_range addr, mb_prot prot) {
	(void)h;
	return mprotect((void *)addr.start, addr.size, prot_to_native(prot));
}

uintptr_t mb_pal_release_unit(mb_handle h) { (void)h; return MB_PAGESIZE; }

int mb_pal_release(mb_handle h, uintptr_t offset, uintptr_t len) {
	return fallocate((int)h.h, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)offset, (off_t)len);
}

int mb_pal_map_code(uintptr_t size, mb_range *exec, mb_range *write) {
	mb_range in = { 0, size };
	if (mb_pal_map_anon(in, MB_PROT_RWX, exec) != 0) return -1;
	*write = *exec;
	return 0;
}

void mb_pal_unmap_code(mb_range exec, mb_range write) { (void)write; mb_pal_unmap_anon(exec); }

#endif
