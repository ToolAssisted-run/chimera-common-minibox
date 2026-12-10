/* waterbox_windows.h - miniBox guest kit: a core's own windows for Chimera.
 *
 * Chimera knows no core tool (owner, 2026-11-17, Chimera issue 610): a core
 * extends Chimera's window with windows of its own, their design QML in its
 * package and the core itself their view model, answering Chimera's requests
 * in JSON (Chimera's docs/porting-a-core.md, "A core's own windows"). This
 * kit answers them: it is the core's WindowRequestBuffer, WindowRequest and
 * SetStopCallback, a core adds windows of its own with wbx_windows_add, and it
 * brings four ready-made ones, built on exports a core may already have:
 *
 *   kit.savedata   Export Save Data   GetSaveDataFileCount, ...Name, ...Size,
 *                                     ...Buffer, or ReadSaveDataFile and
 *                                     GetSaveDataScratch (a file in windows;
 *                                     taken over the pointer when a core has
 *                                     both, as Chimera's engine took it)
 *   kit.registers  CPU Registers      GetRegisterCount, GetRegisterName,
 *                                     GetRegisterValue (GetRegisterBits,
 *                                     SetRegisterValue)
 *   kit.trace      Trace Logger       TraceSetEnabled, TraceGetLineCount,
 *                                     TraceGetBuffer, TraceClear (TraceGetHeader,
 *                                     TraceGetOverflow)
 *   kit.surfaces   Surface Viewer     GetSurfaceCount, GetSurfaceName,
 *                                     GetSurfaceWidth, GetSurfaceHeight,
 *                                     RenderSurface
 *
 * A ready-made window is offered when the core has its exports; its QML and
 * its texts are added to the package by windows/add-windows.py, which reads
 * the core.wbx to see which. Everything the kit keeps is invisible memory: in
 * no savestate, so loading one leaves the windows as they were.
 *
 * Use: in ONE C or C++ file of the core,
 *     #define WBX_WINDOWS_IMPLEMENTATION
 *     #include <waterbox_windows.h>
 * and nothing else for the ready-made windows. A file of the computer reaches
 * a window only as the person picks it in Chimera's own dialog: the kit's
 * file handler is given it open under a name, for one request.
 */
#ifndef WATERBOX_WINDOWS_H
#define WATERBOX_WINDOWS_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* An answer being written: JSON appended to the kit's buffer */
typedef struct wbx_json
{
	char *at;
	size_t len, cap;
	int full; /* past cap: what was written is cut short */
} wbx_json;

void wbx_json_raw(wbx_json *j, const char *text);   /* as it is: JSON already */
void wbx_json_str(wbx_json *j, const char *text);   /* a string: quoted, escaped */
void wbx_json_int(wbx_json *j, int64_t v);

/* A window of the core's own. Each handler writes its answer's members (no
 * braces: the kit adds them) and returns 0, or names an error key of the
 * package's tables with wbx_window_error and returns -1. Any may be null.
 *   describe  "properties", "commands", "lists", "pictures" (JSON arrays)
 *   get       "properties" (an object), "lists", "pictures"
 *   set       name and the value's JSON text
 *   run       command and its arguments' JSON text (an array)
 *   file      purpose, mode ("read", "write", "append"), the name the file
 *             is open under in the sandbox (open it, close it before
 *             returning: with open() rather than fopen() if the core puts
 *             its own fopen in front of the game's files), its own name for
 *             showing */
typedef struct wbx_window
{
	const char *id;
	int (*describe)(wbx_json *out);
	int (*get)(wbx_json *out);
	int (*set)(const char *name, const char *value, wbx_json *out);
	int (*run)(const char *command, const char *args, wbx_json *out);
	int (*file)(const char *purpose, const char *mode, const char *file, const char *name, wbx_json *out);
} wbx_window;

/* adds a window (up to 16, the ready-made ones among them) */
void wbx_windows_add(const wbx_window *w);
/* the error an answer gives: a key of the package's tables */
void wbx_window_error(const char *key);
/* Holds the frame here, part way through, until the core's own command
 * lets it go (wbx_windows_release) or Chimera says it must go on: each wait
 * does one thing a window asks. Returns 1 when Chimera ended the hold. */
int wbx_windows_hold(void);
void wbx_windows_release(void);
/* a request's field, its text (a string's unescaped, anything else as it is
 * written); 0 when the request has no such field */
int wbx_request_field(const char *request, const char *key, char *out, size_t cap);

#ifdef __cplusplus
}
#endif

/* ------------------------------------------------------------------------ */
#ifdef WBX_WINDOWS_IMPLEMENTATION

#include <emulibc.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

/* musl's <unistd.h> declares syscall() only with _GNU_SOURCE or _BSD_SOURCE,
 * and a C core built with -std=c11 has neither: GCC 14 and later refuse the
 * call then, older compilers guess its type. C++ always has _GNU_SOURCE. This
 * is the C library's own declaration, so a second one changes nothing. */
#if !defined(__cplusplus) && !defined(_GNU_SOURCE) && !defined(_BSD_SOURCE)
long syscall(long, ...);
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The core's own exports the ready-made windows are built on, as weak
 * references: a core without one leaves it null. A weakref, not a weak
 * declaration of the same name: that would make the core's own definition in
 * this file weak too, and the host takes only global exports. */
