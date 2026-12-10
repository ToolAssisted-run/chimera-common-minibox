/* Export Save Data through the windows kit (waterbox_windows.h), as Chimera
 * asks for it: run_guest --savedata gives this core files of the sizes it is
 * told (TestSetFile), asks the kit's window to write them into a file on the
 * disk, and kit_savedata.py reads the zip. Built as a C core with -std=c11
 * and every implicit declaration an error.
 *
 * The files are made up as they are read, so one of 5 GiB costs no memory
 * and no disk: byte p of file i is pattern[(i * 37) % 256 + p % 65536], except
 * the first 8 bytes of every 64 KiB, which are (p / 65536) * 256 + i, little
 * endian, so a piece written in the wrong place does not read as the right
 * one. kit_savedata.py makes the same bytes.
 *
 * The files are served a window at a time (ReadSaveDataFile and
 * GetSaveDataScratch), as the cores that export disk images serve them; built
 * with -DWHOLE, whole, through GetSaveDataFileBuffer (small files only). A
 * file may be made to fail part way (TestFailAt), as a disk that cannot be
 * read. */
#define WBX_WINDOWS_IMPLEMENTATION
#include <waterbox_windows.h>
#include <emulibc.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define FILES 8
static int32_t count;
static int64_t sizes[FILES];
static int64_t failAt[FILES]; /* the place reading stops, plus 1; 0 for none */
static char names[FILES][32];
static uint8_t pattern[65536 + 256];

static void make(uint8_t *to, int32_t i, int64_t at, int64_t n)
{
	const uint8_t *from = pattern + (i * 37) % 256;
	for (int64_t k = 0; k < n;)
	{
		const int64_t p = at + k;
		const int64_t j = p & 0xFFFF;
		int64_t take = 65536 - j;
		if (take > n - k) take = n - k;
		memcpy(to + k, from + j, (size_t)take);
		const uint64_t stamp = (uint64_t)(p >> 16) << 8 | (uint64_t)i;
		for (int64_t q = j; q < 8 && q - j < take; q++) to[k + q - j] = (uint8_t)(stamp >> (8 * q));
		k += take;
	}
}

ECL_EXPORT int Init(void)
{
	for (uint32_t k = 0; k < sizeof pattern; k++) pattern[k] = (uint8_t)(k * 31 + (k >> 8) * 7 + 1);
	return 1;
}

/* file i is this many bytes; the files are those set, 0 to the last */
ECL_EXPORT void TestSetFile(int32_t i, int64_t size)
{
	if (i < 0 || i >= FILES) return;
	sizes[i] = size;
	failAt[i] = 0;
	snprintf(names[i], sizeof names[i], i % 2 ? "disk/hd%d.img" : "file%d.sav", (int)i);
	count = i + 1;
}

/* file i is served no further than this place: from there the core answers 0 */
ECL_EXPORT void TestFailAt(int32_t i, int64_t at)
{
	if (i >= 0 && i < FILES && at >= 0) failAt[i] = at + 1;
}

ECL_EXPORT int32_t GetSaveDataFileCount(void) { return count; }
ECL_EXPORT const char *GetSaveDataFileName(int32_t i) { return i >= 0 && i < count ? names[i] : NULL; }
ECL_EXPORT int64_t GetSaveDataFileSize(int32_t i) { return i >= 0 && i < count ? sizes[i] : -1; }

#ifdef WHOLE
static uint8_t whole[4 << 20];
ECL_EXPORT const uint8_t *GetSaveDataFileBuffer(int32_t i)
{
	if (i < 0 || i >= count || sizes[i] < 0 || sizes[i] > (int64_t)sizeof whole || failAt[i]) return NULL;
	make(whole, i, 0, sizes[i]);
	return whole;
}
#else
static uint8_t window[1 << 20];
ECL_EXPORT int64_t ReadSaveDataFile(int32_t i, int64_t at, int64_t n)
{
	if (i < 0 || i >= count || at < 0 || at >= sizes[i] || n <= 0) return 0;
	if (n > (int64_t)sizeof window) n = (int64_t)sizeof window;
	if (n > sizes[i] - at) n = sizes[i] - at;
	if (failAt[i])
	{
		if (at >= failAt[i] - 1) return 0;
		if (n > failAt[i] - 1 - at) n = failAt[i] - 1 - at;
	}
	make(window, i, at, n);
	return n;
}
ECL_EXPORT uintptr_t GetSaveDataScratch(void) { return (uintptr_t)window; }
#endif
