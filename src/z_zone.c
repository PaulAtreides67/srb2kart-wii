// SONIC ROBO BLAST 2
//-----------------------------------------------------------------------------
// Copyright (C) 2006      by Graue.
// Copyright (C) 2006-2018 by Sonic Team Junior.
//
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file  z_zone.c
/// \brief Zone memory allocation.
///        This file does zone memory allocation. Each allocation is done with a
///        tag, and this file keeps track of all the allocations made. Later, you
///        can purge everything with a given tag.
///
///        Some tags (PU_CACHE, for example) may be automatically purged whenever
///        the space is needed, so memory allocated with these tags is no longer
///        guaranteed to be valid after another call to Z_Malloc().
///
///        The original implementation allocated a large block (48 MB, as of the
///        last version of SRB2 that did this) upfront, and Z_Malloc() carved
///        pieces out of that. Unfortunately, this had the effect of masking a
///        lot of read/write past end of buffer type bugs which we have since
///        caught with this direct-malloc version. We also suspected that SRB2's
///        allocator was fragmenting badly. Finally, this version is a bit
///        simpler (about half the lines of code).

#include "doomdef.h"
#include "doomstat.h"
#include "i_system.h" // I_GetFreeMem
#ifdef _WII
#include "i_sound.h" // I_FreeLooseSfx
#include "i_time.h" // I_GetTime
#include "p_tick.h" // leveltime
#include "sdl/wiidl.h"
#ifdef GEKKO
#include <malloc.h> // malloc_usable_size
#endif
#ifdef HWRENDER
#include "hardware/r_gx.h" // GXDrv_LevelAlloc
#endif
#endif
#include "i_video.h" // rendermode
#include "z_zone.h"
#include "m_misc.h" // M_Memcpy
#include "lua_script.h"

#ifdef HWRENDER
#include "hardware/hw_main.h" // For hardware memory info
#endif

#ifdef HAVE_VALGRIND
#include "valgrind.h"
static boolean Z_calloc = false;
#include "memcheck.h"
#endif

#define ZONEID 0xa441d13d

#ifdef ZDEBUG
//#define ZDEBUG2
#endif

struct memblock_s;

typedef struct
{
	struct memblock_s *block; // Describing this memory
	UINT32 id; // Should be ZONEID
} ATTRPACK memhdr_t;

// Some code might want aligned memory. Assume it wants memory n bytes
// aligned -- then we allocate n-1 extra bytes and return a pointer to
// the first byte aligned as requested.
// Thus, "real" is the pointer we get from malloc() and will free()
// later, but "hdr" is where the memhdr_t starts.
// For non-aligned allocations they will be the same.
typedef struct memblock_s
{
	void *real;
	memhdr_t *hdr;

	void **user;
	INT32 tag; // purgelevel

	size_t size; // including the header and blocks
	size_t realsize; // size of real data only

#ifdef ZDEBUG
	const char *ownerfile;
	INT32 ownerline;
#endif

	struct memblock_s *next, *prev;
} ATTRPACK memblock_t;

#ifdef ZDEBUG
#define Ptr2Memblock(s, f) Ptr2Memblock2(s, f, __FILE__, __LINE__)
static memblock_t *Ptr2Memblock2(void *ptr, const char* func, const char *file, INT32 line)
#else
static memblock_t *Ptr2Memblock(void *ptr, const char* func)
#endif
{
	memhdr_t *hdr;
	memblock_t *block;

	if (ptr == NULL)
		return NULL;

#ifdef ZDEBUG2
	CONS_Printf("%s %s:%d\n", func, file, line);
#endif

	hdr = (memhdr_t *)((UINT8 *)ptr - sizeof *hdr);

#ifdef VALGRIND_MAKE_MEM_DEFINED
	VALGRIND_MAKE_MEM_DEFINED(hdr, sizeof *hdr);
#endif

#ifdef VALGRIND_MEMPOOL_EXISTS
	if (!VALGRIND_MEMPOOL_EXISTS(hdr->block))
	{
#ifdef ZDEBUG
		I_Error("%s: bad memblock from %s:%d", func, file, line);
#else
		I_Error("%s: bad memblock", func);
#endif
	}
#endif
	if (hdr->id != ZONEID)
	{
#ifdef ZDEBUG
		I_Error("%s: wrong id from %s:%d", func, file, line);
#else
		I_Error("%s: wrong id", func);
#endif
	}
	block = hdr->block;
#ifdef VALGRIND_MAKE_MEM_NOACCESS
	VALGRIND_MAKE_MEM_NOACCESS(hdr, sizeof *hdr);
#endif
	return block;

}

static memblock_t head;

#ifdef _WII
boolean z_wiitouch = false; // (Z_WiiLevelPool's measurement says)
#endif

#ifdef _WII
// --------------------------------------------------------------------------
// Memory of its own for what goes when a level does
// --------------------------------------------------------------------------

// Every block here is a malloc, and most of them go when a level does. A
// few thousand small ones stay for good, and those are made all through a
// race, each wherever the heap had room just then: in between the level's.
// So what a level gives back comes back in pieces, between them, and with
// every race there are more of them. Three races into the twenty-third
// build the next level's line table, 1.5 MB, found 13.8 MB free and no
// piece of it longer than 1.4.
//
// Twice before, one kind of block that seemed to be the cause was moved out
// of the heap (the sounds that stay, then the textures), and the next kind
// did the same. So the split is by how long a block lives now, whatever it
// is: a block whose tag says it goes with the level (or sooner) is made in
// memory kept for those alone, which is empty again each time a level has
// been let go of. The heap keeps what stays, and what is not the zone's.
//
// That memory is what is left of MEM1 once the game has started, about
// 7 MB (the heap has to move on to MEM2 at some point anyway, and leaves the
// rest of MEM1 behind when it does). Only if MEM1 had less than
// LEVELMEM_SIZE left is a piece of MEM2 added to make it that. The heap
// keeps the rest of MEM2, 16 MB with the GX renderer, for what stays (some
// 5 MB of it is made after this), the music (up to 3.2 MB), the replay
// that is recorded (2 MB) and whatever the libraries allocate, none of
// which can do without.
//
// A level and what it caches took 2.3, 4.0 and 6.5 MB in the log this was
// written from. Going by the sizes of their map data about a dozen of the
// 108 levels need more than MEM1 has left, the biggest (MAP35, the one
// that log ended on) twice as much; none of those has been measured. What
// does not fit goes to the textures' memory, which makes room by letting
// go of textures that can be made again, and only then to the heap.
// (Measured since: MAP35 allocates 16 MB that go with it, so 9 MB of it
// are with the textures. The twenty-fifth build never got through loading
// it: see sdl/wiidl.c for what the textures' memory was then.)
#define LEVELMEM_SIZE (6u<<20)
#define LEVELMEM_LEAST (1u<<20) // less than this of MEM1 or MEM2 is left where it is
#define LEVELMEM_LEAVE (12u<<20) // what MEM2 must still have for the heap after it
#define LEVELMEM_PARTS 2