#define WBX_WEAK(ret, name, args) \
	static ret wbx_weak_##name args __attribute__((weakref(#name))); \
	typedef ret (*wbx_fnp_##name) args; \
	static inline wbx_fnp_##name wbx_fn_##name(void) \
	{ \
		wbx_fnp_##name p = wbx_weak_##name; \
		__asm__("" : "+r"(p)); \
		return p; \
	}
/* A core export, or null: always called through a pointer the compiler cannot
 * see through. A direct call to an export the core lacks is a call to address
 * 0, which a core whose code is not built with the large code model (Ikemen
 * GO's cgo code, for one) cannot reach from where the sandbox loads it: its
 * link fails with "relocation truncated to fit". */
#define WBX_CORE(name) (wbx_fn_##name())
/* the kit's own exports, declared first for a core built with
 * -Wmissing-prototypes (QEMU's, for one) */
ECL_EXPORT uintptr_t WindowRequestBuffer(int32_t size);
ECL_EXPORT uintptr_t WindowRequest(int32_t size);
ECL_EXPORT void SetStopCallback(uint64_t fn);
WBX_WEAK(int32_t, GetSaveDataFileCount, (void));
WBX_WEAK(const char *, GetSaveDataFileName, (int32_t));
WBX_WEAK(int64_t, GetSaveDataFileSize, (int32_t));
WBX_WEAK(const uint8_t *, GetSaveDataFileBuffer, (int32_t));
WBX_WEAK(int64_t, ReadSaveDataFile, (int32_t, int64_t, int64_t));
WBX_WEAK(uintptr_t, GetSaveDataScratch, (void));
WBX_WEAK(int32_t, GetRegisterCount, (void));
WBX_WEAK(const char *, GetRegisterName, (int32_t));
WBX_WEAK(int64_t, GetRegisterValue, (int32_t));
WBX_WEAK(int32_t, GetRegisterBits, (int32_t));
WBX_WEAK(void, SetRegisterValue, (int32_t, int64_t));
WBX_WEAK(void, TraceSetEnabled, (int32_t));
WBX_WEAK(int32_t, TraceGetLineCount, (void));
WBX_WEAK(const char *, TraceGetBuffer, (void));
WBX_WEAK(void, TraceClear, (void));
WBX_WEAK(const char *, TraceGetHeader, (void));
WBX_WEAK(int32_t, TraceGetOverflow, (void));
WBX_WEAK(int32_t, GetSurfaceCount, (void));
WBX_WEAK(const char *, GetSurfaceName, (int32_t));
WBX_WEAK(int32_t, GetSurfaceWidth, (int32_t));
WBX_WEAK(int32_t, GetSurfaceHeight, (int32_t));
WBX_WEAK(uint32_t *, RenderSurface, (int32_t));
#undef WBX_WEAK

#define WBX_WIN_IN (64 * 1024)
#define WBX_WIN_OUT (1024 * 1024)
#define WBX_WIN_MAX 16
ECL_INVISIBLE static char wbx_win_in[WBX_WIN_IN];
ECL_INVISIBLE static char wbx_win_out[WBX_WIN_OUT];
ECL_INVISIBLE static const wbx_window *wbx_win_list[WBX_WIN_MAX];
ECL_INVISIBLE static int wbx_win_count, wbx_win_ready;
ECL_INVISIBLE static const char *wbx_win_error;
ECL_INVISIBLE static uintptr_t (*wbx_win_stop)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
ECL_INVISIBLE static int wbx_win_holding;
/* a request's fields, taken out of it */
ECL_INVISIBLE static char wbx_win_a[16 * 1024], wbx_win_b[1024], wbx_win_c[256], wbx_win_d[256];

static void wbx_json_put(wbx_json *j, const char *s, size_t n)
{
	if (j->len + n + 1 > j->cap)
	{
		j->full = 1;
		return;
	}
	memcpy(j->at + j->len, s, n);
	j->len += n;
	j->at[j->len] = 0;
}

void wbx_json_raw(wbx_json *j, const char *text) { wbx_json_put(j, text, strlen(text)); }

void wbx_json_str(wbx_json *j, const char *text)
{
	wbx_json_put(j, "\"", 1);
	for (const unsigned char *p = (const unsigned char *)(text ? text : ""); *p; p++)
	{
		char e[8];
		if (*p == '"' || *p == '\\') { e[0] = '\\'; e[1] = (char)*p; wbx_json_put(j, e, 2); }
		else if (*p == '\n') wbx_json_put(j, "\\n", 2);
		else if (*p == '\t') wbx_json_put(j, "\\t", 2);
		else if (*p < 32) { snprintf(e, sizeof e, "\\u%04x", *p); wbx_json_put(j, e, 6); }
		else wbx_json_put(j, (const char *)p, 1);
	}
	wbx_json_put(j, "\"", 1);
}

void wbx_json_int(wbx_json *j, int64_t v)
{
	char b[32];
	snprintf(b, sizeof b, "%lld", (long long)v);
	wbx_json_put(j, b, strlen(b));
}

void wbx_windows_add(const wbx_window *w)
{
	for (int i = 0; i < wbx_win_count; i++)
		if (strcmp(wbx_win_list[i]->id, w->id) == 0) return;
	if (wbx_win_count < WBX_WIN_MAX) wbx_win_list[wbx_win_count++] = w;
}

void wbx_window_error(const char *key) { wbx_win_error = key; }

/* the value of a top-level field: a string unescaped, a number, true, false,
 * or an array or object as written */
int wbx_request_field(const char *req, const char *key, char *out, size_t cap)
{
	const size_t klen = strlen(key);
	int depth = 0;
	for (const char *p = req; *p; p++)
	{
		if (*p == '"')
		{
			const char *s = ++p;
			while (*p && *p != '"') { if (*p == '\\' && p[1]) p++; p++; }
			if (!*p) return 0;
			const char *e = p;
			const char *q = p + 1;
			while (*q == ' ') q++;
			if (depth == 1 && *q == ':' && (size_t)(e - s) == klen && memcmp(s, key, klen) == 0)
			{
				q++;
				while (*q == ' ') q++;
				size_t n = 0;
				if (*q == '"')
				{
					for (q++; *q && *q != '"' && n + 1 < cap; q++)
					{
						if (*q == '\\' && q[1])
						{
							q++;
							out[n++] = *q == 'n' ? '\n' : *q == 't' ? '\t' : *q;
						}
						else
							out[n++] = *q;
					}
				}
				else if (*q == '[' || *q == '{')
				{
					int d = 0;
					int inString = 0;
					for (; *q && n + 1 < cap; q++)
					{
						out[n++] = *q;
						if (inString) { if (*q == '\\' && q[1]) { out[n++] = *++q; } else if (*q == '"') inString = 0; continue; }
						if (*q == '"') inString = 1;
						else if (*q == '[' || *q == '{') d++;
						else if ((*q == ']' || *q == '}') && --d == 0) { q++; break; }
					}
				}
				else
					for (; *q && *q != ',' && *q != '}' && *q != ' ' && n + 1 < cap; q++) out[n++] = *q;
				out[n] = 0;
				return 1;
			}
		}
		else if (*p == '{' || *p == '[')
			depth++;
		else if (*p == '}' || *p == ']')
			depth--;
	}
	return 0;
}

/* ---- holding the frame ---------------------------------------------------- */

ECL_EXPORT void SetStopCallback(uint64_t fn)
{
	wbx_win_stop = (uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t))(uintptr_t)fn;
}

