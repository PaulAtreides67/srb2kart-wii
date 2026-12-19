// SONIC ROBO BLAST 2 KART
//-----------------------------------------------------------------------------
// This program is free software distributed under the
// terms of the GNU General Public License, version 2.
// See the 'LICENSE' file for more details.
//-----------------------------------------------------------------------------
/// \file
/// \brief One HTTPS GET, for asking the master server on the Wii, and
///        downloads of a server's addons

#ifndef __I_WIIHTTP__
#define __I_WIIHTTP__

#include <stddef.h>

// GET https://host<path> (port 443). Returns the HTTP status code (200, 404, ...) or a negative number when there was no
// HTTP answer at all. The body (headers stripped) goes to out, always NUL-terminated, cut at outsize-1; *outlen (may be NULL)
// gets the number of body bytes stored. err (may be NULL) gets a short English reason on failure, e.g. "could not resolve host",
// "connect failed (-113)", "TLS failed: BearSSL error 62", "timed out".
// Gives up when the whole request has taken more than timeoutsecs seconds.
//
// The game stands still until this returns. Not reentrant: one call at a time, from one thread.
// On the Wii the network has to be up already (I_WiiNetStart).
int I_WiiHttpsGet(const char *host, const char *path, char *out, size_t outsize, size_t *outlen,
                  unsigned timeoutsecs, char *err, size_t errsize);

// Where a download's body goes, as it comes: 0 to go on, anything else stops it.
typedef int (*I_WiiHttpSink)(void *ctx, const void *data, size_t len);

// A download, done a slice at a time so the game can draw between slices.
// The URL is http://, https:// or without a scheme (taken for http://), and
// redirects are followed. Over HTTPS the certificate is not checked: what is
// downloaded has to be checked by what it is (the game: against an MD5).
// Only the body of the final 200 answer goes to sink. err (may be NULL) gets
// the reason when it fails and has to stay there until I_WiiHttpEnd.
// Shares its memory with I_WiiHttpsGet: one or the other at a time.
//   I_WiiHttpBegin: 0, or -1 if the URL is not one this can fetch
//   I_WiiHttpStep: works for about budgetms (finding the host and connecting
//     take as long as they take), then 0 still going, 1 done, -1 failed
//   I_WiiHttpProgress: body bytes so far and what the server said it would
//     be (-1 if it did not say)
//   I_WiiHttpWhere: the host it is fetching from now (after redirects)
//   I_WiiHttpEnd: closes what is open, also in the middle
int I_WiiHttpBegin(const char *url, I_WiiHttpSink sink, void *sinkctx, char *err, size_t errsize);
int I_WiiHttpStep(unsigned budgetms);
void I_WiiHttpProgress(long long *got, long long *length);
const char *I_WiiHttpWhere(int *tls);
void I_WiiHttpEnd(void);

#endif
