/* Speech subtitles for in-game voices (fighter intros/extros, career player
 * voices, shops, taunts, tutorial, front-end, voicemail).
 * Adapted from DefJamFFNY-recomp/src/hooks/pc_speech_subs.h. */

#ifndef DEFJAM_PC_SPEECH_SUBS_H
#define DEFJAM_PC_SPEECH_SUBS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void pc_speech_subs_load(const char *mod_dir);
int pc_speech_subs_enabled(void);
int pc_speech_subs_get_enabled(void);
void pc_speech_subs_set_enabled(int on);
int pc_speech_subs_current(char *out, size_t cap);

void xbox_speech_notify_open(const char *xbox_path, void *handle);
void xbox_speech_notify_close(void *handle);
void xbox_speech_notify_read(void *handle, uint64_t offset, const void *buf, uint32_t len);
void xbox_speech_notify_path(const char *xbox_path);

void pc_speech_subs_clear_match(void);
void pc_speech_subs_reset(void);
void pc_speech_subs_register_intro(const char *key);
void pc_speech_subs_register_extro(const char *key);
void pc_speech_subs_play_intro(uint32_t fighter_idx);
void pc_speech_subs_play_extro(uint32_t fighter_idx);
void pc_speech_subs_trigger_direct(const char *clip_key);

#ifdef __cplusplus
}
#endif

#endif
