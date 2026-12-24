/* Custom songs: finding the player's music files and keeping library state.
 * Adapted from DefJamFFNY-recomp/src/hooks/song_library.h. */
#ifndef DEFJAM_SONG_LIBRARY_H
#define DEFJAM_SONG_LIBRARY_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SONG_LIBRARY_MAX  64
#define SONG_LIBRARY_PATH 1024

typedef struct {
    char id[16];
    char path[SONG_LIBRARY_PATH];
    int on;
    int interactive;
} SongEntry;

void song_library_id(const char *path, char *out, size_t size);
void song_library_folder(const char *data_root, char *out, size_t size);
int song_library_scan(const char *data_root, SongEntry *out, int max);
int song_library_save(const char *data_root, const SongEntry *e, int n);

#ifdef __cplusplus
}
#endif

#endif
