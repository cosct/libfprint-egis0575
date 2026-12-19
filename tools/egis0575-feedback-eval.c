/*
 * Offline verify-policy replay, not an estimate of FAR/FRR or a safety proof.
 * Historical scores/counts from before the one-to-one matcher and feedback
 * guards are non-authoritative for this policy; they require fresh evaluation.
 *
 * Method (mirrors dev_verify/finalize_verify/feedback_teach in
 * libfprint/libfprint/drivers/egis0575/egis0575.c):
 *   - group runs by identical enrolled gallery (byte hash of gallery dumps),
 *     then replay chronologically (dir mtime, name order to break ties);
 *   - baseline always uses strict scores and the immutable enrolled frames;
 *   - selected policy defaults to strict/no feedback. --second-chance alone
 *     opts into the relaxed agreement retry (strict best still >=335);
 *     --feedback alone opts into in-memory gallery adaptation;
 *   - replay up to six available probes in capture order, stopping on the
 *     first match (the driver's capture limit also applies to old recordings).
 *     A run's reported score belongs to a matching probe if one exists, not
 *     to an independently higher-scoring failing probe;
 *   - teaching requires that the selected teaching probe itself strictly
 *     matches the immutable n_enrolled subset: best >=365 and >=2 original
 *     frames scoring >=150. Taught-only or relaxed agreement cannot teach.
 *     Recheck these gates in teach(), then reject exact repeats (any feature
 *     order) or scores >=650 over all pooled frames;
 *     cap at 16 frames, FIFO among taught frames only, never evict originals;
 *   - compare actual run verdicts with baseline. Cross-session strict score
 *     maxima are diagnostics only (sessions may contain the same finger).
 *
 * Replay cannot recover probes absent from the recording, reproduce capture
 * quality gates, or model the driver's process lifetime/per-print cache LRU.
 * Gallery sizes are read from each session, not assumed to be 12. No identity
 * labels are inferred from scores, so acceptance changes are not FAR claims.
 * Default driver settings are mirrored; custom enroll-dedup settings are not.
 * Runs without gallery dumps may use --storage: runs at/after the template
 * file's mtime are assigned to it. This is an association heuristic only.
 * Stored galleries must pass the driver's v3 feature validation. PGM replay
 * instead extracts from the recorded pixels as-is: it cannot establish that
 * historical images used v3 signed-centered preprocessing or are compatible
 * with a v3 stored gallery. Storage validation is not PGM pipeline validation.
 *
 * Usage (experimental modes must be explicit; environment variables ignored):
 *   egis0575-feedback-eval [datasets-dir] [--storage test-storage.variant]
 *   egis0575-feedback-eval [datasets-dir] --feedback [--second-chance]
 *   egis0575-feedback-eval --self-test   (synthetic features/temp storage only)
 * Build/test without reading datasets (from the repository root):
 *   make -C tools egis0575-feedback-eval
 *   tools/egis0575-feedback-eval --self-test
 *
 * Copyright (C) 2026 cosct <cosct@outlook.com>
 * Copyright (C) 2026 fprintdriver research contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 */

#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include <glib.h>
#include <glib/gstdio.h>

#include "../libfprint/libfprint/drivers/egis0575/egis0575-matcher.h"

/* Driver constants (egis0575.c) replicated for the simulation. */
#define TEACH_MARGIN       30   /* EGIS0575_VERIFY_FEEDBACK_MIN_MARGIN */
#define GALLERY_MAX_FRAMES 16   /* EGIS0575_VERIFY_FEEDBACK_MAX_FRAMES */
#define DEDUP_GATE         650  /* EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT */
#define VERIFY_PROBE_FRAMES 6  /* EGIS0575_VERIFY_PROBE_FRAMES */

#define TEACH_SCORE (EGIS0575_M_MATCH_THRESHOLD + TEACH_MARGIN)

#define MAX_GALLERY 64   /* unpack_feature_frames tolerates up to 64 */
#define MAX_PROBES   32

typedef struct
{
  char               name[128];
  long long          mtime;
  int                n_probes;
  Egis0575MFeatureSet probes[MAX_PROBES];
  int                session;     /* index into sessions[], -1 = unscorable */
  /* results */
  int                base_best;
  int                base_match;
  int                base_probes; /* actually evaluated before early exit */
  int                fb_best;
  int                fb_match;    /* verdict under the explicitly selected policy */
  int                fb_probes;
  int                taught_this_run;
  int                sc_rescued;  /* verdict flipped by the second-chance retry */
} Run;

typedef struct
{
  uint64_t           hash;
  char               label[128];
  int                n_enrolled;
  Egis0575MFeatureSet enrolled[MAX_GALLERY];
  /* simulation state */
  int                n_frames;
  Egis0575MFeatureSet frames[MAX_GALLERY];
  int                n_runs;
  int                taught_total;
} Session;

typedef struct
{
  const char *datasets;
  const char *storage;
  int         feedback;
  int         second_chance;
  int         self_test;
  int         help;
} Options;

typedef struct
{
  int best;
  int matched;
  int rescued;
  int n_evaluated;
  int teach_probe;  /* index of the best original-strict matching probe, or -1 */
} Replay;

static Run      runs[256];
static int      n_runs;
static Session  sessions[16];
static int      n_sessions;

/* ---------------------------------------------------------------- PGM IO */

static int
pgm_next_token (FILE *f, char *buf, size_t len)
{
  int c;

  for (;;)
    {
      c = fgetc (f);
      if (c == EOF)
        return 0;
      if (c == '#')
        {
          while (c != EOF && c != '\n')
            c = fgetc (f);
          continue;
        }
      if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
        break;
    }

  size_t n = 0;
  while (c != EOF && c != ' ' && c != '\t' && c != '\r' && c != '\n' && c != '#')
    {
      if (n + 1 < len)
        buf[n++] = (char) c;
      c = fgetc (f);
    }
  if (c != EOF)
    ungetc (c, f);
  buf[n] = '\0';
  return n > 0;
}

static unsigned char *
load_pgm (const char *path, int *w, int *h)
{
  FILE *f = fopen (path, "rb");
  char tok[32];
  int maxv;

  if (!f)
    return NULL;
  if (!pgm_next_token (f, tok, sizeof (tok)) || strcmp (tok, "P5") != 0 ||
      !pgm_next_token (f, tok, sizeof (tok)) || (*w = atoi (tok)) <= 0 ||
      !pgm_next_token (f, tok, sizeof (tok)) || (*h = atoi (tok)) <= 0 ||
      !pgm_next_token (f, tok, sizeof (tok)) || (maxv = atoi (tok)) != 255)
    {
      fclose (f);
      return NULL;
    }
  {
    int t = fgetc (f);
    if (t == '\r')
      {
        int t2 = fgetc (f);
        if (t2 != '\n')
          ungetc (t2, f);
      }
  }
  size_t npix = (size_t) *w * *h;
  unsigned char *data = malloc (npix);
  if (!data || fread (data, 1, npix, f) != npix)
    {
      free (data);
      fclose (f);
      return NULL;
    }
  fclose (f);
  return data;
}

