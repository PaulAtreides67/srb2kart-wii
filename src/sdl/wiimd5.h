// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief MD5s of the addons, remembered on the card

#ifndef __WIIMD5__
#define __WIIMD5__

#include <stddef.h>

// The MD5 of a file: 0 with the sum in md5, -1 if the file cannot be read.
// A file is only read through the first time; after that its sum comes from
// md5cache.txt in the game's folder, as long as the file's size and time of
// change are what they were. ms (may be NULL): how long it took, 0 when it
// was remembered.
int I_WiiFileMD5(const char *path, unsigned char md5[16], unsigned *ms);

// A file the game has just written and whose MD5 it worked out on the way
// (a download): remembered as if it had been read through.
void I_WiiFileMD5Known(const char *path, const unsigned char md5[16]);

// One more number the game works out from a whole file, kept on the same
// line as its MD5 and forgotten with it when the file changes. 1 and the
// number in fact when it is known, 0 when not.
int I_WiiFileFact(const char *path, int *fact);
void I_WiiFileFactKnown(const char *path, int fact);

// An MD5 worked out a piece at a time. One at a time.
void I_WiiMD5Begin(void);
void I_WiiMD5Add(const void *data, size_t len);
void I_WiiMD5End(unsigned char md5[16]);

#endif
