/* Custom songs played from start to end in every mode (song_cursor.c).
 * Adapted from DefJamFFNY-recomp/src/patches/song_cursor.h. */
#ifndef DEFJAM_SONG_CURSOR_H
#define DEFJAM_SONG_CURSOR_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void song_cursor_register(const char *id, const char *dir, int interactive);
void song_cursor_clear(void);

void song_cursor_map_load(void);
void song_cursor_match_start(void);
void song_cursor_play_node(uint32_t track);

enum { SONG_REQUEST_SKIP = 1, SONG_REQUEST_RESTART = 2 };
void song_cursor_request(int what, const char *from);
void song_cursor_game_tick(void);

int  song_cursor_get_enabled(void);
void song_cursor_set_enabled(int on);

#ifdef __cplusplus
}
#endif

#endif