int wbx_windows_hold(void)
{
	if (!wbx_win_stop) return 1;
	wbx_win_holding = 1;
	while (wbx_win_holding)
		if (wbx_win_stop(0, 0, 0, 0, 0, 0) != 0)
		{
			wbx_win_holding = 0;
			return 1;
		}
	return 0;
}

void wbx_windows_release(void) { wbx_win_holding = 0; }

/* ---- Export Save Data ------------------------------------------------------ */

/* A file Chimera gives a window, written with the system's own calls, not
 * stdio: a core may put its own fopen in front of the game's files (to keep
 * them in its memory, as the RSDK cores do), and the kit's writes must reach
 * the file Chimera opened, not the core's. Buffered; at counts what was
 * written (the zip's offsets), in 64 bits: a disk image is past 4 GiB */
typedef struct wbx_out
{
	long fd;
	uint64_t at;
	size_t n;
	int bad;
	char buf[4096];
} wbx_out;
static int wbx_out_open(wbx_out *o, const char *file, int append)
{
	o->at = 0;
	o->n = 0;
	o->bad = 0;
	o->fd = syscall(SYS_openat, AT_FDCWD, file, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0644);
	return o->fd < 0 ? -1 : 0;
}
static void wbx_out_flush(wbx_out *o)
{
	size_t done = 0;
	while (!o->bad && done < o->n)
	{
		const long w = syscall(SYS_write, o->fd, o->buf + done, o->n - done);
		if (w <= 0) o->bad = 1;
		else done += (size_t)w;
	}
	o->n = 0;
}
static void wbx_out_put(wbx_out *o, const void *p, size_t len)
{
	const char *c = (const char *)p;
	o->at += (uint64_t)len;
	while (len > 0)
	{
		if (o->n == sizeof o->buf) wbx_out_flush(o);
		size_t k = sizeof o->buf - o->n;
		if (k > len) k = len;
		memcpy(o->buf + o->n, c, k);
		o->n += k;
		c += k;
		len -= k;
	}
}
static int wbx_out_close(wbx_out *o)
{
	wbx_out_flush(o);
	if (syscall(SYS_close, o->fd) != 0) o->bad = 1;
	return o->bad ? -1 : 0;
}

/* a file served a window at a time: ReadSaveDataFile copies a part into the
 * scratch, GetSaveDataScratch says where it is */
static int wbx_sd_streams(void) { return WBX_CORE(ReadSaveDataFile) && WBX_CORE(GetSaveDataScratch); }
static int wbx_sd_have(void) { return WBX_CORE(GetSaveDataFileCount) && WBX_CORE(GetSaveDataFileName) && WBX_CORE(GetSaveDataFileSize) &&
	(wbx_sd_streams() || WBX_CORE(GetSaveDataFileBuffer)); }

/* The zip's CRC-32, eight bytes a step from eight tables made the first time
 * (slicing by 8), and only in the first pass: a bit a step in both passes, as
 * it was, made the export ten times as slow (44 MB a second where it is now
 * 470, on one computer: two minutes for a disk image of 5 GiB). In invisible
 * memory, as all the kit keeps. */
ECL_INVISIBLE static uint32_t wbx_crc_table[8][256];
ECL_INVISIBLE static int wbx_crc_made;
static uint32_t wbx_crc32(uint32_t crc, const uint8_t *p, int64_t n)
{
	uint32_t (*t)[256] = wbx_crc_table;
	if (!wbx_crc_made)
	{
		for (uint32_t i = 0; i < 256; i++)
		{
			uint32_t c = i;
			for (int b = 0; b < 8; b++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
			t[0][i] = c;
		}
		for (uint32_t i = 0; i < 256; i++)
			for (int k = 1; k < 8; k++) t[k][i] = (t[k - 1][i] >> 8) ^ t[0][t[k - 1][i] & 0xFF];
		wbx_crc_made = 1;
	}
	for (; n >= 8; p += 8, n -= 8)
	{
		const uint32_t a = crc ^ ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24);
		const uint32_t b = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
		crc = t[7][a & 0xFF] ^ t[6][(a >> 8) & 0xFF] ^ t[5][(a >> 16) & 0xFF] ^ t[4][a >> 24] ^
			t[3][b & 0xFF] ^ t[2][(b >> 8) & 0xFF] ^ t[1][(b >> 16) & 0xFF] ^ t[0][b >> 24];
	}
	for (; n > 0; p++, n--) crc = (crc >> 8) ^ t[0][(crc ^ *p) & 0xFF];
	return crc;
}

/* a file's bytes: their CRC (the first pass), or written to f (the second),
 * whole or a window at a time */
