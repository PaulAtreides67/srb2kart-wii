// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief A second heap in a piece of memory of its own
///
/// What a level allocates has memory to itself (z_zone.c says why), and
/// there are tens of thousands of blocks of it, made and freed all through
/// a race. wiipool.c walks its blocks one by one to find room, which will
/// do for a few hundred sounds and not for this: the biggest level's floor
/// polygons, 90000 blocks asked for one after the other, took it longer
/// than anyone waited (the twenty-fifth build, the textures' memory was
/// still wiipool.c's then and that level overflowed into it). So this is
/// Doug Lea's allocator (libs/dlmalloc, public domain), the one the C
/// library's own malloc descends from, built to do nothing but run heaps
/// in memory it is handed: no sbrk, no mmap, no locks. The levels' memory
/// and the textures' are each one of its heaps.
/// Nothing in here knows about the game or the console.

#include <stdlib.h>
#include "wiidl.h"

static void (*damagetold)(void) = NULL;

static void WiiDL_Damaged(void)
{
	if (damagetold)
		damagetold();
	abort();
}

#define ONLY_MSPACES 1
#define MSPACES 1
#define USE_LOCKS 0
#define HAVE_MMAP 0
#define HAVE_MREMAP 0
#define HAVE_MORECORE 0
#define NO_MALLINFO 1
#define NO_MALLOC_STATS 1
#define LACKS_TIME_H 1 // (only for a random number nothing here needs)
#define malloc_getpagesize ((size_t)4096U)
#define ABORT WiiDL_Damaged()
#define DLMALLOC_EXPORT static

#if defined (__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wcast-qual"
#pragma GCC diagnostic ignored "-Wpointer-arith"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wundef"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"
#pragma GCC diagnostic ignored "-Wmissing-declarations"
#pragma GCC diagnostic ignored "-Winline"
#pragma GCC diagnostic ignored "-Wbad-function-cast"
#pragma GCC diagnostic ignored "-Wdeclaration-after-statement"
#pragma GCC diagnostic ignored "-Wnested-externs"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#pragma GCC diagnostic ignored "-Wnull-dereference"
#pragma GCC diagnostic ignored "-Wexpansion-to-defined"
#endif

#include "../../libs/dlmalloc/malloc-2.8.6.c"

#if defined (__GNUC__)
#pragma GCC diagnostic pop
#endif

void *WiiDL_Create(void *base, size_t size)
{
	if (!base || size < 64*1024)
		return NULL;
	return create_mspace_with_base(base, size, 0);
}

void *WiiDL_Alloc(void *heap, size_t size)
{
	if (!heap)
		return NULL;
	return mspace_malloc(heap, size);
}

void *WiiDL_AllocAligned(void *heap, size_t align, size_t size)
{
	if (!heap)
		return NULL;
	return mspace_memalign(heap, align, size);
}

void WiiDL_Free(void *heap, void *p)
{
	if (heap && p)
		mspace_free(heap, p);
}

size_t WiiDL_Taken(const void *p)
{
	if (!p)
		return 0;
	return chunksize(mem2chunk((size_t)p));
}

void WiiDL_OnDamage(void (*tell)(void))
{
	damagetold = tell;
}