/* ------------------------------------------------------------ simulations */

static int
score_vs (const Egis0575MFeatureSet *probe, const Egis0575MFeatureSet *frame)
{
  return egis0575_m_score (probe, frame, NULL);
}

/* Mirror the driver's order-independent, one-to-one exact-frame equality.
 * Scores alone miss exact repeats when tied descriptors suppress NN votes. */
static int
feature_frames_equal (const Egis0575MFeatureSet *a, const Egis0575MFeatureSet *b)
{
  gboolean used[EGIS0575_M_MAX_FEATURES] = { FALSE };

  if (a->n != b->n || a->n < 0 || a->n > EGIS0575_M_MAX_FEATURES)
    return 0;
  for (int i = 0; i < a->n; i++)
    {
      int j;

      for (j = 0; j < b->n; j++)
        if (!used[j] && a->f[i].x == b->f[j].x && a->f[i].y == b->f[j].y &&
            a->f[i].orient == b->f[j].orient &&
            memcmp (a->f[i].desc, b->f[j].desc, EGIS0575_M_DESC_BYTES) == 0)
          {
            used[j] = TRUE;
            break;
          }
      if (j == b->n)
        return 0;
    }
  return 1;
}

/* Driver verdict for one probe; relaxed agreement is an explicit opt-in. */
static int
probe_match (const Egis0575MFeatureSet *probe,
             const Egis0575MFeatureSet *gallery, int n_gallery,
             int allow_second_chance,
             int *best_out, int *agree_out, int *rescued_out)
{
  int best = 0, agree = 0;

  for (int g = 0; g < n_gallery; g++)
    {
      int s = score_vs (probe, &gallery[g]);
      if (s > best)
        best = s;
      if (s >= EGIS0575_M_AGREE_SCORE)
        agree++;
    }

  /* Experimental driver analogue: strict best passes but agreement falls
   * short -> one re-match at the EGIS0575_M_SC_* tolerances. This is not a
   * claim that the resulting acceptance set has an unchanged FAR. */
  if (rescued_out)
    *rescued_out = 0;
  if (allow_second_chance &&
      best >= EGIS0575_M_MATCH_THRESHOLD && agree < EGIS0575_M_AGREE_FRAMES)
    {
      int relaxed = 0;

      for (int g = 0; g < n_gallery; g++)
        if (egis0575_m_score_ex (probe, &gallery[g], NULL,
                                 EGIS0575_M_SC_POS_TOL_PX,
                                 EGIS0575_M_SC_ANGLE_TOL_DEG) >= EGIS0575_M_AGREE_SCORE)
          relaxed++;
      if (relaxed >= EGIS0575_M_AGREE_FRAMES)
        {
          agree = relaxed;
          if (rescued_out)
            *rescued_out = 1;
        }
    }

  *best_out = best;
  *agree_out = agree;
  return best >= EGIS0575_M_MATCH_THRESHOLD && agree >= EGIS0575_M_AGREE_FRAMES;
}

/* Replay available captures as the driver would: stop at the first match.
 * Do not pair action-wide success with an unrelated highest failing probe. */
static Replay
replay (const Run *r, const Session *s, int feedback, int second_chance)
{
  Replay result = { .teach_probe = -1 };
  const Egis0575MFeatureSet *gallery = feedback ? s->frames : s->enrolled;
  int n_gallery = feedback ? s->n_frames : s->n_enrolled;
  int teach_best = 0;

  for (int p = 0; p < r->n_probes && p < VERIFY_PROBE_FRAMES; p++)
    {
      int best, agree, rescued;
      int matched = probe_match (&r->probes[p], gallery, n_gallery,
                                 second_chance, &best, &agree, &rescued);

      result.n_evaluated++;
      if (best > result.best)
        result.best = best;
      if (feedback)
        {
          int original_best, original_agree;

          if (probe_match (&r->probes[p], s->enrolled, s->n_enrolled, 0,
                           &original_best, &original_agree, NULL) &&
              original_best >= TEACH_SCORE && original_best > teach_best)
            {
              teach_best = original_best;
              result.teach_probe = p;
            }
        }
      if (matched)
        {
          result.best = best;  /* matching probe, even if an earlier failure scored higher */
          result.matched = 1;
          result.rescued = rescued;
          break;
        }
    }
  return result;
}

/* feedback_teach(): independently recheck the very probe being taught against
 * immutable originals before dedup/FIFO. Never trust an action-wide score. */
static int
teach (Session *s, const Egis0575MFeatureSet *probe)
{
  int best, agree;

  if (s->n_enrolled >= GALLERY_MAX_FRAMES ||
      !probe_match (probe, s->enrolled, s->n_enrolled, 0, &best, &agree, NULL) ||
      best < TEACH_SCORE)
    return 0;

  for (int i = 0; i < s->n_frames; i++)
    if (feature_frames_equal (probe, &s->frames[i]) ||
        score_vs (probe, &s->frames[i]) >= DEDUP_GATE)
      return 0;

  if (s->n_frames >= GALLERY_MAX_FRAMES)
    {
      int n_taught = s->n_frames - s->n_enrolled;
      if (n_taught > 1)
        memmove (&s->frames[s->n_enrolled], &s->frames[s->n_enrolled + 1],
                 (n_taught - 1) * sizeof (Egis0575MFeatureSet));
      s->n_frames--;
    }

  s->frames[s->n_frames++] = *probe;
  return 1;
}

static uint64_t
fnv1a_file (const char *path, uint64_t h)
{
  FILE *f = fopen (path, "rb");
  unsigned char buf[4096];
  size_t n;

  if (!f)
    return h;
  while ((n = fread (buf, 1, sizeof (buf), f)) > 0)
    for (size_t i = 0; i < n; i++)
      {
        h ^= buf[i];
        h *= 1099511628211ULL;
      }
  fclose (f);
  return h;
}

static int
cmp_runs_by_mtime (const void *a, const void *b)
{
  const Run *ra = a, *rb = b;
  if (ra->mtime != rb->mtime)
    return (ra->mtime > rb->mtime) - (ra->mtime < rb->mtime);
  return strcmp (ra->name, rb->name);
}

/* ------------------------------------------------------- storage template */

/* The driver's persisted contract is v3 only, with default padded/resized
 * geometry: round the 103-pixel stride to 104, 52 rows, then resize 2x.
 * These bounds apply to stored features, not arbitrary PGM replay images. */
#define STORAGE_TEMPLATE_VERSION 3
#define STORAGE_FRAME_WIDTH  (104 * 2)
#define STORAGE_FRAME_HEIGHT (52 * 2)

/* Validate the complete gallery before publishing any of it to the caller.
 * Do not truncate oversized frames, skip bad features, or count repeated
 * coordinates/frames as independent evidence. Calibration is unused here;
 * like the driver, its length does not determine feature-gallery validity. */
