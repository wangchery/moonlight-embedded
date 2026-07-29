/*
 * Pipe video backend for Moonlight Embedded.
 *
 * Writes the decoded (depacketized, decrypted, FEC-recovered) Annex-B
 * elementary stream straight to a sink, without any local decode or display.
 * Intended for a headless relay: feed the raw H.264/HEVC/AV1 bytes to ffmpeg
 * for remux/restream.
 *
 * Sink selection (env var ML_SINK):
 *   - unset       -> stdout (fd 1)
 *   - a path      -> fopen(path, "wb"); works for regular files and FIFOs
 * Log output from the rest of moonlight goes to stdout too, so when writing
 * the stream to stdout you must run with -debug OFF and redirect logs; the
 * recommended usage is ML_SINK=<fifo-or-file>.
 *
 * Periodic keyframes (env var ML_IDR_SEC, default 1):
 *   Sunshine uses an infinite GOP (one IDR at stream start), which prevents
 *   HLS segmentation and mid-stream client join with a plain -c copy remux.
 *   We periodically return DR_NEED_IDR (~every ML_IDR_SEC seconds) to ask the
 *   host for a fresh keyframe, giving the downstream a keyframe-aligned stream
 *   without any transcode. Set ML_IDR_SEC=0 to disable.
 */

#include "video.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>

static FILE* pipe_out = NULL;
static bool pipe_own = false;
static int idr_interval = 1;      // seconds between forced keyframes; 0 = disabled
static time_t last_idr = 0;

static int pipe_setup(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags) {
  // Writing to a FIFO whose reader has gone away would raise SIGPIPE and kill
  // the process; ignore it and handle the short write instead.
  signal(SIGPIPE, SIG_IGN);
  const char* idr_env = getenv("ML_IDR_SEC");
  if (idr_env != NULL && idr_env[0] != '\0')
    idr_interval = atoi(idr_env);
  last_idr = 0;
  const char* path = getenv("ML_SINK");
  if (path == NULL || path[0] == '\0') {
    pipe_out = stdout;
    pipe_own = false;
  } else {
    pipe_out = fopen(path, "wb");
    if (pipe_out == NULL) {
      fprintf(stderr, "pipe: cannot open sink '%s'\n", path);
      return -1;
    }
    pipe_own = true;
  }
  fprintf(stderr, "pipe: sink ready (%s), format=0x%x %dx%d@%d\n",
          pipe_own ? getenv("ML_SINK") : "stdout", videoFormat, width, height, redrawRate);
  return 0;
}

static void pipe_cleanup(void) {
  if (pipe_out != NULL) {
    fflush(pipe_out);
    if (pipe_own)
      fclose(pipe_out);
    pipe_out = NULL;
  }
}

static int pipe_submit_decode_unit(PDECODE_UNIT decodeUnit) {
  if (pipe_out == NULL)
    return DR_OK;

  PLENTRY entry = decodeUnit->bufferList;
  while (entry != NULL) {
    if (fwrite(entry->data, 1, entry->length, pipe_out) != (size_t) entry->length) {
      fprintf(stderr, "pipe: short write, sink closed?\n");
      return DR_OK;
    }
    entry = entry->next;
  }
  fflush(pipe_out);

  // Periodically ask the host for a fresh keyframe so the downstream stays
  // keyframe-aligned despite Sunshine's infinite GOP. The frame just written
  // is still valid; DR_NEED_IDR only requests that an IDR follow soon.
  if (idr_interval > 0) {
    time_t now = time(NULL);
    if (last_idr == 0) {
      last_idr = now;
    } else if (now - last_idr >= idr_interval) {
      last_idr = now;
      return DR_NEED_IDR;
    }
  }
  return DR_OK;
}

DECODER_RENDERER_CALLBACKS decoder_callbacks_pipe = {
  .setup = pipe_setup,
  .cleanup = pipe_cleanup,
  .submitDecodeUnit = pipe_submit_decode_unit,
  .capabilities = CAPABILITY_DIRECT_SUBMIT,
};
