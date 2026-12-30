/* xrc_apkfs.h -- the game's files inside the app's APKs (xrc_apkfs.c: Android, and Linux test builds with -DXRC_APKFS) */
#ifndef XRC_APKFS_H
#define XRC_APKFS_H
/* the game folder when it is in the APKs (a path no real file has) */
#define XRC_APKFS_ROOT "/xrc-apk/game"
/* the link flags the wrappers need (tools/xrc_build.sh; the launcher's options.odin has the same list) */
#define XRC_APKFS_WRAP "-Wl,--wrap=fopen,--wrap=fopen64,--wrap=stat,--wrap=stat64,--wrap=lstat,--wrap=access,--wrap=opendir,--wrap=readdir,--wrap=readdir64,--wrap=closedir"
/* the APKs' stored assets/game/ entries indexed (once): how many files; 0 = none (the game is elsewhere) */
int xrc_apkfs_init(const char *const *apks, int napks);
/* whether the game's files are in the APKs */
int xrc_apkfs_on(void);
/* a file under XRC_APKFS_ROOT: its APK's descriptor (not to be closed), the data's offset in it and its size; 0 if not one */
int xrc_apkfs_find(const char *path, int *fd, long long *off, long long *size);
#endif