static int
unpack_storage_frames (GVariant *data, Session *s)
{
  g_autoptr(GVariant) frames = NULL, calibration = NULL;
  g_autofree Egis0575MFeatureSet *sets = NULL;
  guint8 version;
  gsize n_frames;
  int result = 0;

  if (!g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaa(qqyay)ay)")))
    return 0;
  g_variant_get (data, "(y@aa(qqyay)@ay)", &version, &frames, &calibration);
  if (version != STORAGE_TEMPLATE_VERSION)
    return 0;
  n_frames = g_variant_n_children (frames);
  if (n_frames == 0 || n_frames > MAX_GALLERY)
    return 0;
  sets = g_new0 (Egis0575MFeatureSet, n_frames);

  for (gsize fi = 0; fi < n_frames; fi++)
    {
      g_autoptr(GVariant) frame = g_variant_get_child_value (frames, fi);
      gsize nf = g_variant_n_children (frame);

      if (nf < EGIS0575_M_MIN_FEATURES || nf > EGIS0575_M_MAX_FEATURES)
        goto out;
      for (gsize k = 0; k < nf; k++)
        {
          g_autoptr(GVariant) feature = g_variant_get_child_value (frame, k);
          g_autoptr(GVariant) descriptor = NULL;
          Egis0575MFeature *f = &sets[fi].f[k];
          gsize len = 0;
          const void *bytes;

          g_variant_get (feature, "(qqy@ay)", &f->x, &f->y, &f->orient, &descriptor);
          bytes = g_variant_get_fixed_array (descriptor, &len, 1);
          if (len != EGIS0575_M_DESC_BYTES || f->orient >= EGIS0575_M_N_ORIENT ||
              f->x >= STORAGE_FRAME_WIDTH || f->y >= STORAGE_FRAME_HEIGHT)
            goto out;
          for (gsize previous = 0; previous < k; previous++)
            if (f->x == sets[fi].f[previous].x && f->y == sets[fi].f[previous].y)
              goto out;
          memcpy (f->desc, bytes, EGIS0575_M_DESC_BYTES);
          sets[fi].n++;
        }
      for (gsize previous = 0; previous < fi; previous++)
        if (feature_frames_equal (&sets[fi], &sets[previous]))
          goto out;
    }
  memcpy (s->enrolled, sets, n_frames * sizeof (*sets));
  result = (int) n_frames;

out:
  /* The private decode buffer must not retain template material on either
   * success or rejection (same volatile wipe policy as the driver). */
  {
    volatile guint8 *wipe = (volatile guint8 *) sets;

    for (gsize i = 0; i < n_frames * sizeof (*sets); i++)
      wipe[i] = 0;
  }
  return result;
}

/* Parse one enrolled print from examples' test-storage.variant:
 * vardict{key -> ay("FP3" + store((issbymsmsia{sv}v)))}, whose trailing
 * variant wraps the driver's v3 fpi-data "(yaa(qqyay)ay)".
 * Return a fully validated frame count, or <=0 without modifying Session. */
static int
load_storage_gallery (const char *path, Session *s)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = NULL;
  g_autoptr(GVariant) dict = NULL;
  gchar *contents = NULL;
  gsize length = 0;
  GVariant *next;
  GVariantIter iter;
  const gchar *key;

  if (!g_file_get_contents (path, &contents, &length, &error))
    {
      fprintf (stderr, "storage: %s\n", error->message);
      return -1;
    }
  bytes = g_bytes_new_take (contents, length);
  dict = g_variant_ref_sink (g_variant_new_from_bytes (G_VARIANT_TYPE_VARDICT, bytes, FALSE));
  if (!g_variant_is_normal_form (dict))
    return 0;

  g_variant_iter_init (&iter, dict);
  while (g_variant_iter_next (&iter, "{&sv}", &key, &next))
    {
      g_autoptr(GVariant) val = next;
      gsize plen = 0;
      const guchar *pdata;
      g_autoptr(GBytes) pbytes = NULL;
      g_autoptr(GVariant) raw = NULL, value = NULL, print_data = NULL, fpi = NULL;
      int n;

      if (!g_variant_is_of_type (val, G_VARIANT_TYPE ("ay")))
        continue;
      pdata = g_variant_get_fixed_array (val, &plen, 1);
      if (!pdata || plen < 4 || memcmp (pdata, "FP3", 3) != 0)
        continue;

      pbytes = g_bytes_new (pdata + 3, plen - 3);
      raw = g_variant_ref_sink (g_variant_new_from_bytes (G_VARIANT_TYPE ("(issbymsmsia{sv}v)"),
                                                         pbytes, FALSE));
      if (!g_variant_is_normal_form (raw))
        continue;
#if (G_BYTE_ORDER == G_BIG_ENDIAN)
      value = g_variant_byteswap (raw);
#else
      value = g_variant_ref (raw);
#endif
      print_data = g_variant_get_child_value (value, 9);
      fpi = g_variant_get_variant (print_data);

      /* fp_print_serialize boxes print->data twice ("v" slot + explicit
       * g_variant_new_variant). Peel remaining wrappers without copying
       * unrelated print metadata or leaking its maybe-string allocations. */
      while (g_variant_is_of_type (fpi, G_VARIANT_TYPE ("v")))
        {
          GVariant *inner = g_variant_get_variant (fpi);
          g_variant_unref (fpi);
          fpi = inner;
        }

      n = unpack_storage_frames (fpi, s);
      if (n > 0)
        {
          g_snprintf (s->label, sizeof (s->label), "storage:%s", key);
          return n;  /* one valid enrolled print per storage file in practice */
        }
    }
  return 0;
}

/* ------------------------------------------------------- CLI / self-tests */

static int
parse_options (int argc, char **argv, Options *out)
{
  int have_dataset = 0, positional_only = 0;

  *out = (Options) { .datasets = "datasets" };
  for (int i = 1; i < argc; i++)
    {
      if (!positional_only && strcmp (argv[i], "--") == 0)
        positional_only = 1;
      else if (!positional_only && strcmp (argv[i], "--feedback") == 0)
        out->feedback = 1;
      else if (!positional_only && strcmp (argv[i], "--second-chance") == 0)
        out->second_chance = 1;
      else if (!positional_only && strcmp (argv[i], "--self-test") == 0)
        out->self_test = 1;
      else if (!positional_only &&
               (strcmp (argv[i], "--help") == 0 || strcmp (argv[i], "-h") == 0))
        out->help = 1;
      else if (!positional_only && strcmp (argv[i], "--storage") == 0)
        {
          if (i + 1 >= argc || argv[i + 1][0] == '-')
            return 0;
          out->storage = argv[++i];
        }
      else if ((!positional_only && argv[i][0] == '-') || have_dataset)
        return 0;
      else
        {
          out->datasets = argv[i];
          have_dataset = 1;
        }
    }
  return !out->self_test ||
         (!have_dataset && !out->storage && !out->feedback && !out->second_chance);
}

