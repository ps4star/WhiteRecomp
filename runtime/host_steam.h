/* host_steam.h - Steam achievements, cloud saves (host_steam.c: Windows and Linux ARM64 through a helper, Linux x86-64 directly) */
#ifndef HOST_STEAM_H
#define HOST_STEAM_H
#include <stddef.h>
/* once: runs tools/steamhelper.exe on the install's sgw.dll (game_dir: the FINAL FANTASY XIII folder) */
void host_steam_start(const char *game_dir);
void host_discord_start(void); /* (host_discord.c: Discord's "Playing FINAL FANTASY XIII") */
/* the game unlocked achievement n (1..35: sgw.dll's numbers) */
void host_steam_unlock(unsigned n);
/* Steam's record of the install (game_dir): steamapps/appmanifest_<app>.acf two folders above it, the one whose
 * "installdir" is the install's folder name -- the regional editions are told apart there (the Asian one need not be
 * app 292120). path: that file; app: its app ID. 1 if found. */
int host_steam_manifest(const char *game_dir, char *path, size_t pn, char *app, size_t an);
/* the install's Steam app ID: its manifest's (above), else its white_data/prog/win/bin/steam_appid.txt, else 292120 */
const char *host_steam_app_id(const char *game_dir);
/* Steam Cloud saves (host_steam.c, its notes): at the start, after host_steam_start and before the game reads its
 * saves: the save folder (save_dir: its host path) and the cloud put in step; then each file the game wrote and closed
 * (host path) -- one of the save folder's goes to the cloud */
void host_steam_cloud_sync(const char *game_dir, const char *save_dir);
void host_steam_file_written(const char *path);
/* the fallback (host_steam.c): the save folder cannot be used -- the game's view of it (hle_kernel32_io.c) is the saves
 * found, read in place (host_save_source: the newest copy of a name, host_save_found: the i-th name), with the folder new
 * saves go into (host_save_write_dir; 0: none) */
int host_saves_fallback(void);
const char *host_save_folder(void);
/* XRC_SAVE_PER_ACCOUNT: the Steam account's own save folder name (steam_<id>; 0: the shared one), its first-time copy */
const char *host_save_account_sub(void);
void host_save_account_seed(const char *base);
unsigned host_steam_account(void);
const char *host_save_write_dir(void);
const char *host_save_source(const char *name);
const char *host_save_found(int i);
#include "xrc_quiet.h" /* (-DXRC_NO_TOOLS: nothing printed) */
#endif
