/* g2-arm64: the loader's input files from a game folder (the user's own plaintext dump), made
 * the way the port's scripts/prepare.py, link_modules.py and content_profile.py make them on a
 * PC - for the Android app, which has no Python. */
#ifndef GAME_PREPARE_H
#define GAME_PREPARE_H

#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* <out_dir>/boot-linked.bin (BBPROBE5: <game_dir>/<exe> linked with the game's bundled
 * sce_module/libc.prx and libSceFios2.prx) and <out_dir>/content.bin (BBCONT01, SKU full, from
 * sce_sys/param.sfo). Also writes boot-aot.json: the SHA256 of all immutable boot
 * bytes and the exact main/PRX address ranges for the AOT packer. This sidecar is
 * advisory; the loader independently hashes and validates the loaded image.
 * <out_dir> must exist. 0 on success; otherwise -1 and a message in error. */
int game_prepare(const char *game_dir, const char *exe, const char *out_dir,
                 bool include_web_api, char *error, size_t error_size);

/* A string or number of <game_dir>/sce_sys/param.sfo as text (TITLE, TITLE_ID, APP_VER...):
 * 0 on success, -1 if the file or the key is missing. */
int game_sfo_value(const char *game_dir, const char *key, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif
