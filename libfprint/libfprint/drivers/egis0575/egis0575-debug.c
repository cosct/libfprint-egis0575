/*
 * EH575 owner-only (0600/0700) biometric debug dumps and PGM helpers.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

#define FP_COMPONENT "egis0575"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>

#include "egis0575-debug.h"

guint
egis0575_debug_dump_max_files (void)
{
  const gchar *env = g_getenv ("EGIS0575_DEBUG_MAX_FILES");
  guint64 v;

  if (!env || !env[0])
    return EGIS0575_DEBUG_DUMP_MAX_FILES_DEFAULT;

  v = g_ascii_strtoull (env, NULL, 10);
  return (v > 0 && v <= G_MAXUINT) ? (guint) v : EGIS0575_DEBUG_DUMP_MAX_FILES_DEFAULT;
}

/* Biometric sinks (frame dumps, verify images, metrics logs) must never be
 * briefly group/world-readable: create 0600 up front and pin via fchmod()
 * while empty so no permissive window ever holds fingerprint data. */
gboolean
egis0575_write_file_0600 (const gchar   *path,
                          gconstpointer  data,
                          gsize          len,
                          GError       **error)
{
  const guchar *buf = data;
  int fd = g_open (path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  gsize off = 0;

  if (fd < 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "Failed to create %s: %s", path, g_strerror (errno));
      return FALSE;
    }

  fchmod (fd, 0600);

  while (off < len)
    {
      ssize_t n = write (fd, buf + off, len - off);

      if (n < 0)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                       "Failed to write %s: %s", path, g_strerror (errno));
          close (fd);
          return FALSE;
        }
      off += n;
    }

  close (fd);
  return TRUE;
}

FILE *
egis0575_append_file_0600 (const gchar *path)
{
  int fd = g_open (path, O_WRONLY | O_CREAT | O_APPEND, 0600);
  FILE *f;

  if (fd < 0)
    return NULL;

  fchmod (fd, 0600);
  f = fdopen (fd, "a");
  if (!f)
    close (fd);
  return f;
}

gboolean
egis0575_write_image_pgm (FpImage     *img,
                          const gchar *path,
                          GError     **error)
{
  gchar header[64];
  int header_len;
  gsize data_len;
  g_autofree gchar *buf = NULL;

  header_len = g_snprintf (header, sizeof (header), "P5 %u %u 255\n", img->width, img->height);
  data_len = (gsize) img->width * img->height;
  buf = g_malloc (header_len + data_len);
  memcpy (buf, header, header_len);
  memcpy (buf + header_len, img->data, data_len);

  return egis0575_write_file_0600 (path, buf, header_len + data_len, error);
}

void
egis0575_maybe_write_live_frame_pgm (FpImage *img)
{
  const gchar *path = g_getenv ("EGIS0575_LIVE_FRAME_PATH");
  g_autoptr(GError) error = NULL;

  if (!path || !path[0])
    return;

  if (!egis0575_write_image_pgm (img, path, &error))
    fp_dbg ("live frame write failed: %s", error->message);
}

void
egis0575_dump_raw_frame_if_requested (guint          *frame_counter,
                                      const gchar    *array_name,
                                      FpiUsbTransfer *transfer,
                                      gsize           nonzero)
{
  const gchar *dump_dir = g_getenv ("EGIS0575_FRAME_DUMP_DIR");
  g_autofree gchar *path = NULL;
  g_autofree gchar *base = NULL;
  g_autoptr(GError) error = NULL;
  guint cap = egis0575_debug_dump_max_files ();

  if (!dump_dir || dump_dir[0] == '\0')
    return;

  if (transfer->actual_length != EGIS0575_IMGSIZE)
    return;

  if (*frame_counter >= cap)
    {
      if (*frame_counter == cap)
        {
          fp_warn ("EH575 frame dump cap reached (%u files); skipping further frames", cap);
          (*frame_counter)++;   /* one-shot latch: warn only once */
        }
      return;
    }

  if (g_mkdir_with_parents (dump_dir, 0700) != 0)
    {
      fp_warn ("Failed to create EH575 frame dump dir: %s", dump_dir);
      return;
    }

  base = g_strdup_printf ("%04u-%s-nonzero-%zu.bin",
                          (*frame_counter)++,
                          array_name,
                          nonzero);
  path = g_build_filename (dump_dir, base, NULL);

  if (!egis0575_write_file_0600 (path, transfer->buffer, transfer->actual_length, &error))
    {
      fp_warn ("Failed to dump EH575 frame to %s: %s", path, error->message);
      return;
    }

  fp_dbg ("Dumped EH575 frame to %s", path);
}

gboolean
egis0575_pgm_debug_enabled (void)
{
  const gchar *dir = g_getenv ("EGIS0575_PGM_DEBUG_DIR");

  return dir && dir[0];
}

gboolean
egis0575_pgm_debug_control_active (void)
{
  const gchar *control_path = g_getenv ("EGIS0575_PGM_DEBUG_CONTROL");
  g_autofree gchar *contents = NULL;
  gsize len = 0;

  if (!control_path || !control_path[0])
    return TRUE;

  if (!g_file_get_contents (control_path, &contents, &len, NULL) || len == 0)
    return FALSE;

  return contents[0] == '1' || contents[0] == 'f' || contents[0] == 'F' ||
         g_str_has_prefix (contents, "running");
}

guint
egis0575_pgm_debug_interval_ms (void)
{
  const gchar *value = g_getenv ("EGIS0575_PGM_DEBUG_INTERVAL_MS");
  gint64 parsed;

  if (!value || !value[0])
    return 100;

  parsed = g_ascii_strtoll (value, NULL, 10);
  if (parsed < 1)
    return 100;

  return (guint) CLAMP (parsed, 1, 10000);
}

void
egis0575_dump_verify_image (const gchar *kind, guint index, FpImage *img)
{
  const gchar *dir = g_getenv ("EGIS0575_VERIFY_DUMP_DIR");
  g_autofree gchar *path = NULL;
  g_autoptr(GError) error = NULL;

  if (!dir || !dir[0])
    return;

  g_mkdir_with_parents (dir, 0700);

  path = g_strdup_printf ("%s/%s-%03u.pgm", dir, kind, index);
  if (!egis0575_write_image_pgm (img, path, &error))
    fp_warn ("verify dump: failed to write %s: %s", path, error->message);
}
