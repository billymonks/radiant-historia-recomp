#ifndef PORT_TRANSLATE_H
#define PORT_TRANSLATE_H

/*
 * Translates the game's code from the player's ROM to C (docs/build_from_rom.md). It is
 * tools/recomp in C++, so players do not need Python.
 *
 * The output must be identical to the scripts', so change both together. A release has the SHA-1 of
 * the scripts' output to check against.
 */
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* permille is 0-1000, text says what is being done. Called from the translating thread. */
typedef void (*RhTranslateProgress)(void *user, int permille, const char *text);

/*
 * Translates rom's code into outDir (r9_*.c, r7_*.c, headers, sources.txt), with the function list
 * and hooks in dataDir. cancel: stops when nonzero (may be NULL). cHash: gets the translation's
 * SHA-1 as 40 hex digits and a 0, the same as build_game.py's c_hash. Returns 1, or 0 with the
 * reason in err.
 */
int rh_translate(const char *rom, const char *dataDir, const char *outDir, RhTranslateProgress progress, void *user,
                 volatile int *cancel, char cHash[41], char *err, size_t errSize);

#ifdef __cplusplus
}
#endif

#endif /* PORT_TRANSLATE_H */
