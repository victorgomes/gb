// camera_sdl.c — portable webcam source for the Game Boy Camera (SDL3).
//
// Implements the platform hook `plat_camera_capture()`: the sensor pipeline in
// camera.c pulls one grayscale frame per shot through here. SDL3's camera API is
// cross-platform (macOS/Linux/Windows), so this single backend replaces the old
// macOS-only AVFoundation file (camera_macos.m).
//
// The contract is "lazy init, never block": if there is no device, the OS hasn't
// granted permission yet, or no frame has arrived, we return false and camera.c
// falls back to its synthetic pattern. Permission on SDL3 is asynchronous — the
// first shots return false (PENDING) and a later shot succeeds once the user
// approves — so a capture-less or denied box just keeps showing the synthetic
// scene. The open camera is a process-lifetime singleton.
#include "gb.h"
#include <SDL3/SDL.h>

static SDL_Camera *g_cam;
static bool        g_tried;

bool plat_camera_capture(uint8_t *gray, int width, int height) {
  if (!g_tried) {
    g_tried = true;
    if (SDL_InitSubSystem(SDL_INIT_CAMERA)) {
      int           n = 0;
      SDL_CameraID *ids = SDL_GetCameras(&n);
      if (ids && n > 0) g_cam = SDL_OpenCamera(ids[0], NULL); // NULL = device's native format
      SDL_free(ids);
    }
  }
  if (!g_cam) return false;

  // PENDING resolves on a later shot; DENIED never does. Either way, don't wait.
  if (SDL_GetCameraPermissionState(g_cam) != SDL_CAMERA_PERMISSION_STATE_APPROVED) return false;

  SDL_Surface *frame = SDL_AcquireCameraFrame(g_cam, NULL);
  if (!frame) return false; // none ready yet this shot

  // The acquired format is driver-chosen (often YUV/NV12), so normalize to a
  // known byte layout. Release the acquired frame straight back to the camera's
  // ring — only the converted surface is ours to destroy.
  SDL_Surface *rgb = SDL_ConvertSurface(frame, SDL_PIXELFORMAT_ARGB8888);
  SDL_ReleaseCameraFrame(g_cam, frame);
  if (!rgb) return false;

  // Center-crop the frame to the target aspect ratio, then box-sample to WxH.
  int sw = rgb->w, sh = rgb->h;
  int cw = sw, ch = sh;
  if (sw * height > sh * width)
    cw = sh * width / height; // source is wider: trim the sides
  else
    ch = sw * height / width; // source is taller: trim top/bottom
  int ox = (sw - cw) / 2, oy = (sh - ch) / 2;
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++) {
      int      sx = ox + x * cw / width, sy = oy + y * ch / height;
      // ARGB8888 on little-endian is byte order B,G,R,A; index rows by pitch
      // because ConvertSurface may pad each row past width*4.
      uint8_t *p = (uint8_t *)rgb->pixels + (size_t)sy * rgb->pitch + (size_t)sx * 4;
      int      luma = (p[2] * 77 + p[1] * 150 + p[0] * 29) >> 8; // Rec.601 from R,G,B
      gray[y * width + x] = (uint8_t)luma;
    }

  SDL_DestroySurface(rgb);
  return true;
}
