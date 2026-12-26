/*
 * Offline unlock-session replay & A/B policy evaluator for EgisTec EH575.
 *
 * Replays local 103x52 sessions (session.tsv and referenced frames;
 * see write_synth_session for an example) against a v5/v6/v7 enrolled template
 * (raw fprintd "FP3" print file or examples' test-storage.variant),
 * directly compiling and linking the driver's modules:
 *   - egis0575-template.c       (stored policy, group parsing and VDM tail)
 *   - egis0575-profile.c        (experimental v7 idle mask and selected image)
 *   - egis0575-engine.c         (Windows model-5 extractor + matcher + rescue)
 *   - egis0575-quality.c        (Windows 6-class quality classifier)
 *   - egis0575-preprocess*.c    (Windows 3.7.2.1 AD80, 154E8, A55C/A30C, profile)
 *
 * Note: only the replay-nbis target links the v7 Stage-2 NBIS gate. Replay
 * evaluates presence, warm background, settle timing, engine extraction
 * (live floor >=11 features), optional native/AD80 quality gates, rescue,
 * and the immutable 660/5 match verdict.
 *
 * Usage:
 *   egis0575-replay --compare-geometry <sessions-dir> [--settle-ms 150]
 *   egis0575-replay --print template.fp3 <sessions-dir> [--compare]
 *   egis0575-replay --print template.fp3 <sessions-dir> [--input centered|raw|profile]
 *                   [--rescue] [--adaptive-settle] [--settle-ms 250]
 *                   [--quality none|native|ad80] [--bad-mask mask.bin]
 *   egis0575-replay --self-test
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "egis0575-template.h"
#include "egis0575-profile.h"
#include "egis0575-quality.h"
#ifdef EGIS0575_REPLAY_NBIS
#include "egis0575-stage2.h"
#define V7_NBIS "enabled"
#else
#define V7_NBIS "omitted"
#endif

#define IMG_W EGIS0575_SENSOR_STRIDE_X
#define IMG_H EGIS0575_SENSOR_STRIDE_Y
#define IMG_SIZE EGIS0575_IMGSIZE

#define LIVE_MIN_FEATS     EGIS0575_M_MIN_FEATURES
#define MAX_PROBES         EGIS0575_VERIFY_PROBE_FRAMES
#define MATCH_SCORE_GATE   EGIS0575_ENGINE_MATCH_SCORE
#define MATCH_VOTES_GATE   EGIS0575_ENGINE_MIN_VOTES

#define PRESENCE_MIN_COV   EGIS0575_PRESENCE_MIN_COVERAGE_PCT
#define PRESENCE_MIN_INT   EGIS0575_PRESENCE_MIN_INTENSITY
#define PRESENCE_MIN_RAWFP EGIS0575_PRESENCE_MIN_RAW_FINGER_PIXELS
#define BG_MAX_STD         EGIS0575_BG_UPDATE_MAX_STD
#define WARMUP_FRAMES      EGIS0575_BACKGROUND_WARMUP_FRAMES
#define BG_AVG_WINDOW      EGIS0575_BG_AVG_WINDOW
#define SETTLE_DEFAULT_MS  EGIS0575_FINGER_SETTLE_MS_DEFAULT
#define EARLY_VERIFY_MS    EGIS0575_EARLY_VERIFY_MS
#define STABLE_SPAN_MS     EGIS0575_STABLE_SPAN_MS
#define STABLE_FRAMES      EGIS0575_STABLE_FRAMES
#define TURN_TIMEOUT_MS    EGIS0575_TURN_TIMEOUT_MS

typedef enum
{
  INPUT_AUTO = 0,
  INPUT_RAW = 1,
  INPUT_CENTERED = 2,
  INPUT_PROFILE = 3,
} InputMode;

typedef enum
{
  QUALITY_NONE = 0,
  QUALITY_NATIVE = 1,
  QUALITY_AD80 = 2,
} QualityMode;

typedef enum
{
  VERDICT_RETRY = 0,
  VERDICT_NO_MATCH = 1,
  VERDICT_MATCH = 2,
} Verdict;

typedef enum
{
  LABEL_UNLABELED = 0,
  LABEL_SAME = 1,
  LABEL_OTHER = 2,
} SessionLabel;

typedef struct
{
  InputMode   input_mode;
  QualityMode quality_mode;
  int         rescue;
  int         adaptive_settle;
  int         settle_ms;
  int         bg_avg;
  const char *name;
} Policy;

typedef struct
{
  Egis0575EFeatureSet *groups;
  guint                n_groups;
  InputMode            tagged_input;
  Egis0575EngineInput policy;
  char                 source[256];
} Gallery;

typedef struct
{
  int      seq;
  int64_t  t_ms;
  char     role[32];
  uint8_t  pixels[IMG_SIZE];
} SessionFrame;

typedef struct
{
  char          name[256];
  SessionLabel  label;
  int           has_bg;
  uint8_t       bg[IMG_SIZE];
  int           has_fill_mean;
  uint8_t       fill_mean;
  int           incomplete;
  int           n_frames;
  SessionFrame *frames;
} SessionData;

typedef struct
{
  Verdict verdict;
  int     probes;
  int     best_score;
  int     best_votes;
  int     max_votes;
  int     rescued;
  int64_t latency_ms; /* first touch -> verdict; -1 if no touch detected */
} PolicyResult;

typedef struct
{
  int best_native_class;
  int max_ad80;
  int max_ridge_bands;
  int max_detect_pct;
  int select_outcome;
  int select_best_quality;
} ShadowDiag;

/* ----------------------------------------------------------- memory safety */

#define secure_wipe egis0575_secure_wipe
#define engine_set_clear egis0575_engine_set_clear

static void
gallery_clear (Gallery *g)
{
  if (!g)
    return;
  if (g->groups)
    {
      for (guint i = 0; i < g->n_groups; i++)
        engine_set_clear (&g->groups[i]);
      g_free (g->groups);
    }
  memset (g, 0, sizeof (*g));
}

static void
session_clear (SessionData *s)
{
  if (!s)
    return;
  if (s->frames)
    {
      secure_wipe (s->frames, (size_t) s->n_frames * sizeof (*s->frames));
      free (s->frames);
    }
  secure_wipe (s->bg, sizeof (s->bg));
  memset (s, 0, sizeof (*s));
}

/* ------------------------------------------------------- template parsing */

static gboolean
unpack_engine_fpi_data (GVariant *fpi, Gallery *out)
{
  Egis0575EngineInput policy;

  if (!egis0575_unpack_engine_frames (fpi, &out->groups, &out->n_groups, &policy))
    return FALSE;
  out->policy = policy;
  out->tagged_input = egis0575_is_profile (policy) ? INPUT_PROFILE :
                      policy == EGIS0575_ENGINE_INPUT_CENTERED ? INPUT_CENTERED : INPUT_RAW;
  return TRUE;
}

static gboolean
parse_fp3_blob (const guchar *pdata, gsize plen, Gallery *out)
{
  g_autoptr(GBytes) pbytes = NULL;
  g_autoptr(GVariant) raw = NULL, value = NULL, print_data = NULL, fpi = NULL;

  if (!pdata || plen < 4 || memcmp (pdata, "FP3", 3) != 0)
    return FALSE;

  pbytes = g_bytes_new (pdata + 3, plen - 3);
  raw = g_variant_ref_sink (g_variant_new_from_bytes (G_VARIANT_TYPE ("(issbymsmsia{sv}v)"),
                                                      pbytes, FALSE));
  if (!g_variant_is_normal_form (raw))
    return FALSE;
#if (G_BYTE_ORDER == G_BIG_ENDIAN)
  value = g_variant_byteswap (raw);
#else
  value = g_variant_ref (raw);
#endif
  print_data = g_variant_get_child_value (value, 9);
  fpi = g_variant_get_variant (print_data);
  while (g_variant_is_of_type (fpi, G_VARIANT_TYPE ("v")))
    {
      GVariant *inner = g_variant_get_variant (fpi);
      g_variant_unref (fpi);
      fpi = inner;
    }

  return unpack_engine_fpi_data (fpi, out);
}

static gboolean
load_gallery (const char *path, Gallery *out)
{
  g_autoptr(GError) error = NULL;
  gchar *contents = NULL;
  gsize length = 0;

  memset (out, 0, sizeof (*out));
  if (!g_file_get_contents (path, &contents, &length, &error))
    {
      fprintf (stderr, "print: failed to read %s: %s\n", path, error->message);
      return FALSE;
    }

  /* Format 1: direct fprintd FP3 print file (/var/lib/fprint/...). */
  if (length >= 4 && memcmp (contents, "FP3", 3) == 0)
    {
      gboolean ok = parse_fp3_blob ((const guchar *) contents, length, out);
      secure_wipe (contents, length);
      g_free (contents);
      if (ok)
        g_snprintf (out->source, sizeof (out->source), "fp3:%s", path);
      return ok;
    }

  /* Format 2: examples/storage.c test-storage.variant (a{sv} -> ay("FP3" + ...)). */
  {
    g_autoptr(GBytes) bytes = g_bytes_new_take (contents, length);
    g_autoptr(GVariant) dict = g_variant_ref_sink (
        g_variant_new_from_bytes (G_VARIANT_TYPE_VARDICT, bytes, FALSE));

    if (!g_variant_is_normal_form (dict))
      return FALSE;

    GVariantIter iter;
    const gchar *key = NULL;
    GVariant *next = NULL;

    g_variant_iter_init (&iter, dict);
    while (g_variant_iter_next (&iter, "{&sv}", &key, &next))
      {
        g_autoptr(GVariant) val = next;
        gsize plen = 0;
        const guchar *pdata;

        if (!g_variant_is_of_type (val, G_VARIANT_TYPE ("ay")))
          continue;
        pdata = g_variant_get_fixed_array (val, &plen, 1);
        if (parse_fp3_blob (pdata, plen, out))
          {
            g_snprintf (out->source, sizeof (out->source), "storage:%s", key);
            return TRUE;
          }
      }
  }
  return FALSE;
}

