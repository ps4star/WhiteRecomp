/* ovr_game_chapters.h (Airship chapter visits, ovr_game.c): the chapters' starts: the start zone, Party work 2 (the zone
 * come from), the scenario flag to put in (0: the progress data's own), a story point's start label.
 * NOT HERE: each start's progress (as_cd, as_cr: 46,939 bytes of the game's progress block). It was read from saves of the
 * game, so it is not part of the public sources: without it (AS_NO_VISITS) a chapter picked in the Airship's list says so
 * and nothing else happens; its other destinations work. */
#define AS_NO_VISITS 1
enum { AS_CH_1, AS_CH_2, AS_CH_3, AS_CH_4, AS_CH_5, AS_CH_6, AS_CH_7, AS_CH_8, AS_CH_9, AS_CH_10, AS_CH_12, AS_CH_12B, AS_CH_12C, AS_NCH };
static const unsigned char as_cd[1] = {0};
static const struct { unsigned short off, len; unsigned dat; } as_cr[1] = {{0, 0, 0}};
static const struct { unsigned char zone, from; unsigned short scen; const char *label; unsigned short r0, nr; } as_ch[AS_NCH] = {
	{16, 0, 0, 0, 0, 14}, /* AS_CH_1: Chapter 1: new game (save 02, early chapter 1, with the progress cleared): the Hanging Edge (its save's scenario flag 0) */
	{17, 16, 0, 0, 14, 28}, /* AS_CH_2: Chapter 2: the Pulse Vestige (save 14, chapter 1 end) (its save's scenario flag 1100) */
	{2, 17, 0, 0, 42, 40}, /* AS_CH_3: Chapter 3: Lake Bresha (save 16, chapter 2 end) (its save's scenario flag 2100) */
	{4, 2, 0, 0, 82, 46}, /* AS_CH_4: Chapter 4: the Vile Peaks (save 18, chapter 3 end) (its save's scenario flag 3100) */
	{15, 4, 0, 0, 128, 60}, /* AS_CH_5: Chapter 5: the Gapra Whitewood (save 20, chapter 4 end) (its save's scenario flag 4100) */
	{10, 15, 0, 0, 188, 72}, /* AS_CH_6: Chapter 6: the Sunleth Waterscape (save 22, chapter 5 end) (its save's scenario flag 5100) */
	{8, 10, 0, 0, 260, 74}, /* AS_CH_7: Chapter 7: Palumpolum (save 24, chapter 6 end) (its save's scenario flag 6600) */
	{6, 8, 8499, 0, 334, 89}, /* AS_CH_8: Chapter 8: Nautilus (save 26, chapter 7 end) (its save's scenario flag 8500) */
	{3, 6, 9099, 0, 423, 102}, /* AS_CH_9: Chapter 9: the Palamecia (save 28, chapter 8 end) (its save's scenario flag 9100) */
	{18, 3, 0, 0, 525, 118}, /* AS_CH_10: Chapter 10: the Fifth Ark (save 30, chapter 9 end) (its save's scenario flag 10100) */
	{19, 27, 0, 0, 643, 206}, /* AS_CH_12: Chapter 12: Eden from its start (save 38, chapter 11 end) (its save's scenario flag 20000) */
	{19, 27, 20650, "zm110End_02", 849, 206}, /* AS_CH_12B: Chapter 12 "Eden Under Siege": after the Behemoth fight (debug start 110End) (its save's scenario flag 20000) */
	{19, 27, 21050, "zm220_02", 1055, 206}, /* AS_CH_12C: Chapter 12 "A Common Goal": the Central Tower (debug start 220) (its save's scenario flag 20000) */
};
