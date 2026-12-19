// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief Pieces of memory of their own for what must not lie in the heap

#ifndef __WIIPOOL_H__
#define __WIIPOOL_H__

#include <stddef.h>

// what comes out of a pool starts on a multiple of this
#define WIIPOOL_ALIGN 32

// One pool. All zero is a pool that has no memory and hands out nothing.
typedef struct
{
	unsigned char *base;
	size_t size, used; // bytes of it, and bytes of it that are taken
	unsigned char *low; // no block before this one is free
} wiipool_t;

/**	\brief	Takes the memory the pool hands out from then on

	\param	pool	the pool
	\param	base	where it starts
	\param	size	how many bytes of it there are
*/
void WiiPool_InitIn(wiipool_t *pool, void *base, size_t size);

/**	\brief	Room for size bytes

	\return	NULL when the pool has no memory, or no piece of it that long is free
*/
void *WiiPool_AllocIn(wiipool_t *pool, size_t size);

/**	\brief	Gives back what WiiPool_AllocIn returned

	\return	0 when p is not something the pool has handed out, nothing is done then
*/
int WiiPool_FreeIn(wiipool_t *pool, void *p);

/**	\brief	Is p inside the pool's memory?
*/
int WiiPool_HasIn(const wiipool_t *pool, const void *p);

/**	\brief	How many of the pool's bytes the block at p takes, with what lies before it

	\return	0 when p is not something the pool has handed out
*/
size_t WiiPool_TakenBy(const wiipool_t *pool, const void *p);

/**	\brief	The longest piece that WiiPool_AllocIn could still hand out
*/
size_t WiiPool_LargestIn(wiipool_t *pool);

// The same for the pool of the sounds that stay, which was the only one
// there was to begin with.
void WiiPool_Init(void *base, size_t size);
void *WiiPool_Alloc(size_t size);
int WiiPool_Free(void *p);
int WiiPool_Has(const void *p);
size_t WiiPool_Size(void);
size_t WiiPool_Used(void);
size_t WiiPool_Largest(void);

#endif
