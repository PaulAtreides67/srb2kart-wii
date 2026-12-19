// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief MD5s of the addons, remembered on the card
///
///        A net game knows its files by MD5: the server lists each file it
///        has loaded with its sum, and a client that has a file of that name
///        with another sum must not use it (another version: the game would
///        go out of step with the server). The Wii build had no MD5s at all
///        (NOMD5: hashing the 600 MB of data files off the card cost a
///        minute at every start), so the sums it compared were nothing, and
///        a second join in the same session was turned away ("wrong addons
///        loaded") however right the files were.
///
///        The data files still go unhashed: no server lists them. An addon
///        is hashed, once: md5cache.txt in the game's folder keeps its sum
///        with its size and time of change, and a download is hashed as it
///        comes in and never read again for it. The hashing is BearSSL's
///        MD5, which the console has anyway for the HTTPS.
///
///        The same line keeps one more thing the game works out from a whole
///        file (a "fact", a number): for a .pk3 it reads the local header of
///        every lump, one seek forwards and one back each, to find whether
///        the file is only music and sounds, and a big .pk3 on the card takes
///        seconds over that at every join.
///
///        Nothing in here knows about the game.

#ifdef GEKKO // the console (the native bench builds the game with _WII)
#define MD5_WII
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <sys/stat.h>

#ifdef MD5_WII
#include <gccore.h>
#include <ogc/lwp_watchdog.h>
#endif

#include <bearssl.h>

#include "wiimd5.h"

#define CACHE_FILE "md5cache.txt"
#define READ_SIZE (64*1024)

void I_WiiAlive(const char *stage); // sdl/i_wii.c: no frames while a big file is hashed

typedef struct
{
	char *path;
	long long size;
	long long mtime;
	int hasmd5, hasfact;
	unsigned char md5[16];
	int fact;
} known_t;

static known_t *known;
static size_t numknown, maxknown;
static int loaded;

static unsigned Md5_Ms(void)
{
#ifdef MD5_WII
	return (unsigned)ticks_to_millisecs(gettime());
#else
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned)(ts.tv_sec*1000 + ts.tv_nsec/1000000);
#endif
}

// "./DOWNLOAD/x.pk3" and "DOWNLOAD/x.pk3" are the same file
static const char *Md5_Path(const char *path)
{
	while (path[0] == '.' && path[1] == '/')
		path += 2;
	return path;
}

static known_t *Md5_Find(const char *path)
{
	size_t i;

	for (i = 0; i < numknown; i++)
	{
		if (!strcasecmp(known[i].path, path))
			return &known[i];
	}
	return NULL;
}

// The entry for the file as it is now (what was known of it before it
// changed is forgotten), in memory only. NULL if there is no memory for it.
static known_t *Md5_Entry(const char *path, long long size, long long mtime)
{
	known_t *k = Md5_Find(path);

	if (!k)
	{
		char *copy;

		if (numknown == maxknown)
		{
			const size_t more = maxknown ? maxknown*2 : 64;
			known_t *bigger = realloc(known, more * sizeof (*known));

			if (!bigger)
				return NULL;
			known = bigger;
			maxknown = more;
		}
		copy = malloc(strlen(path) + 1);
		if (!copy)
			return NULL;
		strcpy(copy, path);
		k = &known[numknown++];
		memset(k, 0, sizeof (*k));
		k->path = copy;
	}
	else if (k->size != size || k->mtime != mtime)
		k->hasmd5 = k->hasfact = 0;

	k->size = size;
	k->mtime = mtime;
	return k;
}