static void
print_usage (FILE *out)
{
  fprintf (out,
           "Usage: egis0575-feedback-eval [datasets-dir] [--storage FILE]\n"
           "                               [--feedback] [--second-chance]\n"
           "       egis0575-feedback-eval --self-test\n"
           "       egis0575-feedback-eval --help\n\n"
           "Default: strict verdicts, immutable enrolled gallery, no feedback.\n"
           "Baseline is always strict/no feedback, regardless of opt-ins.\n"
           "  --feedback       Experimental in-memory teaching (driver:\n"
           "                   EGIS0575_VERIFY_FEEDBACK=1). The SAME probe must\n"
           "                   strictly match originals: best >=%d, >=%d frames\n"
           "                   >=%d, then dedup exact repeats or >=%d; cap %d.\n"
           "  --second-chance  Experimental relaxed agreement retry (driver:\n"
           "                   EGIS0575_SECOND_CHANCE=1); never qualifies teaching.\n"
           "  --storage FILE   Validated v3 gallery; associate runs after its mtime.\n"
           "                   Historical PGM/v3 pipeline compatibility is unknown.\n"
           "  --self-test      Generated features/temp storage only; no real inputs.\n\n"
           "Modes are CLI-only; environment variables do not enable them.\n"
           "Unlabelled replay/score changes are NOT FAR/FRR estimates. Historical\n"
           "results predating matcher/feedback guards are non-authoritative.\n",
           TEACH_SCORE, EGIS0575_M_AGREE_FRAMES, EGIS0575_M_AGREE_SCORE,
           DEDUP_GATE, GALLERY_MAX_FRAMES);
}

/* Deterministic artificial descriptors, never derived from images/templates. */
static void
synthetic_probe (Egis0575MFeatureSet *fs, int n, uint32_t seed)
{
  memset (fs, 0, sizeof (*fs));
  fs->n = n;
  for (int i = 0; i < n; i++)
    {
      fs->f[i].x = 20 + 20 * i;
      fs->f[i].y = 40 + 13 * i;
      for (int b = 0; b < EGIS0575_M_DESC_BYTES; b++)
        {
          seed ^= seed << 13;
          seed ^= seed >> 17;
          seed ^= seed << 5;
          fs->f[i].desc[b] = seed & 0xff;
        }
    }
}

static void
synthetic_frame (Egis0575MFeatureSet *frame,
                 const Egis0575MFeatureSet *probe, int target_score)
{
  *frame = *probe;
  for (int i = 0; i < frame->n; i++)
    {
      int contribution = target_score / frame->n + (i < target_score % frame->n);
      int distance = 128 - contribution;

      for (int bit = 0; bit < distance; bit++)
        frame->f[i].desc[bit / 8] ^= 1u << (bit % 8);
    }
}

static void
synthetic_session (Session *s, const Egis0575MFeatureSet *probe, int score0, int score1)
{
  memset (s, 0, sizeof (*s));
  s->n_enrolled = s->n_frames = 2;
  synthetic_frame (&s->enrolled[0], probe, score0);
  synthetic_frame (&s->enrolled[1], probe, score1);
  memcpy (s->frames, s->enrolled, 2 * sizeof (*s->frames));
}

typedef enum
{
  STORAGE_VALID,
  STORAGE_NO_FRAMES,
  STORAGE_TOO_MANY_FRAMES,
  STORAGE_NO_FEATURES,
  STORAGE_TOO_FEW_FEATURES,
  STORAGE_TOO_MANY_FEATURES,
  STORAGE_SHORT_DESCRIPTOR,
  STORAGE_LONG_DESCRIPTOR,
  STORAGE_BAD_ORIENTATION,
  STORAGE_BAD_X,
  STORAGE_BAD_Y,
  STORAGE_DUPLICATE_COORDINATES,
  STORAGE_DUPLICATE_FRAME,
  STORAGE_REORDERED_FRAME,
} SyntheticStorageCase;

/* Serialize only artificial features, including malformed cases that cannot
 * be represented by a bounded Egis0575MFeatureSet (e.g. 121 features). */
static GVariant *
synthetic_storage_data (guint8 version, const Egis0575MFeatureSet sets[2],
                        SyntheticStorageCase test)
{
  GVariantBuilder frames;
  int n_frames = test == STORAGE_NO_FRAMES ? 0 :
                 test == STORAGE_TOO_MANY_FRAMES ? MAX_GALLERY + 1 : 2;

  g_variant_builder_init (&frames, G_VARIANT_TYPE ("aa(qqyay)"));
  for (int fi = 0; fi < n_frames; fi++)
    {
      const Egis0575MFeatureSet *fs = &sets[fi % 2];
      int nf;

      if (test == STORAGE_DUPLICATE_FRAME || test == STORAGE_REORDERED_FRAME)
        fs = &sets[0];
      nf = fs->n;
      if (fi == 1)
        {
          if (test == STORAGE_NO_FEATURES)
            nf = 0;
          else if (test == STORAGE_TOO_FEW_FEATURES)
            nf = EGIS0575_M_MIN_FEATURES - 1;
          else if (test == STORAGE_TOO_MANY_FEATURES)
            nf = EGIS0575_M_MAX_FEATURES + 1;
        }
      g_variant_builder_open (&frames, G_VARIANT_TYPE ("a(qqyay)"));
      for (int k = 0; k < nf; k++)
        {
          int index = fi == 1 && test == STORAGE_REORDERED_FRAME ? nf - 1 - k : k;
          Egis0575MFeature feature = fs->f[index % fs->n];
          guint8 descriptor[EGIS0575_M_DESC_BYTES + 1] = { 0 };
          gsize len = EGIS0575_M_DESC_BYTES;

          if (test == STORAGE_TOO_MANY_FRAMES)
            feature.desc[0] ^= fi / 2;  /* distinct frames, even beyond the cap */
          if (fi == 1 && test == STORAGE_TOO_MANY_FEATURES)
            {
              /* All 121 coordinates are distinct and in range: truncating
               * to 120 must not accidentally reject for another defect. */
              feature.x = (k % 13) * 16;
              feature.y = (k / 13) * 10;
            }
          if (fi == 1 && k == 0)
            {
              if (test == STORAGE_SHORT_DESCRIPTOR)
                len--;
              else if (test == STORAGE_LONG_DESCRIPTOR)
                len++;
              else if (test == STORAGE_BAD_ORIENTATION)
                feature.orient = EGIS0575_M_N_ORIENT;
              else if (test == STORAGE_BAD_X)
                feature.x = 208;  /* driver's padded 104-pixel width, resized 2x */
              else if (test == STORAGE_BAD_Y)
                feature.y = 104;  /* driver's 52 rows, resized 2x */
            }
          if (fi == 1 && k == 1 && test == STORAGE_DUPLICATE_COORDINATES)
            {
              feature.x = fs->f[0].x;
              feature.y = fs->f[0].y;
            }
          memcpy (descriptor, feature.desc, EGIS0575_M_DESC_BYTES);
          g_variant_builder_add (&frames, "(qqy@ay)", feature.x, feature.y,
                                 feature.orient,
                                 g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                            descriptor, len, 1));
        }
      g_variant_builder_close (&frames);
    }
  if (version == 1)
    return g_variant_ref_sink (g_variant_new ("(y@aa(qqyay))", version,
                                             g_variant_builder_end (&frames)));
  return g_variant_ref_sink (g_variant_new ("(y@aa(qqyay)@ay)", version,
                                           g_variant_builder_end (&frames),
                                           g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                                      NULL, 0, 1)));
}

