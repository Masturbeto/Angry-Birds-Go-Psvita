#ifndef ABGO_CONFIG_H
#define ABGO_CONFIG_H

#define DATA_PATH    "ux0:data/abgo"
#define FILES_PATH   DATA_PATH "/files"
#define CACHE_PATH   DATA_PATH "/cache"
#define EXTERN_PATH  DATA_PATH "/external"
#define LOG_PATH     DATA_PATH "/loader.log"

#define GAME_PATH    DATA_PATH "/game"   /* filled by the first-run installer from the player's APK */
#define LIB_PATH     GAME_PATH "/lib/armeabi-v7a"
#define ASSETS_PATH  GAME_PATH "/assets"

#define SCREEN_W 960
#define SCREEN_H 544

/* Load addresses for the Android libraries (same layout the old loader used). */
#define LOAD_ADDR_GNUSTL  0x98000000
#define LOAD_ADDR_SKYNEST 0x99000000
#define LOAD_ADDR_ABK     0x9A000000

/* RAM left outside vitaGL's pool (thread stacks, kernel objects, misc). */
#define VGL_RAM_THRESHOLD (20 * 1024 * 1024)

#endif
