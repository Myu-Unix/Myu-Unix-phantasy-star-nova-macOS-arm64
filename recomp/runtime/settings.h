/* Runtime settings: the settings file and the run-time setters the F3 menu (menu.cpp) uses.
 *
 * out/settings.env holds NOVA_* variables, one "NAME=value" per line ("export " and # comments allowed). main() loads it
 * before anything reads the environment; a variable already set in the environment at launch wins over the file. The
 * menu's Save rewrites the lines of the keys it manages and keeps every other line.
 */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define SETTINGS_FILE "out/settings.env"

void settings_load(void);
/* 1 if name was set in the environment at launch (so the file's value was not used, and a saved value will not be either) */
int settings_from_env(const char *name);
/* set or replace name=value for each pair in the file, keeping its other lines; 0 on success */
int settings_save(const char *const *names, const char *const *values, int n);

/* run-time setters and getters (each module keeps its own state) */
void     display_set_fps_target(unsigned fps);      /* hle_display.c: 60 or 30, at once */
unsigned display_fps_target(void);
float    audio_volume(void);                         /* hle_audio.c: 0..1 */
void     audio_set_volume(float v);
int      avplayer_movies_on(void);                   /* hle_avplayer.c: applies to the next movie */
void     avplayer_set_movies(int on);
int      present_overlay_mode(void);                 /* present.c: 0 hidden, 1 compact, 2 detailed (F1) */
void     present_set_overlay(int mode);
int      present_fullscreen(void);
void     present_set_fullscreen(int on);
int      present_shares_device(void);                /* the internal resolution can only change when it does */

#ifdef __cplusplus
}
#endif