static int wbx_sd_copy(int32_t i, wbx_out *f, uint32_t *crc_out, int64_t size)
{
	uint32_t crc = 0xFFFFFFFFu;
	int64_t done = 0;
	while (done < size)
	{
		const uint8_t *src;
		int64_t n;
		/* the streaming pair, when the core has it, replaces the pointer, as
		 * Chimera's engine took it: a core that has both answers the pointer
		 * with null (86box, PCem, DOSBox-X) */
		if (wbx_sd_streams())
		{
			n = WBX_CORE(ReadSaveDataFile)(i, done, size - done);
			src = (const uint8_t *)WBX_CORE(GetSaveDataScratch)();
			if (n <= 0 || !src) return -1;
			if (n > size - done) n = size - done; /* never more than was asked */
		}
		else
		{
			src = WBX_CORE(GetSaveDataFileBuffer)(i);
			if (!src) return -1;
			src += done;
			n = size - done;
		}
		if (crc_out) crc = wbx_crc32(crc, src, n);
		if (f) wbx_out_put(f, src, (size_t)n);
		done += n;
	}
	if (crc_out) *crc_out = ~crc;
	return 0;
}

static void wbx_le16(wbx_out *f, uint32_t v) { const unsigned char b[2] = {(unsigned char)(v & 0xFF), (unsigned char)((v >> 8) & 0xFF)}; wbx_out_put(f, b, 2); }
static void wbx_le32(wbx_out *f, uint32_t v) { wbx_le16(f, v & 0xFFFF); wbx_le16(f, v >> 16); }
static void wbx_le64(wbx_out *f, uint64_t v) { wbx_le32(f, (uint32_t)v); wbx_le32(f, (uint32_t)(v >> 32)); }

/* A size, or a place in the zip, of 4 GiB - 1 or more does not fit the 32 bits
 * the zip format first gave it: the field says 0xFFFFFFFF, and the value is in
 * the entry's zip64 field instead (zip64: the format's extension for files and
 * zips past 4 GiB, its version 4.5). A test may lower the limit, to make zip64
 * records with small files. */
#ifndef WBX_SD_ZIP64_FROM
#define WBX_SD_ZIP64_FROM 0xFFFFFFFFu
#endif
static int wbx_sd_fits(uint64_t v) { return v < (uint64_t)(WBX_SD_ZIP64_FROM); }

/* what the second pass needs of each file: where its header is, its size and its CRC */
#define WBX_SD_MAX 256
ECL_INVISIBLE static uint64_t wbx_sd_at[WBX_SD_MAX], wbx_sd_size[WBX_SD_MAX];
ECL_INVISIBLE static uint32_t wbx_sd_crc[WBX_SD_MAX];

/* Always a zip of the files, one file too, each stored as it is under the
 * core's own name (Chimera issue 716, owner, 2026-12-02): the zip may be named
 * anything, and a project's save data slot opens it and gives the core each
 * file under the name it exported, which a core that takes only its own
 * names needs. Before, one file was written as it is.
 *
 * A file of any size (owner, 2026-12-10, for a hard disk with a system on
 * it, Chimera issue 788): a value that does not fit 32 bits goes in zip64
 * fields, and only then, so a zip of small files is the one written before,
 * byte for byte. An entry with a zip64 field says version 4.5 in both its
 * headers; its local header has both sizes in it, as the format asks, and
 * its central one the values that do not fit, in the format's order (size,
 * size stored, place). A central directory past 4 GiB adds the zip64 end
 * record and its locator before the end record. Before, a file over 2 GiB
 * was refused. */
static int wbx_sd_write(wbx_out *f)
{
	const int32_t n = WBX_CORE(GetSaveDataFileCount)();
	if (n <= 0) { wbx_window_error("kit.savedata.none"); return -1; }
	const int32_t count = n < WBX_SD_MAX ? n : WBX_SD_MAX;
	for (int32_t i = 0; i < count; i++)
	{
		const char *name = WBX_CORE(GetSaveDataFileName)(i);
		const int64_t size = WBX_CORE(GetSaveDataFileSize)(i);
		if (!name || size < 0) { wbx_window_error("kit.savedata.not_written"); return -1; }
		uint32_t crc = 0;
		if (wbx_sd_copy(i, NULL, &crc, size) != 0) { wbx_window_error("kit.savedata.not_written"); return -1; }
		const uint64_t at = f->at, bytes = (uint64_t)size;
		wbx_sd_at[i] = at;
		wbx_sd_size[i] = bytes;
		wbx_sd_crc[i] = crc;
		const int big = !wbx_sd_fits(bytes), z64 = big || !wbx_sd_fits(at);
		const uint32_t s32 = big ? 0xFFFFFFFFu : (uint32_t)bytes;
		const size_t nl = strlen(name);
		wbx_le32(f, 0x04034b50u); wbx_le16(f, z64 ? 45 : 10); wbx_le16(f, 0); wbx_le16(f, 0); wbx_le16(f, 0); wbx_le16(f, 0x21);
		wbx_le32(f, crc); wbx_le32(f, s32); wbx_le32(f, s32); wbx_le16(f, (uint32_t)nl); wbx_le16(f, big ? 20 : 0);
		wbx_out_put(f, name, nl);
		if (big) { wbx_le16(f, 1); wbx_le16(f, 16); wbx_le64(f, bytes); wbx_le64(f, bytes); }
		if (wbx_sd_copy(i, f, NULL, size) != 0) { wbx_window_error("kit.savedata.not_written"); return -1; }
	}
	const uint64_t central = f->at;
	for (int32_t i = 0; i < count; i++)
	{
		const char *name = WBX_CORE(GetSaveDataFileName)(i);
		const size_t nl = strlen(name);
		const uint64_t at = wbx_sd_at[i], bytes = wbx_sd_size[i];
		const int big = !wbx_sd_fits(bytes), far = !wbx_sd_fits(at);
		const uint32_t s32 = big ? 0xFFFFFFFFu : (uint32_t)bytes;
		const uint32_t extra = (big ? 16u : 0u) + (far ? 8u : 0u);
		wbx_le32(f, 0x02014b50u); wbx_le16(f, extra ? 45 : 20); wbx_le16(f, extra ? 45 : 10); wbx_le16(f, 0); wbx_le16(f, 0); wbx_le16(f, 0); wbx_le16(f, 0x21);
		wbx_le32(f, wbx_sd_crc[i]); wbx_le32(f, s32); wbx_le32(f, s32); wbx_le16(f, (uint32_t)nl); wbx_le16(f, extra ? 4 + extra : 0); wbx_le16(f, 0);
		wbx_le16(f, 0); wbx_le16(f, 0); wbx_le32(f, 0); wbx_le32(f, far ? 0xFFFFFFFFu : (uint32_t)at);
		wbx_out_put(f, name, nl);
		if (extra)
		{
			wbx_le16(f, 1); wbx_le16(f, extra);
			if (big) { wbx_le64(f, bytes); wbx_le64(f, bytes); }
			if (far) wbx_le64(f, at);
		}
	}
	const uint64_t end = f->at, length = end - central;
	if (!wbx_sd_fits(central) || !wbx_sd_fits(length))
	{
		/* the zip64 end record (its size counts from after its size field)
		 * and the locator that says where it is */
		wbx_le32(f, 0x06064b50u); wbx_le64(f, 44); wbx_le16(f, 45); wbx_le16(f, 45); wbx_le32(f, 0); wbx_le32(f, 0);
		wbx_le64(f, (uint64_t)count); wbx_le64(f, (uint64_t)count); wbx_le64(f, length); wbx_le64(f, central);
		wbx_le32(f, 0x07064b50u); wbx_le32(f, 0); wbx_le64(f, end); wbx_le32(f, 1);
	}
	wbx_le32(f, 0x06054b50u); wbx_le16(f, 0); wbx_le16(f, 0); wbx_le16(f, (uint32_t)count); wbx_le16(f, (uint32_t)count);
	wbx_le32(f, wbx_sd_fits(length) ? (uint32_t)length : 0xFFFFFFFFu); wbx_le32(f, wbx_sd_fits(central) ? (uint32_t)central : 0xFFFFFFFFu); wbx_le16(f, 0);
	return f->bad ? (wbx_window_error("kit.savedata.not_written"), -1) : 0;
}