#define LEVELTAG(tag) ((tag) >= PU_HWRCACHE)

typedef struct
{
	UINT8 *base;
	size_t size;
	void *heap; // what sdl/wiidl.c knows it as
} levelpart_t;

static levelpart_t levelparts[LEVELMEM_PARTS];

// What a texture is made from and in: the pictures read from the card for
// it and the block it is put together in (hardware/hw_cache.c), gone again
// a frame or a few later. On a level whose own blocks fill the levels'
// memory, each of those went to the textures' memory, which made room for
// it by letting go of textures: 43 MB of them on MAP58 of the thirty-seventh
// build, and 2960 textures (14.7 MB, most of the ones that stay from level
// to level) let go of and made again, a 268 KB picture read from the card
// over and over. They come here first now (Z_WiiPassing). The textures'
// memory is that much smaller (hardware/r_gx.c), the heap is not.
#define PASSINGMEM_SIZE (1536u<<10)

static levelpart_t passingpart;
static boolean zpassing = false; // what is allocated now is of that kind

static struct
{
	size_t used, most; // bytes of it that were asked for, and the most since the log was last told
	size_t missed; // bytes of that kind that found no room in it, since then
	size_t toheap; // of those, what went to the heap
} passingmem;

// The heap is left at least this much free by what does not fit above
#define PASSING_HEAPKEEP (4u<<20)

/**	\brief	What is allocated from here on is what a texture is made from or in

	\param	on	true from here on, false no more

	\return	what it was, to put back
*/
boolean Z_WiiPassing(boolean on)
{
	const boolean was = zpassing;

	zpassing = on;
	return was;
}

static boolean Z_WiiInPassing(const void *p)
{
	return passingpart.base && (const UINT8 *)p >= passingpart.base
		&& (const UINT8 *)p < passingpart.base + passingpart.size;
}

static struct
{
	size_t size, used; // bytes of it, and bytes of it that were asked for
	size_t most; // the most that were, since the log was last told
	size_t totextures, toheap; // bytes that had to go elsewhere, since then
} levelmem;

// What a level makes while it is played (the karts, items, sparks, dust,
// thousands of small blocks a minute, each let go of soon after) came last,
// after the load had filled this memory with the level's tables, so on the
// big levels all of it went to the textures' memory, in between the
// textures, and left holes there that no texture fitted: MAP31 and MAP03 of
// the thirty-ninth build's log ended with 3-4 MB of that memory free and
// still let go of 2500-3700 textures a race, remaking them from the card
// lap after lap. So a load leaves this much of it for later; whatever of
// the level's own does not fit then goes to the textures' memory in one
// piece, before the textures are made, and stays there till the level goes.
#define LEVELMEM_KEEP (2u<<20)

static boolean levelloading = false;
static size_t levelloadtextures; // what a load put in the textures' memory

// The blocks Z_WiiRoomAnywhere purges when the heap has no room (not the
// hardware renderer's patch headers, see there), counted as their tags come
// and go. Until the sixty-sixth build every block that found no room in the
// heap walked the whole zone twice for them (Z_FreeTags, and Z_CheckHeap in
// it) whether there were any or not: on MAP35 with Csharpmore's 36 addons
// the heap was full, every one of Lua's allocations walked tens of thousands
// of blocks, frames took 3-4.3 s, and the console timed itself out of the
// server in the countdown.
#define ZPURGED(tag) ((tag) >= PU_PURGELEVEL && (tag) < PU_HWRPATCHINFO_UNLOCKED)
static size_t zpurgable = 0;

static struct
{
	UINT32 full; // times the heap had no room, since the log was last told
	UINT32 purges, loose; // times the cache was purged, sounds let go of then
	UINT32 purgeus; // microseconds the purges took
	UINT32 outside, nowhere; // blocks that went past the heap, found nothing
	boolean told; // the first time has been put in the log
} zfull;

void *I_WiiTakeMEM1(unsigned int most, unsigned int least, unsigned int *size); // sdl/i_wii.c
void *I_WiiTakeMEM2(unsigned int size, unsigned int leave);
void I_WiiMemoryTimes(void *mem1, void *mem2, unsigned int size, unsigned int *times);

static void Z_WiiLevelDamaged(void)
{
	I_Error("The memory kept for levels and textures has been written over");
}

static levelpart_t *Z_WiiLevelPart(const void *p)
{
	size_t i;

	for (i = 0; i < LEVELMEM_PARTS; i++)
		if (levelparts[i].base && (const UINT8 *)p >= levelparts[i].base
			&& (const UINT8 *)p < levelparts[i].base + levelparts[i].size)
			return &levelparts[i];
	return NULL;
}

// Room in the levels' memory, NULL when it has no piece that long
static void *Z_WiiLevelAlloc(size_t size)
{
	size_t i;

	for (i = 0; i < LEVELMEM_PARTS; i++)
	{
		void *p = WiiDL_Alloc(levelparts[i].heap, size);

		if (p)
		{
			levelmem.used += size;
			if (levelmem.used > levelmem.most)
				levelmem.most = levelmem.used;
			return p;
		}
	}
	return NULL;
}

// Gives back size bytes that came from the levels' memory, from the
// textures' or from the heap
static void Z_WiiGiveBack(void *p, size_t size)
{
	levelpart_t *part = Z_WiiLevelPart(p);

	if (part)
	{
		WiiDL_Free(part->heap, p);
		levelmem.used -= size;
		return;
	}
	if (Z_WiiInPassing(p))
	{
		WiiDL_Free(passingpart.heap, p);
		passingmem.used -= size;
		return;
	}
#ifdef HWRENDER
	if (GXDrv_LevelFree(p))
		return;
#endif
	free(p);
}

