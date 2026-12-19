// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief A second heap in a piece of memory of its own

#ifndef __WIIDL_H__
#define __WIIDL_H__

#include <stddef.h>

/**	\brief	Makes a heap out of size bytes at base

	\return	what the other functions take as the heap, NULL when that is too little memory

	The heap never grows past what it was given. Nothing here is safe to
	call from two threads at a time.
*/
void *WiiDL_Create(void *base, size_t size);

/**	\brief	Room for size bytes, on a multiple of 8

	\return	NULL when the heap has no piece that long
*/
void *WiiDL_Alloc(void *heap, size_t size);

/**	\brief	Room for size bytes, on a multiple of align (a power of two)

	\return	NULL when the heap has no piece that long
*/
void *WiiDL_AllocAligned(void *heap, size_t align, size_t size);

/**	\brief	Gives back what WiiDL_Alloc or WiiDL_AllocAligned returned from this heap
*/
void WiiDL_Free(void *heap, void *p);

/**	\brief	How many bytes of its heap the block at p takes, with what the heap keeps before it

	p has to be a block that one of the heaps handed out and has not got back.
*/
size_t WiiDL_Taken(const void *p);

/**	\brief	Who to tell when a heap finds its own bookkeeping overwritten

	It is called in place of abort(), and should not return.
*/
void WiiDL_OnDamage(void (*tell)(void));

#endif