ECL_INVISIBLE static char wbx_sd_last[256];

static int wbx_sd_describe(wbx_json *o)
{
	wbx_json_raw(o, "\"properties\":[{\"name\":\"files\"},{\"name\":\"count\"},{\"name\":\"last\"},{\"name\":\"suggested\"}]");
	return 0;
}

static int wbx_sd_get(wbx_json *o)
{
	const int32_t n = WBX_CORE(GetSaveDataFileCount)();
	wbx_json_raw(o, "\"properties\":{\"files\":");
	char list[4096];
	size_t at = 0;
	list[0] = 0;
	for (int32_t i = 0; i < n && at + 128 < sizeof list; i++)
	{
		const char *name = WBX_CORE(GetSaveDataFileName)(i);
		at += (size_t)snprintf(list + at, sizeof list - at, "%s%s (%lld)", i ? "\n" : "", name ? name : "?",
			(long long)WBX_CORE(GetSaveDataFileSize)(i));
	}
	wbx_json_str(o, list);
	wbx_json_raw(o, ",\"count\":");
	wbx_json_int(o, n);
	wbx_json_raw(o, ",\"last\":");
	wbx_json_str(o, wbx_sd_last);
	/* the name the dialog suggests: the game's and the date and time, which
	 * Chimera puts in for {game} and {date} (an older Chimera shows the
	 * braces as they are) */
	wbx_json_raw(o, ",\"suggested\":");
	wbx_json_str(o, "{game} {date}.zip");
	wbx_json_raw(o, "}");
	return 0;
}

static int wbx_sd_file(const char *purpose, const char *mode, const char *file, const char *name, wbx_json *o)
{
	(void)o;
	if (strcmp(purpose, "export") != 0 || strcmp(mode, "write") != 0) { wbx_window_error("kit.no_command"); return -1; }
	wbx_out f;
	if (wbx_out_open(&f, file, 0) != 0) { wbx_window_error("kit.file_unopened"); return -1; }
	const int r = wbx_sd_write(&f);
	if (wbx_out_close(&f) != 0 && r == 0) { wbx_window_error("kit.savedata.not_written"); return -1; }
	if (r == 0) snprintf(wbx_sd_last, sizeof wbx_sd_last, "%s", name);
	return r;
}

static const wbx_window wbx_sd_window = {"kit.savedata", wbx_sd_describe, wbx_sd_get, NULL, NULL, wbx_sd_file};

/* ---- CPU Registers --------------------------------------------------------- */

static int wbx_reg_have(void) { return WBX_CORE(GetRegisterCount) && WBX_CORE(GetRegisterName) && WBX_CORE(GetRegisterValue); }

static int wbx_reg_describe(wbx_json *o)
{
	wbx_json_raw(o, "\"properties\":[{\"name\":\"settable\"}],\"commands\":[{\"name\":\"set\",\"params\":[\"name\",\"value\"]}],"
		"\"lists\":[{\"name\":\"registers\",\"columns\":[\"name\",\"value\",\"bits\"]}]");
	return 0;
}

static int wbx_reg_get(wbx_json *o)
{
	wbx_json_raw(o, "\"properties\":{\"settable\":");
	wbx_json_raw(o, WBX_CORE(SetRegisterValue) ? "true" : "false");
	wbx_json_raw(o, "},\"lists\":{\"registers\":[");
	const int32_t n = WBX_CORE(GetRegisterCount)();
	for (int32_t i = 0; i < n; i++)
	{
		const int32_t bits = WBX_CORE(GetRegisterBits) ? WBX_CORE(GetRegisterBits)(i) : 32;
		const uint64_t v = (uint64_t)WBX_CORE(GetRegisterValue)(i);
		char hex[24];
		const int digits = bits <= 0 ? 8 : (bits + 3) / 4;
		snprintf(hex, sizeof hex, "%0*llX", digits, (unsigned long long)(bits >= 64 ? v : (v & ((1ull << bits) - 1))));
		wbx_json_raw(o, i ? ",[" : "[");
		wbx_json_str(o, WBX_CORE(GetRegisterName)(i));
		wbx_json_raw(o, ",");
		wbx_json_str(o, hex);
		wbx_json_raw(o, ",");
		wbx_json_int(o, bits);
		wbx_json_raw(o, "]");
	}
	wbx_json_raw(o, "]}");
	return 0;
}