/**	\brief	Sets the levels' memory apart, once the game has started its video

	Not before: what is allocated up to there stays where it was put in
	every build that ran on the console, the pictures the TV is shown among
	it. The heap grows through MEM2 from here on.
*/
void Z_WiiLevelPool(void)
{
	unsigned int size = 0, inmem1 = 0;
	UINT8 *base;

	if (levelmem.size)
		return;

	WiiDL_OnDamage(Z_WiiLevelDamaged);

	base = I_WiiTakeMEM1(24u<<20, LEVELMEM_LEAST, &size); // (all there is)
	if (base && (levelparts[0].heap = WiiDL_Create(base, size)) != NULL)
	{
		levelparts[0].base = base;
		levelparts[0].size = size;
		levelmem.size = inmem1 = size;
	}

	if (levelmem.size + LEVELMEM_LEAST <= LEVELMEM_SIZE)
	{
		size = LEVELMEM_SIZE - (unsigned int)levelmem.size;
		base = I_WiiTakeMEM2(size, LEVELMEM_LEAVE);
		if (base && (levelparts[1].heap = WiiDL_Create(base, size)) != NULL)
		{
			levelparts[1].base = base;
			levelparts[1].size = size;
			levelmem.size += size;
		}
	}

	// (only with the levels' memory: without it all of that is in the heap
	// as before, nolevelmem.txt)
	if (levelmem.size)
	{
		base = I_WiiTakeMEM2(PASSINGMEM_SIZE, LEVELMEM_LEAVE);
		if (base && (passingpart.heap = WiiDL_Create(base, PASSINGMEM_SIZE)) != NULL)
		{
			passingpart.base = base;
			passingpart.size = PASSINGMEM_SIZE;
		}
	}

	I_OutputMsg("Levels: %u KB kept apart for what goes when a level does, %u KB of it in MEM1, and %u KB for what textures are made from; %u KB free for the rest\n",
		(unsigned)(levelmem.size>>10), (unsigned)(inmem1>>10), (unsigned)(passingpart.size>>10), (unsigned)(I_GetFreeMem(NULL)>>10));

	// A big level's tables are mostly with the textures in MEM2, and the
	// renderer reads through them every frame: what that costs against MEM1,
	// timed once here while both are empty
	if (levelparts[0].heap && passingpart.heap)
	{
		const unsigned int size = 1u<<20;
		void *a = WiiDL_Alloc(levelparts[0].heap, size);
		void *b = WiiDL_Alloc(passingpart.heap, size);

		if (a && b)
		{
			unsigned int t[8];

			I_WiiMemoryTimes(a, b, size, t);
			I_OutputMsg("Memory: a read that misses the cache takes %u.%u ns in MEM1 and %u.%u ns in MEM2; reading a word of each 32 bytes through 1 MB takes %u us in MEM1 and %u us in MEM2\n",
				t[0]/10, t[0]%10, t[2]/10, t[2]%10, t[1], t[3]);
			// (see I_WiiTouchTime; z_wiitouch is what r_fps.c and p_tick.c go by)
			z_wiitouch = (t[7] < t[6] * 3 / 4);
			I_OutputMsg("Memory: lines at random places read through a list take %u.%u ns each in MEM1, %u.%u with the one 4 further on asked for first; %u.%u and %u.%u in MEM2, so the game %s for the things ahead\n",
				t[4]/10, t[4]%10, t[5]/10, t[5]%10, t[6]/10, t[6]%10, t[7]/10, t[7]%10,
				z_wiitouch ? "asks" : "does not ask");
		}
		if (a)
			WiiDL_Free(levelparts[0].heap, a);
		if (b)
			WiiDL_Free(passingpart.heap, b);
	}
}

/**	\brief	Bytes kept apart for levels, 0 when there are none
*/
size_t Z_WiiLevelMemory(void)
{
	return levelmem.size;
}

/**	\brief	A level is being loaded (true), or it is loaded (false)

	While it is, the levels' memory keeps LEVELMEM_KEEP for what the level
	makes once it runs.
*/
void Z_WiiLevelLoading(boolean on)
{
	if (on == levelloading)
		return;
	levelloading = on;
	if (on)
	{
		levelloadtextures = 0;
		return;
	}
	if (levelmem.size)
		I_OutputMsg("Levels: the load left %u KB of the levels' memory for what the level makes while it runs; %u KB of the level went to the textures' memory\n",
			(unsigned)((levelmem.size - min(levelmem.size, levelmem.used))>>10), (unsigned)(levelloadtextures>>10));
}

/**	\brief	Puts in the log how the levels' memory stands

	\param	when	what the line starts with after "Memory, "

	The figures for what went elsewhere, and the most that was in use,
	start again with each call.
*/
void Z_WiiLogLevelMemory(const char *when)
{
	const memblock_t *block;
	size_t stays = 0, inheap = 0, intextures = 0, staysblocks = 0;

	for (block = head.next; block != &head; block = block->next)
	{
		const boolean ownmemory = (Z_WiiLevelPart(block->real) != NULL) || Z_WiiInPassing(block->real);
		boolean withtextures = false;

#ifdef HWRENDER
		withtextures = GXDrv_LevelHas(block->real);
#endif
		if (!LEVELTAG(block->tag))
		{
			// a tag that was changed, or the heap had no room for it
			if (ownmemory || withtextures)
			{
				stays += block->size + sizeof *block;
				staysblocks++;
			}
		}
		else if (withtextures)
			intextures += block->size + sizeof *block;
		else if (!ownmemory)
			inheap += block->size + sizeof *block;
	}

	I_OutputMsg("Memory, %s: what goes with the level has %u KB of the %u KB kept for it (%u KB at the most), "
		"%u KB more are with the textures and %u KB in the heap\n", when,
		(unsigned)(levelmem.used>>10), (unsigned)(levelmem.size>>10), (unsigned)(levelmem.most>>10),
		(unsigned)(intextures>>10), (unsigned)(inheap>>10));
	I_OutputMsg("Memory, %s: since the last of these lines %u KB of it had to go to the textures' memory and %u KB to the heap; "
		"%u blocks (%u KB) that stay are not in the heap\n", when,
		(unsigned)(levelmem.totextures>>10), (unsigned)(levelmem.toheap>>10),
		(unsigned)staysblocks, (unsigned)(stays>>10));
	if (passingpart.size)
		I_OutputMsg("Memory, %s: what textures are made from has %u KB of the %u KB kept for it (%u KB at the most); "
			"%u KB of that kind found no room there since the last of these lines, %u KB of those went to the heap\n", when,
			(unsigned)(passingmem.used>>10), (unsigned)(passingpart.size>>10), (unsigned)(passingmem.most>>10),
			(unsigned)(passingmem.missed>>10), (unsigned)(passingmem.toheap>>10));

	I_OutputMsg("Memory, %s: since the last of these lines the heap had no room %u times; the cache was purged then %u times (%u ms in all), "
		"sounds let go of %u times; %u blocks went past the heap, %u found no room anywhere; %u blocks could be purged now\n", when,
		(unsigned)zfull.full, (unsigned)zfull.purges, (unsigned)(zfull.purgeus/1000), (unsigned)zfull.loose,
		(unsigned)zfull.outside, (unsigned)zfull.nowhere, (unsigned)zpurgable);
	memset(&zfull, 0, sizeof zfull);

	levelmem.most = levelmem.used;
	levelmem.totextures = levelmem.toheap = 0;
	passingmem.most = passingmem.used;
	passingmem.missed = passingmem.toheap = 0;
}
#endif

