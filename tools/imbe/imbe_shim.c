/*
 * imbe_shim.c - a small C interface around mbelib's IMBE 7200x4400 decoder for tools/p25voice.py (ctypes).
 *
 * mbelib (tools/imbe/mbelib/, ISC licence, see mbelib/COPYRIGHT) keeps its decoder state in three
 * mbe_parms structures that the caller owns; this file hides them behind an opaque handle so that Python
 * does not need to know the structure layout.
 *
 * The 88 information bits are passed in mbelib's own order (mbe_eccImbe7200x4400Data): u0..u3 (12 bits
 * each), u4..u6 (11 bits each), u7 (7 bits), most significant bit first, one char (0/1) per bit.
 */
#include <stdlib.h>
#include <string.h>
#include "mbelib/mbelib.h"

typedef struct {
  mbe_parms cur, prev, prev_enhanced;
} imbe_state;

const char *
imbe_version (void)
{
  return MBELIB_VERSION;
}

void
imbe_reset (void *handle)
{
  imbe_state *st = (imbe_state *) handle;
  mbe_initMbeParms (&st->cur, &st->prev, &st->prev_enhanced);
  srand (1);                    /* mbelib draws unvoiced phases from rand(): the same call decodes the same way twice */
}

void *
imbe_new (void)
{
  imbe_state *st = (imbe_state *) calloc (1, sizeof (imbe_state));
  if (st)
    imbe_reset (st);
  return st;
}

void
imbe_free (void *handle)
{
  free (handle);
}

/*
 * One 20 ms frame: 88 bits in, 160 samples of 8 kHz audio out.
 * errs2 = mbelib's error figure for the frame: more than 5 makes it repeat the previous frame's
 * parameters; after more than 3 repeats in a row it mutes and resets (mbe_processImbe4400Dataf).
 * gain: mbelib's own float-to-short conversion uses 7 (mbe_floattoshort); the same clipping is used here.
 * status: at least 16 chars; receives mbelib's error string ('=' per error, 'R' repeated, 'M' muted).
 * Returns the number of consecutive repeats so far (0 = the frame was used as it is).
 */
int
imbe_decode (void *handle, const char *bits88, int errs2, int uvquality, float gain, short *out160, char *status)
{
  imbe_state *st = (imbe_state *) handle;
  float fbuf[160];
  char bits[88], err_str[64];
  int errs = 0, i;

  if (errs2 < 0)
    errs2 = 0;
  if (errs2 > 8)
    errs2 = 8;                  /* err_str gets one char per error */
  memcpy (bits, bits88, 88);
  mbe_processImbe4400Dataf (fbuf, &errs, &errs2, err_str, bits, &st->cur, &st->prev, &st->prev_enhanced, uvquality);
  for (i = 0; i < 160; i++)
    {
      float v = fbuf[i] * gain;
      if (v > 32760.0f)
        v = 32760.0f;
      else if (v < -32760.0f)
        v = -32760.0f;
      out160[i] = (short) v;
    }
  if (status)
    {
      strncpy (status, err_str, 15);
      status[15] = 0;
    }
  return st->cur.repeat;
}

/* 160 samples of silence, decoder state untouched (for frames that are deliberately not played). */
void
imbe_silence (short *out160)
{
  memset (out160, 0, 160 * sizeof (short));
}

/*
 * mbelib's own error correction, for cross-checking the Python implementation: fr = the eight code
 * vectors as mbelib wants them (char[8][23], index = bit number, bit 22 / 14 / 6 first on the air),
 * still scrambled. Fills bits88, returns mbelib's total error figure; *e0 = errors in the first vector.
 */
int
imbe_fec (const char *fr8x23, char *bits88, int *e0)
{
  char fr[8][23];
  int errs, errs2;

  memcpy (fr, fr8x23, sizeof (fr));
  errs = mbe_eccImbe7200x4400C0 (fr);
  mbe_demodulateImbe7200x4400Data (fr);
  errs2 = errs + mbe_eccImbe7200x4400Data (fr, bits88);
  if (e0)
    *e0 = errs;
  return errs2;
}