/* set: a register by name, a value in hexadecimal (as shown) */
static int wbx_reg_run(const char *command, const char *args, wbx_json *o)
{
	(void)o;
	if (strcmp(command, "set") != 0) { wbx_window_error("kit.no_command"); return -1; }
	if (!WBX_CORE(SetRegisterValue)) { wbx_window_error("kit.registers.not_settable"); return -1; }
	/* ["name","value"] */
	char name[64] = {0}, value[64] = {0};
	const char *p = strchr(args, '"');
	if (p) { size_t n = 0; for (p++; *p && *p != '"' && n + 1 < sizeof name; p++) name[n++] = *p; if (*p) p = strchr(p + 1, '"'); }
	if (p) { size_t n = 0; for (p++; *p && *p != '"' && n + 1 < sizeof value; p++) value[n++] = *p; }
	char *end = NULL;
	const unsigned long long v = strtoull(value, &end, 16);
	if (!name[0] || !value[0] || (end && *end)) { wbx_window_error("kit.registers.bad_value"); return -1; }
	const int32_t n = WBX_CORE(GetRegisterCount)();
	for (int32_t i = 0; i < n; i++)
		if (strcmp(WBX_CORE(GetRegisterName)(i), name) == 0)
		{
			WBX_CORE(SetRegisterValue)(i, (int64_t)v);
			return 0;
		}
	wbx_window_error("kit.registers.no_register");
	return -1;
}

static const wbx_window wbx_reg_window = {"kit.registers", wbx_reg_describe, wbx_reg_get, NULL, wbx_reg_run, NULL};

/* ---- Trace Logger ---------------------------------------------------------- */

static int wbx_tr_have(void) { return WBX_CORE(TraceSetEnabled) && WBX_CORE(TraceGetLineCount) && WBX_CORE(TraceGetBuffer) && WBX_CORE(TraceClear); }

/* the lines taken from the core's trace since the window last showed them,
 * and since the log file was last added to: a line each, kept apart */
#define WBX_TR_VIEW (512 * 1024)
#define WBX_TR_FILE (8 * 1024 * 1024)
ECL_INVISIBLE static char wbx_tr_view[WBX_TR_VIEW], wbx_tr_file[WBX_TR_FILE];
ECL_INVISIBLE static size_t wbx_tr_viewLen, wbx_tr_fileLen;
ECL_INVISIBLE static int wbx_tr_viewing, wbx_tr_logging, wbx_tr_viewLost, wbx_tr_fileLost;
ECL_INVISIBLE static int64_t wbx_tr_keep = 10000;
ECL_INVISIBLE static char wbx_tr_logName[256];

static void wbx_tr_add(char *buf, size_t *len, size_t cap, int *lost, const char *line, size_t n)
{
	if (*len + n + 1 > cap) { *lost = 1; return; }
	memcpy(buf + *len, line, n);
	buf[*len + n] = '\n';
	*len += n + 1;
}

/* what the core traced, taken: its tracing on again first (Chimera turns it
 * off after every state it loads, unless it traces itself) */
static void wbx_tr_drain(void)
{
	if (!wbx_tr_viewing && !wbx_tr_logging) return;
	const int32_t count = WBX_CORE(TraceGetLineCount)();
	const char *p = WBX_CORE(TraceGetBuffer)();
	for (int32_t i = 0; p && i < count; i++)
	{
		const size_t n = strlen(p);
		if (wbx_tr_viewing) wbx_tr_add(wbx_tr_view, &wbx_tr_viewLen, sizeof wbx_tr_view, &wbx_tr_viewLost, p, n);
		if (wbx_tr_logging) wbx_tr_add(wbx_tr_file, &wbx_tr_fileLen, sizeof wbx_tr_file, &wbx_tr_fileLost, p, n);
		p += n + 1;
	}
	if (WBX_CORE(TraceGetOverflow) && WBX_CORE(TraceGetOverflow)()) wbx_tr_viewLost = wbx_tr_fileLost = 1;
	WBX_CORE(TraceClear)();
	WBX_CORE(TraceSetEnabled)(1);
}

static int wbx_tr_describe(wbx_json *o)
{
	wbx_json_raw(o, "\"properties\":[{\"name\":\"header\"},{\"name\":\"viewing\"},{\"name\":\"logging\"},{\"name\":\"logFile\"},"
		"{\"name\":\"lost\"},{\"name\":\"keep\",\"writable\":true}],"
		"\"commands\":[{\"name\":\"start\"},{\"name\":\"stop\"},{\"name\":\"clear\"},{\"name\":\"stopLog\"}],"
		"\"lists\":[{\"name\":\"lines\",\"columns\":[\"line\"]}]");
	return 0;
}

