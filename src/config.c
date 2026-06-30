// config.c — load a flat `key = value` gb.conf into a Config.
//
// Lines are `key = value`; blank lines and `#` comments are ignored. Button
// values are SDL key names (see SDL_GetKeyFromName, e.g. "X", "Return",
// "Space", "Left"). Unknown keys/values warn but never abort — callers fall
// back to config_defaults().
#include "gb.h"
#include <SDL3/SDL.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void config_defaults(Config *c) {
  c->keymap[BTN_RIGHT] = SDLK_RIGHT;
  c->keymap[BTN_LEFT] = SDLK_LEFT;
  c->keymap[BTN_UP] = SDLK_UP;
  c->keymap[BTN_DOWN] = SDLK_DOWN;
  c->keymap[BTN_A] = SDLK_X;
  c->keymap[BTN_B] = SDLK_Z;
  c->keymap[BTN_SELECT] = SDLK_BACKSPACE;
  c->keymap[BTN_START] = SDLK_RETURN;

  // --split player 1 (left): WASD movement, face/start/select on the left hand,
  // all chosen to avoid the host hotkeys (q/f/r/p/m/Space/Tab/Escape/F5-F7/digits).
  c->keymap_p1[BTN_UP] = SDLK_W;
  c->keymap_p1[BTN_DOWN] = SDLK_S;
  c->keymap_p1[BTN_LEFT] = SDLK_A;
  c->keymap_p1[BTN_RIGHT] = SDLK_D;
  c->keymap_p1[BTN_A] = SDLK_H;
  c->keymap_p1[BTN_B] = SDLK_G;
  c->keymap_p1[BTN_SELECT] = SDLK_T;
  c->keymap_p1[BTN_START] = SDLK_Y;

  // --split player 2 (right): arrow keys + the right hand.
  c->keymap_p2[BTN_UP] = SDLK_UP;
  c->keymap_p2[BTN_DOWN] = SDLK_DOWN;
  c->keymap_p2[BTN_LEFT] = SDLK_LEFT;
  c->keymap_p2[BTN_RIGHT] = SDLK_RIGHT;
  c->keymap_p2[BTN_A] = SDLK_L;
  c->keymap_p2[BTN_B] = SDLK_K;
  c->keymap_p2[BTN_SELECT] = SDLK_RSHIFT;
  c->keymap_p2[BTN_START] = SDLK_RETURN;

  c->quit = SDLK_Q;
  c->fps_key = SDLK_F;
  c->turbo_key = SDLK_TAB;
  c->save_key = SDLK_F5;
  c->load_key = SDLK_F6;
  c->autoload_key = SDLK_F7;
  c->screenshot_key = SDLK_P;
  c->reset_key = SDLK_R;
  c->fullscreen_key = SDLK_ESCAPE;
  c->mute_key = SDLK_M;
  c->pause_key = SDLK_SPACE;
  c->turbo_speed = 4;
  c->scale = 4;
  c->boot_path[0] = '\0';
  c->battery_folder[0] = '\0';
  c->save_folder[0] = '\0';
  c->screenshot_folder[0] = '\0';
}

// Trim leading/trailing whitespace in place; returns a pointer within s.
static char *trim(char *s) {
  while (*s && isspace((unsigned char)*s)) s++;
  char *end = s + strlen(s);
  while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
  return s;
}

// Resolve an SDL key name, warning (and returning SDLK_UNKNOWN) if invalid.
static SDL_Keycode parse_key(const char *val, const char *path, int lineno) {
  SDL_Keycode k = SDL_GetKeyFromName(val);
  if (k == SDLK_UNKNOWN)
    fprintf(stderr, "config: %s:%d: unknown key name '%s'\n", path, lineno, val);
  return k;
}

// Logical-button index for a `<prefix>button_*` config key, or -1 if not one.
// `prefix` is "" for single-player, "p1_"/"p2_" for the split keymaps.
static int button_index(const char *key, const char *prefix) {
  static const char *names[BTN_COUNT] = {
      [BTN_RIGHT] = "button_right",   [BTN_LEFT] = "button_left",   [BTN_UP] = "button_up",
      [BTN_DOWN] = "button_down",     [BTN_A] = "button_a",         [BTN_B] = "button_b",
      [BTN_SELECT] = "button_select", [BTN_START] = "button_start",
  };
  size_t plen = strlen(prefix);
  if (strncmp(key, prefix, plen)) return -1;
  for (int i = 0; i < BTN_COUNT; i++)
    if (!strcmp(key + plen, names[i])) return i;
  return -1;
}

bool config_load(Config *c, const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) return false;

  char line[1024];
  int  lineno = 0;
  while (fgets(line, sizeof line, f)) {
    lineno++;
    char *p = trim(line);
    if (!*p || *p == '#') continue;

    char *eq = strchr(p, '=');
    if (!eq) {
      fprintf(stderr, "config: %s:%d: line has no '='\n", path, lineno);
      continue;
    }
    *eq = '\0';
    char *key = trim(p), *val = trim(eq + 1);

    int b, p1, p2;
    if ((b = button_index(key, "")) >= 0) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->keymap[b] = k;
    } else if ((p1 = button_index(key, "p1_")) >= 0) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->keymap_p1[p1] = k;
    } else if ((p2 = button_index(key, "p2_")) >= 0) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->keymap_p2[p2] = k;
    } else if (!strcmp(key, "quit")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->quit = k;
    } else if (!strcmp(key, "fps")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->fps_key = k;
    } else if (!strcmp(key, "turbo")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->turbo_key = k;
    } else if (!strcmp(key, "save_state")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->save_key = k;
    } else if (!strcmp(key, "load_state")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->load_key = k;
    } else if (!strcmp(key, "load_autosave")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->autoload_key = k;
    } else if (!strcmp(key, "screenshot")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->screenshot_key = k;
    } else if (!strcmp(key, "reset")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->reset_key = k;
    } else if (!strcmp(key, "fullscreen")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->fullscreen_key = k;
    } else if (!strcmp(key, "mute")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->mute_key = k;
    } else if (!strcmp(key, "pause")) {
      SDL_Keycode k = parse_key(val, path, lineno);
      if (k != SDLK_UNKNOWN) c->pause_key = k;
    } else if (!strcmp(key, "turbo_speed")) {
      int s = atoi(val);
      if (s >= 1 && s <= 16)
        c->turbo_speed = s;
      else
        fprintf(stderr, "config: %s:%d: turbo_speed must be 1-16\n", path, lineno);
    } else if (!strcmp(key, "boot")) {
      snprintf(c->boot_path, sizeof c->boot_path, "%s", val);
    } else if (!strcmp(key, "battery_folder")) {
      snprintf(c->battery_folder, sizeof c->battery_folder, "%s", val);
    } else if (!strcmp(key, "save_folder")) {
      snprintf(c->save_folder, sizeof c->save_folder, "%s", val);
    } else if (!strcmp(key, "screenshot_folder")) {
      snprintf(c->screenshot_folder, sizeof c->screenshot_folder, "%s", val);
    } else if (!strcmp(key, "scale")) {
      int s = atoi(val);
      if (s >= 1 && s <= 8)
        c->scale = s;
      else
        fprintf(stderr, "config: %s:%d: scale must be 1-8\n", path, lineno);
    } else {
      fprintf(stderr, "config: %s:%d: unknown key '%s'\n", path, lineno, key);
    }
  }
  fclose(f);
  return true;
}