static void Command_Memfree_f(void);
#ifdef ZDEBUG
static void Command_Memdump_f(void);
#endif

void Z_Init(void)
{
	UINT32 total, memfree;

	memset(&head, 0x00, sizeof(head));

	head.next = head.prev = &head;

	memfree = I_GetFreeMem(&total)>>20;
	CONS_Printf("System memory: %uMB - Free: %uMB\n", total>>20, memfree);

	// Note: This allocates memory. Watch out.
	COM_AddCommand("memfree", Command_Memfree_f);

#ifdef ZDEBUG
	COM_AddCommand("memdump", Command_Memdump_f);
#endif
}

#ifdef ZDEBUG
void Z_Free2(void *ptr, const char *file, INT32 line)
#else
void Z_Free(void *ptr)
#endif
{
	memblock_t *block;

	if (ptr == NULL)
		return;

#ifdef ZDEBUG2
	CONS_Debug(DBG_MEMORY, "Z_Free %s:%d\n", file, line);
#endif

#ifdef ZDEBUG
	block = Ptr2Memblock2(ptr, "Z_Free", file, line);
#else
	block = Ptr2Memblock(ptr, "Z_Free");
#endif
#ifdef _WII
	if (ZPURGED(block->tag))
		zpurgable--;
#endif

#ifdef ZDEBUG
	// Write every Z_Free call to a debug file.
	CONS_Debug(DBG_MEMORY, "Z_Free at %s:%d\n", file, line);
#endif

#ifdef HAVE_BLUA
	// anything that isn't by lua gets passed to lua just in case.
	if (block->tag != PU_LUA)
		LUA_InvalidateUserdata(ptr);
#endif

	// TODO: if zdebugging, make sure no other block has a user
	// that is about to be freed.

	// Clear the user's mark.
	if (block->user != NULL)
		*block->user = NULL;

	// Free the memory and get rid of the block.
#ifdef _WII
	block->prev->next = block->next;
	block->next->prev = block->prev;
	if (block->real == (void *)(block + 1)) // both in one piece, see Z_MallocAlign
		Z_WiiGiveBack(block, sizeof *block + block->size);
	else
	{
		Z_WiiGiveBack(block->real, block->size + sizeof (size_t));
		Z_WiiGiveBack(block, sizeof *block + sizeof (size_t));
	}
#else
	free(block->real);
	block->prev->next = block->next;
	block->next->prev = block->prev;
	free(block);
#endif
#ifdef VALGRIND_DESTROY_MEMPOOL
	VALGRIND_DESTROY_MEMPOOL(block);
#endif
}

#ifdef _WII
// who asked last, so running out of memory can say what for (see the .map file)
static void *zcaller[2];

unsigned int I_WiiLargestFree(void); // sdl/i_wii.c
#endif

#ifdef _WII
// Is p in the levels' memory or the textures' (and not in the heap)?
static boolean Z_WiiOutsideHeap(const void *p)
{
	if (Z_WiiLevelPart(p) || Z_WiiInPassing(p))
		return true;
#ifdef HWRENDER
	if (GXDrv_LevelHas(p))
		return true;
#endif
	return false;
}

// Memory when malloc has none, NULL when there is none to be had anywhere.
// What is tried, in this order: the heap again, once the cache is purged
// and then once the sounds nothing is playing are gone; heapsize bytes of
// the heap, or outsidesize bytes of the levels' memory or the textures'
// (*outside is true then); the heap and the textures' memory once more,
// after the textures not seen for a while are let go of.
//
// The caller has just found no room in the heap for heapsize bytes.
static void *Z_WiiRoomAnywhere(size_t heapsize, size_t outsidesize, boolean *outside)
{
	static tic_t loosetime = (tic_t)-1;
	void *p = NULL;

	*outside = false;

	zfull.full++;
	if (!zfull.told)
	{
		zfull.told = true;
		I_OutputMsg("Memory: the heap first had no room at level tic %u, for %u bytes (asked for from %p, %p); %u blocks could be purged\n",
			(unsigned)leveltime, (unsigned)heapsize, zcaller[0], zcaller[1], (unsigned)zpurgable);
	}

	// (Not the patch headers of the hardware renderer, they are purgable
	// in name only: nothing would know they were gone, see P_SetupLevel.)
	// The walk stops at the last of them.
	if (zpurgable)
	{
		const precise_t start = I_GetPreciseTime();
		memblock_t *block, *next;

		for (block = head.next; block != &head && zpurgable; block = next)
		{
			next = block->next; // get link before freeing
			if (ZPURGED(block->tag))
				Z_Free((UINT8 *)block->hdr + sizeof *block->hdr);
		}
		zfull.purges++;
		zfull.purgeus += (UINT32)((I_GetPreciseTime() - start)*1000000/I_GetPrecisePrecision());
		p = malloc(heapsize);
	}

	// Sounds that nothing is playing can be loaded again. (Once a tic: a
	// sound stops being heard no faster than that, and the walk is over
	// all of them.)
	if (p == NULL && I_GetTime() != loosetime)
	{
		loosetime = I_GetTime();
		if (I_FreeLooseSfx())
		{
			zfull.loose++;
			p = malloc(heapsize);
		}
	}

	// The heap is not all there is: the levels' memory may have room
	// (what was just purged came out of it), and the textures' makes
	// some. Something that stays is in the way there from then on, but
	// that is better than stopping here.
	if (p == NULL && (p = Z_WiiLevelAlloc(outsidesize)) != NULL)
		*outside = true;
#ifdef HWRENDER
	if (p == NULL && (p = GXDrv_LevelAlloc(outsidesize)) != NULL)
	{
		levelmem.totextures += outsidesize;
		*outside = true;
	}

	// Nor is a texture lost that is not on the screen: the ones that
	// did not fit into the textures' own memory are in the heap.
	if (p == NULL && HWR_DropOldTextures())
	{
		p = malloc(heapsize);
		if (p == NULL && (p = GXDrv_LevelAlloc(outsidesize)) != NULL)
		{
			levelmem.totextures += outsidesize;
			*outside = true;
		}
	}
#endif
	if (*outside)
		zfull.outside++;
	else if (p == NULL)
		zfull.nowhere++;
	return p;
}
#endif

