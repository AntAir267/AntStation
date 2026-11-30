#pragma once
/* Guest save states (savestate.c): the guest machine's state in a file a NEW build can load, for
   tests that start near the interesting part of a game. Guest-level only: no host pointers, no
   fibers. Each part of the machine registers a chunk; a chunk this build doesn't know is skipped,
   and a part whose chunk is missing stays at its reset state.
   AntStation chat, 2026-11-25.

   File: "ANTSTATE" (8 bytes), u32 format version, u32 chunk count, 32-byte SHA-256 of the game
   program, 16-byte toolkit version (VERSION, zero-padded); then chunks: 8-byte tag (zero-padded),
   u64 length, data. All little-endian (the host's). */
#include <stdint.h>
#include <stddef.h>

#define SS_FORMAT 1

typedef void (*ss_fn)(void);
/* At start-up, once per part: tag up to 8 characters, unique. save_fn writes the part with
   ss_put; load_fn reads it back with ss_get in the same order. */
void ss_register(const char *tag, ss_fn save_fn, ss_fn load_fn);

/* Inside a save_fn / load_fn. ss_get returns 0 if the chunk had fewer bytes left than asked (the
   rest of the buffer is left as it was), so a part can grow its chunk in a later version and still
   read an older one: read the old fields first, then the new ones only if ss_get says they're
   there. */
void ss_put(const void *p, size_t n);
int  ss_get(void *p, size_t n);
/* Format version of the file being loaded (inside a load_fn), for parts that change layout. */
uint32_t ss_file_format(void);

/* The game program's SHA-256, set once by the loader (before any save/load); a state from another
   program is refused. */
void ss_set_program_hash(const uint8_t sha256[32]);

/* Write every registered part to path. 0 on success. Call only at a safe point (the runtime
   decides: every guest thread parked where it can resume). */
int ss_save(const char *path);
/* Read path into the registered parts. 0 on success; -1 file, -2 not a state, -3 other program,
   -4 newer format than this build. */
int ss_load(const char *path);