/* Full examples/storage.c -> fp_print_serialize envelope, with the extra
 * variant layer used for FPI_PRINT_RAW. No external template is consulted. */
static gboolean
write_synthetic_storage (const char *path, GVariant *fpi)
{
  GVariantBuilder dict;
  g_autoptr(GVariant) print = NULL, storage = NULL;
  g_autofree guint8 *bytes = NULL;
  gsize len;

  print = g_variant_ref_sink (g_variant_new ("(issbymsmsi@a{sv}v)",
                                             1, "egis0575", "synthetic-device", FALSE,
                                             1, NULL, NULL, G_MININT32,
                                             g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0),
                                             g_variant_new_variant (fpi)));
#if (G_BYTE_ORDER == G_BIG_ENDIAN)
  {
    GVariant *swapped = g_variant_byteswap (print);
    g_variant_unref (print);
    print = swapped;
  }
#endif
  len = g_variant_get_size (print);
  bytes = g_malloc (len + 3);
  memcpy (bytes, "FP3", 3);
  /* As in fp_print_serialize, materialize aligned backing bytes before
   * copying behind the three-byte (therefore unaligned) FP3 prefix. */
  g_variant_get_data (print);
  g_variant_store (print, bytes + 3);
  g_variant_builder_init (&dict, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add (&dict, "{sv}", "synthetic-only",
                         g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, bytes, len + 3, 1));
  storage = g_variant_ref_sink (g_variant_builder_end (&dict));
  return g_file_set_contents (path, g_variant_get_data (storage),
                              g_variant_get_size (storage), NULL);
}

static int
security_self_test (int *checks)
{
  g_autoptr(GError) error = NULL;
  g_autofree gchar *dir = g_dir_make_tmp ("egis0575-eval-self-test-XXXXXX", &error);
  g_autofree gchar *path = NULL;
  g_autofree Session *s = g_new0 (Session, 1);
  g_autofree Session *unchanged = g_new0 (Session, 1);
  Egis0575MFeatureSet sets[2], probe;
  int failures = 0, best, agree;
  const char *case_names[] = {
    "valid", "no-frames", "too-many-frames", "no-features", "too-few-features",
    "too-many-features", "short-descriptor", "long-descriptor", "bad-orientation",
    "bad-x", "bad-y", "duplicate-coordinates", "duplicate-frame", "reordered-frame",
  };

#define SECURITY_CHECK(name, condition) do { \
  (*checks)++; \
  if (!(condition)) { \
    fprintf (stderr, "self-test failed: %s (line %d): %s\n", name, __LINE__, #condition); \
    failures++; \
  } \
} while (0)

  if (!dir)
    {
      fprintf (stderr, "self-test temp directory: %s\n", error->message);
      return 1;
    }
  path = g_build_filename (dir, "synthetic-storage.variant", NULL);
  synthetic_probe (&sets[0], EGIS0575_M_MIN_FEATURES, 0x05751234u);
  /* Persisted v3 coordinates use the default padded/resized geometry, not
   * arbitrary replay-image dimensions. Descriptor bytes remain artificial. */
  for (int i = 0; i < sets[0].n; i++)
    {
      sets[0].f[i].x = (i % 13) * 16;
      sets[0].f[i].y = (i / 13) * 10;
    }
  synthetic_frame (&sets[1], &sets[0], 500);
  synthetic_session (unchanged, &sets[0], 365, 150);
  g_strlcpy (unchanged->label, "unchanged-on-rejection", sizeof (unchanged->label));

  /* Every rejection must leave the caller's gallery/label untouched, even
   * if the bad feature/frame follows a valid first frame. Test legacy
   * payloads too so pre-fix rejection of all v3 does not mask lax decoding. */
  for (int version = 1; version <= 3; version++)
    for (int test = STORAGE_VALID; test <= STORAGE_REORDERED_FRAME; test++)
      {
        g_autoptr(GVariant) fpi = synthetic_storage_data (version, sets, test);
        g_autofree gchar *name = g_strdup_printf ("storage-v%d/%s", version, case_names[test]);
        gboolean wrote = write_synthetic_storage (path, fpi);
        int n;

        SECURITY_CHECK ("write generated storage", wrote);
        if (!wrote)
          continue;
        *s = *unchanged;
        n = load_storage_gallery (path, s);
        if (version == 3 && test == STORAGE_VALID)
          {
            SECURITY_CHECK (name, n == 2 &&
                            memcmp (s->enrolled, sets, sizeof (sets)) == 0 &&
                            strcmp (s->label, "storage:synthetic-only") == 0);
            SECURITY_CHECK ("v3 roundtrip strict match", n == 2 &&
                            probe_match (&sets[0], s->enrolled, n, 0, &best, &agree, NULL));
          }
        else
          SECURITY_CHECK (name, n <= 0 && memcmp (s, unchanged, sizeof (*s)) == 0);
      }

  /* Maximum-sized valid frames and the last valid x/y/orientation must not
   * be rejected by off-by-one bounds. Compare all feature fields on reload. */
  for (int fi = 0; fi < 2; fi++)
    {
      synthetic_probe (&sets[fi], EGIS0575_M_MAX_FEATURES, 0x05751234u + fi);
      for (int i = 0; i < sets[fi].n; i++)
        {
          sets[fi].f[i].x = (i % 13) * 16;
          sets[fi].f[i].y = (i / 13) * 10;
          sets[fi].f[i].orient = i % EGIS0575_M_N_ORIENT;
        }
      sets[fi].f[0].x = 207;
      sets[fi].f[0].y = 103;
      sets[fi].f[0].orient = EGIS0575_M_N_ORIENT - 1;
    }
  {
    g_autoptr(GVariant) fpi = synthetic_storage_data (3, sets, STORAGE_VALID);
    gboolean wrote = write_synthetic_storage (path, fpi);

    SECURITY_CHECK ("write max-feature storage", wrote);
    SECURITY_CHECK ("v3 max-feature roundtrip", wrote && load_storage_gallery (path, s) == 2 &&
                    memcmp (s->enrolled, sets, sizeof (sets)) == 0);
  }

  /* Five unique descriptors plus six tied descriptors: reciprocal matching
   * gives an exact repeat only 5*128=640, below the score-only dedup gate. */
  synthetic_probe (&probe, EGIS0575_M_MIN_FEATURES, 0x05751234u);
  for (int i = 6; i < probe.n; i++)
    memcpy (probe.f[i].desc, probe.f[5].desc, EGIS0575_M_DESC_BYTES);
  for (int reordered = 0; reordered < 2; reordered++)
    {
      memset (s, 0, sizeof (*s));
      s->n_enrolled = s->n_frames = 2;
      s->enrolled[0] = s->enrolled[1] = probe;
      for (int i = 0; i < probe.n; i++)
        s->enrolled[1].f[i].desc[0] ^= 1;
      memcpy (s->frames, s->enrolled, 2 * sizeof (*s->frames));
      if (reordered)
        for (int i = 0; i < probe.n / 2; i++)
          {
            Egis0575MFeature swap = probe.f[i];
            probe.f[i] = probe.f[probe.n - 1 - i];
            probe.f[probe.n - 1 - i] = swap;
          }
      SECURITY_CHECK ("tied exact-repeat setup",
                      probe_match (&probe, s->enrolled, 2, 0, &best, &agree, NULL) && best == 640);
      *unchanged = *s;
      SECURITY_CHECK (reordered ? "feedback reordered exact repeat" : "feedback exact repeat",
                      !teach (s, &probe) && memcmp (s, unchanged, sizeof (*s)) == 0);
    }
  /* Equality is not descriptor-only: a distinct, strictly qualifying probe
   * below the score dedup gate must still teach. Reset after the negative
   * case so a broken dedup implementation cannot mask this positive test. */
  *s = *unchanged;
  probe.f[0].x++;
  SECURITY_CHECK ("distinct tied probe can teach", teach (s, &probe) && s->n_frames == 3);
  SECURITY_CHECK ("taught exact-repeat setup", score_vs (&probe, &s->frames[2]) == 640);
  *unchanged = *s;
  SECURITY_CHECK ("feedback taught exact repeat",
                  !teach (s, &probe) && memcmp (s, unchanged, sizeof (*s)) == 0);
  {
    Egis0575MFeature swap = probe.f[0];
    probe.f[0] = probe.f[probe.n - 1];
    probe.f[probe.n - 1] = swap;
  }
  *s = *unchanged;
  SECURITY_CHECK ("feedback reordered taught repeat",
                  !teach (s, &probe) && memcmp (s, unchanged, sizeof (*s)) == 0);

  SECURITY_CHECK ("remove generated storage", g_remove (path) == 0);
  SECURITY_CHECK ("remove isolated temp directory", g_rmdir (dir) == 0);
#undef SECURITY_CHECK
  return failures;
}

