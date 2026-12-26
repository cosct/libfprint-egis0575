/*
 * EH575 biometric memory wiping, calibration-block check, v3/v5/v6/v7 template
 * packing/unpacking, and legacy gallery match selection.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#define FP_COMPONENT "egis0575"

#include <string.h>

#include "fpi-log.h"
#include "egis0575-template.h"

/* Biometric material (feature descriptors, probe/template frames) must not
 * linger in freed heap memory. glib 2.68 (our minimum) has no
 * g_explicit_bzero, so wipe through a volatile pointer the compiler cannot
 * elide. */
void
egis0575_secure_wipe (void *p, gsize len)
{
  volatile guint8 *v = p;

  while (len--)
    *v++ = 0;
}

gboolean
egis0575_calibration_block_is_broken (const guint8 *calibration)
{
  guint8 last = calibration[EGIS0575_IMGSIZE - 1];

  for (int i = EGIS0575_IMGSIZE - 2; i > EGIS0575_IMGSIZE - EGIS0575_CAL_BROKEN_TAIL_RUN; i--)
    if (calibration[i] != last)
      return FALSE;

  return TRUE;
}

void
egis0575_calibration_block_clear (guint8 **block)
{
  if (*block)
    egis0575_secure_wipe (*block, EGIS0575_IMGSIZE);
  g_clear_pointer (block, g_free);
}

/* Feature-template serialization:
 *   version 1: (y aa(qqyay)) — a version byte plus frames of features
 *              (x, y, orientation index, 64-byte descriptor);
 *   version 2: (y aa(qqyay) ay) — additionally embeds the 5356-byte
 *              calibration block captured at enroll time (VDM-only host fallback).
 *   version 3: marks signed-centered preprocessing and the reciprocal matcher policy.
 *              v1/v2 are rejected rather than silently mixing incompatible features. */
GVariant *
egis0575_pack_feature_frames (const Egis0575MFeatureSet *sets, guint n_sets,
                              const guint8 *calibration)
{
  GVariantBuilder outer;

  g_variant_builder_init (&outer, G_VARIANT_TYPE ("aa(qqyay)"));
  for (guint s = 0; s < n_sets; s++)
    {
      g_variant_builder_open (&outer, G_VARIANT_TYPE ("a(qqyay)"));
      for (int i = 0; i < sets[s].n; i++)
        {
          const Egis0575MFeature *f = &sets[s].f[i];

          g_variant_builder_add (&outer, "(qqy@ay)",
                                 f->x, f->y, f->orient,
                                 g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                            f->desc,
                                                            EGIS0575_M_DESC_BYTES,
                                                            1));
        }
      g_variant_builder_close (&outer);
    }

  return g_variant_new ("(y@aa(qqyay)@ay)",
                        (guint8) EGIS0575_TEMPLATE_VERSION,
                        g_variant_builder_end (&outer),
                        g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                   calibration,
                                                   calibration ? EGIS0575_IMGSIZE : 0,
                                                   1));
}

gboolean
egis0575_feature_frames_equal (const Egis0575MFeatureSet *a, const Egis0575MFeatureSet *b)
{
  gboolean used[EGIS0575_M_MAX_FEATURES] = { FALSE };

  if (a->n != b->n || a->n < 0 || a->n > EGIS0575_M_MAX_FEATURES)
    return FALSE;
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
        return FALSE;
    }
  return TRUE;
}