/* -------------------------------------------------------- session loading */

static gboolean
is_safe_basename (const char *name)
{
  if (!name || !name[0])
    return FALSE;
  if (strstr (name, "..") != NULL || strchr (name, '/') != NULL || strchr (name, '\\') != NULL)
    return FALSE;
  return TRUE;
}

static gboolean
read_exact_bin (const char *path, uint8_t *dst, size_t expected)
{
  FILE *f = fopen (path, "rb");
  size_t got;

  if (!f)
    return FALSE;
  got = fread (dst, 1, expected, f);
  int extra = fgetc (f);
  fclose (f);
  return got == expected && extra == EOF;
}

static void
parse_meta_fill_mean (const char *meta_path, SessionData *s)
{
  gchar *text = NULL;
  gsize len = 0;

  if (!g_file_get_contents (meta_path, &text, &len, NULL))
    return;

  const char *p = strstr (text, "\"fill_mean\"");
  if (p)
    {
      p = strchr (p, ':');
      if (p)
        {
          p++;
          while (*p == ' ' || *p == '\t')
            p++;
          if (*p >= '0' && *p <= '9')
            {
              char *end;
              long v = strtol (p, &end, 10);
              while (g_ascii_isspace (*end))
                end++;
              if (v >= 0 && v <= 255 && (*end == ',' || *end == '}') &&
                  !strstr (end, "\"fill_mean\""))
                {
                  s->has_fill_mean = 1;
                  s->fill_mean = (uint8_t) v;
                }
            }
        }
    }
  g_free (text);
}

static void
parse_label_file (const char *label_path, SessionData *s)
{
  gchar *text = NULL;
  gsize len = 0;

  if (!g_file_get_contents (label_path, &text, &len, NULL))
    return;
  g_strstrip (text);
  if (g_ascii_strcasecmp (text, "same") == 0 || g_ascii_strcasecmp (text, "genuine") == 0)
    s->label = LABEL_SAME;
  else if (g_ascii_strcasecmp (text, "other") == 0 || g_ascii_strcasecmp (text, "impostor") == 0)
    s->label = LABEL_OTHER;
  g_free (text);
}

static gboolean
load_session_dir (const char *dir_path, SessionData *s)
{
  g_autofree gchar *tsv_path = g_build_filename (dir_path, "session.tsv", NULL);
  g_autofree gchar *bg_path = g_build_filename (dir_path, "bg.bin", NULL);
  g_autofree gchar *meta_path = g_build_filename (dir_path, "meta.json", NULL);
  g_autofree gchar *label_path = g_build_filename (dir_path, "label", NULL);
  g_autofree gchar *base = g_path_get_basename (dir_path);
  FILE *f;
  char line[512];
  int cap = 32;

  memset (s, 0, sizeof (*s));
  g_strlcpy (s->name, base, sizeof (s->name));

  f = fopen (tsv_path, "r");
  if (!f)
    return FALSE;

  s->has_bg = read_exact_bin (bg_path, s->bg, IMG_SIZE) ? 1 : 0;
  parse_meta_fill_mean (meta_path, s);
  parse_label_file (label_path, s);

  s->frames = calloc ((size_t) cap, sizeof (*s->frames));
  if (!s->frames)
    {
      fclose (f);
      return FALSE;
    }

  int line_no = 0;
  while (fgets (line, sizeof (line), f))
    {
      line_no++;
      if (line_no == 1 && g_str_has_prefix (line, "seq\t"))
        continue;

      int seq = 0;
      long long t_ms = 0;
      char role[32] = { 0 };
      char fname[128] = { 0 };
      if (sscanf (line, "%d\t%lld\t%31[^\t]\t%127[^\t\r\n]", &seq, &t_ms, role, fname) != 4 ||
          !is_safe_basename (fname))
        {
          s->incomplete = 1;
          continue;
        }

      g_autofree gchar *fpath = g_build_filename (dir_path, fname, NULL);
      if (s->n_frames >= cap)
        {
          int new_cap = cap * 2;
          SessionFrame *grown = realloc (s->frames, (size_t) new_cap * sizeof (*s->frames));
          if (!grown)
            {
              fclose (f);
              session_clear (s);
              return FALSE;
            }
          s->frames = grown;
          cap = new_cap;
        }

      SessionFrame *fr = &s->frames[s->n_frames];
      memset (fr, 0, sizeof (*fr));
      if (!read_exact_bin (fpath, fr->pixels, IMG_SIZE))
        {
          s->incomplete = 1;
          continue;
        }
      fr->seq = seq;
      fr->t_ms = (int64_t) t_ms;
      g_strlcpy (fr->role, role, sizeof (fr->role));
      s->n_frames++;
    }

  fclose (f);
  if (s->n_frames == 0)
    {
      session_clear (s);
      return FALSE;
    }
  return TRUE;
}

/* ----------------------------------------------------- driver heuristics */

static gboolean
frame_is_uniform (const uint8_t *buf)
{
  for (int i = 1; i < IMG_SIZE; i++)
    if (buf[i] != buf[0])
      return FALSE;
  return TRUE;
}

static double
frame_pixel_std (const uint8_t *buf)
{
  double sum = 0.0, sq = 0.0;

  for (int i = 0; i < IMG_SIZE; i++)
    {
      double v = buf[i];
      sum += v;
      sq += v * v;
    }
  return sqrt (fmax (sq / IMG_SIZE - (sum / IMG_SIZE) * (sum / IMG_SIZE), 0.0));
}

static gboolean
finger_detected_driver (const uint8_t *buf, const uint8_t *bg)
{
  int cov_px = 0;
  long long int_sum = 0;
  int raw_fp = 0;

  for (int i = 0; i < IMG_SIZE; i++)
    {
      int v = buf[i];
      int d = bg ? abs (v - (int) bg[i]) : v;

      if (v > 15 && v < 150)
        raw_fp++;
      if (d > 15)
        {
          cov_px++;
          int_sum += d;
        }
    }

  int cov = (cov_px * 100) / IMG_SIZE;
  int inten = cov_px > 0 ? (int) (int_sum / cov_px) : 0;
  return cov >= PRESENCE_MIN_COV && inten >= PRESENCE_MIN_INT && raw_fp >= PRESENCE_MIN_RAWFP;
}

static gboolean
prepare_engine_input (const uint8_t *raw,
                      const uint8_t *bg,
                      InputMode      mode,
                      const uint8_t *bad_mask,
                      uint8_t        fill_mean,
                      uint8_t        out[IMG_SIZE])
{
  if (mode == INPUT_RAW)
    {
      memcpy (out, raw, IMG_SIZE);
      return TRUE;
    }
  if (mode == INPUT_CENTERED)
    {
      if (!bg)
        return FALSE;
      for (int i = 0; i < IMG_SIZE; i++)
        {
          int v = 128 + (int) raw[i] - (int) bg[i];
          out[i] = (uint8_t) CLAMP (v, 0, 255);
        }
      return TRUE;
    }
  if (mode == INPUT_PROFILE)
    {
      uint8_t zero_mask[IMG_SIZE];
      Egis0575EImage img = { .width = IMG_W, .height = IMG_H, .data = out };
      Egis0575PProfileInputs pin = { 0 };
      Egis0575PProfileResult pres = { 0 };

      memcpy (out, raw, IMG_SIZE);
      if (!bad_mask)
        {
          memset (zero_mask, 0, sizeof (zero_mask));
          bad_mask = zero_mask;
        }
      pin.profile = EGIS0575_P_PROFILE_CAPTURE_SELECTED;
      pin.cal_mask = bad_mask;
      pin.cal_length = IMG_SIZE;
      pin.fill_mean = fill_mean;
      pin.repair_padding = 0;
      pin.background_control = 0;
      pin.quality = 0;
      return egis0575_p_profile_apply_measured (&img, &pin, NULL, &pres) == EGIS0575_P_OK;
    }
  return FALSE;
}

/* ----------------------------------------------------- shadow diagnostics */