// malloc() that doesn't accept failure.
static void *xm(size_t size)
{
	const size_t padedsize = size+sizeof (size_t);
	void *p = malloc(padedsize);

	if (p == NULL)
	{
		// Oh crumbs: we're out of heap. Try purging the cache and reallocating.
#ifdef _WII
		boolean outside;

		p = Z_WiiRoomAnywhere(padedsize, padedsize, &outside);
		(void)outside; // (Z_Free finds out where a block is by itself)
#else
		Z_FreeTags(PU_PURGELEVEL, INT32_MAX);
		p = malloc(padedsize);
#endif

		if (p == NULL)
		{
#if defined (_NDS) | defined (_PSP) | defined (_WII)
			// Temporary-ish debugging measure
			Command_Memfree_f();
#endif
#ifdef _WII
			// free memory in pieces that are all too small is no use
			CONS_Printf("Largest free block       : %7u KB\n", I_WiiLargestFree()>>10);
			I_Error("Out of memory allocating %s bytes\n(asked for from %p, %p)", sizeu1(size), zcaller[0], zcaller[1]);
#else
			I_Error("Out of memory allocating %s bytes", sizeu1(size));
#endif
		}
	}

	return p;
}

#if defined (_WII) && defined (GEKKO)
// What the libraries allocate (SDL, its mixer, the module player in it),
// through SDL_SetMemoryFunctions and C++'s new (sdl/i_wii.c). They took the
// heap or nothing until the fifty-sixth build, which crashed after four
// online races with 36 addons: the heap had 3.6 MB free in 2568 pieces, the
// module player asked SDL for 357 KB in one for MAP36's music (KMAP36, the
// only tracker music among the game's) and SDL copied into the NULL it got.
// A block that does not fit in the heap now goes where the zone's go
// (Z_WiiRoomAnywhere), with this in front of it: no library ever asks the
// zone where its blocks are.
#define LIBHEAD 16
#define LIBMAGIC 0x4c49424du // "LIBM"

typedef struct
{
	size_t size; // what was asked for
	UINT32 magic;
	UINT32 unused[2];
} libhead_t;

typedef char libhead_fits[(sizeof (libhead_t) == LIBHEAD) ? 1 : -1];

int I_WiiOnMainThread(void); // sdl/i_wii.c
int I_WiiFreeLater(void *p); // (an int there, it has no game headers)
void *I_WiiFreeNow(void);

static struct
{
	size_t outside, most; // bytes of the libraries' outside the heap now, and the most
	UINT32 times, failed, later, lost; // went outside, found nothing, given back later, could not be
} libmem;

static void Z_WiiLibDamaged(void)
{
	I_Error("A library's memory outside the heap has been written over");
}

static size_t Z_WiiLibSize(const void *p)
{
	const libhead_t *head = (const libhead_t *)((const UINT8 *)p - LIBHEAD);

	if (head->magic != LIBMAGIC)
		Z_WiiLibDamaged();
	return head->size;
}

// Gives back a block outside the heap (its head, not what the library has)
static void Z_WiiLibGiveBack(void *block)
{
	libhead_t *head = block;
	const size_t size = head->size;

	if (head->magic != LIBMAGIC)
		Z_WiiLibDamaged();
	head->magic = 0;
	libmem.outside -= size + LIBHEAD;
	Z_WiiGiveBack(block, size + LIBHEAD);
}

// What another thread gave back outside the heap, given back now: the
// memory outside it is not for two threads at once (sdl/wiidl.c has no
// lock, and room in the textures' is made by letting go of textures).
static void Z_WiiLibCatchUp(void)
{
	void *block;

	while ((block = I_WiiFreeNow()) != NULL)
		Z_WiiLibGiveBack(block);
}

// size bytes when the heap had none. Only the main thread goes past the
// heap: the purge and the textures that are let go of are its, and the
// mixing thread must not wait on any of it.
static void *Z_WiiLibRoom(size_t size)
{
	boolean outside;
	UINT8 *p;

	if (!I_WiiOnMainThread() || size > (size_t)-1 - LIBHEAD)
		return NULL;

	Z_WiiLibCatchUp();
	p = Z_WiiRoomAnywhere(size, size + LIBHEAD, &outside);
	if (!p)
	{
		libmem.failed++;
		return NULL;
	}
	if (outside)
	{
		libhead_t *head = (libhead_t *)p;

		head->size = size;
		head->magic = LIBMAGIC;
		head->unused[0] = head->unused[1] = 0;
		libmem.outside += size + LIBHEAD;
		if (libmem.outside > libmem.most)
			libmem.most = libmem.outside;
		libmem.times++;
		p += LIBHEAD;
	}
	return p;
}

void *Z_WiiLibMalloc(size_t size)
{
	void *p;

	if (!size)
		size = 1;
	p = malloc(size);
	return p ? p : Z_WiiLibRoom(size);
}

void *Z_WiiLibCalloc(size_t count, size_t size)
{
	size_t total;
	void *p;

	if (size && count > (size_t)-1 / size)
		return NULL;
	total = count * size;
	p = Z_WiiLibMalloc(total);
	if (p)
		memset(p, 0, total ? total : 1);
	return p;
}

void Z_WiiLibFree(void *p)
{
	if (!p)
		return;
	if (!Z_WiiOutsideHeap(p))
	{
		free(p);
		return;
	}
	(void)Z_WiiLibSize(p); // (checks its head)
	if (!I_WiiOnMainThread())
	{
		if (I_WiiFreeLater((UINT8 *)p - LIBHEAD))
			libmem.later++;
		else
			libmem.lost++; // (stays taken, nothing worse)
		return;
	}
	Z_WiiLibCatchUp();
	Z_WiiLibGiveBack((UINT8 *)p - LIBHEAD);
}

void *Z_WiiLibRealloc(void *p, size_t size)
{
	void *moved;
	size_t had;

	if (!p)
		return Z_WiiLibMalloc(size);
	if (!size)
		size = 1;

	if (!Z_WiiOutsideHeap(p))
	{
		moved = realloc(p, size);
		if (moved)
			return moved;
		had = malloc_usable_size(p);
	}
	else
	{
		had = Z_WiiLibSize(p);
		if (size <= had)
			return p; // (it stays as long as it was)
		moved = malloc(size);
		if (moved)
		{
			M_Memcpy(moved, p, had);
			Z_WiiLibFree(p);
			return moved;
		}
	}

	moved = Z_WiiLibRoom(size);
	if (!moved)
		return NULL; // (p is as it was, as realloc leaves it)
	M_Memcpy(moved, p, min(had, size));
	Z_WiiLibFree(p);
	return moved;
}