gboolean
egis0575_unpack_feature_frames (GVariant             *data,
                                Egis0575MFeatureSet **out_sets,
                                guint                *out_n,
                                guint8              **out_cal)
{
  Egis0575MFeatureSet *sets;
  GVariant *frames;
  guint8 version;
  guint n_frames, fi;
  guint8 *cal_copy = NULL;

  *out_sets = NULL;
  *out_n = 0;
  if (out_cal)
    *out_cal = NULL;

  if (g_variant_is_of_type (data, G_VARIANT_TYPE ("aa(qqay)")))
    {
      fp_warn ("Enrolled print uses the v0 template format (no orientation data); "
               "it is incompatible; re-enroll manually when ready");
      return FALSE;
    }

  if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaa(qqyay))")))
    {
      g_variant_get (data, "(y@aa(qqyay))", &version, &frames);
      fp_warn ("Enrolled print has unsupported template version %u; preprocessing identity is required", version);
      g_variant_unref (frames);
      return FALSE;
    }
  else if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaa(qqyay)ay)")))
    {
      GVariant *cal;
      gsize cal_len = 0;
      gconstpointer cal_data;

      g_variant_get (data, "(y@aa(qqyay)@ay)", &version, &frames, &cal);
      if (version != EGIS0575_TEMPLATE_VERSION)
        {
          fp_warn ("Enrolled print has unsupported template version %u; preprocessing identity is required", version);
          g_variant_unref (frames);
          g_variant_unref (cal);
          return FALSE;
        }
      cal_data = g_variant_get_fixed_array (cal, &cal_len, 1);
      if (cal_len != 0 && cal_len != EGIS0575_IMGSIZE)
        {
          fp_warn ("Enrolled print embeds a %zu-byte calibration block (expected %d); ignoring it",
                   cal_len, EGIS0575_IMGSIZE);
        }
      else if (cal_len == EGIS0575_IMGSIZE)
        {
          /* Copied to the caller only on success: every FALSE return must
           * leave *out_cal NULL and wipe this copy before freeing. */
          cal_copy = g_memdup2 (cal_data, EGIS0575_IMGSIZE);
        }
      g_variant_unref (cal);
    }
  else
    return FALSE;

  n_frames = (guint) g_variant_n_children (frames);
  if (n_frames == 0 || n_frames > 64)
    {
      egis0575_calibration_block_clear (&cal_copy);
      g_variant_unref (frames);
      return FALSE;
    }

  sets = g_new0 (Egis0575MFeatureSet, n_frames);

  for (fi = 0; fi < n_frames; fi++)
    {
      GVariant *frame = g_variant_get_child_value (frames, fi);
      guint nf = (guint) g_variant_n_children (frame);
      guint k;

      if (nf < EGIS0575_M_MIN_FEATURES || nf > EGIS0575_M_MAX_FEATURES)
        {
          g_variant_unref (frame);
          goto invalid_frames;
        }

      for (k = 0; k < nf; k++)
        {
          GVariant *feat = g_variant_get_child_value (frame, k);
          GVariant *desc;
          Egis0575MFeature *f = &sets[fi].f[k];
          gsize len = 0;
          const void *raw;

          g_variant_get (feat, "(qqy@ay)", &f->x, &f->y, &f->orient, &desc);
          raw = g_variant_get_fixed_array (desc, &len, 1);
          if (len != EGIS0575_M_DESC_BYTES || f->orient >= EGIS0575_M_N_ORIENT ||
              f->x >= ((EGIS0575_SENSOR_STRIDE_X + 3) / 4 * 4) * EGIS0575_RESIZE ||
              f->y >= EGIS0575_SENSOR_STRIDE_Y * EGIS0575_RESIZE)
            {
              g_variant_unref (desc);
              g_variant_unref (feat);
              g_variant_unref (frame);
              goto invalid_frames;
            }
          memcpy (f->desc, raw, EGIS0575_M_DESC_BYTES);
          g_variant_unref (desc);
          g_variant_unref (feat);
          for (guint previous = 0; previous < k; previous++)
            if (f->x == sets[fi].f[previous].x && f->y == sets[fi].f[previous].y)
              {
                g_variant_unref (frame);
                goto invalid_frames;
              }
          sets[fi].n++;
        }
      g_variant_unref (frame);
      for (guint previous = 0; previous < fi; previous++)
        if (egis0575_feature_frames_equal (&sets[fi], &sets[previous]))
          goto invalid_frames;
    }
  g_variant_unref (frames);

  if (out_cal)
    *out_cal = g_steal_pointer (&cal_copy);
  else
    egis0575_calibration_block_clear (&cal_copy);

  *out_sets = sets;
  *out_n = n_frames;
  return TRUE;

invalid_frames:
  egis0575_calibration_block_clear (&cal_copy);
  g_variant_unref (frames);
  egis0575_secure_wipe (sets, (gsize) n_frames * sizeof (*sets));
  g_free (sets);
  return FALSE;
}

/* ---- Windows engine templates (versions 5, 6 and experimental 7) ---- */

void
egis0575_engine_set_clear (Egis0575EFeatureSet *set)
{
  if (!set)
    return;
  if (set->features)
    {
      egis0575_secure_wipe (set->features, (gsize) MAX (set->count, 0) * sizeof (*set->features));
      g_free (set->features);
    }
  if (set->match_image.data)
    {
      egis0575_secure_wipe (set->match_image.data,
                            (gsize) MAX (set->match_image.width, 0) * MAX (set->match_image.height, 0));
      egis0575_e_image_free (&set->match_image);
    }
  memset (set, 0, sizeof (*set));
}

