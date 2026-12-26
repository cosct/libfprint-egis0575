/* Opt-in EH575 idle/calibration check. Build-tree only; no images or prints.
 * SPDX-License-Identifier: LGPL-2.1-or-later */
#include <libfprint/fprint.h>

static gboolean
cancel_check (gpointer data)
{
  guint *timer = g_object_get_data (data, "timer");

  *timer = 0;
  g_cancellable_cancel (data);
  return G_SOURCE_REMOVE;
}

int
main (int argc, char **argv)
{
  g_autoptr(FpContext) context = NULL;
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GError) error = NULL;
  g_autoptr(FpImage) image = NULL;
  GPtrArray *devices;
  FpDevice *device = NULL;
  guint timer;
  gboolean checked;

  if (argc != 2 || g_strcmp0 (argv[1], "--run-idle") != 0)
    {
      g_printerr ("Keep the sensor empty. Usage: %s --run-idle\n", argv[0]);
      return 2;
    }
  g_unsetenv ("G_MESSAGES_DEBUG");
  g_unsetenv ("FP_DEBUG_TRANSFER");
  g_unsetenv ("LIBFPRINT_DEBUG");
  g_unsetenv ("EGIS0575_FRAME_DUMP_DIR");
  g_unsetenv ("EGIS0575_PGM_DEBUG_DIR");
  g_unsetenv ("EGIS0575_LIVE_FRAME_PATH");
  g_unsetenv ("EGIS0575_SKIP_CALIBRATION");
  g_unsetenv ("EGIS0575_AGC");
  g_unsetenv ("EGIS0575_AGC_71");
  g_unsetenv ("EGIS0575_ACTIVE_WIDTH");
  g_setenv ("EGIS0575_MASK_DIAGNOSTIC", "1", TRUE);
  g_setenv ("FP_DRIVERS_ALLOWLIST", "egis0575", TRUE);
  context = fp_context_new ();
  devices = fp_context_get_devices (context);
  for (guint i = 0; i < devices->len; i++)
    {
      FpDevice *candidate = g_ptr_array_index (devices, i);

      if (g_strcmp0 (fp_device_get_driver (candidate), "egis0575") == 0)
        {
          if (device)
            {
              g_printerr ("Multiple EH575 sensors; refusing ambiguous check.\n");
              return 1;
            }
          device = candidate;
        }
    }
  if (!device || !fp_device_open_sync (device, NULL, &error))
    {
      g_printerr ("EH575 unavailable: %s\n", error ? error->message : "no accessible device");
      return 1;
    }
  g_object_set_data (G_OBJECT (cancel), "timer", &timer);
  timer = g_timeout_add_seconds (15, cancel_check, cancel);
  image = fp_device_capture_sync (device, TRUE, cancel, &error);
  g_clear_handle_id (&timer, g_source_remove);
  /* There is deliberately no image. Accept only the matching driver signal. */
  checked = !image && g_error_matches (error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_GENERAL) &&
            g_str_equal (error->message, "EH575 idle-only check complete");
  if (!checked)
    g_printerr ("Idle check failed: %s\n", error ? error->message : "unexpected capture");
  g_clear_error (&error);
  if (!fp_device_close_sync (device, NULL, &error))
    {
      g_printerr ("Close failed: %s\n", error->message);
      return 1;
    }
  return checked ? 0 : 1;
}