static void
compute_shadow_diag (const SessionData *s, const uint8_t *bad_mask, ShadowDiag *diag)
{
  uint8_t zero_mask[IMG_SIZE] = { 0 };
  const uint8_t *mask = bad_mask ? bad_mask : zero_mask;
  Egis0575PSelectState sel;
  int sel_done = 0;

  diag->best_native_class = -99;
  diag->max_ad80 = -1;
  diag->max_ridge_bands = -1;
  diag->max_detect_pct = -99;
  diag->select_outcome = 0;
  diag->select_best_quality = -1;

  egis0575_p_select_init (&sel);

  for (int i = 0; i < s->n_frames; i++)
    {
      const SessionFrame *fr = &s->frames[i];
      if (!s->has_bg || !finger_detected_driver (fr->pixels, s->bg))
        continue;

      /* 6-class Windows Engine quality classifier on centered input. */
      uint8_t centered[IMG_SIZE];
      Egis0575QResult qres = { 0 };
      if (prepare_engine_input (fr->pixels, s->bg, INPUT_CENTERED, mask, s->fill_mean, centered))
        {
          int cls = egis0575_q_classify103 (centered, &qres);
          if (cls == EGIS0575_Q_WINDOWS_ACCEPT_CLASS ||
              (diag->best_native_class != EGIS0575_Q_WINDOWS_ACCEPT_CLASS &&
               cls > diag->best_native_class))
            diag->best_native_class = cls;
          secure_wipe (centered, sizeof (centered));
        }

      /* 3.7.2.1 AD80 + 154E8 + A55C/A30C on min-shifted raw frame. */
      uint8_t work[IMG_SIZE];
      memcpy (work, fr->pixels, IMG_SIZE);
      Egis0575EImage wimg = { .width = IMG_W, .height = IMG_H, .data = work };
      Egis0575PStatistics st = { 0 };

      if (egis0575_p_subtract_minimum (&wimg, mask, IMG_SIZE,
                                       s->has_fill_mean ? s->fill_mean : 0, &st) == EGIS0575_P_OK)
        {
          if (!sel_done)
            {
              Egis0575PSelectOutcome outc = EGIS0575_P_SELECT_CONTINUE;
              if (egis0575_p_select_step (&sel, &wimg, 0, &outc) == EGIS0575_P_OK)
                {
                  diag->select_outcome = (int) outc;
                  if (outc == EGIS0575_P_SELECT_COMPLETE || outc == EGIS0575_P_SELECT_DOWN_FAILED)
                    sel_done = 1;
                }
            }

          Egis0575EImage inv = { .width = IMG_W, .height = IMG_H, .data = work };
          if (egis0575_p_invert (&inv, 0) == EGIS0575_P_OK)
            {
              Egis0575PQualityResult ad80 = { 0 };
              Egis0575PFingerCheck fc = { 0 };
              if (egis0575_p_quality (&inv, &ad80) == EGIS0575_P_OK && ad80.quality > diag->max_ad80)
                diag->max_ad80 = ad80.quality;
              if (egis0575_p_finger_check (&inv, 1, &fc) == EGIS0575_P_OK)
                {
                  if (fc.ridge_bands > diag->max_ridge_bands)
                    diag->max_ridge_bands = fc.ridge_bands;
                  if (fc.detect_percentage > diag->max_detect_pct)
                    diag->max_detect_pct = fc.detect_percentage;
                }
            }
        }
      secure_wipe (work, sizeof (work));
    }

  if (sel.has_best)
    diag->select_best_quality = sel.best_quality;
  egis0575_p_select_clear (&sel);
}

/* --------------------------------------------------------- session replay */

static void
bg_avg_fold (uint16_t bg_sum[IMG_SIZE], uint32_t *bg_count,
             uint8_t bg[IMG_SIZE], const uint8_t frame[IMG_SIZE])
{
  if (*bg_count < BG_AVG_WINDOW)
    {
      uint32_t n = ++(*bg_count);
      for (int k = 0; k < IMG_SIZE; k++)
        {
          bg_sum[k] = (uint16_t) (bg_sum[k] + frame[k]);
          bg[k] = (uint8_t) ((bg_sum[k] + n / 2) / n);
        }
      return;
    }
  for (int k = 0; k < IMG_SIZE; k++)
    {
      uint32_t prev = ((uint32_t) bg_sum[k] + (BG_AVG_WINDOW / 2)) / BG_AVG_WINDOW;
      uint32_t next_sum = (uint32_t) bg_sum[k] - prev + frame[k];
      bg_sum[k] = (uint16_t) next_sum;
      bg[k] = (uint8_t) ((next_sum + (BG_AVG_WINDOW / 2)) / BG_AVG_WINDOW);
    }
}

/* v7: use the real three-frame mask and selector. Offline data cannot prove
 * upload completion, so never count this as acceptance. */
typedef enum
{
  PROFILE_MISSING, PROFILE_VDM, PROFILE_MASK, PROFILE_NO_PRESS,
  PROFILE_INCOMPLETE, PROFILE_DOWN, PROFILE_NBIS, PROFILE_REPAIR, PROFILE_SELECTED, PROFILE_N
} ProfileStage;

static ProfileStage
select_profile (const SessionData *s, const char *dir, int settle_ms,
                uint8_t *selected, int64_t *elapsed, uint32_t *bad_count)
{
  Egis0575Profile profile = { 0 };
  g_autofree gchar *path = g_build_filename (dir, "cal_read.bin", NULL);
  uint8_t cal[IMG_SIZE], bg[IMG_SIZE];
  uint16_t sums[IMG_SIZE] = { 0 };
  uint32_t count = 0;
  Egis0575EImage vdm = { IMG_W, IMG_H, cal };
  ProfileStage stage = PROFILE_MISSING;
  int present;
  int64_t first = -1;

  *elapsed = -1;
  *bad_count = 0;
  if (!s->has_fill_mean || s->incomplete || s->n_frames <= WARMUP_FRAMES ||
      s->frames[0].t_ms < 0 || s->frames[0].seq < 0 ||
      !read_exact_bin (path, cal, IMG_SIZE))
    goto out;
  /* The recorder may omit idle polls between warmup and first touch. A
   * gap inside warmup or an active selection window is not recoverable. */
  for (int i = 1; i < s->n_frames; i++)
    if (s->frames[i].t_ms < s->frames[i - 1].t_ms ||
        s->frames[i].seq <= s->frames[i - 1].seq ||
        (i < WARMUP_FRAMES && s->frames[i].seq - s->frames[i - 1].seq != 1))
      goto out;
  stage = PROFILE_VDM;
  if (egis0575_calibration_block_is_broken (cal) ||
      egis0575_p_vdm_finger_check (&vdm, NULL, &present) != EGIS0575_P_OK || present)
    goto out;
  stage = PROFILE_MASK;
  for (int i = 0; i < WARMUP_FRAMES; i++)
    {
      const SessionFrame *fr = &s->frames[i];
      if (strcmp (fr->role, "warmup") || frame_is_uniform (fr->pixels) ||
          frame_pixel_std (fr->pixels) >= BG_MAX_STD ||
          egis0575_profile_sample (&profile, fr->pixels, 1, s->fill_mean) != EGIS0575_P_OK)
        goto out;
      bg_avg_fold (sums, &count, bg, fr->pixels);
    }
  *bad_count = profile.bad_count;
  stage = PROFILE_NO_PRESS;
  for (int i = WARMUP_FRAMES; i < s->n_frames; i++)
    {
      const SessionFrame *fr = &s->frames[i];
      Egis0575PSelectOutcome outcome;
      gboolean idle = !frame_is_uniform (fr->pixels) && frame_pixel_std (fr->pixels) < BG_MAX_STD;

      if (first >= 0)
        {
          *elapsed = fr->t_ms - first;
          if (*elapsed > TURN_TIMEOUT_MS || fr->seq - s->frames[i - 1].seq != 1)
            goto out;
        }
      if (frame_is_uniform (fr->pixels) || !finger_detected_driver (fr->pixels, bg))
        {
          if (first < 0)
            {
              if (idle)
                bg_avg_fold (sums, &count, bg, fr->pixels);
              continue;
            }
          if (!idle || !profile.press.select.has_best)
            goto out;
        }
      else
        {
          if (first < 0)
            {
              first = fr->t_ms;
              *elapsed = 0;
            }
          stage = PROFILE_INCOMPLETE;
          if (*elapsed < settle_ms)
            continue;
          if (egis0575_profile_step (&profile, fr->pixels, &outcome) != EGIS0575_P_OK ||
              outcome == EGIS0575_P_SELECT_DOWN_FAILED)
            {
              stage = PROFILE_DOWN;
              goto out;
            }
          if (outcome != EGIS0575_P_SELECT_COMPLETE)
            continue;
        }
#ifdef EGIS0575_REPLAY_NBIS
      g_autoptr(FpImage) image = egis0575_background_snapshot (profile.press.winner, bg,
                                                             IMG_W, (IMG_W + 3) & ~3);
      g_autoptr(FpImage) resized = image ? fpi_image_resize (image, EGIS0575_RESIZE, EGIS0575_RESIZE) : NULL;
      if (!resized || !egis0575_stage2_snapshot_quality_ok (resized, NULL, NULL, NULL, NULL, NULL))
        {
          stage = PROFILE_NBIS;
          goto out;
        }
#endif
      stage = egis0575_profile_finish (&profile, selected) == EGIS0575_P_OK ?
              PROFILE_SELECTED : PROFILE_REPAIR;
      break;
    }
out:
  secure_wipe (cal, sizeof cal);
  secure_wipe (&profile, sizeof profile);
  secure_wipe (bg, sizeof bg);
  secure_wipe (sums, sizeof sums);
  return stage;
}