/* Rebuild a feature set from a serialised payload (header 0x47, 11 bytes,
 * then 69-byte records). */
gboolean
egis0575_engine_set_parse (const guint8 *payload, gsize len, Egis0575EFeatureSet *set)
{
  return egis0575_engine_set_parse_input (payload, len, EGIS0575_ENGINE_INPUT_RAW, set);
}

gboolean
egis0575_engine_set_parse_input (const guint8 *payload, gsize len,
                                  Egis0575EngineInput input, Egis0575EFeatureSet *set)
{
  guint count, width, height;

  memset (set, 0, sizeof (*set));
  if (!payload || len < 11 || payload[0] != 0x47 || payload[1] != 0x01)
    return FALSE;
  count = payload[2] | (payload[3] << 8);
  width = payload[4] | (payload[5] << 8);
  height = payload[6] | (payload[7] << 8);
  if (count < EGIS0575_ENGINE_STORED_MIN_FEATURES || count > EGIS0575_E_ENROLL_MAX_FEATURES ||
      !egis0575_input_dimensions (input, width, height) || payload[8] != EGIS0575_E_CHANNELS ||
      len != 11 + (gsize) count * 69)
    return FALSE;

  set->count = (int) count;
  set->width = (int) width;
  set->height = (int) height;
  set->binarize_status = payload[9];
  set->features = g_new0 (Egis0575EFeature, count);
  for (guint i = 0; i < count; i++)
    {
      const guint8 *record = payload + 11 + (gsize) i * 69;
      guint32 packed = record[3] | (record[4] << 8) | (record[5] << 16) | ((guint32) record[6] << 24);

      set->features[i].x = record[0] | ((int32_t) (packed >> 18 & 7) << 8);
      set->features[i].y = record[1] | ((int32_t) (packed >> 14 & 7) << 8);
      set->features[i].angle = (int16_t) (record[2] | ((packed >> 13 & 1) << 8));
      set->features[i].value = (int32_t) (packed & 0x1fff);
      set->features[i].flag = (guint8) (packed >> 22 & 1);
      set->features[i].priority = (int8_t) record[7];
      if (set->features[i].x >= set->width || set->features[i].y >= set->height ||
          set->features[i].angle >= 360)
        {
          egis0575_engine_set_clear (set);
          return FALSE;
        }
      memcpy (set->features[i].desc, record + 8, EGIS0575_E_DESC_BYTES);
    }
  return TRUE;
}

/* Serialise one frame into a GBytes payload. */
GBytes *
egis0575_engine_set_pack (const Egis0575EFeatureSet *set)
{
  gsize capacity;
  g_autofree guint8 *buffer = NULL;
  int size;

  if (!set || set->count < 1 || set->count > EGIS0575_E_ENROLL_MAX_FEATURES ||
      (gsize) set->count > (G_MAXSIZE - 16) / 69)
    return NULL;
  capacity = 5 + 11 + (gsize) set->count * 69;
  if (capacity > G_MAXINT)
    return NULL;
  buffer = g_malloc0 (capacity);
  size = egis0575_e_serialize (set, buffer, (int) capacity);

  if (size <= 5)
    return NULL;
  return g_bytes_new (buffer + 5, (gsize) size - 5);
}

GVariant *
egis0575_pack_engine_frames (GBytes **payloads, guint n, Egis0575EngineInput input)
{
  GVariantBuilder outer;

  if (!payloads || n == 0 || n > EGIS0575_E_ENROLL_MAX_SAMPLES ||
      (input != EGIS0575_ENGINE_INPUT_RAW && input != EGIS0575_ENGINE_INPUT_CENTERED &&
       !egis0575_is_profile (input)))
    return NULL;
  for (guint i = 0; i < n; i++)
    {
      if (!payloads[i])
        return NULL;
      if (egis0575_is_profile (input))
        {
          Egis0575EFeatureSet checked;
          gsize len;
          const guint8 *data = g_bytes_get_data (payloads[i], &len);

          if (!egis0575_engine_set_parse_input (data, len, input, &checked))
            return NULL;
          egis0575_engine_set_clear (&checked);
        }
    }

  g_variant_builder_init (&outer, G_VARIANT_TYPE ("aay"));
  for (guint i = 0; i < n; i++)
    {
      gsize len = 0;
      const guint8 *data = g_bytes_get_data (payloads[i], &len);

      g_variant_builder_add (&outer, "@ay", g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                                      data, len, 1));
    }
  if (egis0575_is_profile (input))
    return g_variant_new ("(yyy@aay)", EGIS0575_ENGINE_TEMPLATE_PROFILE,
                          EGIS0575_ENGINE_PROFILE_IDLE,
                          input == EGIS0575_ENGINE_INPUT_PROFILE_SENSOR ? 1 : 0,
                          g_variant_builder_end (&outer));
  return g_variant_new ("(yy@aay)", (guint8) EGIS0575_ENGINE_TEMPLATE_VERSION,
                        (guint8) input, g_variant_builder_end (&outer));
}

