/* Songs: restored and player-supplied music (up to 27 custom + Holler).
 * Adapted from DefJamFFNY-recomp/src/hooks/pc_songs.h. */
#ifndef DEFJAM_PC_SONGS_H
#define DEFJAM_PC_SONGS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PC_SONGS_MAX_ROWS 60

/* Initialize songs after xbox_path_init():
 *   game_dir  = extracted disc root (e.g. sdmc:/switch/defjamx/game)
 *   data_root = Switch data root (e.g. sdmc:/switch/defjamx)
 * Scans <data_root>/songs/ for .mp3/.flac/.ogg/.wav (up to 27 custom + Holler),
 * converts new/modified tracks into <data_root>/cache/songs/<id>/,
 * patches assets/djv2.sod chaining onto any prior redirect (language pack),
 * and serves both via g_xbox_game_file_redirect. */
void pc_songs_init(const char *game_dir, const char *data_root);

int pc_songs_count(void);
const char *pc_songs_entity(int i);

int pc_songs_retail_rows(void);
const char *pc_songs_data_root(void);
int pc_songs_rows(void);
const char *pc_songs_entity_for_rank(uint32_t rank);
const char *pc_songs_id_for_rank(uint32_t rank);
const char *pc_songs_label_for_rank(uint32_t rank);

uint32_t pc_songs_name_hash(const char *s);

int pc_songs_sod_add_rows(const uint8_t *in, size_t n, const char *name, const char *const *field_names,
                          int nfields, const char *const *values, int count, uint8_t **out, size_t *out_n,
                          int *added);

#ifdef __cplusplus
}
#endif

#endif