static PolicyResult
replay_v7 (const Gallery *gallery, const SessionData *s, const char *dir, int settle_ms)
{
  PolicyResult result = { .verdict = VERDICT_RETRY, .latency_ms = -1 };
  Egis0575EFeatureSet probe = { 0 };
  uint8_t selected[IMG_SIZE];
  uint32_t bad;

  if (select_profile (s, dir, settle_ms, selected, &result.latency_ms, &bad) != PROFILE_SELECTED ||
      egis0575_e_extract_geometry (selected, &probe, egis0575_input_geometry (gallery->policy), 0) ||
      probe.count < LIVE_MIN_FEATS)
    goto out;
  result.probes = 1;
  result.verdict = VERDICT_NO_MATCH;
  for (guint i = 0; i < gallery->n_groups; i++)
    {
      int votes = 0;
      int score = egis0575_e_match (&gallery->groups[i], &probe, &votes);

      result.max_votes = MAX (votes, result.max_votes);
      if (score > result.best_score || (score == result.best_score && votes > result.best_votes))
        {
          result.best_score = score;
          result.best_votes = votes;
        }
      if (score >= MATCH_SCORE_GATE && votes >= MATCH_VOTES_GATE)
        result.verdict = VERDICT_MATCH;
    }
out:
  engine_set_clear (&probe);
  secure_wipe (selected, sizeof selected);
  return result;
}

static PolicyResult
replay_session (const Gallery     *gallery,
                const SessionData *s,
                const Policy      *pol,
                const uint8_t     *bad_mask)
{
  PolicyResult res = {
    .verdict = VERDICT_RETRY,
    .probes = 0,
    .best_score = 0,
    .best_votes = 0,
    .max_votes = 0,
    .rescued = 0,
    .latency_ms = -1,
  };

  InputMode mode = (pol->input_mode == INPUT_AUTO) ? gallery->tagged_input : pol->input_mode;
  uint8_t bg[IMG_SIZE];
  uint16_t bg_sum[IMG_SIZE] = { 0 };
  uint32_t bg_count = 0;
  uint8_t last_bg_sample[IMG_SIZE] = { 0 };
  int has_last_bg_sample = 0;
  int bg_bin_folded = 0;
  int has_bg = s->has_bg;
  if (has_bg)
    memcpy (bg, s->bg, IMG_SIZE);

  int warmup_count = has_bg ? WARMUP_FRAMES : 0;
  int turn_open = 0;
  int64_t touch_start_ms = 0;
  int early_evaluated = 0;

  /* Adaptive settle tracking matching egis0575.c. */
  uint8_t settle_ref[IMG_SIZE];
  int has_settle_ref = 0;
  int64_t settle_ref_ms = 0;
  int settle_frames = 0;

  int matched = 0;

  for (int i = 0; i < s->n_frames; i++)
    {
      const SessionFrame *fr = &s->frames[i];
      gboolean uniform = frame_is_uniform (fr->pixels);
      gboolean bg_ok = !uniform && (frame_pixel_std (fr->pixels) < BG_MAX_STD);
      gboolean is_warmup_role = strcmp (fr->role, "warmup") == 0 ||
                                strcmp (fr->role, "warmup-reject") == 0;

      /* Recorded warmup frames precede bg.bin. In single-frame mode they must not
       * overwrite the newer pre-touch bg.bin; in bg-avg mode we fold them into the
       * running background average without double-counting duplicates. */
      if (is_warmup_role && s->has_bg)
        {
          if (pol->bg_avg && strcmp (fr->role, "warmup") == 0 && bg_ok)
            {
              bg_avg_fold (bg_sum, &bg_count, bg, fr->pixels);
              memcpy (last_bg_sample, fr->pixels, IMG_SIZE);
              has_last_bg_sample = 1;
            }
          continue;
        }

      if (pol->bg_avg && s->has_bg && !bg_bin_folded)
        {
          bg_bin_folded = 1;
          if (!has_last_bg_sample || memcmp (last_bg_sample, s->bg, IMG_SIZE) != 0)
            {
              bg_avg_fold (bg_sum, &bg_count, bg, s->bg);
              memcpy (last_bg_sample, s->bg, IMG_SIZE);
              has_last_bg_sample = 1;
            }
        }

      if (warmup_count < WARMUP_FRAMES)
        {
          if (bg_ok)
            {
              if (pol->bg_avg)
                bg_avg_fold (bg_sum, &bg_count, bg, fr->pixels);
              else
                memcpy (bg, fr->pixels, IMG_SIZE);
              has_bg = 1;
              warmup_count++;
            }
          else
            {
              warmup_count = 0;
              has_bg = 0;
              memset (bg_sum, 0, sizeof (bg_sum));
              bg_count = 0;
            }
          continue;
        }

      if (uniform || !finger_detected_driver (fr->pixels, has_bg ? bg : NULL))
        {
          if (turn_open || res.probes > 0)
            {
              res.latency_ms = fr->t_ms - touch_start_ms;
              break;
            }
          if (bg_ok)
            {
              if (pol->bg_avg)
                {
                  if (!has_last_bg_sample || memcmp (last_bg_sample, fr->pixels, IMG_SIZE) != 0)
                    {
                      bg_avg_fold (bg_sum, &bg_count, bg, fr->pixels);
                      memcpy (last_bg_sample, fr->pixels, IMG_SIZE);
                      has_last_bg_sample = 1;
                    }
                }
              else
                {
                  memcpy (bg, fr->pixels, IMG_SIZE);
                }
              has_bg = 1;
            }
          continue;
        }

      if (!turn_open)
        {
          turn_open = 1;
          touch_start_ms = fr->t_ms;
          early_evaluated = 0;
          has_settle_ref = 0;
          settle_frames = 0;
        }

      int64_t elapsed_ms = fr->t_ms - touch_start_ms;
      if (elapsed_ms >= TURN_TIMEOUT_MS)
        {
          res.latency_ms = elapsed_ms;
          break;
        }

      gboolean ready = FALSE;
      if (elapsed_ms >= pol->settle_ms)
        {
          ready = TRUE;
        }
      else if (pol->adaptive_settle && !early_evaluated)
        {
          if (!has_settle_ref)
            {
              memcpy (settle_ref, fr->pixels, IMG_SIZE);
              has_settle_ref = 1;
              settle_ref_ms = fr->t_ms;
              settle_frames = 1;
            }
          else
            {
              int delta = 0, changed = 0;
              for (int k = 0; k < IMG_SIZE; k++)
                {
                  int d = abs ((int) fr->pixels[k] - (int) settle_ref[k]);
                  delta += d;
                  if (d > 15)
                    changed++;
                }
              if (delta > 4 * IMG_SIZE || changed * 100 > IMG_SIZE)
                {
                  memcpy (settle_ref, fr->pixels, IMG_SIZE);
                  settle_ref_ms = fr->t_ms;
                  settle_frames = 1;
                }
              else
                {
                  settle_frames++;
                  if (settle_frames >= STABLE_FRAMES &&
                      fr->t_ms - settle_ref_ms >= STABLE_SPAN_MS &&
                      elapsed_ms >= EARLY_VERIFY_MS)
                    {
                      early_evaluated = 1;
                      ready = TRUE;
                    }
                }
            }
        }

      if (!ready)
        continue;

      uint8_t input_buf[IMG_SIZE];
      if (!prepare_engine_input (fr->pixels, has_bg ? bg : NULL, mode,
                                 bad_mask, s->has_fill_mean ? s->fill_mean : 0, input_buf))
        continue;

      /* Optional quality gate. */
      if (pol->quality_mode == QUALITY_NATIVE)
        {
          Egis0575QResult qres = { 0 };
          int cls = egis0575_q_classify103 (input_buf, &qres);
          if (cls != EGIS0575_Q_WINDOWS_ACCEPT_CLASS)
            {
              secure_wipe (input_buf, sizeof (input_buf));
              continue;
            }
        }
      else if (pol->quality_mode == QUALITY_AD80)
        {
          uint8_t qwork[IMG_SIZE];
          uint8_t zero_mask[IMG_SIZE] = { 0 };
          const uint8_t *qmask = bad_mask ? bad_mask : zero_mask;
          Egis0575EImage qimg = { .width = IMG_W, .height = IMG_H, .data = qwork };
          Egis0575PStatistics qst = { 0 };
          Egis0575PQualityResult ad80 = { 0 };
          gboolean ad80_ok = FALSE;

          memcpy (qwork, fr->pixels, IMG_SIZE);
          if (egis0575_p_subtract_minimum (&qimg, qmask, IMG_SIZE,
                                           s->has_fill_mean ? s->fill_mean : 0, &qst) == EGIS0575_P_OK &&
              egis0575_p_invert (&qimg, 0) == EGIS0575_P_OK &&
              egis0575_p_quality (&qimg, &ad80) == EGIS0575_P_OK &&
              ad80.quality >= EGIS0575_P_PROFILE_QUALITY_THRESHOLD)
            ad80_ok = TRUE;
          secure_wipe (qwork, sizeof (qwork));
          if (!ad80_ok)
            {
              secure_wipe (input_buf, sizeof (input_buf));
              continue;
            }
        }

      Egis0575EFeatureSet probe = { 0 };
      int rc = pol->rescue ? egis0575_e_extract_live (input_buf, &probe)
                           : egis0575_e_extract (input_buf, &probe);
      secure_wipe (input_buf, sizeof (input_buf));

      if (rc != 0 || !probe.features || probe.count < LIVE_MIN_FEATS)
        {
          engine_set_clear (&probe);
          continue;
        }

      res.probes++;
      for (guint g = 0; g < gallery->n_groups; g++)
        {
          Egis0575EMatchResult mr = { 0 };
          int score = egis0575_e_match_full (&gallery->groups[g], &probe, &mr);
          if (score < 0)
            continue;
          if (mr.votes > res.max_votes)
            res.max_votes = mr.votes;
          if (mr.score > res.best_score ||
              (mr.score == res.best_score && mr.votes > res.best_votes))
            {
              res.best_score = mr.score;
              res.best_votes = mr.votes;
            }
          if (mr.votes >= MATCH_VOTES_GATE && mr.score >= MATCH_SCORE_GATE)
            {
              matched = 1;
              if (mr.rescued)
                res.rescued = 1;
            }
        }
      engine_set_clear (&probe);

      if (matched || res.probes >= MAX_PROBES)
        {
          res.latency_ms = elapsed_ms;
          break;
        }
    }

  if (turn_open && res.latency_ms < 0 && s->n_frames > 0)
    res.latency_ms = s->frames[s->n_frames - 1].t_ms - touch_start_ms;

  if (matched)
    res.verdict = VERDICT_MATCH;
  else if (res.probes == 0)
    res.verdict = VERDICT_RETRY;
  else
    res.verdict = VERDICT_NO_MATCH;

  secure_wipe (bg, sizeof (bg));
  secure_wipe (bg_sum, sizeof (bg_sum));
  secure_wipe (last_bg_sample, sizeof (last_bg_sample));
  secure_wipe (settle_ref, sizeof (settle_ref));
  return res;
}