static int wbx_tr_get(wbx_json *o)
{
	wbx_tr_drain();
	wbx_json_raw(o, "\"properties\":{\"header\":");
	wbx_json_str(o, WBX_CORE(TraceGetHeader) ? WBX_CORE(TraceGetHeader)() : "");
	wbx_json_raw(o, wbx_tr_viewing ? ",\"viewing\":true" : ",\"viewing\":false");
	wbx_json_raw(o, wbx_tr_logging ? ",\"logging\":true" : ",\"logging\":false");
	wbx_json_raw(o, ",\"logFile\":");
	wbx_json_str(o, wbx_tr_logging ? wbx_tr_logName : "");
	wbx_json_raw(o, wbx_tr_viewLost ? ",\"lost\":true" : ",\"lost\":false");
	wbx_json_raw(o, ",\"keep\":");
	wbx_json_int(o, wbx_tr_keep);
	/* only the lines new since the last answer, added to what the window keeps */
	wbx_json_raw(o, "},\"lists\":{\"lines\":{\"keep\":");
	wbx_json_int(o, wbx_tr_keep);
	wbx_json_raw(o, ",\"append\":[");
	size_t at = 0;
	int first = 1;
	while (at < wbx_tr_viewLen && !o->full)
	{
		const char *e = (const char *)memchr(wbx_tr_view + at, '\n', wbx_tr_viewLen - at);
		const size_t n = e ? (size_t)(e - (wbx_tr_view + at)) : wbx_tr_viewLen - at;
		const size_t before = o->len;
		wbx_json_raw(o, first ? "[" : ",[");
		char line[1024];
		const size_t m = n < sizeof line - 1 ? n : sizeof line - 1;
		memcpy(line, wbx_tr_view + at, m);
		line[m] = 0;
		wbx_json_str(o, line);
		wbx_json_raw(o, "]");
		if (o->full)
		{
			/* the rest waits for the next answer */
			o->len = before;
			o->at[o->len] = 0;
			o->full = 0;
			break;
		}
		first = 0;
		at += n + 1;
	}
	memmove(wbx_tr_view, wbx_tr_view + at, wbx_tr_viewLen - at);
	wbx_tr_viewLen -= at;
	wbx_tr_viewLost = 0;
	wbx_json_raw(o, "]}}");
	return 0;
}

static int wbx_tr_set(const char *name, const char *value, wbx_json *o)
{
	(void)o;
	if (strcmp(name, "keep") != 0) { wbx_window_error("kit.not_settable"); return -1; }
	const long long k = strtoll(value, NULL, 10);
	wbx_tr_keep = k < 1 ? 1 : k > 1000000 ? 1000000 : k;
	return 0;
}

static int wbx_tr_run(const char *command, const char *args, wbx_json *o)
{
	(void)args; (void)o;
	if (strcmp(command, "start") == 0)
	{
		wbx_tr_viewing = 1;
		WBX_CORE(TraceClear)();
		WBX_CORE(TraceSetEnabled)(1);
	}
	else if (strcmp(command, "stop") == 0)
	{
		wbx_tr_drain();
		wbx_tr_viewing = 0;
		if (!wbx_tr_logging) WBX_CORE(TraceSetEnabled)(0);
	}
	else if (strcmp(command, "clear") == 0)
		wbx_tr_viewLen = 0;
	else if (strcmp(command, "stopLog") == 0)
	{
		wbx_tr_logging = 0;
		wbx_tr_fileLen = 0;
		if (!wbx_tr_viewing) WBX_CORE(TraceSetEnabled)(0);
	}
	else { wbx_window_error("kit.no_command"); return -1; }
	return 0;
}

/* the log file: emptied when picked, then added to after every frame */
static int wbx_tr_given(const char *purpose, const char *mode, const char *file, const char *name, wbx_json *o)
{
	(void)o;
	if (strcmp(purpose, "log") != 0) { wbx_window_error("kit.no_command"); return -1; }
	wbx_out f;
	if (wbx_out_open(&f, file, strcmp(mode, "append") == 0) != 0) { wbx_window_error("kit.file_unopened"); return -1; }
	if (strcmp(mode, "write") == 0)
	{
		wbx_tr_logging = 1;
		wbx_tr_fileLen = 0;
		wbx_tr_fileLost = 0;
		snprintf(wbx_tr_logName, sizeof wbx_tr_logName, "%s", name);
		if (WBX_CORE(TraceGetHeader))
		{
			const char *head = WBX_CORE(TraceGetHeader)();
			if (head) wbx_out_put(&f, head, strlen(head));
			wbx_out_put(&f, "\n", 1);
		}
		WBX_CORE(TraceClear)();
		WBX_CORE(TraceSetEnabled)(1);
	}
	else if (wbx_tr_logging)
	{
		wbx_tr_drain();
		if (wbx_tr_fileLen) wbx_out_put(&f, wbx_tr_file, wbx_tr_fileLen);
		if (wbx_tr_fileLost)
		{
			static const char lost[] = "[core: trace buffer full, lines dropped]\n";
			wbx_out_put(&f, lost, sizeof lost - 1);
		}
		wbx_tr_fileLen = 0;
		wbx_tr_fileLost = 0;
	}
	return wbx_out_close(&f) == 0 ? 0 : (wbx_window_error("kit.file_unopened"), -1);
}

static const wbx_window wbx_tr_window = {"kit.trace", wbx_tr_describe, wbx_tr_get, wbx_tr_set, wbx_tr_run, wbx_tr_given};

/* ---- Surface Viewer -------------------------------------------------------- */

static int wbx_sf_have(void) { return WBX_CORE(GetSurfaceCount) && WBX_CORE(GetSurfaceName) && WBX_CORE(GetSurfaceWidth) &&
	WBX_CORE(GetSurfaceHeight) && WBX_CORE(RenderSurface); }
ECL_INVISIBLE static int32_t wbx_sf_chosen;

static int wbx_sf_describe(wbx_json *o)
{
	wbx_json_raw(o, "\"properties\":[{\"name\":\"names\"},{\"name\":\"chosen\",\"writable\":true},{\"name\":\"width\"},{\"name\":\"height\"}],"
		"\"pictures\":[{\"name\":\"surface\"}]");
	return 0;
}