/**	\brief	How the libraries' memory outside the heap stands

	\param	outside	bytes of it there now
	\param	most	the most there were at once, since the last call
	\param	times	blocks that went there, since the last call
	\param	failed	asks that found no room anywhere, since the last call
	\param	lost	blocks another thread gave back that could not be, ever
*/
void Z_WiiLibMemory(UINT32 *outside, UINT32 *most, UINT32 *times, UINT32 *failed, UINT32 *lost)
{
	*outside = (UINT32)libmem.outside;
	*most = (UINT32)libmem.most;
	*times = libmem.times;
	*failed = libmem.failed;
	*lost = libmem.lost;
	libmem.most = libmem.outside;
	libmem.times = libmem.failed = 0;
}
#endif

// Z_Malloc
// You can pass Z_Malloc() a NULL user if the tag is less than
// PU_PURGELEVEL.

#ifdef ZDEBUG
void *Z_Malloc2(size_t size, INT32 tag, void *user, INT32 alignbits,
	const char *file, INT32 line)
#else
void *Z_MallocAlign(size_t size, INT32 tag, void *user, INT32 alignbits)
#endif
{
	size_t extrabytes = (1<<alignbits) - (sizeof(size_t)*8 > (UINT32) alignbits); // only subtract 1 if the bit shift did not cause an overflow
	size_t padsize = 0;
	memblock_t *block;
	void *ptr;
	memhdr_t *hdr;
	void *given;
	size_t blocksize = extrabytes + sizeof *hdr + size;
#ifdef _WII
	boolean passingtoheap = false;
#endif

#ifdef _WII
	zcaller[0] = __builtin_return_address(0);
#endif
#ifdef ZDEBUG2
	CONS_Debug(DBG_MEMORY, "Z_Malloc %s:%d\n", file, line);
#endif

#ifdef _WII
	block = NULL;
	if (LEVELTAG(tag) && levelmem.size)
	{
		// Out of the levels' memory, and in one piece: what describes the
		// block, then the block. (Z_Free tells by that these are one.)
		const size_t both = sizeof *block + blocksize;

		if (zpassing && passingpart.heap)
		{
			block = WiiDL_Alloc(passingpart.heap, both);
			if (block)
			{
				passingmem.used += both;
				if (passingmem.used > passingmem.most)
					passingmem.most = passingmem.used;
			}
			else
			{
				passingmem.missed += both;
				// What does not fit there is gone again in a frame or a few,
				// and the heap has room for it far more often than not. The
				// textures' memory below makes room by letting go of textures:
				// on MAP12 in the forty-first build's log 9 MB of this kind
				// found no room here, and 2397 textures (10 MB) were let go
				// of and made again in the race.
				if (I_GetFreeMemQuick() > both + PASSING_HEAPKEEP)
				{
					passingtoheap = true;
					passingmem.toheap += both;
				}
			}
		}
		// (a load leaves room here for later, see LEVELMEM_KEEP)
		if (block == NULL && !passingtoheap && !(levelloading && levelmem.used + both + LEVELMEM_KEEP > levelmem.size))
			block = Z_WiiLevelAlloc(both);
#ifdef HWRENDER
		if (block == NULL && !passingtoheap && (block = GXDrv_LevelAlloc(both)) != NULL)
		{
			levelmem.totextures += both;
			if (levelloading)
				levelloadtextures += both;
		}
#endif
		if (block == NULL && !passingtoheap)
			block = Z_WiiLevelAlloc(both); // (that room rather than the heap)
		if (block == NULL)
			levelmem.toheap += both;
	}

	if (block != NULL)
		ptr = block + 1;
	else
	{
		block = xm(sizeof *block);
		ptr = xm(blocksize);
	}
#else
	block = xm(sizeof *block);
#ifdef HAVE_VALGRIND
	padsize += (1<<sizeof(size_t))*2;
#endif
	ptr = xm(blocksize + padsize*2);
#endif

	// This horrible calculation makes sure that "given" is aligned
	// properly.
	given = (void *)((size_t)((UINT8 *)ptr + extrabytes + sizeof *hdr + padsize/2)
		& ~extrabytes);

	// The mem header lives 'sizeof (memhdr_t)' bytes before given.
	hdr = (memhdr_t *)((UINT8 *)given - sizeof *hdr);

#ifdef VALGRIND_CREATE_MEMPOOL
	VALGRIND_CREATE_MEMPOOL(block, padsize, Z_calloc);
	Z_calloc = false;
#endif
#ifdef VALGRIND_MEMPOOL_ALLOC
	VALGRIND_MEMPOOL_ALLOC(block, hdr, size + sizeof *hdr);
#endif

	block->next = head.next;
	block->prev = &head;
	head.next = block;
	block->next->prev = block;

	block->real = ptr;
	block->hdr = hdr;
	block->tag = tag;
#ifdef _WII
	if (ZPURGED(tag))
		zpurgable++;
#endif
	block->user = NULL;
#ifdef ZDEBUG
	block->ownerline = line;
	block->ownerfile = file;
#endif
	block->size = blocksize;
	block->realsize = size;

	hdr->id = ZONEID;
	hdr->block = block;

#ifdef VALGRIND_MAKE_MEM_NOACCESS
	VALGRIND_MAKE_MEM_NOACCESS(hdr, sizeof *hdr);
#endif

	if (user != NULL)
	{
		block->user = user;
		*(void **)user = given;
	}
	else if (tag >= PU_PURGELEVEL)
		I_Error("Z_Malloc: attempted to allocate purgable block "
			"(size %s) with no user", sizeu1(size));

#ifdef _WII
	zcaller[1] = NULL; // or the next plain Z_Malloc is blamed on an old Z_Calloc
#endif
	return given;
}

#ifdef ZDEBUG
void *Z_Calloc2(size_t size, INT32 tag, void *user, INT32 alignbits, const char *file, INT32 line)
#else
void *Z_CallocAlign(size_t size, INT32 tag, void *user, INT32 alignbits)
#endif
{
#ifdef _WII
	zcaller[1] = __builtin_return_address(0);
#endif
#ifdef VALGRIND_MEMPOOL_ALLOC
	Z_calloc = true;
#endif
#ifdef ZDEBUG
	return memset(Z_Malloc2    (size, tag, user, alignbits, file, line), 0, size);
#else
	return memset(Z_MallocAlign(size, tag, user, alignbits            ), 0, size);
#endif
}

