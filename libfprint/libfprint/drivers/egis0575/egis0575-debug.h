/*
 * EH575 owner-only (0600/0700) biometric debug dumps and PGM helpers.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include <stdio.h>

#include "drivers_api.h"
#include "egis0575.h"

#define EGIS0575_DEBUG_DUMP_MAX_FILES_DEFAULT 5000

guint egis0575_debug_dump_max_files (void);
gboolean egis0575_write_file_0600 (const gchar   *path,
                                   gconstpointer  data,
                                   gsize          len,
                                   GError       **error);
FILE *egis0575_append_file_0600 (const gchar *path);
gboolean egis0575_write_image_pgm (FpImage     *img,
                                   const gchar *path,
                                   GError     **error);
void egis0575_maybe_write_live_frame_pgm (FpImage *img);
void egis0575_dump_raw_frame_if_requested (guint          *frame_counter,
                                           const gchar    *array_name,
                                           FpiUsbTransfer *transfer,
                                           gsize           nonzero);
gboolean egis0575_pgm_debug_enabled (void);
gboolean egis0575_pgm_debug_control_active (void);
guint egis0575_pgm_debug_interval_ms (void);
void egis0575_dump_verify_image (const gchar *kind, guint index, FpImage *img);