static const char *
verdict_short (Verdict v)
{
  return v == VERDICT_MATCH ? "M" : (v == VERDICT_NO_MATCH ? "N" : "R");
}

static const char *
verdict_long (Verdict v)
{
  return v == VERDICT_MATCH ? "MATCH" : (v == VERDICT_NO_MATCH ? "NO-MATCH" : "RETRY");
}

static const char *
label_str (SessionLabel l)
{
  return l == LABEL_SAME ? "same" : (l == LABEL_OTHER ? "other" : "-");
}

static int
cmp_int64 (const void *a, const void *b)
{
  int64_t x = *(const int64_t *) a;
  int64_t y = *(const int64_t *) b;
  return (x > y) - (x < y);
}

static int
cmp_strptr (const void *a, const void *b)
{
  return strcmp (*(const char *const *) a, *(const char *const *) b);
}

/* ------------------------------------------------------------- self-test */

static void
synth_idle_frame (uint8_t *raw, uint32_t seed)
{
  for (int i = 0; i < IMG_SIZE; i++)
    raw[i] = (uint8_t) (120 + ((i + (int) seed) % 5));
}

static void
synth_pattern_frame (uint8_t *raw, int shift_x)
{
  for (int y = 0; y < IMG_H; y++)
    for (int x = 0; x < IMG_W; x++)
      {
        double dx = (x + shift_x) - 52.0, dy = y - 26.0;
        double r = sqrt (dx * dx + dy * dy);
        double v = 30.0 + 170.0 * exp (-(r / 34.0) * (r / 34.0)) *
                   (0.5 + 0.5 * cos (2.0 * G_PI * r / 5.0)) +
                   40.0 * cos (2.0 * G_PI * (0.8 * (x + shift_x) + 0.6 * y) / 6.0);
        raw[y * IMG_W + x] = (uint8_t) CLAMP (v + 0.5, 0.0, 255.0);
      }
}

static void
synth_noise_frame (uint8_t *raw, uint32_t seed)
{
  uint32_t x = seed;
  for (int i = 0; i < IMG_SIZE; i++)
    {
      x = (1103515245u * x + 12345u) & 0x7fffffffu;
      raw[i] = (uint8_t) (20 + ((x >> 16) % 90));
    }
}

static gboolean
write_synth_fp3 (const char *path, const uint8_t *pixels, Egis0575EngineInput input)
{
  Egis0575EFeatureSet set = { 0 };
  g_autoptr(GBytes) payload = NULL;
  g_autoptr(GVariant) fpi = NULL;

  if (egis0575_e_extract_geometry (pixels, &set, egis0575_input_geometry (input), 0) != 0)
    return FALSE;
  payload = egis0575_engine_set_pack (&set);
  engine_set_clear (&set);
  fpi = egis0575_pack_engine_frames (&payload, 1, input);
  if (!fpi)
    return FALSE;
  g_variant_ref_sink (fpi);

  GVariantBuilder props;
  g_variant_builder_init (&props, G_VARIANT_TYPE ("a{sv}"));
  g_autoptr(GVariant) print = g_variant_ref_sink (
      g_variant_new ("(issbymsmsi@a{sv}v)",
                     (gint32) 1, "egis0575", "0", FALSE, (guint8) 0,
                     NULL, NULL, (gint32) 0,
                     g_variant_builder_end (&props),
                     g_variant_new_variant (fpi)));
#if (G_BYTE_ORDER == G_BIG_ENDIAN)
  {
    GVariant *swapped = g_variant_byteswap (print);
    g_variant_unref (print);
    print = swapped;
  }
#endif

  gsize psz = g_variant_get_size (print);
  g_autofree guint8 *blob = g_malloc (3 + psz);
  memcpy (blob, "FP3", 3);
  memcpy (blob + 3, g_variant_get_data (print), psz);
  return g_file_set_contents (path, (const gchar *) blob, (gssize) (3 + psz), NULL);
}

static gboolean
write_synth_session (const char *dir, const uint8_t *bg, const uint8_t *press, const char *label)
{
  if (g_mkdir_with_parents (dir, 0700) != 0)
    return FALSE;

  g_autofree gchar *bg_p = g_build_filename (dir, "bg.bin", NULL);
  g_autofree gchar *meta_p = g_build_filename (dir, "meta.json", NULL);
  g_autofree gchar *lbl_p = g_build_filename (dir, "label", NULL);
  g_autofree gchar *tsv_p = g_build_filename (dir, "session.tsv", NULL);

  if (!g_file_set_contents (bg_p, (const gchar *) bg, IMG_SIZE, NULL))
    return FALSE;
  if (!g_file_set_contents (meta_p, "{\"fill_mean\": 122}\n", -1, NULL))
    return FALSE;
  if (!g_file_set_contents (lbl_p, label, -1, NULL))
    return FALSE;

  GString *tsv = g_string_new ("seq\tt_ms\trole\tfile\tcoverage\tintensity\traw_fp\tstd\n");
  for (int i = 0; i < 4; i++)
    {
      g_autofree gchar *fname = g_strdup_printf ("frame-%04d.bin", i);
      g_autofree gchar *fp = g_build_filename (dir, fname, NULL);
      if (!g_file_set_contents (fp, (const gchar *) press, IMG_SIZE, NULL))
        {
          g_string_free (tsv, TRUE);
          return FALSE;
        }
      g_string_append_printf (tsv, "%d\t%d\tfinger\t%s\t80\t40\t3000\t20.0\n",
                              i, 100 + i * 100, fname);
    }
  gboolean ok = g_file_set_contents (tsv_p, tsv->str, (gssize) tsv->len, NULL);
  g_string_free (tsv, TRUE);
  return ok;
}