#ifdef ZDEBUG
void *Z_Realloc2(void *ptr, size_t size, INT32 tag, void *user, INT32 alignbits, const char *file, INT32 line)
#else
void *Z_ReallocAlign(void *ptr, size_t size,INT32 tag, void *user,  INT32 alignbits)
#endif
{
	void *rez;
	memblock_t *block;
	size_t copysize;

#ifdef _WII
	zcaller[1] = __builtin_return_address(0);
#endif

#ifdef ZDEBUG2
	CONS_Debug(DBG_MEMORY, "Z_Realloc %s:%d\n", file, line);
#endif

	if (!size)
	{
		Z_Free(ptr);
		return NULL;
	}

	if (!ptr)
	{
#ifdef ZDEBUG
		return Z_Calloc2(size, tag, user, alignbits, file , line);
#else
		return Z_CallocAlign(size, tag, user, alignbits);
#endif
	}

#ifdef ZDEBUG
	block = Ptr2Memblock2(ptr, "Z_Realloc", file, line);
#else
	block = Ptr2Memblock(ptr, "Z_Realloc");
#endif

	if (block == NULL)
		return NULL;

#ifdef ZDEBUG
	// Write every Z_Realloc call to a debug file.
	DEBFILE(va("Z_Realloc at %s:%d\n", file, line));
	rez = Z_Malloc2(size, tag, user, alignbits, file, line);
#else
	rez = Z_MallocAlign(size, tag, user, alignbits);
#endif

	if (size < block->realsize)
		copysize = size;
	else
		copysize = block->realsize;

	M_Memcpy(rez, ptr, copysize);

#ifdef ZDEBUG
	Z_Free2(ptr, file, line);
#else
	Z_Free(ptr);
#endif

	// Need to set the user in case the old block had the same one, in
	// which case the Z_Free will just have NULLed it out.
	if (user)
		*((void**)user) = rez;

	if (size > copysize)
		memset((char*)rez+copysize, 0x00, size-copysize);

	return rez;
}

void Z_FreeTags(INT32 lowtag, INT32 hightag)
{
	memblock_t *block, *next;

	Z_CheckHeap(420);
	for (block = head.next; block != &head; block = next)
	{
		next = block->next; // get link before freeing

		if (block->tag >= lowtag && block->tag <= hightag)
			Z_Free((UINT8 *)block->hdr + sizeof *block->hdr);
	}
}

//
// Z_CheckMemCleanup
//
// TODO: Currently blocks >= PU_PURGELEVEL are freed every
// CLEANUPCOUNT. It might be better to keep track of
// the total size of all purgable memory and free it when the
// size exceeds some value.
//
// This was in Z_Malloc, but was freeing data at
// unsafe times. Now it is only called when it is safe
// to cleanup memory.

#define CLEANUPCOUNT 2000

static INT32 nextcleanup = CLEANUPCOUNT;

void Z_CheckMemCleanup(void)
{
	if (nextcleanup-- == 0)
	{
		nextcleanup = CLEANUPCOUNT;
		Z_FreeTags(PU_PURGELEVEL, INT32_MAX);
	}
}


/** Checks the heap, as well as the memhdr_ts, for any corruption or
  * other problems.
  * \param i Identifies from where in the code Z_CheckHeap was called.
  * \author Graue <graue@oceanbase.org>
  */
void Z_CheckHeap(INT32 i)
{
	memblock_t *block;
	memhdr_t *hdr;
	UINT32 blocknumon = 0;
	void *given;
#ifdef _WII
	size_t purged = 0; // blocks Z_WiiRoomAnywhere would purge
#endif

	for (block = head.next; block != &head; block = block->next)
	{
		blocknumon++;
		hdr = block->hdr;
		given = (UINT8 *)hdr + sizeof *hdr;
#ifdef ZDEBUG2
		CONS_Debug(DBG_MEMORY, "block %u owned by %s:%d\n",
			blocknumon, block->ownerfile, block->ownerline);
#endif
#ifdef VALGRIND_MEMPOOL_EXISTS
		if (!VALGRIND_MEMPOOL_EXISTS(block))
		{
			I_Error("Z_CheckHeap %d: block %u"
#ifdef ZDEBUG
				"(owned by %s:%d)"
#endif
				" should not exist", i, blocknumon
#ifdef ZDEBUG
				, block->ownerfile, block->ownerline
#endif
			        );
		}
#endif
		if (block->user != NULL && *(block->user) != given)
		{
			I_Error("Z_CheckHeap %d: block %u"
#ifdef ZDEBUG
				"(owned by %s:%d)"
#endif
				" doesn't have a proper user", i, blocknumon
#ifdef ZDEBUG
				, block->ownerfile, block->ownerline
#endif
			       );
		}
		if (block->next->prev != block)
		{
			I_Error("Z_CheckHeap %d: block %u"
#ifdef ZDEBUG
				"(owned by %s:%d)"
#endif
				" lacks proper backlink", i, blocknumon
#ifdef ZDEBUG
				, block->ownerfile, block->ownerline
#endif
			       );
		}
		if (block->prev->next != block)
		{
			I_Error("Z_CheckHeap %d: block %u"
#ifdef ZDEBUG
				"(owned by %s:%d)"
#endif
				" lacks proper forward link", i, blocknumon
#ifdef ZDEBUG
				, block->ownerfile, block->ownerline
#endif
			       );
		}
#ifdef VALGRIND_MAKE_MEM_DEFINED
		VALGRIND_MAKE_MEM_DEFINED(hdr, sizeof *hdr);
#endif
		if (hdr->block != block)
		{
			I_Error("Z_CheckHeap %d: block %u"
#ifdef ZDEBUG
				"(owned by %s:%d)"
#endif
				" doesn't have linkback from allocated memory",
				i, blocknumon
#ifdef ZDEBUG
				, block->ownerfile, block->ownerline
#endif
					);
		}
		if (hdr->id != ZONEID)
		{
			I_Error("Z_CheckHeap %d: block %u"
#ifdef ZDEBUG
				"(owned by %s:%d)"
#endif
				" have the wrong ID", i, blocknumon
#ifdef ZDEBUG
				, block->ownerfile, block->ownerline
#endif
					);
		}
#ifdef VALGRIND_MAKE_MEM_NOACCESS
	VALGRIND_MAKE_MEM_NOACCESS(hdr, sizeof *hdr);
#endif
#ifdef _WII
		if (ZPURGED(block->tag))
			purged++;
#endif
	}
#ifdef _WII
	if (purged != zpurgable)
	{
		I_OutputMsg("Memory: %u blocks were counted as could be purged, there are %u (Z_CheckHeap %d)\n",
			(unsigned)zpurgable, (unsigned)purged, i);
		zpurgable = purged;
	}
#endif
}