static int
self_test (void)
{
  g_autofree Session *s = g_new0 (Session, 1);
  g_autofree Run *r = g_new0 (Run, 1);
  Egis0575MFeatureSet probe, other, saved;
  Replay base, selected;
  Options options;
  int best, agree, rescued, checks = 0;
  char *defaults[] = { "eval", NULL };
  char *optins[] = { "eval", "--feedback", "--second-chance", NULL };
  char *missing[] = { "eval", "--storage", NULL };
  char *unknown[] = { "eval", "--feedbak", NULL };
  char *feedback_only[] = { "eval", "--feedback", NULL };
  char *second_chance_only[] = { "eval", "--second-chance", NULL };
  char *unsafe_self_test[] = { "eval", "--self-test", "--storage", "unused", NULL };

#define CHECK(condition) do { \
  checks++; \
  if (!(condition)) { \
    fprintf (stderr, "self-test failed at line %d: %s\n", __LINE__, #condition); \
    return 1; \
  } \
} while (0)

  CHECK (parse_options (1, defaults, &options) &&
         !options.feedback && !options.second_chance);
  CHECK (parse_options (3, optins, &options) && options.feedback && options.second_chance);
  CHECK (!parse_options (2, missing, &options));
  CHECK (!parse_options (2, unknown, &options));
  CHECK (parse_options (2, feedback_only, &options) &&
         options.feedback && !options.second_chance);
  CHECK (parse_options (2, second_chance_only, &options) &&
         !options.feedback && options.second_chance);
  CHECK (!parse_options (4, unsafe_self_test, &options));

  synthetic_probe (&probe, EGIS0575_M_MIN_FEATURES, 0x05751234u);
  synthetic_session (s, &probe, 365, 150);  /* exact teaching/agree boundaries */
  CHECK (score_vs (&probe, &s->enrolled[0]) == TEACH_SCORE);
  CHECK (score_vs (&probe, &s->enrolled[1]) == EGIS0575_M_AGREE_SCORE);
  r->n_probes = 1;
  r->probes[0] = probe;
  base = replay (r, s, 0, 0);
  CHECK (base.matched && base.best == TEACH_SCORE && base.teach_probe == -1);
  CHECK (s->n_frames == s->n_enrolled);  /* default replay never teaches */
  selected = replay (r, s, 1, 0);
  CHECK (selected.matched && selected.teach_probe == 0);
  saved = s->enrolled[0];
  CHECK (teach (s, &probe) && s->n_frames == 3);
  CHECK (memcmp (&saved, &s->enrolled[0], sizeof (saved)) == 0 &&
         memcmp (&saved, &s->frames[0], sizeof (saved)) == 0);

  synthetic_session (s, &probe, 360, 150);  /* strict match, below teach margin */
  selected = replay (r, s, 1, 0);
  CHECK (selected.matched && selected.teach_probe == -1 && !teach (s, &probe));
  synthetic_session (s, &probe, 335, 150);
  synthetic_frame (&s->frames[s->n_frames++], &probe, 400);
  selected = replay (r, s, 1, 0);
  CHECK (selected.matched && selected.best == 400 && selected.teach_probe == -1 &&
         !teach (s, &probe));  /* a taught best cannot supply the original margin */
  synthetic_session (s, &probe, 365, 149);  /* second below agreement floor */
  CHECK (!probe_match (&probe, s->enrolled, 2, 0, &best, &agree, NULL));
  CHECK (!teach (s, &probe));
  /* Nonduplicate taught agreement must not authorize further teaching. */
  synthetic_frame (&s->frames[s->n_frames++], &probe, 200);
  base = replay (r, s, 0, 0);
  selected = replay (r, s, 1, 0);
  CHECK (!base.matched && selected.matched && selected.teach_probe == -1 &&
         !teach (s, &probe));

  /* An earlier higher-scoring failure cannot become the teaching probe when
   * a later, lower-scoring original-strict probe makes the action succeed. */
  synthetic_probe (&other, EGIS0575_M_MIN_FEATURES, 0x12340575u);
  synthetic_session (s, &probe, 365, 150);
  synthetic_frame (&s->enrolled[2], &other, 576);
  s->n_frames = s->n_enrolled = 3;
  memcpy (s->frames, s->enrolled, 3 * sizeof (*s->frames));
  r->n_probes = 3;
  r->probes[0] = other;
  r->probes[1] = probe;
  r->probes[2] = other;  /* must never be evaluated after probe1 matches */
  selected = replay (r, s, 1, 0);
  CHECK (selected.matched && selected.best == TEACH_SCORE &&
         selected.teach_probe == 1 && selected.n_evaluated == 2);
  CHECK (!teach (s, &other));  /* defensive gate rejects unrelated failure */
  synthetic_session (s, &probe, 365, 150);
  r->n_probes = VERIFY_PROBE_FRAMES + 1;
  for (int p = 0; p < r->n_probes; p++)
    r->probes[p] = p < VERIFY_PROBE_FRAMES ? other : probe;
  selected = replay (r, s, 1, 0);
  CHECK (!selected.matched && selected.teach_probe == -1 &&
         selected.n_evaluated == VERIFY_PROBE_FRAMES);

  /* Split orientation votes: strict agreement stays below150 in frame1;
   * the opt-in wider angle tolerance admits all eleven artificial features. */
  synthetic_session (s, &other, 408, 220);
  for (int i = 6; i < other.n; i++)
    s->enrolled[1].f[i].orient = 1;
  memcpy (s->frames, s->enrolled, 2 * sizeof (*s->frames));
  CHECK (!probe_match (&other, s->enrolled, 2, 0, &best, &agree, &rescued) &&
         best >= TEACH_SCORE && agree == 1 && !rescued);
  CHECK (probe_match (&other, s->enrolled, 2, 1, &best, &agree, &rescued) && rescued);
  r->n_probes = 1;
  r->probes[0] = other;
  base = replay (r, s, 0, 0);
  selected = replay (r, s, 1, 1);
  CHECK (!base.matched && selected.matched && selected.rescued &&
         selected.teach_probe == -1 && !teach (s, &other));
  synthetic_frame (&s->enrolled[0], &other, 334);  /* below strict best threshold */
  CHECK (!probe_match (&other, s->enrolled, 2, 1, &best, &agree, &rescued) && !rescued);
  synthetic_frame (&s->enrolled[0], &other, 335);  /* exact verdict threshold */
  CHECK (probe_match (&other, s->enrolled, 2, 1, &best, &agree, &rescued) && rescued);

  synthetic_session (s, &other, 649, 150);  /* immediately below dedup650 */
  CHECK (teach (s, &other));
  CHECK (!teach (s, &other));  /* dedup also checks already-taught frames */
  synthetic_session (s, &other, 650, 150);  /* dedup boundary is inclusive */
  CHECK (!teach (s, &other));

  /* FIFO evicts only taught frames, even when all slots are occupied. */
  synthetic_session (s, &probe, 365, 150);
  s->n_frames = GALLERY_MAX_FRAMES;
  s->frames[s->n_enrolled].n = 1;
  s->frames[s->n_enrolled + 1].n = 2;
  CHECK (teach (s, &probe) && s->n_frames == GALLERY_MAX_FRAMES &&
         s->frames[s->n_enrolled].n == 2 &&
         memcmp (s->frames, s->enrolled, s->n_enrolled * sizeof (*s->frames)) == 0);
  s->n_enrolled = GALLERY_MAX_FRAMES;
  CHECK (!teach (s, &probe));

  {
    int failures = security_self_test (&checks);

    if (failures)
      {
        fprintf (stderr, "Synthetic self-test: %d/%d checks failed; generated inputs only.\n",
                 failures, checks);
        return 1;
      }
  }
  printf ("Synthetic self-test: %d checks passed; no real dataset/template reads.\n", checks);
#undef CHECK
  return 0;
}

