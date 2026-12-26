/* Shared EH575 engine template policy for the driver and offline reader.
 * SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <glib.h>
#include "egis0575-engine.h"

#define EGIS0575_ENGINE_TEMPLATE_VERSION_LEGACY 5
#define EGIS0575_ENGINE_TEMPLATE_VERSION 6
#define EGIS0575_ENGINE_TEMPLATE_PROFILE 7
#define EGIS0575_ENGINE_PROFILE_IDLE 1
#define EGIS0575_ENGINE_STORED_MIN_FEATURES 5

typedef enum
{
  EGIS0575_ENGINE_INPUT_RAW,
  EGIS0575_ENGINE_INPUT_CENTERED,
  EGIS0575_ENGINE_INPUT_PROFILE_LOCAL,
  EGIS0575_ENGINE_INPUT_PROFILE_SENSOR,
} Egis0575EngineInput;

static inline gboolean
egis0575_is_profile (Egis0575EngineInput input)
{
  return input == EGIS0575_ENGINE_INPUT_PROFILE_LOCAL ||
         input == EGIS0575_ENGINE_INPUT_PROFILE_SENSOR;
}

static inline Egis0575EGeometry
egis0575_input_geometry (Egis0575EngineInput input)
{
  return input == EGIS0575_ENGINE_INPUT_PROFILE_SENSOR ?
         EGIS0575_E_GEOMETRY_SENSOR : EGIS0575_E_GEOMETRY_LOCAL;
}

static inline gboolean
egis0575_input_dimensions (Egis0575EngineInput input, guint width, guint height)
{
  switch (input)
    {
    case EGIS0575_ENGINE_INPUT_RAW:
    case EGIS0575_ENGINE_INPUT_CENTERED:
    case EGIS0575_ENGINE_INPUT_PROFILE_LOCAL:
      return width == 308 && height == 154;
    case EGIS0575_ENGINE_INPUT_PROFILE_SENSOR:
      return width == 180 && height == 91;
    default:
      return FALSE;
    }
}

/* Check type AND tags before allocating a gallery. The caller owns the
 * returned aay. A new transform, padding or mask policy needs a new id. */
static inline GVariant *
egis0575_engine_container (GVariant *data, Egis0575EngineInput *input)
{
  g_autoptr(GVariant) frames = NULL;
  guint8 version, tag, geometry;
  Egis0575EngineInput policy;
  gsize limit = 64;

  if (!data || !g_variant_is_normal_form (data))
    return NULL;
  if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yyyaay)")))
    {
      g_variant_get (data, "(yyy@aay)", &version, &tag, &geometry, &frames);
      if (version != EGIS0575_ENGINE_TEMPLATE_PROFILE ||
          tag != EGIS0575_ENGINE_PROFILE_IDLE || geometry > 1)
        return NULL;
      policy = geometry ? EGIS0575_ENGINE_INPUT_PROFILE_SENSOR : EGIS0575_ENGINE_INPUT_PROFILE_LOCAL;
      limit = EGIS0575_E_ENROLL_MAX_SAMPLES;
    }
  else if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yyaay)")))
    {
      g_variant_get (data, "(yy@aay)", &version, &tag, &frames);
      if (version != EGIS0575_ENGINE_TEMPLATE_VERSION || tag > EGIS0575_ENGINE_INPUT_CENTERED)
        return NULL;
      policy = (Egis0575EngineInput) tag;
    }
  else if (g_variant_is_of_type (data, G_VARIANT_TYPE ("(yaay)")))
    {
      g_variant_get (data, "(y@aay)", &version, &frames);
      if (version != EGIS0575_ENGINE_TEMPLATE_VERSION_LEGACY)
        return NULL;
      policy = EGIS0575_ENGINE_INPUT_RAW;
    }
  else
    return NULL;

  if (!g_variant_n_children (frames) || g_variant_n_children (frames) > limit)
    return NULL;
  *input = policy;
  return g_steal_pointer (&frames);
}