static gboolean
test_v7_replay (const char *dir, const char *fp3_path)
{
  g_autofree gchar *cal_path = g_build_filename (dir, "cal_read.bin", NULL);
  g_autofree SessionFrame *frames = g_new0 (SessionFrame, 6);
  SessionData session = { .frames = frames, .n_frames = 6, .has_fill_mean = 1, .fill_mean = 120 };
  uint8_t cal[IMG_SIZE] = { 0 }, selected[IMG_SIZE];
  int64_t elapsed;
  uint32_t bad;

  cal[IMG_SIZE - 1] = 1;
  if (!g_file_set_contents (cal_path, (const gchar *) cal, IMG_SIZE, NULL))
    return FALSE;
  for (int i = 0; i < 6; i++)
    {
      frames[i].seq = i;
      frames[i].t_ms = 150 * i;
      g_strlcpy (frames[i].role, i < 3 ? "warmup" : i == 5 ? "lift" : "finger", sizeof frames[i].role);
      for (int k = 0; k < IMG_SIZE; k++)
        {
          int x = k % IMG_W, y = k / IMG_W;
          int ridge = y * 9 + x + (x - 51) * (x - 51) / 30 +
                      ((x >= 36 && x < 68 && y >= 21 && y < 31) ? 8 : 0);
          frames[i].pixels[k] = i < 3 || i == 5 ? 119 + k % 3 :
            (ridge % 32 < 16 ? 210 : 40) + k % 3 - 1 +
            (x * 17 + y * 29 + (x * y % 31) * 3) % 61 - 30;
        }
    }
  if (select_profile (&session, dir, 150, selected, &elapsed, &bad) != PROFILE_SELECTED ||
      elapsed != 300 || bad != 0)
    return FALSE;
  for (int i = 0; i < 2; i++)
    {
      Egis0575EngineInput input = i ? EGIS0575_ENGINE_INPUT_PROFILE_SENSOR : EGIS0575_ENGINE_INPUT_PROFILE_LOCAL;
      Gallery gallery = { 0 };
      if (!write_synth_fp3 (fp3_path, selected, input) || !load_gallery (fp3_path, &gallery))
        return FALSE;
      PolicyResult hit = replay_v7 (&gallery, &session, dir, 150);
      PolicyResult short_turn = replay_v7 (&gallery, &session, dir, 250);
      gboolean valid = gallery.policy == input && hit.verdict == VERDICT_MATCH && hit.probes == 1 &&
                       short_turn.verdict == VERDICT_RETRY && short_turn.probes == 0;
      gallery_clear (&gallery);
      if (!valid)
        return FALSE;
    }
  session.has_fill_mean = 0;
  if (select_profile (&session, dir, 150, selected, &elapsed, &bad) != PROFILE_MISSING)
    return FALSE;
  session.has_fill_mean = 1;
  frames[5].seq++;
  if (select_profile (&session, dir, 150, selected, &elapsed, &bad) != PROFILE_INCOMPLETE)
    return FALSE;
  frames[5].seq--;
  memset (frames[5].pixels, 60, IMG_SIZE);
  if (select_profile (&session, dir, 150, selected, &elapsed, &bad) != PROFILE_INCOMPLETE)
    return FALSE;
  memcpy (frames[5].pixels, frames[0].pixels, IMG_SIZE);
  frames[2].seq = frames[1].seq;
  if (select_profile (&session, dir, 150, selected, &elapsed, &bad) != PROFILE_MISSING)
    return FALSE;
  frames[2].seq = 2;
  memset (frames[2].pixels, 0, IMG_SIZE);
  if (select_profile (&session, dir, 150, selected, &elapsed, &bad) != PROFILE_MASK)
    return FALSE;
  cal[IMG_SIZE - 1] = 0;
  return g_file_set_contents (cal_path, (const gchar *) cal, IMG_SIZE, NULL) &&
         select_profile (&session, dir, 150, selected, &elapsed, &bad) == PROFILE_VDM;
}

static int
run_self_test (void)
{
  g_autofree gchar *tmp = g_dir_make_tmp ("egis0575-replay-selftest-XXXXXX", NULL);
  if (!tmp)
    {
      fprintf (stderr, "FAIL: g_dir_make_tmp\n");
      return 1;
    }

  uint8_t bg[IMG_SIZE], pat[IMG_SIZE], pat_centered[IMG_SIZE], noise[IMG_SIZE];
  synth_idle_frame (bg, 0);
  synth_pattern_frame (pat, 0);
  synth_noise_frame (noise, 1337);
  for (int i = 0; i < IMG_SIZE; i++)
    pat_centered[i] = (uint8_t) CLAMP (128 + (int) pat[i] - (int) bg[i], 0, 255);

  g_autofree gchar *fp3_path = g_build_filename (tmp, "template.fp3", NULL);
  g_autofree gchar *same_dir = g_build_filename (tmp, "sess-0001-same", NULL);
  g_autofree gchar *other_dir = g_build_filename (tmp, "sess-0002-other", NULL);

  int failed = 0;
  if (!write_synth_fp3 (fp3_path, pat_centered, EGIS0575_ENGINE_INPUT_CENTERED))
    {
      fprintf (stderr, "FAIL: write_synth_fp3\n");
      failed = 1;
    }
  if (!failed && !write_synth_session (same_dir, bg, pat, "same\n"))
    {
      fprintf (stderr, "FAIL: write_synth_session(same)\n");
      failed = 1;
    }
  if (!failed && !write_synth_session (other_dir, bg, noise, "other\n"))
    {
      fprintf (stderr, "FAIL: write_synth_session(other)\n");
      failed = 1;
    }

  Gallery gal = { 0 };
  SessionData s_same = { 0 }, s_other = { 0 };
  if (!failed)
    {
      if (!load_gallery (fp3_path, &gal) || gal.n_groups != 1 || gal.tagged_input != INPUT_CENTERED)
        {
          fprintf (stderr, "FAIL: load_gallery\n");
          failed = 1;
        }
    }
  if (!failed && (!load_session_dir (same_dir, &s_same) || !load_session_dir (other_dir, &s_other)))
    {
      fprintf (stderr, "FAIL: load_session_dir\n");
      failed = 1;
    }

  if (!failed)
    {
      Policy base = { INPUT_AUTO, QUALITY_NONE, 0, 0, SETTLE_DEFAULT_MS, 0, "base" };
      Policy adapt = { INPUT_AUTO, QUALITY_NONE, 0, 1, SETTLE_DEFAULT_MS, 0, "adapt" };
      Policy rescue = { INPUT_AUTO, QUALITY_NONE, 1, 0, SETTLE_DEFAULT_MS, 0, "rescue" };
      Policy bgavg = { INPUT_AUTO, QUALITY_NONE, 0, 0, SETTLE_DEFAULT_MS, 1, "bgavg" };

      PolicyResult r_same = replay_session (&gal, &s_same, &base, NULL);
      PolicyResult r_adapt = replay_session (&gal, &s_same, &adapt, NULL);
      PolicyResult r_rescue = replay_session (&gal, &s_same, &rescue, NULL);
      PolicyResult r_bgavg = replay_session (&gal, &s_same, &bgavg, NULL);
      PolicyResult r_other = replay_session (&gal, &s_other, &base, NULL);
      PolicyResult r_other_avg = replay_session (&gal, &s_other, &bgavg, NULL);
      ShadowDiag diag = { 0 };
      compute_shadow_diag (&s_same, NULL, &diag);

      if (r_same.verdict != VERDICT_MATCH || r_same.best_score < MATCH_SCORE_GATE ||
          r_same.best_votes < MATCH_VOTES_GATE)
        {
          fprintf (stderr, "FAIL: expected MATCH for same pattern (got %s score=%d votes=%d)\n",
                   verdict_long (r_same.verdict), r_same.best_score, r_same.best_votes);
          failed = 1;
        }
      if (r_adapt.verdict != VERDICT_MATCH || r_adapt.latency_ms >= r_same.latency_ms)
        {
          fprintf (stderr, "FAIL: adaptive settle did not finish earlier (%lld vs %lld)\n",
                   (long long) r_adapt.latency_ms, (long long) r_same.latency_ms);
          failed = 1;
        }
      if (r_rescue.verdict != VERDICT_MATCH)
        {
          fprintf (stderr, "FAIL: rescue policy rejected matching pattern\n");
          failed = 1;
        }
      if (r_bgavg.verdict != VERDICT_MATCH)
        {
          fprintf (stderr, "FAIL: bg-avg policy rejected matching pattern\n");
          failed = 1;
        }
      if (r_other.verdict == VERDICT_MATCH || r_other_avg.verdict == VERDICT_MATCH)
        {
          fprintf (stderr, "FAIL: impostor noise matched! score=%d/%d votes=%d/%d\n",
                   r_other.best_score, r_other_avg.best_score,
                   r_other.best_votes, r_other_avg.best_votes);
          failed = 1;
        }
      if (diag.max_ad80 < 0 || s_same.fill_mean != 122 || s_same.label != LABEL_SAME ||
          s_other.label != LABEL_OTHER)
        {
          fprintf (stderr, "FAIL: metadata/shadow diag mismatch\n");
          failed = 1;
        }
    }

  gallery_clear (&gal);
  session_clear (&s_same);
  session_clear (&s_other);

  if (!failed && !test_v7_replay (same_dir, fp3_path))
    {
      fprintf (stderr, "FAIL: v7 profile replay\n");
      failed = 1;
    }

  /* Clean temp files. */
  const char *sub[2] = { same_dir, other_dir };
  for (int d = 0; d < 2; d++)
    {
      GDir *gd = g_dir_open (sub[d], 0, NULL);
      if (gd)
        {
          const gchar *fn;
          while ((fn = g_dir_read_name (gd)) != NULL)
            {
              g_autofree gchar *p = g_build_filename (sub[d], fn, NULL);
              g_remove (p);
            }
          g_dir_close (gd);
        }
      g_rmdir (sub[d]);
    }
  g_remove (fp3_path);
  g_rmdir (tmp);

  if (failed)
    return 1;
  printf ("PASS: egis0575-replay self-test (FP3 v6/v7, both geometries, settle/adaptive/rescue, impostor reject, shadow 3.7.2.1)\n");
  return 0;
}