#ifdef PARANOIA
void Z_ChangeTag2(void *ptr, INT32 tag, const char *file, INT32 line)
#else
void Z_ChangeTag2(void *ptr, INT32 tag)
#endif
{
	memblock_t *block;
	memhdr_t *hdr;

	if (ptr == NULL)
		return;

	hdr = (memhdr_t *)((UINT8 *)ptr - sizeof *hdr);

#ifdef VALGRIND_MAKE_MEM_DEFINED
	VALGRIND_MAKE_MEM_DEFINED(hdr, sizeof *hdr);
#endif

#ifdef VALGRIND_MEMPOOL_EXISTS
	if (!VALGRIND_MEMPOOL_EXISTS(hdr->block))
	{
#ifdef PARANOIA
		I_Error("Z_CT at %s:%d: bad memblock", file, line);
#else
		I_Error("Z_CT: bad memblock");
#endif
	}
#endif
#ifdef PARANOIA
	if (hdr->id != ZONEID) I_Error("Z_CT at %s:%d: wrong id", file, line);
#endif

	block = hdr->block;

#ifdef VALGRIND_MAKE_MEM_NOACCESS
	VALGRIND_MAKE_MEM_NOACCESS(hdr, sizeof *hdr);
#endif

	if (tag >= PU_PURGELEVEL && block->user == NULL)
		I_Error("Internal memory management error: "
			"tried to make block purgable but it has no owner");

#ifdef _WII
	if (ZPURGED(block->tag) && !ZPURGED(tag))
		zpurgable--;
	else if (!ZPURGED(block->tag) && ZPURGED(tag))
		zpurgable++;
#endif
	block->tag = tag;
}

/** Calculates memory usage for a given set of tags.
  * \param lowtag The lowest tag to consider.
  * \param hightag The highest tag to consider.
  * \return Number of bytes currently allocated in the heap for the
  *         given tags.
  * \sa Z_TagUsage
  */
size_t Z_TagsUsage(INT32 lowtag, INT32 hightag)
{
	size_t cnt = 0;
	memblock_t *rover;

	for (rover = head.next; rover != &head; rover = rover->next)
	{
		if (rover->tag < lowtag || rover->tag > hightag)
			continue;
		cnt += rover->size + sizeof *rover;
	}

	return cnt;
}

size_t Z_TagUsage(INT32 tagnum)
{
	return Z_TagsUsage(tagnum, tagnum);
}

void Command_Memfree_f(void)
{
	UINT32 freebytes, totalbytes;

	Z_CheckHeap(-1);
	CONS_Printf("\x82%s", M_GetText("Memory Info\n"));
	CONS_Printf(M_GetText("Total heap used   : %7s KB\n"), sizeu1(Z_TagsUsage(0, INT32_MAX)>>10));
	CONS_Printf(M_GetText("Static            : %7s KB\n"), sizeu1(Z_TagUsage(PU_STATIC)>>10));
	CONS_Printf(M_GetText("Static (sound)    : %7s KB\n"), sizeu1(Z_TagUsage(PU_SOUND)>>10));
	CONS_Printf(M_GetText("Static (music)    : %7s KB\n"), sizeu1(Z_TagUsage(PU_MUSIC)>>10));
	CONS_Printf(M_GetText("Locked cache      : %7s KB\n"), sizeu1(Z_TagUsage(PU_CACHE)>>10));
	CONS_Printf(M_GetText("Level             : %7s KB\n"), sizeu1(Z_TagUsage(PU_LEVEL)>>10));
	CONS_Printf(M_GetText("Special thinker   : %7s KB\n"), sizeu1(Z_TagUsage(PU_LEVSPEC)>>10));
	CONS_Printf(M_GetText("All purgable      : %7s KB\n"),
		sizeu1(Z_TagsUsage(PU_PURGELEVEL, INT32_MAX)>>10));

#ifdef HWRENDER
	if (rendermode != render_soft && rendermode != render_none)
	{
		CONS_Printf(M_GetText("Patch info headers: %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRPATCHINFO)>>10));
		CONS_Printf(M_GetText("Mipmap patches    : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRPATCHCOLMIPMAP)>>10));
		CONS_Printf(M_GetText("HW Texture cache  : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRCACHE)>>10));
		CONS_Printf(M_GetText("Plane polygons    : %7s KB\n"), sizeu1(Z_TagUsage(PU_HWRPLANE)>>10));
	}
#endif

	CONS_Printf("\x82%s", M_GetText("System Memory Info\n"));
	freebytes = I_GetFreeMem(&totalbytes);
	CONS_Printf(M_GetText("    Total physical memory: %7u KB\n"), totalbytes>>10);
	CONS_Printf(M_GetText("Available physical memory: %7u KB\n"), freebytes>>10);
#ifdef _WII
	// (the two above are the heap; what goes with a level is not in it)
	CONS_Printf("Kept apart for levels    : %7u KB\n", (unsigned)(levelmem.size>>10));
	CONS_Printf("Of that in use           : %7u KB\n", (unsigned)(levelmem.used>>10));
#endif
}

#ifdef ZDEBUG
static void Command_Memdump_f(void)
{
	memblock_t *block;
	INT32 mintag = 0, maxtag = INT32_MAX;
	INT32 i;

	if ((i = COM_CheckParm("-min")))
		mintag = atoi(COM_Argv(i + 1));

	if ((i = COM_CheckParm("-max")))
		maxtag = atoi(COM_Argv(i + 1));

	for (block = head.next; block != &head; block = block->next)
		if (block->tag >= mintag && block->tag <= maxtag)
		{
			char *filename = strrchr(block->ownerfile, PATHSEP[0]);
			CONS_Printf("[%3d] %s (%s) bytes @ %s:%d\n", block->tag, sizeu1(block->size), sizeu2(block->realsize), filename ? filename + 1 : block->ownerfile, block->ownerline);
		}
}
#endif

// Creates a copy of a string.
char *Z_StrDup(const char *s)
{
	return strcpy(ZZ_Alloc(strlen(s) + 1), s);
}


#ifdef PARANOIA
void Z_SetUser2(void *ptr, void **newuser, const char *file, INT32 line)
#else
void Z_SetUser2(void *ptr, void **newuser)
#endif
{
	memblock_t *block;
	memhdr_t *hdr;

	if (ptr == NULL)
		return;

	hdr = (memhdr_t *)((UINT8 *)ptr - sizeof *hdr);

#ifdef VALGRIND_MAKE_MEM_DEFINED
	VALGRIND_MAKE_MEM_DEFINED(hdr, sizeof *hdr);
#endif

#ifdef PARANOIA
	if (hdr->id != ZONEID) I_Error("Z_CT at %s:%d: wrong id", file, line);
#endif

	block = hdr->block;

#ifdef VALGRIND_MAKE_MEM_NOACCESS
	VALGRIND_MAKE_MEM_NOACCESS(hdr, sizeof *hdr);
#endif

	if (block->tag >= PU_PURGELEVEL && newuser == NULL)
		I_Error("Internal memory management error: "
			"tried to make block purgable but it has no owner");

	block->user = (void*)newuser;
	*newuser = ptr;
}