/* ------------------------------------------------------------------- main */

int
main (int argc, char **argv)
{
  Options options;
  struct stat storage_st;

  if (!parse_options (argc, argv, &options))
    {
      print_usage (stderr);
      return 2;
    }
  if (options.help)
    {
      print_usage (stdout);
      return 0;
    }
  if (options.self_test)
    return self_test ();

  const char *datasets = options.datasets;
  const char *storage = options.storage;

  /* ---- scan verify-run dirs ---- */
  DIR *dp = opendir (datasets);
  if (!dp)
    {
      fprintf (stderr, "cannot open %s\n", datasets);
      return 1;
    }

  struct dirent *de;
  while ((de = readdir (dp)) != NULL)
    {
      if (strncmp (de->d_name, "verify-run-", 11) != 0 || n_runs >= 256)
        continue;

      Run *r = &runs[n_runs];
      char path[512];
      struct stat st;

      g_snprintf (r->name, sizeof (r->name), "%s", de->d_name);
      r->session = -1;
      r->n_probes = 0;
      r->base_best = r->fb_best = 0;
      r->taught_this_run = 0;
      r->fb_match = 0;

      g_snprintf (path, sizeof (path), "%s/%s", datasets, de->d_name);
      if (stat (path, &st) != 0 || !S_ISDIR (st.st_mode))
        continue;
      r->mtime = (long long) st.st_mtime;

      /* probes (capture order = filename order) */
      for (int p = 0; p < MAX_PROBES; p++)
        {
          char ppath[640];
          int w, h;
          unsigned char *img;

          g_snprintf (ppath, sizeof (ppath), "%s/probe-%03d.pgm", path, p);
          img = load_pgm (ppath, &w, &h);
          if (!img)
            break;
          egis0575_m_extract (img, w, h, &r->probes[r->n_probes]);
          free (img);
          r->n_probes++;
        }

      /* gallery: hash the raw dumps to find the session */
      uint64_t h = 1469598103934665603ULL;
      int n_gal = 0;
      for (int g = 0; g < MAX_GALLERY; g++)
        {
          char gpath[640];

          g_snprintf (gpath, sizeof (gpath), "%s/gallery-%03d.pgm", path, g);
          uint64_t before = h;
          h = fnv1a_file (gpath, h);
          if (h == before)
            break;
          n_gal++;
        }
      if (n_gal == 0)
        {
          n_runs++;  /* gallery-less: may be assigned to --storage below */
          continue;
        }

      int si = -1;
      for (int i = 0; i < n_sessions; i++)
        if (sessions[i].hash == h)
          {
            si = i;
            break;
          }
      if (si < 0)
        {
          if (n_sessions >= 16)
            {
              fprintf (stderr, "too many sessions\n");
              return 1;
            }
          si = n_sessions++;
          Session *s = &sessions[si];
          s->hash = h;
          s->n_enrolled = 0;
          s->n_runs = 0;
          s->taught_total = 0;
          g_snprintf (s->label, sizeof (s->label), "gal-%s", r->name);

          for (int g = 0; g < n_gal; g++)
            {
              char gpath[640];
              int w, hh;
              unsigned char *img;

              g_snprintf (gpath, sizeof (gpath), "%s/gallery-%03d.pgm", path, g);
              img = load_pgm (gpath, &w, &hh);
              if (!img)
                break;
              egis0575_m_extract (img, w, hh, &s->enrolled[s->n_enrolled]);
              free (img);
              s->n_enrolled++;
            }
        }
      r->session = si;
      sessions[si].n_runs++;
      n_runs++;
    }
  closedir (dp);

  /* ---- storage template session for gallery-less runs ---- */
  int storage_session = -1;
  if (storage && stat (storage, &storage_st) == 0)
    {
      if (n_sessions < 16)
        {
          Session *s = &sessions[n_sessions];
          int n = load_storage_gallery (storage, s);

          if (n > 0)
            {
              s->hash = 0x53544f52414745ULL;  /* "STORAGE" */
              s->n_enrolled = n;
              s->n_runs = 0;
              s->taught_total = 0;
              storage_session = n_sessions++;
              for (int i = 0; i < n_runs; i++)
                if (runs[i].session < 0 && runs[i].n_probes > 0 &&
                    runs[i].mtime >= (long long) storage_st.st_mtime)
                  {
                    runs[i].session = storage_session;
                    s->n_runs++;
                  }
            }
        }
    }

  qsort (runs, n_runs, sizeof (Run), cmp_runs_by_mtime);

  /* ---- baseline pass + feedback simulation per session ---- */
  for (int si = 0; si < n_sessions; si++)
    {
      Session *s = &sessions[si];
      s->n_frames = s->n_enrolled;
      memcpy (s->frames, s->enrolled, s->n_enrolled * sizeof (Egis0575MFeatureSet));
    }

  for (int i = 0; i < n_runs; i++)
    {
      Run *r = &runs[i];
      Session *s;

      if (r->session < 0 || r->n_probes == 0)
        continue;
      s = &sessions[r->session];

      Replay baseline = replay (r, s, 0, 0);
      Replay selected = replay (r, s, options.feedback, options.second_chance);

      r->base_best = baseline.best;
      r->base_match = baseline.matched;
      r->base_probes = baseline.n_evaluated;
      r->fb_best = selected.best;
      r->fb_match = selected.matched;
      r->fb_probes = selected.n_evaluated;
      r->sc_rescued = selected.rescued;
      if (options.feedback && selected.matched && selected.teach_probe >= 0 &&
          teach (s, &r->probes[selected.teach_probe]))
        {
          r->taught_this_run = 1;
          s->taught_total++;
        }
    }

  /* ---- report ---- */
  int total_probes = 0, scored_runs = 0, unscorable = 0, sc_total = 0;
  for (int i = 0; i < n_runs; i++)
    {
      total_probes += runs[i].n_probes;
      if (runs[i].session >= 0 && runs[i].n_probes > 0)
        scored_runs++;
      else if (runs[i].n_probes > 0)
        unscorable++;
    }

  printf ("语料：%d 个 verify-run（%d 个可评分 / %d 个无画廊且无法归属 / "
          "%d 个 probe 总计），%d 个录入会话\n\n",
          n_runs, scored_runs, unscorable, total_probes, n_sessions);

  printf ("基线：strict / feedback OFF / second-chance OFF\n"
          "所选策略：feedback %s / second-chance %s（仅 CLI 显式启用）\n",
          options.feedback ? "ON" : "OFF", options.second_chance ? "ON" : "OFF");
  printf ("阈值：strict best ≥%d，agree ≥%d 帧 × ≥%d；教入探针自身须对"
          "原始录入帧 strict best ≥%d 且满足原始多帧 agree；去重 ≥%d，"
          "画廊上限 %d 帧\n",
          EGIS0575_M_MATCH_THRESHOLD, EGIS0575_M_AGREE_FRAMES,
          EGIS0575_M_AGREE_SCORE, TEACH_SCORE, DEDUP_GATE, GALLERY_MAX_FRAMES);
  printf ("注意：旧 matcher/feedback guard 变更前的结果与计数不代表当前策略；"
          "无身份标签，不能据此估计 FAR/FRR。\n\n");

  int base_matches = 0, selected_matches = 0, accept_flips = 0, reject_flips = 0;
  int teach_exposure = 0;

  for (int si = 0; si < n_sessions; si++)
    {
      Session *s = &sessions[si];
      printf ("会话 %d：%s（%d 帧录入模板，%d 个运行）\n",
              si, s->label, s->n_enrolled, s->n_runs);
      printf ("  %-38s %4s %6s %8s %6s %8s %9s %5s\n",
              "运行", "探针", "基线分", "基线判定", "策略分", "策略判定", "已评基/策", "教入");
      for (int i = 0; i < n_runs; i++)
        {
          Run *r = &runs[i];

          if (r->session != si || r->n_probes == 0)
            continue;
          printf ("  %-38s %4d %6d %8s %6d %8s %4d/%-4d %5s%s\n",
                  r->name, r->n_probes, r->base_best,
                  r->base_match ? "MATCH" : "NO-MATCH", r->fb_best,
                  r->fb_match ? "MATCH" : "NO-MATCH", r->base_probes, r->fb_probes,
                  r->taught_this_run ? "是" : "",
                  r->sc_rescued ? "  <== 宽容差 agree 后通过" : "");
          sc_total += r->sc_rescued;
          base_matches += r->base_match;
          selected_matches += r->fb_match;
          accept_flips += !r->base_match && r->fb_match;
          reject_flips += r->base_match && !r->fb_match;
          teach_exposure += r->taught_this_run;
        }
      printf ("  → 回授教入 %d 帧（最终画廊 %d 帧）\n\n",
              s->taught_total, s->n_frames);
    }

  printf ("== 运行级判定变化（无身份标签，非 FAR/FRR）==\n");
  printf ("基线通过 %d，所选策略通过 %d；NO-MATCH -> MATCH %d，"
          "MATCH -> NO-MATCH %d\n",
          base_matches, selected_matches, accept_flips, reject_flips);
  printf ("所选策略中由宽容差 agree 后通过的运行数：%d\n", sc_total);
  printf ("触发回授的运行数（原始严格门 %d 分）：%d\n\n", TEACH_SCORE, teach_exposure);

  /* ---- strict score diagnostics only; no implicit relaxed replay ---- */
  printf ("== 跨会话 strict 分数诊断（全部已记录 probe vs 他会话最终画廊；"
          "不作运行判定；同指重录非纯冒充集）==\n");
  int cross_max = 0;
  char cross_max_run[128] = "";
  int cross_max_gal = -1;

  for (int i = 0; i < n_runs; i++)
    {
      Run *r = &runs[i];
      if (r->session < 0 || r->n_probes == 0)
        continue;

      for (int sj = 0; sj < n_sessions; sj++)
        {
          if (sj == r->session)
            continue;
          for (int p = 0; p < r->n_probes; p++)
            for (int g = 0; g < sessions[sj].n_frames; g++)
              {
                int score = score_vs (&r->probes[p], &sessions[sj].frames[g]);

                if (cross_max_gal < 0 || score > cross_max)
                  {
                    cross_max = score;
                    g_snprintf (cross_max_run, sizeof (cross_max_run), "%s", r->name);
                    cross_max_gal = sj;
                  }
              }
        }
    }
  if (cross_max_gal >= 0)
    printf ("跨会话峰值 %d（%s vs 会话 %d 画廊；阈值 %d，回授门 %d）\n",
            cross_max, cross_max_run, cross_max_gal,
            EGIS0575_M_MATCH_THRESHOLD, TEACH_SCORE);
  else
    printf ("（没有可比较的跨会话探针/画廊，跳过）\n");

  return 0;
}