/* ------------------------------------------------------------------- CLI */

static void
usage (const char *prog)
{
  fprintf (stderr,
           "Usage:\n"
           "  %s --print <template.fp3|storage.variant> <sessions-dir> [options]\n"
           "  %s --compare-geometry <sessions-dir> [--settle-ms N]\n"
           "  %s --self-test\n\n"
           "Options:\n"
           "  --compare                 Compare 5 policies side-by-side + diff list\n"
           "  --input auto|centered|raw|profile\n"
           "  --quality none|native|ad80\n"
           "  --rescue                  Enable Windows FUN_18000a6c0 rescue branch\n"
           "  --adaptive-settle         Enable adaptive settle (150ms early check)\n"
           "  --settle-ms N             Fixed settle window in ms (default: 250)\n"
           "  --bg-avg                  Average low-spread warmup + idle background frames\n"
           "  --bad-mask FILE           Optional 5356-byte bad-pixel mask for 3.7.2.1 stages\n"
           "  --self-test               Run synthetic-only regression self-test\n",
           prog, prog, prog);
}

static char **
collect_session_dirs (const char *root, int *out_n)
{
  *out_n = 0;
  g_autofree gchar *direct_tsv = g_build_filename (root, "session.tsv", NULL);
  if (g_file_test (direct_tsv, G_FILE_TEST_IS_REGULAR))
    {
      char **list = malloc (sizeof (char *));
      list[0] = g_strdup (root);
      *out_n = 1;
      return list;
    }

  GDir *gd = g_dir_open (root, 0, NULL);
  if (!gd)
    return NULL;

  int cap = 32, n = 0;
  char **list = malloc ((size_t) cap * sizeof (char *));
  const gchar *entry;
  while ((entry = g_dir_read_name (gd)) != NULL)
    {
      g_autofree gchar *sub = g_build_filename (root, entry, NULL);
      g_autofree gchar *tsv = g_build_filename (sub, "session.tsv", NULL);
      if (!g_file_test (tsv, G_FILE_TEST_IS_REGULAR))
        continue;
      if (n >= cap)
        {
          cap *= 2;
          list = realloc (list, (size_t) cap * sizeof (char *));
        }
      list[n++] = g_strdup (sub);
    }
  g_dir_close (gd);

  qsort (list, (size_t) n, sizeof (char *), cmp_strptr);
  *out_n = n;
  return list;
}

/* Same selected pixels, two independent extractions, no template and no
 * cross-geometry match. Publish aggregate counts only. */
static int
compare_geometry (const char *root, int settle_ms)
{
  int n = 0, stages[PROFILE_N] = { 0 }, usable[2] = { 0 }, extracted[2] = { 0 };
  int masks = 0, nonempty = 0;
  uint64_t totals[2] = { 0 };
  char **dirs = collect_session_dirs (root, &n);
  if (!n)
    {
      free (dirs);
      fprintf (stderr, "No sessions available\n");
      return 1;
    }
  for (int i = 0; i < n; i++)
    {
      SessionData s = { 0 };
      uint8_t pixels[IMG_SIZE];
      uint32_t bad = 0;
      int64_t elapsed;
      ProfileStage stage = PROFILE_MISSING;

      if (load_session_dir (dirs[i], &s))
        stage = select_profile (&s, dirs[i], settle_ms, pixels, &elapsed, &bad);
      stages[stage]++;
      masks += stage > PROFILE_MASK;
      nonempty += bad > 0;
      if (stage == PROFILE_SELECTED)
        for (int j = 0; j < 2; j++)
          {
            Egis0575EFeatureSet set = { 0 };
            if (!egis0575_e_extract_geometry (pixels, &set, j ? EGIS0575_E_GEOMETRY_SENSOR :
                                               EGIS0575_E_GEOMETRY_LOCAL, 0))
              {
                extracted[j]++;
                totals[j] += set.count;
                usable[j] += set.count >= LIVE_MIN_FEATS;
              }
            engine_set_clear (&set);
          }
      secure_wipe (pixels, sizeof pixels);
      session_clear (&s);
      g_free (dirs[i]);
    }
  free (dirs);
  printf ("Offline only: no upload ACK, gallery or identity inference. NBIS=" V7_NBIS " settle=%dms\n"
          "sessions=%d missing=%d vdm_reject=%d mask_reject=%d masks=%d nonempty=%d "
          "no_press=%d incomplete=%d down_failed=%d nbis_reject=%d repair_failed=%d selected=%d\n",
          settle_ms, n, stages[PROFILE_MISSING], stages[PROFILE_VDM], stages[PROFILE_MASK],
          masks, nonempty, stages[PROFILE_NO_PRESS], stages[PROFILE_INCOMPLETE],
          stages[PROFILE_DOWN], stages[PROFILE_NBIS], stages[PROFILE_REPAIR], stages[PROFILE_SELECTED]);
  for (int j = 0; j < 2; j++)
    printf ("%s extracted=%d live_min_11=%d mean_features=%.2f\n", j ? "180x91" : "308x154",
            extracted[j], usable[j], extracted[j] ? (double) totals[j] / extracted[j] : 0.0);
  return extracted[0] && extracted[1] ? 0 : 1;
}

