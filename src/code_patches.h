#ifndef CODE_PATCHES_H
#define CODE_PATCHES_H

#include <stddef.h>
#include <stdint.h>

/*
 * In-memory code patches for server.dll bugs that cannot be fixed from the
 * outside (hooks around recv/send only see the symptoms).
 *
 * Every patch is located by a byte pattern inside server.dll's .text section
 * and is applied only when the pattern occurs exactly the expected number of
 * times. Any other count (unknown build, already patched, mismatch) leaves the
 * code untouched. The pure search/build helpers below have no Windows
 * dependencies so they can be unit tested on their own.
 */

typedef struct
{
    const char    *name;        /* log tag, e.g. "RECVFIX" */
    const char    *opt_out_env; /* set to "0" to skip this patch */
    const uint8_t *pattern;     /* bytes that must match */
    size_t         pattern_len;
    size_t         patch_offset; /* where inside the pattern to write */
    const uint8_t *replacement;  /* bytes written at patch_offset */
    size_t         replacement_len;
    size_t         expected_count; /* exact number of matches required */
} code_patch_t;

/* Upper bound on matches any single patch may expect. */
#define CODE_PATCH_MAX_SITES 8

/*
 * Finds every non-overlapping occurrence of `pat` in `hay`. Stores up to
 * `max_offsets` match offsets in `offsets` (may be NULL when max_offsets is 0)
 * and returns the total number of matches, which can exceed max_offsets.
 * Returns 0 for empty or oversized patterns.
 */
size_t cp_find_all(const uint8_t *hay, size_t hay_len, const uint8_t *pat, size_t pat_len,
                   size_t *offsets, size_t max_offsets);

/* TRUE (1) when a patch definition is internally consistent. */
int cp_patch_is_valid(const code_patch_t *patch);

/* The patches applied to server.dll, terminated by an entry with name NULL. */
extern const code_patch_t server_code_patches[];

/* The patches applied to the game executable, terminated likewise. */
extern const code_patch_t game_code_patches[];

#endif // CODE_PATCHES_H
