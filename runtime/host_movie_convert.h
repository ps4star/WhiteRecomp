/* host_movie_convert.h - the streams of a movie file and their MP4s' names (host_movie_convert.c) */
#ifndef HOST_MOVIE_CONVERT_H
#define HOST_MOVIE_CONVERT_H

/* A .wmp holds one Bink 2 stream or several (z016_us: 8), one after the other: the first at 16, each next one at the
 * previous one's offset + its size (its header +4) + 8. The game opens the .wmp and seeks to the stream it plays.
 * Their MP4s (tools/bink2mp4, launcher/movies.odin: the same names): the one at 16 <name>.mp4, one at offset N
 * <name>_N.mp4. A .wmp the launcher discarded (cut to its first 4 KB) keeps its streams' headers in <name>.wmp.heads,
 * a line each: "offset frames width height rate rate_div". */
typedef struct { unsigned long long off; unsigned frames, w, h, num, den; } HostMovieStream;
/* the streams of wmp (from the .wmp, else its .heads, else -- no .wmp -- its MP4s): their number, at most max */
int host_movie_streams(const char *wmp, HostMovieStream *s, int max);
/* the MP4 of wmp's stream at off */
void host_movie_stream_mp4(const char *wmp, unsigned long long off, char *out, unsigned long n);
/* the offsets of the streams of wmp that have an MP4 beside it (from their names), in order: their number, at most max */
int host_movie_mp4s(const char *wmp, unsigned long long *off, int max);
#include "xrc_quiet.h" /* (-DXRC_NO_TOOLS: nothing printed) */
#endif
