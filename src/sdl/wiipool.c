// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief Pieces of memory of their own for what must not lie in the heap
///
/// Nearly everything the game allocates goes when a level does, and the
/// memory comes back in one piece. What stays, stays where it happened to
/// be put, in between the level's things: a few hundred sounds that were
/// loaded one by one while a race was on left the free memory in pieces
/// none of which could hold two megabytes of music, with seventeen free.
/// So what stays is kept out of the way, in a pool.
///
/// The other way round as well: the textures GX is given go with the level,
/// and the thousands of little headers the game makes along with them stay.
/// With both in the heap, what the textures gave back was in thousands of
/// pieces between the headers (the twenty-second build ended with eleven
/// megabytes free and no piece of 256 KB). The textures had a pool too,
/// until the biggest levels put tens of thousands of their own blocks in
/// with them: theirs is one of sdl/wiidl.c's heaps now, and only the
/// sounds are here.
///
/// The blocks lie one after the other from the start of the pool to its
/// end, each behind a header that says how long it is. Looking for room
/// walks through them from the first free one.
/// Nothing in here knows about the game or the console.

#include "wiipool.h"

typedef struct
{
	unsigned int size; // of the block with this header, a multiple of WIIPOOL_ALIGN
	unsigned int mark; // POOL_TAKEN or POOL_FREE, anything else is not a block's header
	unsigned int unused[6];
} poolhead_t;

#define POOL_TAKEN 0x57504f4cu
#define POOL_FREE 0x66726565u
#define POOL_HEAD sizeof (poolhead_t)

typedef char poolhead_is_one_step[(sizeof (poolhead_t) == WIIPOOL_ALIGN) ? 1 : -1];

static wiipool_t soundpool; // the one the functions without a pool mean

static poolhead_t *WiiPool_After(poolhead_t *block)
{
	return (poolhead_t *)(void *)((unsigned char *)block + block->size);
}

static poolhead_t *WiiPool_End(const wiipool_t *pool)
{
	return (poolhead_t *)(void *)(pool->base + pool->size);
}

// A free block takes in the free ones that follow it
static void WiiPool_Join(const wiipool_t *pool, poolhead_t *block)
{
	poolhead_t *next = WiiPool_After(block);

	while (next < WiiPool_End(pool) && next->mark == POOL_FREE)
	{
		block->size += next->size;
		next->mark = 0;
		next = WiiPool_After(block);
	}
}

void WiiPool_InitIn(wiipool_t *pool, void *base, size_t size)
{
	const size_t off = (WIIPOOL_ALIGN - ((size_t)base & (WIIPOOL_ALIGN - 1))) & (WIIPOOL_ALIGN - 1);
	poolhead_t *first;

	pool->base = pool->low = NULL;
	pool->size = pool->used = 0;
	if (!base || size < off + 2*POOL_HEAD || size - off > 0x7fffffffu)
		return;

	pool->base = pool->low = (unsigned char *)base + off;
	pool->size = (size - off) & ~(size_t)(WIIPOOL_ALIGN - 1);

	first = (poolhead_t *)(void *)pool->base;
	first->size = (unsigned int)pool->size;
	first->mark = POOL_FREE;
}

void *WiiPool_AllocIn(wiipool_t *pool, size_t size)
{
	poolhead_t *block;
	size_t need;

	if (!pool->base || !size || size > pool->size)
		return NULL;
	need = ((size + WIIPOOL_ALIGN - 1) & ~(size_t)(WIIPOOL_ALIGN - 1)) + POOL_HEAD;

	// The first one that is long enough. (From the first free one: a pool
	// that is only filled has thousands of taken blocks before it.)
	for (block = (poolhead_t *)(void *)pool->low; block < WiiPool_End(pool); block = WiiPool_After(block))
	{
		if (block->mark != POOL_FREE)
			continue;

		WiiPool_Join(pool, block);
		if (block->size < need)
			continue;

		// what is left over is a free block of its own
		if (block->size - need >= 2*POOL_HEAD)
		{
			poolhead_t *rest = (poolhead_t *)(void *)((unsigned char *)block + need);

			rest->size = block->size - (unsigned int)need;
			rest->mark = POOL_FREE;
			block->size = (unsigned int)need;
		}

		block->mark = POOL_TAKEN;
		pool->used += block->size;
		if ((unsigned char *)block == pool->low)
			pool->low = (unsigned char *)WiiPool_After(block);
		return block + 1;
	}

	return NULL;
}

int WiiPool_FreeIn(wiipool_t *pool, void *p)
{
	poolhead_t *block;

	if (!WiiPool_HasIn(pool, p) || ((size_t)p & (WIIPOOL_ALIGN - 1)))
		return 0;
	if ((unsigned char *)p < pool->base + POOL_HEAD)
		return 0;

	block = (poolhead_t *)p - 1;
	if (block->mark != POOL_TAKEN)
		return 0;

	block->mark = POOL_FREE;
	pool->used -= block->size;
	if ((unsigned char *)block < pool->low)
		pool->low = (unsigned char *)block;
	return 1;
}

int WiiPool_HasIn(const wiipool_t *pool, const void *p)
{
	const unsigned char *at = p;

	return (pool->base && at >= pool->base && at < pool->base + pool->size);
}

size_t WiiPool_TakenBy(const wiipool_t *pool, const void *p)
{
	const poolhead_t *block;

	if (!WiiPool_HasIn(pool, p) || ((size_t)p & (WIIPOOL_ALIGN - 1)))
		return 0;
	if ((const unsigned char *)p < pool->base + POOL_HEAD)
		return 0;

	block = (const poolhead_t *)p - 1;
	return (block->mark == POOL_TAKEN) ? block->size : 0;
}

size_t WiiPool_LargestIn(wiipool_t *pool)
{
	poolhead_t *block;
	size_t largest = 0;

	if (!pool->base)
		return 0;

	for (block = (poolhead_t *)(void *)pool->low; block < WiiPool_End(pool); block = WiiPool_After(block))
	{
		if (block->mark != POOL_FREE)
			continue;
		WiiPool_Join(pool, block);
		if (block->size - POOL_HEAD > largest)
			largest = block->size - POOL_HEAD;
	}
	return largest;
}

void WiiPool_Init(void *base, size_t size)
{
	WiiPool_InitIn(&soundpool, base, size);
}

void *WiiPool_Alloc(size_t size)
{
	return WiiPool_AllocIn(&soundpool, size);
}

int WiiPool_Free(void *p)
{
	return WiiPool_FreeIn(&soundpool, p);
}

int WiiPool_Has(const void *p)
{
	return WiiPool_HasIn(&soundpool, p);
}

size_t WiiPool_Size(void)
{
	return soundpool.size;
}

size_t WiiPool_Used(void)
{
	return soundpool.used;
}

size_t WiiPool_Largest(void)
{
	return WiiPool_LargestIn(&soundpool);
}