static int Md5_Hex(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

// "md5 size mtime fact path", with "-" for an MD5 or a fact not known
static void Md5_Line(FILE *f, const known_t *k)
{
	int i;

	if (k->hasmd5)
	{
		for (i = 0; i < 16; i++)
			fprintf(f, "%02x", k->md5[i]);
	}
	else
		fputc('-', f);
	fprintf(f, " %lld %lld ", k->size, k->mtime);
	if (k->hasfact)
		fprintf(f, "%d", k->fact);
	else
		fputc('-', f);
	fprintf(f, " %s\n", k->path);
}

// What the card remembers. A file named again further down counts as it is
// there; when the old lines are most of the file, it is written anew.
static void Md5_Load(void)
{
	char line[1200];
	size_t lines = 0;
	FILE *f;

	loaded = 1;
	f = fopen(CACHE_FILE, "rt");
	if (!f)
		return;

	while (fgets(line, sizeof (line), f))
	{
		unsigned char md5[16];
		long long size, mtime;
		long fact = 0;
		int hasmd5 = 0, hasfact = 0;
		char *p = line, *end;
		known_t *k;
		int i;

		if (p[0] == '-' && p[1] == ' ')
			p += 2;
		else
		{
			for (i = 0; i < 16; i++)
			{
				const int hi = Md5_Hex(p[i*2]), lo = (hi < 0) ? -1 : Md5_Hex(p[i*2 + 1]);

				if (lo < 0)
					break;
				md5[i] = (unsigned char)(hi*16 + lo);
			}
			if (i < 16 || p[32] != ' ')
				continue;
			hasmd5 = 1;
			p += 33;
		}

		size = strtoll(p, &end, 10);
		if (end == p || *end != ' ')
			continue;
		p = end + 1;
		mtime = strtoll(p, &end, 10);
		if (end == p || *end != ' ')
			continue;
		p = end + 1;
		if (p[0] == '-' && p[1] == ' ')
			p += 2;
		else
		{
			fact = strtol(p, &end, 10);
			if (end == p || *end != ' ')
				continue;
			hasfact = 1;
			p = end + 1;
		}

		end = p + strlen(p);
		while (end > p && (end[-1] == '\n' || end[-1] == '\r'))
			*--end = '\0';
		if (!*p)
			continue;

		k = Md5_Entry(p, size, mtime);
		if (!k)
			continue;
		if (hasmd5)
		{
			memcpy(k->md5, md5, 16);
			k->hasmd5 = 1;
		}
		if (hasfact)
		{
			k->fact = (int)fact;
			k->hasfact = 1;
		}
		lines++;
	}
	fclose(f);

	if (lines > 32 && lines > numknown*2)
	{
		f = fopen(CACHE_FILE, "wt");
		if (f)
		{
			size_t i;

			for (i = 0; i < numknown; i++)
				Md5_Line(f, &known[i]);
			fclose(f);
		}
	}
}

static void Md5_Save(const known_t *k)
{
	FILE *f = fopen(CACHE_FILE, "at");

	if (f)
	{
		Md5_Line(f, k);
		fclose(f);
	}
}

// the entry for a file on the card as it is now, NULL if it is not there
static known_t *Md5_Now(const char *path)
{
	struct stat st;

	if (!loaded)
		Md5_Load();
	if (stat(path, &st) != 0)
		return NULL;
	return Md5_Entry(Md5_Path(path), (long long)st.st_size, (long long)st.st_mtime);
}

int I_WiiFileMD5(const char *path, unsigned char md5[16], unsigned *ms)
{
	const unsigned began = Md5_Ms();
	known_t *k;
	br_md5_context ctx;
	unsigned char *buf;
	FILE *f;
	size_t n;
	int failed;

	if (ms)
		*ms = 0;

	k = Md5_Now(path);
	if (k && k->hasmd5)
	{
		memcpy(md5, k->md5, 16);
		return 0;
	}

	f = fopen(path, "rb");
	if (!f)
		return -1;
	buf = malloc(READ_SIZE);
	if (!buf)
	{
		fclose(f);
		return -1;
	}

	br_md5_init(&ctx);
	while ((n = fread(buf, 1, READ_SIZE, f)) > 0)
	{
		br_md5_update(&ctx, buf, n);
		I_WiiAlive(NULL);
	}
	failed = ferror(f);
	fclose(f);
	free(buf);
	if (failed)
		return -1;

	br_md5_out(&ctx, md5);
	if (ms)
		*ms = Md5_Ms() - began;
	if (k)
	{
		memcpy(k->md5, md5, 16);
		k->hasmd5 = 1;
		Md5_Save(k);
	}
	return 0;
}

void I_WiiFileMD5Known(const char *path, const unsigned char md5[16])
{
	known_t *k = Md5_Now(path);

	if (k)
	{
		memcpy(k->md5, md5, 16);
		k->hasmd5 = 1;
		Md5_Save(k);
	}
}

int I_WiiFileFact(const char *path, int *fact)
{
	known_t *k = Md5_Now(path);

	if (!k || !k->hasfact)
		return 0;
	*fact = k->fact;
	return 1;
}

void I_WiiFileFactKnown(const char *path, int fact)
{
	known_t *k = Md5_Now(path);

	if (k)
	{
		k->fact = fact;
		k->hasfact = 1;
		Md5_Save(k);
	}
}

static br_md5_context running;

void I_WiiMD5Begin(void)
{
	br_md5_init(&running);
}

void I_WiiMD5Add(const void *data, size_t len)
{
	br_md5_update(&running, data, len);
}

void I_WiiMD5End(unsigned char md5[16])
{
	br_md5_out(&running, md5);
}