int
main (int argc, char **argv)
{
#ifdef EGIS0575_REPLAY_NBIS
  g_unsetenv ("EGIS0575_DISABLE_STRETCH");
#endif
  const char *print_path = NULL;
  const char *sessions_path = NULL;
  const char *bad_mask_path = NULL;
  int compare_mode = 0;
  int geometry_mode = 0;
  int self_test = 0;
  Policy single = {
    .input_mode = INPUT_AUTO,
    .quality_mode = QUALITY_NONE,
    .rescue = 0,
    .adaptive_settle = 0,
    .settle_ms = SETTLE_DEFAULT_MS,
    .bg_avg = 0,
    .name = "custom",
  };

  for (int i = 1; i < argc; i++)
    {
      if (strcmp (argv[i], "--self-test") == 0)
        self_test = 1;
      else if (strcmp (argv[i], "--compare") == 0)
        compare_mode = 1;
      else if (strcmp (argv[i], "--compare-geometry") == 0)
        geometry_mode = 1;
      else if (strcmp (argv[i], "--rescue") == 0)
        single.rescue = 1;
      else if (strcmp (argv[i], "--adaptive-settle") == 0)
        single.adaptive_settle = 1;
      else if (strcmp (argv[i], "--bg-avg") == 0)
        single.bg_avg = 1;
      else if (strcmp (argv[i], "--print") == 0 && i + 1 < argc)
        print_path = argv[++i];
      else if (strcmp (argv[i], "--bad-mask") == 0 && i + 1 < argc)
        bad_mask_path = argv[++i];
      else if (strcmp (argv[i], "--settle-ms") == 0 && i + 1 < argc)
        {
          guint64 value;
          if (!g_ascii_string_to_unsigned (argv[++i], 10, 0, TURN_TIMEOUT_MS, &value, NULL))
            return 2;
          single.settle_ms = (int) value;
        }
      else if (strcmp (argv[i], "--input") == 0 && i + 1 < argc)
        {
          const char *v = argv[++i];
          if (strcmp (v, "auto") == 0) single.input_mode = INPUT_AUTO;
          else if (strcmp (v, "centered") == 0) single.input_mode = INPUT_CENTERED;
          else if (strcmp (v, "raw") == 0) single.input_mode = INPUT_RAW;
          else if (strcmp (v, "profile") == 0) single.input_mode = INPUT_PROFILE;
          else { usage (argv[0]); return 2; }
        }
      else if (strcmp (argv[i], "--quality") == 0 && i + 1 < argc)
        {
          const char *v = argv[++i];
          if (strcmp (v, "none") == 0) single.quality_mode = QUALITY_NONE;
          else if (strcmp (v, "native") == 0) single.quality_mode = QUALITY_NATIVE;
          else if (strcmp (v, "ad80") == 0) single.quality_mode = QUALITY_AD80;
          else { usage (argv[0]); return 2; }
        }
      else if (strcmp (argv[i], "-h") == 0 || strcmp (argv[i], "--help") == 0)
        {
          usage (argv[0]);
          return 0;
        }
      else if (argv[i][0] != '-' && !sessions_path)
        sessions_path = argv[i];
      else
        {
          usage (argv[0]);
          return 2;
        }
    }

  if (self_test)
    {
      if (argc != 2)
        {
          fprintf (stderr, "--self-test refuses --print or real session paths\n");
          return 2;
        }
      return run_self_test ();
    }

  if (geometry_mode && sessions_path && !print_path && !bad_mask_path && !compare_mode &&
      single.input_mode == INPUT_AUTO && single.quality_mode == QUALITY_NONE &&
      !single.rescue && !single.adaptive_settle && !single.bg_avg)
    return compare_geometry (sessions_path, single.settle_ms);
  if (geometry_mode || !print_path || !sessions_path)
    {
      usage (argv[0]);
      return 2;
    }

  Gallery gal = { 0 };
  if (!load_gallery (print_path, &gal))
    {
      fprintf (stderr, "Failed to load v5/v6/v7 gallery from %s\n", print_path);
      return 1;
    }

  if (egis0575_is_profile (gal.policy) &&
      (compare_mode || bad_mask_path || single.input_mode != INPUT_AUTO ||
       single.quality_mode != QUALITY_NONE || single.rescue || single.adaptive_settle))
    {
      fprintf (stderr, "v7 requires its stored profile, recorded idle frames and fixed settling\n");
      gallery_clear (&gal);
      return 2;
    }

  uint8_t bad_mask_buf[IMG_SIZE];
  const uint8_t *bad_mask = NULL;
  if (bad_mask_path)
    {
      if (!read_exact_bin (bad_mask_path, bad_mask_buf, IMG_SIZE))
        {
          fprintf (stderr, "Failed to read 5356-byte bad mask: %s\n", bad_mask_path);
          gallery_clear (&gal);
          return 1;
        }
      bad_mask = bad_mask_buf;
    }

  int n_dirs = 0;
  char **dirs = collect_session_dirs (sessions_path, &n_dirs);
  if (!dirs || n_dirs == 0)
    {
      fprintf (stderr, "No replay sessions found under %s\n", sessions_path);
      gallery_clear (&gal);
      free (dirs);
      return 1;
    }

  printf ("Gallery: %s (%u groups, tagged_input=%s)\n",
          gal.source, gal.n_groups,
          gal.policy == EGIS0575_ENGINE_INPUT_PROFILE_SENSOR ? "profile-180" :
          gal.policy == EGIS0575_ENGINE_INPUT_PROFILE_LOCAL ? "profile-308" :
          gal.tagged_input == INPUT_CENTERED ? "centered" : "raw");
  printf ("Sessions: %d (from %s)\n\n", n_dirs, sessions_path);
  if (egis0575_is_profile (gal.policy))
    printf ("v7 offline only: no upload ACK, NBIS=" V7_NBIS "; shadow columns use a separate diagnostic transform.\n");
  else
    printf ("v5/v6 offline only: NBIS omitted.\n");

  Policy compare_policies[5] = {
    { INPUT_AUTO,     QUALITY_NONE,   0, 0, SETTLE_DEFAULT_MS, 0, "base" },
    { INPUT_AUTO,     QUALITY_NONE,   1, 0, SETTLE_DEFAULT_MS, 0, "rescue" },
    { INPUT_AUTO,     QUALITY_NONE,   0, 1, SETTLE_DEFAULT_MS, 0, "adapt" },
    { INPUT_RAW,      QUALITY_NONE,   0, 0, SETTLE_DEFAULT_MS, 0, "raw" },
    { INPUT_AUTO,     QUALITY_NATIVE, 0, 0, SETTLE_DEFAULT_MS, 0, "nat-q3" },
  };
  const Policy *pols = compare_mode ? compare_policies : &single;
  int n_pols = compare_mode ? 5 : 1;

  int match_cnt[5][3] = { { 0 } };
  int nomatch_cnt[5][3] = { { 0 } };
  int retry_cnt[5][3] = { { 0 } };
  int max_other_score[5] = { 0 };
  int max_other_votes[5] = { 0 };
  int64_t *latencies[5] = { NULL };
  int lat_n[5] = { 0 };
  for (int p = 0; p < n_pols; p++)
    latencies[p] = calloc ((size_t) n_dirs, sizeof (int64_t));

  GString *diffs = g_string_new ("");

  if (compare_mode)
    printf ("%-26s %-5s | %-13s %-13s %-13s %-13s %-13s | shadow(cls/ad80/rb/a55c)\n",
            "session", "lbl", "base", "rescue", "adapt", "raw", "nat-q3");
  else
    printf ("%-26s %-5s | %-8s %-6s %-6s %-6s %-7s | shadow(cls/ad80/rb/a55c)\n",
            "session", "lbl", "verdict", "probes", "score", "votes", "lat_ms");

  for (int i = 0; i < n_dirs; i++)
    {
      SessionData s = { 0 };
      if (!load_session_dir (dirs[i], &s))
        continue;

      ShadowDiag diag = { 0 };
      compute_shadow_diag (&s, bad_mask, &diag);

      PolicyResult pr[5];
      for (int p = 0; p < n_pols; p++)
        {
          pr[p] = egis0575_is_profile (gal.policy) ? replay_v7 (&gal, &s, dirs[i], single.settle_ms) :
                  replay_session (&gal, &s, &pols[p], bad_mask);
          int lb = (int) s.label;
          if (pr[p].verdict == VERDICT_MATCH)
            {
              match_cnt[p][lb]++;
              if (pr[p].latency_ms >= 0)
                latencies[p][lat_n[p]++] = pr[p].latency_ms;
            }
          else if (pr[p].verdict == VERDICT_NO_MATCH)
            nomatch_cnt[p][lb]++;
          else
            retry_cnt[p][lb]++;

          if (s.label == LABEL_OTHER)
            {
              if (pr[p].best_score > max_other_score[p])
                max_other_score[p] = pr[p].best_score;
              if (pr[p].max_votes > max_other_votes[p])
                max_other_votes[p] = pr[p].max_votes;
            }
        }

      if (compare_mode)
        {
          printf ("%-26s %-5s |", s.name, label_str (s.label));
          int any_diff = 0;
          for (int p = 0; p < n_pols; p++)
            {
              printf (" %s:%4d/%2d %3lld",
                      verdict_short (pr[p].verdict), pr[p].best_score, pr[p].best_votes,
                      (long long) (pr[p].latency_ms >= 0 ? pr[p].latency_ms : -1));
              if (p > 0 && pr[p].verdict != pr[0].verdict)
                any_diff = 1;
            }
          printf (" | c=%d q=%d rb=%d sel=%d\n",
                  diag.best_native_class, diag.max_ad80, diag.max_ridge_bands, diag.select_outcome);
          if (any_diff)
            {
              g_string_append_printf (diffs, "  %s (lbl=%s): base=%s(%d/%d)",
                                      s.name, label_str (s.label),
                                      verdict_short (pr[0].verdict),
                                      pr[0].best_score, pr[0].best_votes);
              for (int p = 1; p < n_pols; p++)
                if (pr[p].verdict != pr[0].verdict)
                  g_string_append_printf (diffs, "  %s=%s(%d/%d)",
                                          pols[p].name, verdict_short (pr[p].verdict),
                                          pr[p].best_score, pr[p].best_votes);
              g_string_append_c (diffs, '\n');
            }
        }
      else
        {
          printf ("%-26s %-5s | %-8s %-6d %-6d %-6d %-7lld | c=%d q=%d rb=%d sel=%d\n",
                  s.name, label_str (s.label),
                  verdict_long (pr[0].verdict), pr[0].probes,
                  pr[0].best_score, pr[0].best_votes, (long long) pr[0].latency_ms,
                  diag.best_native_class, diag.max_ad80, diag.max_ridge_bands, diag.select_outcome);
        }

      session_clear (&s);
    }

  printf ("\nSummary:\n");
  for (int p = 0; p < n_pols; p++)
    {
      int tot_m = match_cnt[p][0] + match_cnt[p][1] + match_cnt[p][2];
      int tot_n = nomatch_cnt[p][0] + nomatch_cnt[p][1] + nomatch_cnt[p][2];
      int tot_r = retry_cnt[p][0] + retry_cnt[p][1] + retry_cnt[p][2];
      int64_t p50 = -1, p95 = -1;
      if (lat_n[p] > 0)
        {
          qsort (latencies[p], (size_t) lat_n[p], sizeof (int64_t), cmp_int64);
          p50 = latencies[p][(lat_n[p] - 1) / 2];
          p95 = latencies[p][((lat_n[p] - 1) * 95) / 100];
        }
      printf ("  %-8s total M/N/R=%d/%d/%d  lat(p50/p95)=%lld/%lldms",
              pols[p].name, tot_m, tot_n, tot_r, (long long) p50, (long long) p95);
      int same_tot = match_cnt[p][LABEL_SAME] + nomatch_cnt[p][LABEL_SAME] + retry_cnt[p][LABEL_SAME];
      int other_tot = match_cnt[p][LABEL_OTHER] + nomatch_cnt[p][LABEL_OTHER] + retry_cnt[p][LABEL_OTHER];
      if (same_tot > 0)
        printf ("  same=%d/%d", match_cnt[p][LABEL_SAME], same_tot);
      if (other_tot > 0)
        printf ("  other_FA=%d/%d(max=%d/%d)",
                match_cnt[p][LABEL_OTHER], other_tot, max_other_score[p], max_other_votes[p]);
      printf ("\n");
    }

  if (compare_mode && diffs->len > 0)
    printf ("\nVerdict diffs vs base:\n%s", diffs->str);
  else if (compare_mode)
    printf ("\nVerdict diffs vs base: (none)\n");

  g_string_free (diffs, TRUE);
  for (int p = 0; p < n_pols; p++)
    free (latencies[p]);
  for (int i = 0; i < n_dirs; i++)
    g_free (dirs[i]);
  free (dirs);
  gallery_clear (&gal);
  return 0;
}