static int wbx_sf_get(wbx_json *o)
{
	const int32_t n = WBX_CORE(GetSurfaceCount)();
	if (wbx_sf_chosen >= n) wbx_sf_chosen = 0;
	wbx_json_raw(o, "\"properties\":{\"names\":\"[");
	for (int32_t i = 0; i < n; i++)
	{
		/* a JSON array as a string: the window parses it */
		char quoted[160];
		snprintf(quoted, sizeof quoted, "%s\\\"%s\\\"", i ? "," : "", WBX_CORE(GetSurfaceName)(i));
		wbx_json_raw(o, quoted);
	}
	wbx_json_raw(o, "]\",\"chosen\":");
	wbx_json_int(o, wbx_sf_chosen);
	const int32_t w = n > 0 ? WBX_CORE(GetSurfaceWidth)(wbx_sf_chosen) : 0, h = n > 0 ? WBX_CORE(GetSurfaceHeight)(wbx_sf_chosen) : 0;
	wbx_json_raw(o, ",\"width\":");
	wbx_json_int(o, w);
	wbx_json_raw(o, ",\"height\":");
	wbx_json_int(o, h);
	wbx_json_raw(o, "}");
	const uint32_t *px = n > 0 ? WBX_CORE(RenderSurface)(wbx_sf_chosen) : NULL;
	if (px && w > 0 && h > 0)
	{
		wbx_json_raw(o, ",\"pictures\":{\"surface\":{\"width\":");
		wbx_json_int(o, w);
		wbx_json_raw(o, ",\"height\":");
		wbx_json_int(o, h);
		wbx_json_raw(o, ",\"pixels\":");
		wbx_json_int(o, (int64_t)(uintptr_t)px);
		wbx_json_raw(o, "}}");
	}
	return 0;
}

static int wbx_sf_set(const char *name, const char *value, wbx_json *o)
{
	(void)o;
	if (strcmp(name, "chosen") != 0) { wbx_window_error("kit.not_settable"); return -1; }
	wbx_sf_chosen = (int32_t)strtol(value, NULL, 10);
	if (wbx_sf_chosen < 0) wbx_sf_chosen = 0;
	return 0;
}

static const wbx_window wbx_sf_window = {"kit.surfaces", wbx_sf_describe, wbx_sf_get, wbx_sf_set, NULL, NULL};

/* ---- the requests -------------------------------------------------------- */

static void wbx_windows_ready(void)
{
	if (wbx_win_ready) return;
	wbx_win_ready = 1;
	if (wbx_sd_have()) wbx_windows_add(&wbx_sd_window);
	if (wbx_reg_have()) wbx_windows_add(&wbx_reg_window);
	if (wbx_tr_have()) wbx_windows_add(&wbx_tr_window);
	if (wbx_sf_have()) wbx_windows_add(&wbx_sf_window);
}

ECL_EXPORT uintptr_t WindowRequestBuffer(int32_t size) { return size >= 0 && size < WBX_WIN_IN ? (uintptr_t)wbx_win_in : 0; }

ECL_EXPORT uintptr_t WindowRequest(int32_t length)
{
	if (length < 0 || length >= WBX_WIN_IN) return 0;
	wbx_win_in[length] = 0;
	wbx_windows_ready();
	char op[16], id[64];
	wbx_json o;
	o.at = wbx_win_out;
	o.cap = WBX_WIN_OUT;
	o.len = 0;
	o.full = 0;
	wbx_win_out[0] = 0;
	wbx_win_error = NULL;
	if (!wbx_request_field(wbx_win_in, "op", op, sizeof op) || !wbx_request_field(wbx_win_in, "window", id, sizeof id))
		return (uintptr_t)"{\"error\":\"kit.no_such_window\"}";
	const wbx_window *w = NULL;
	for (int i = 0; i < wbx_win_count; i++)
		if (strcmp(wbx_win_list[i]->id, id) == 0) w = wbx_win_list[i];
	if (!w) return (uintptr_t)"{\"error\":\"kit.no_such_window\"}";
	wbx_json_raw(&o, "{");
	int r = 0;
	char *a = wbx_win_a, *b = wbx_win_b, *c = wbx_win_c, *d = wbx_win_d;
	if (strcmp(op, "describe") == 0) r = w->describe ? w->describe(&o) : 0;
	else if (strcmp(op, "get") == 0) r = w->get ? w->get(&o) : 0;
	else if (strcmp(op, "set") == 0)
	{
		if (!w->set || !wbx_request_field(wbx_win_in, "name", c, sizeof wbx_win_c) || !wbx_request_field(wbx_win_in, "value", a, sizeof wbx_win_a))
			wbx_window_error("kit.not_settable"), r = -1;
		else
			r = w->set(c, a, &o);
	}
	else if (strcmp(op, "run") == 0)
	{
		if (!w->run || !wbx_request_field(wbx_win_in, "command", c, sizeof wbx_win_c))
			wbx_window_error("kit.no_command"), r = -1;
		else
		{
			if (!wbx_request_field(wbx_win_in, "args", a, sizeof wbx_win_a)) strcpy(a, "[]");
			r = w->run(c, a, &o);
		}
	}
	else if (strcmp(op, "file") == 0)
	{
		char mode[16];
		if (!w->file || !wbx_request_field(wbx_win_in, "purpose", c, sizeof wbx_win_c) || !wbx_request_field(wbx_win_in, "mode", mode, sizeof mode) ||
			!wbx_request_field(wbx_win_in, "file", d, sizeof wbx_win_d) || !wbx_request_field(wbx_win_in, "name", b, sizeof wbx_win_b))
			wbx_window_error("kit.file_unopened"), r = -1;
		else
			r = w->file(c, mode, d, b, &o);
	}
	if (r != 0 || wbx_win_error)
	{
		o.len = 0;
		o.full = 0;
		wbx_json_raw(&o, "{\"error\":");
		wbx_json_str(&o, wbx_win_error ? wbx_win_error : "kit.no_command");
	}
	wbx_json_raw(&o, "}");
	return (uintptr_t)wbx_win_out;
}

#ifdef __cplusplus
}
#endif

#endif /* WBX_WINDOWS_IMPLEMENTATION */
#endif /* WATERBOX_WINDOWS_H */
