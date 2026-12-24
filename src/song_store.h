/* Songs in the profile's jukebox and music playlist (song_store.c).
 * Adapted from DefJamFFNY-recomp/src/patches/song_store.h. */
#ifndef DEFJAM_SONG_STORE_H
#define DEFJAM_SONG_STORE_H

#include <stdint.h>

void song_store_before_build(uint32_t store);
void song_store_after_build(void);

void song_store_before_load(uint32_t manager);
void song_store_after_load(uint32_t manager);

void song_store_on_funccall(const char *text);

void song_store_build_playlist(void (*builder)(void), int shuffled);
void song_store_set_playlist(void (*set)(void));
void song_store_playlist_built(void);

void song_jukebox_build(void (*original)(void));
void song_jukebox_enable(void (*original)(void));
void song_jukebox_play(void (*original)(void));
int song_store_active(void);

void song_store_test_only(void);

void song_info_add(void);
void song_info_find(void);
void song_info_before_random(void);

#endif