/* The stored policy governs every record, including intermediate groups. */
gboolean
egis0575_unpack_engine_frames (GVariant *data, Egis0575EFeatureSet **out_sets, guint *out_n,
                               Egis0575EngineInput *out_input)
{
  g_autoptr(GVariant) frames = NULL;
  Egis0575EngineInput input;
  guint n;

  *out_sets = NULL;
  *out_n = 0;
  *out_input = EGIS0575_ENGINE_INPUT_RAW;
  frames = egis0575_engine_container (data, &input);
  if (!frames)
    return FALSE;

  n = (guint) g_variant_n_children (frames);

  Egis0575EFeatureSet *sets = g_new0 (Egis0575EFeatureSet, n);
  for (guint i = 0; i < n; i++)
    {
      g_autoptr(GVariant) payload = g_variant_get_child_value (frames, i);
      gsize len = 0;
      const guint8 *bytes = g_variant_get_fixed_array (payload, &len, 1);

      if (!egis0575_engine_set_parse_input (bytes, len, input, &sets[i]))
        {
          for (guint k = 0; k <= i; k++)
            egis0575_engine_set_clear (&sets[k]);
          g_free (sets);
          return FALSE;
        }
    }
  *out_sets = sets;
  *out_n = n;
  *out_input = input;
  return TRUE;
}

/* A probe needs both the best-score threshold and gallery-frame agreement.
 * Experimental second chance is opt-in and never used to authorize feedback. */
gboolean
egis0575_probe_matches_gallery (const Egis0575MFeatureSet *probe,
                                const Egis0575MFeatureSet *gallery,
                                guint                      gallery_n,
                                gboolean                   allow_second_chance,
                                int                       *best_out)
{
  int best = 0;
  guint agree = 0;

  for (guint g = 0; g < gallery_n; g++)
    {
      int s = egis0575_m_score (probe, &gallery[g], NULL);

      if (s > best)
        best = s;
      if (s >= EGIS0575_M_AGREE_SCORE)
        agree++;
    }

  if (allow_second_chance &&
      best >= EGIS0575_M_MATCH_THRESHOLD && agree < EGIS0575_M_AGREE_FRAMES)
    {
      guint relaxed = 0;

      for (guint g = 0; g < gallery_n; g++)
        if (egis0575_m_score_ex (probe, &gallery[g], NULL,
                                 EGIS0575_M_SC_POS_TOL_PX,
                                 EGIS0575_M_SC_ANGLE_TOL_DEG) >= EGIS0575_M_AGREE_SCORE)
          relaxed++;

      if (relaxed >= EGIS0575_M_AGREE_FRAMES)
        {
          fp_info ("Second chance: agree %u -> %u with relaxed tolerances (best %d)",
                   agree, relaxed, best);
          agree = relaxed;
        }
    }

  if (best_out)
    *best_out = best;
  return best >= EGIS0575_M_MATCH_THRESHOLD && agree >= EGIS0575_M_AGREE_FRAMES;
}

/* Keep a candidate's verdict and score together: another probe's success
 * must never authorize teaching a higher-scoring, nonmatching candidate. */
const Egis0575MFeatureSet *
egis0575_select_matching_probe (const GPtrArray *probes,
                                const Egis0575MFeatureSet *gallery, guint gallery_n,
                                gboolean allow_second_chance, int *best_out)
{
  const Egis0575MFeatureSet *selected = NULL;
  int best_matching = 0, best_overall = 0;

  for (guint p = 0; p < probes->len; p++)
    {
      const Egis0575MFeatureSet *probe = g_ptr_array_index (probes, p);
      int best = 0;
      gboolean matches = egis0575_probe_matches_gallery (probe, gallery, gallery_n,
                                                         allow_second_chance, &best);

      best_overall = MAX (best_overall, best);
      if (matches && (!selected || best > best_matching))
        {
          selected = probe;
          best_matching = best;
        }
    }
  if (best_out)
    *best_out = selected ? best_matching : best_overall;
  return selected;
}
