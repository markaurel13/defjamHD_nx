/* Custom songs: converting player music files into EA PathFinder/SCHl game format.
 * Adapted from DefJamFFNY-recomp/src/hooks/song_convert.h. */
#ifndef DEFJAM_SONG_CONVERT_H
#define DEFJAM_SONG_CONVERT_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SONG_CONVERT_VERSION 8

typedef struct {
    char title[48], artist[48], album[48];
} SongTags;

int song_is_music_file(const char *path);
int song_read_tags(const char *path, SongTags *out);

typedef struct {
    uint8_t *mpf, *loading, *overlay;
    size_t mpf_n, loading_n, overlay_n;
    uint8_t header[128];
    size_t header_n;
    uint32_t hash;
    int interactive;
} SongTemplate;

int song_template_load(const char *game_dir, int interactive, SongTemplate *t, char *err, size_t errn);
void song_template_free(SongTemplate *t);

int song_convert(const char *path, const char *out_dir, const SongTemplate *t, int interactive, char *err, size_t errn);

typedef struct {
    uint32_t table;
    int track0, pieces, lanes;
    uint8_t lane[256];
    uint32_t off[4][256], ms[4][256];
} SongPlan;

int song_plan(const uint8_t *mpf, size_t n, const char *pieces_txt, SongPlan *p);
void song_eaxa_frame(const int16_t *x, int n, int32_t *h1, int32_t *h2, uint8_t out[15]);

#ifdef __cplusplus
}
#endif

#endif
