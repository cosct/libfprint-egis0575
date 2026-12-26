/*
 * EH575 capture and calibration regression tests (LGPL-2.1-or-later).
 * Include the driver so these tests exercise its actual static helpers and
 * state handler. USB entry points are replaced below, so no test can access
 * hardware. Most tests use a recording SSM; lifecycle tests drain real SSMs
 * through a single outstanding synthetic transfer.
 */
#define FP_COMPONENT "egis0575"
#include "drivers_api.h"
#include "../libfprint/drivers/egis0575/egis0575-engine.h"
#include "../libfprint/drivers/egis0575/egis0575-quality.h"

static int test_classify103 (const uint8_t *raw, Egis0575QResult *result);
static int test_extract (const uint8_t *raw, Egis0575EFeatureSet *set);
static int test_extract_live (const uint8_t *raw, Egis0575EFeatureSet *set);
static int test_match (const Egis0575EFeatureSet *gallery, const Egis0575EFeatureSet *probe, int *votes);
#define egis0575_e_match test_match
#define egis0575_q_classify103 test_classify103
#define egis0575_e_extract test_extract
#define egis0575_e_extract_live test_extract_live

static GUsbDevice *test_usb_device (FpDevice *dev);
static gboolean test_claim_interface (GUsbDevice *usb, gint iface,
                                       GUsbDeviceClaimInterfaceFlags flags, GError **error);
static gboolean test_release_interface (GUsbDevice *usb, gint iface,
                                         GUsbDeviceClaimInterfaceFlags flags, GError **error);
static void test_transfer_submit (FpiUsbTransfer *transfer, guint timeout,
                                  GCancellable *cancellable, FpiUsbTransferCallback callback,
                                  gpointer user_data);
static void test_ssm_jump_delayed (FpiSsm *ssm, int state, int delay);

/* Advance only the driver's clock for deterministic frame sequences. */
static gint64 frame_time;
static gint64
test_monotonic_time (void)
{
  return frame_time ? frame_time : g_get_monotonic_time ();
}

#define g_get_monotonic_time test_monotonic_time
#define fpi_ssm_jump_to_state_delayed test_ssm_jump_delayed
#define fpi_device_get_usb_device test_usb_device
#define g_usb_device_claim_interface test_claim_interface
#define g_usb_device_release_interface test_release_interface
#define fpi_usb_transfer_submit test_transfer_submit
#include "../libfprint/drivers/egis0575/egis0575.c"
#undef g_get_monotonic_time
#undef fpi_ssm_jump_to_state_delayed
#undef fpi_device_get_usb_device
#undef g_usb_device_claim_interface
#undef g_usb_device_release_interface
#undef fpi_usb_transfer_submit
#undef egis0575_q_classify103
#undef egis0575_e_extract
#undef egis0575_e_extract_live
#undef egis0575_e_match

static int quality_override = G_MININT;
static const Egis0575EFeatureSet *extract_override;
static guint quality_calls, extract_calls, extract_live_calls, match_calls;

static int
test_match (const Egis0575EFeatureSet *gallery, const Egis0575EFeatureSet *probe, int *votes)
{
  match_calls++;
  return egis0575_e_match (gallery, probe, votes);
}

static int
test_classify103 (const uint8_t *raw, Egis0575QResult *result)
{
  quality_calls++;
  if (quality_override != G_MININT)
    {
      memset (result, 0, sizeof (*result));
      result->image_type = quality_override;
      return quality_override;
    }
  return egis0575_q_classify103 (raw, result);
}

static int
test_extract (const uint8_t *raw, Egis0575EFeatureSet *set)
{
  extract_calls++;
  if (extract_override)
    {
      *set = *extract_override;
      set->features = g_memdup2 (set->features, set->count * sizeof (*set->features));
      return 0;
    }
  return egis0575_e_extract (raw, set);
}

static int
test_extract_live (const uint8_t *raw, Egis0575EFeatureSet *set)
{
  extract_live_calls++;
  return egis0575_e_extract_live (raw, set);
}

static guint last_delay_ms;
static int last_delay_state;

static void
test_ssm_jump_delayed (FpiSsm *ssm, int state, int delay)
{
  last_delay_ms = delay;
  last_delay_state = state;
  fpi_ssm_jump_to_state_delayed (ssm, state, delay);
}

static struct
{
  FpiUsbTransfer *pending;
  GCancellable  *cancellable;
  guint          claims, releases, submissions;
} usb;

static GUsbDevice *
test_usb_device (FpDevice *dev)
{
  return (GUsbDevice *) dev; /* opaque identity, never passed into libgusb */
}

static gboolean
test_claim_interface (GUsbDevice *device, gint iface,
                       GUsbDeviceClaimInterfaceFlags flags, GError **error)
{
  (void) device;
  (void) flags;
  (void) error;
  g_assert_cmpint (iface, ==, EGIS0575_INTERFACE);
  usb.claims++;
  return TRUE;
}

static gboolean
test_release_interface (GUsbDevice *device, gint iface,
                         GUsbDeviceClaimInterfaceFlags flags, GError **error)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 ((FpDevice *) device);

  (void) flags;
  (void) error;
  g_assert_cmpint (iface, ==, EGIS0575_INTERFACE);
  g_assert_false (self->transfer_in_flight);
  g_assert_null (usb.pending);
  if (fpi_device_get_current_action (FP_DEVICE (self)) == FPI_DEVICE_ACTION_CLOSE)
    {
      g_assert_false (self->running);
      g_assert_null (self->capture_ssm);
    }
  usb.releases++;
  return TRUE;
}

static void
test_transfer_submit (FpiUsbTransfer *transfer, guint timeout,
                      GCancellable *cancellable, FpiUsbTransferCallback callback,
                      gpointer user_data)
{
  g_assert_null (usb.pending);
  g_assert_cmpuint (timeout, ==, EGIS0575_TIMEOUT);
  usb.pending = transfer;
  usb.cancellable = cancellable ? g_object_ref (cancellable) : NULL;
  transfer->callback = callback;
  transfer->user_data = user_data;
  usb.submissions++;
}

static void
complete_test_transfer_length (gssize actual_length, GError *error)
{
  FpiUsbTransfer *transfer = g_steal_pointer (&usb.pending);
  g_autoptr(GCancellable) cancellable = g_steal_pointer (&usb.cancellable);
  FpiUsbTransferCallback callback;

  g_assert_nonnull (transfer);
  callback = transfer->callback;
  transfer->callback = NULL;
  transfer->actual_length = error ? -1 : actual_length;
  callback (transfer, transfer->device, transfer->user_data, error);
  fpi_usb_transfer_unref (transfer);
}

static void
complete_test_transfer (GError *error)
{
  g_assert_nonnull (usb.pending);
  complete_test_transfer_length (usb.pending->length, error);
}

/* Complete short reads from fprintd on SFX14-41G, 2026-12-25/26 UTC.
 * The service log only contains the first seven bytes: exclude every
 * response longer than that. See docs/eh575-runtime.md for provenance. */
static void
test_linux_short_acks (void)
{
  static const struct { guint index; guint8 command; guint8 response[7]; } samples[] = {
    {  0, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x40, 0x00, 0x01 } },
    {  1, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x0c, 0x22, 0x01 } },
    {  2, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x0b, 0x03, 0x01 } },
    {  3, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x0a, 0xfc, 0x01 } },
    {  4, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x40, 0x00, 0x01 } },
    {  7, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x23, 0x00, 0x01 } },
    {  8, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x24, 0x33, 0x01 } },
    {  9, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x20, 0x00, 0x01 } },
    { 10, 0x61, { 0x53, 0x49, 0x47, 0x45, 0x21, 0x66, 0x01 } },
    { 11, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x00, 0xaa, 0x01 } },
    { 11, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x00, 0xab, 0x01 } },
    { 12, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x01, 0x00, 0x01 } },
    { 14, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x2d, 0x47, 0x01 } },
    { 16, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x0f, 0x20, 0x01 } },
    { 18, 0x60, { 0x53, 0x49, 0x47, 0x45, 0x00, 0xab, 0x01 } },
  };

  for (guint i = 0; i < G_N_ELEMENTS (samples); i++)
    {
      const Packet *pkt = &EGIS0575_POST_CALIBRATION_PACKETS[samples[i].index];
      guint8 changed[7];

      g_assert_cmpuint (pkt->sequence[4], ==, samples[i].command);
      g_assert_cmpuint (pkt->sequence[5], ==, samples[i].response[4]);
      g_assert_true (packet_response_is_valid (pkt, samples[i].response, 7));
      g_assert_false (packet_response_is_valid (pkt, samples[i].response, 6));
      memcpy (changed, samples[i].response, 7);
      changed[6] = 0;
      g_assert_false (packet_response_is_valid (pkt, changed, 7));
    }
}

/* Explicitly synthetic ACKs, not captured hardware responses. Byte 5 remains
 * command data/progress; only byte 6 is the success status. */
static void
fill_synthetic_ack (guint8 *response, gsize length, guint8 data)
{
  g_assert_cmpuint (length, >=, 7);
  memset (response, 0, length);
  memcpy (response, "SIGE", 4);
  response[5] = data;
  response[6] = 1;
}

typedef enum
{
  RESPONSE_SUCCESS,
  RESPONSE_BAD_MAGIC,
  RESPONSE_BAD_STATUS,
  RESPONSE_SHORT,
  RESPONSE_NULL,
  RESPONSE_ZERO_HEADER,
  RESPONSE_LONG,
  RESPONSE_SHAPES,
} ResponseShape;

static gssize
shape_synthetic_ack (guint8 *response, gsize length, guint8 data, ResponseShape shape)
{
  fill_synthetic_ack (response, length, data);
  if (shape == RESPONSE_BAD_MAGIC)
    response[0] ^= 0xff;
  else if (shape == RESPONSE_BAD_STATUS)
    response[6] = 0;
  else if (shape == RESPONSE_ZERO_HEADER)
    memset (response, 0, length);
  return length + (shape == RESPONSE_LONG) - (shape == RESPONSE_SHORT);
}

static void
complete_synthetic_ack (ResponseShape shape, guint8 data)
{
  gssize length;

  g_assert_nonnull (usb.pending);
  g_assert_cmpuint (usb.pending->endpoint, ==, EGIS0575_EPIN);
  length = shape_synthetic_ack (usb.pending->buffer, usb.pending->length, data, shape);
  if (shape == RESPONSE_NULL)
    {
      usb.pending->free_buffer (usb.pending->buffer);
      usb.pending->buffer = NULL;
    }
  complete_test_transfer_length (length, NULL);
}

static void
reset_test_usb (void)
{
  g_assert_null (usb.pending);
  g_assert_null (usb.cancellable);
  memset (&usb, 0, sizeof usb);
}

static void
record_state (FpiSsm *ssm, FpDevice *dev)
{
  (void) ssm;
  (void) dev;
}

static FpiSsm *
new_test_ssm (FpDeviceEgis0575 *self, int state)
{
  FpiSsm *ssm = fpi_ssm_new (FP_DEVICE (self), record_state, SM_STATES_NUM);

  fpi_ssm_start (ssm, NULL);
  fpi_ssm_jump_to_state (ssm, state);
  return ssm;
}

typedef struct
{
  guint   calls;
  GError *error;
} ResponseResult;

static void
collect_response_result (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  ResponseResult *result = fpi_ssm_get_data (ssm);

  (void) dev;
  g_assert_cmpuint (result->calls, ==, 0);
  result->calls++;
  result->error = error;
}

static FpiSsm *
new_response_ssm (FpDeviceEgis0575 *self, int state, ResponseResult *result)
{
  FpiSsm *ssm = fpi_ssm_new (FP_DEVICE (self), record_state, SM_STATES_NUM);

  fpi_ssm_set_data (ssm, result, NULL);
  fpi_ssm_start (ssm, collect_response_result);
  fpi_ssm_jump_to_state (ssm, state);
  return ssm;
}

static void
assert_response_result (FpiSsm *ssm, ResponseResult *result, gboolean valid, int state)
{
  if (valid)
    {
      g_assert_cmpuint (result->calls, ==, 0);
      g_assert_no_error (result->error);
      g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, state);
      fpi_ssm_free (ssm);
    }
  else
    {
      g_assert_cmpuint (result->calls, ==, 1);
      g_assert_error (result->error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
      g_clear_error (&result->error);
    }
}

static guint8 *
new_calibration (void)
{
  guint8 *cal = g_malloc0 (EGIS0575_IMGSIZE);

  cal[0] = 0x55;
  cal[EGIS0575_IMGSIZE - 1] = 1;
  return cal;
}

static void
assert_calibration_state (const Egis0575CalibrationBlockState *state,
                          Egis0575CalibrationSource source,
                          Egis0575CalibrationValidity validity, guint64 generation)
{
  g_assert_cmpint (state->source, ==, source);
  g_assert_cmpint (state->validity, ==, validity);
  g_assert_cmpuint (state->generation, ==, generation);
}

static void
seed_test_calibration (FpDeviceEgis0575 *self, guint8 marker)
{
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_CHECK);

  g_assert_null (self->calibration);
  self->calibration = new_calibration ();
  self->calibration[0] = marker;
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_RESET);
}

static void
upload_test_calibration (FpDeviceEgis0575 *self)
{
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_ENTER_REQ);

  ssm_run_state (ssm, FP_DEVICE (self));
  complete_test_transfer (NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_WRITE);
  ssm_run_state (ssm, FP_DEVICE (self));
  complete_test_transfer (NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_ACK);
  ssm_run_state (ssm, FP_DEVICE (self));
  complete_synthetic_ack (RESPONSE_SUCCESS, 0x42);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_INIT);
}

static void
check_heuristics (const guint8 *raw, const guint8 *bg, gsize len,
                  int expected_coverage, int expected_intensity)
{
  FpDeviceEgis0575 self = { 0 };
  FpiUsbTransfer transfer = { 0 };
  int coverage = -1, intensity = -1;

  self.background = (guint8 *) bg;
  transfer.buffer = (guint8 *) raw;
  transfer.actual_length = len;
  calculate_finger_heuristics (&self, &transfer, &coverage, &intensity);
  g_assert_cmpint (coverage, ==, expected_coverage);
  g_assert_cmpint (intensity, ==, expected_intensity);
}

static void
test_positive_signal (void)
{
  const guint8 raw[] = { 130, 140, 150, 160 };
  const guint8 bg[] = { 110, 110, 110, 110 };

  check_heuristics (raw, bg, G_N_ELEMENTS (raw), 100, 35);
}

static void
test_negative_signal (void)
{
  const guint8 raw[] = { 90, 80, 70, 60 };
  const guint8 bg[] = { 110, 110, 110, 110 };

  check_heuristics (raw, bg, G_N_ELEMENTS (raw), 100, 35);
}

static void
test_idle_signal (void)
{
  const guint8 raw[] = { 108, 109, 111, 112 };
  const guint8 bg[] = { 110, 110, 110, 110 };

  check_heuristics (raw, bg, G_N_ELEMENTS (raw), 0, 0);
}

static void
test_no_background (void)
{
  const guint8 raw[] = { 0, 15, 16, 100 };

  check_heuristics (raw, NULL, G_N_ELEMENTS (raw), 50, 58);
}

static void
test_empty_signal (void)
{
  check_heuristics (NULL, NULL, 0, 0, 0);
}

static void
test_snapshot_padding (void)
{
  FpDeviceEgis0575 self = { 0 };
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE], bg[EGIS0575_IMGSIZE];
  g_autoptr(FpImage) img = NULL;

  memset (raw, 140, sizeof raw);
  memset (bg, 110, sizeof bg);
  self.active_width = EGIS0575_SENSOR_STRIDE_X;
  self.padded_img_width = 104;
  self.background = bg;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  img = create_background_snapshot (&self, &transfer);

  for (guint y = 0; y < img->height; y++)
    g_assert_cmpuint (img->data[y * img->width + self.active_width], ==,
                      img->data[y * img->width + self.active_width - 1]);
}

static void
test_snapshot_signed (void)
{
  FpDeviceEgis0575 self = { 0 };
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE], bg[EGIS0575_IMGSIZE];
  g_autoptr(FpImage) img = NULL;

  memset (raw, 80, sizeof raw);
  memset (bg, 110, sizeof bg);
  self.active_width = EGIS0575_SENSOR_STRIDE_X;
  self.padded_img_width = 104;
  self.background = bg;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  img = create_background_snapshot (&self, &transfer);
  for (guint i = 0; i < img->width * img->height; i++)
    g_assert_cmpuint (img->data[i], ==, 98);
}

/* Slow reference for both passes. Each window reads unmodified pixels. */
static guint8
reference_median (const guint8 *center, gint stride)
{
  guint8 sorted[9];
  guint n = 0;

  for (int y = -1; y <= 1; y++)
    for (int x = -1; x <= 1; x++)
      {
        guint8 v = center[y * stride + x];
        guint i = n++;

        while (i && sorted[i - 1] > v)
          {
            sorted[i] = sorted[i - 1];
            i--;
          }
        sorted[i] = v;
      }
  return sorted[4];
}

static void
test_median_windows (void)
{
  g_autoptr(FpImage) img = fp_image_new (3, 3);

  for (guint mask = 0; mask < 512; mask++)
    {
      guint8 expected[9];

      for (guint i = 0; i < 9; i++)
        expected[i] = img->data[i] = (mask & (1u << i)) ? 255 : 0;
      expected[4] = reference_median (expected + 4, 3);
      denoise_snapshot_median3x3 (img);
      g_assert_cmpmem (img->data, 9, expected, 9);
    }
}

static void
check_stage2_pixels (guint w, guint h, guint pattern, gboolean disabled)
{
  g_autoptr(FpImage) img = fp_image_new (w, h);
  g_autofree guint8 *expected = g_malloc (w * h);
  guint histogram[256] = { 0 };
  guint lo, hi, p5, p99, ridge, expected_ridge = 0, noise = 0, interior = 0;

  for (guint i = 0; i < w * h; i++)
    {
      guint v = (i * 17 + i / w * 29 + (i % 31) * 3) & 0xff;

      if (pattern == 1)
        v = 179;
      else if (pattern == 2)
        v = i % 2 ? 180 : 179;
      else if (pattern == 3)
        v = i % 113 ? 180 : 0;
      img->data[i] = expected[i] = v;
    }
  for (guint y = 1; y + 1 < h; y++)
    for (guint x = 1; x + 1 < w; x++)
      expected[y * w + x] = reference_median (img->data + y * w + x, w);
  denoise_snapshot_median3x3 (img);
  g_assert_cmpmem (img->data, w * h, expected, w * h);

  for (guint i = 0; i < w * h; i++)
    histogram[expected[i]]++;
  lo = histogram_percentile_value (histogram, w * h, 5);
  hi = histogram_percentile_value (histogram, w * h, 99);
  for (guint i = 0; i < w * h; i++)
    {
      if (!disabled && hi > lo)
        {
          guint v = CLAMP (expected[i], lo, hi) - lo;

          expected[i] = 20 + (v * 225 + (hi - lo) / 2) / (hi - lo);
        }
      expected_ridge += expected[i] < 180;
    }
  ridge = enhance_snapshot_image_stretch5 (img, &p5, &p99);
  g_assert_cmpuint (p5, ==, lo);
  g_assert_cmpuint (p99, ==, hi);
  g_assert_cmpuint (ridge, ==, expected_ridge);
  g_assert_cmpmem (img->data, w * h, expected, w * h);

  for (guint y = 1; y + 1 < h; y++)
    for (guint x = 1; x + 1 < w; x++)
      {
        const guint8 *center = expected + y * w + x;
        int median = reference_median (center, w);

        noise += ABS ((int) *center - median) > 25;
        interior++;
      }
  g_assert_cmpuint (stage2_grain_pct_x1000 (img), ==,
                    interior ? noise * 100000ULL / interior : G_MAXUINT);
}

static void
test_stage2_pixels (void)
{
  g_autofree gchar *saved = g_strdup (g_getenv ("EGIS0575_DISABLE_STRETCH"));

  for (guint disabled = 0; disabled <= 1; disabled++)
    {
      g_setenv ("EGIS0575_DISABLE_STRETCH", disabled ? "1" : "0", TRUE);
      check_stage2_pixels (2, 5, 0, disabled);
      check_stage2_pixels (7, 2, 0, disabled);
      check_stage2_pixels (5, 7, 0, disabled);
      check_stage2_pixels (200, 104, 0, disabled);
      for (guint pattern = 0; pattern < 4; pattern++)
        check_stage2_pixels (208, 104, pattern, disabled);
    }
  if (saved)
    g_setenv ("EGIS0575_DISABLE_STRETCH", saved, TRUE);
  else
    g_unsetenv ("EGIS0575_DISABLE_STRETCH");
}

static void
benchmark_stage2_pixels (void)
{
  g_autoptr(FpImage) img = fp_image_new (208, 104);
  guint8 raw[208 * 104];
  const guint iterations = 100;
  guint checksum = 0;
  gint64 start = 0;
  double us;
  guint handler = g_log_set_handler (G_LOG_DOMAIN, G_LOG_LEVEL_DEBUG, g_log_default_handler, NULL);

  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = (i * 17 + i / 208 * 29 + (i % 31) * 3) & 0xff;
  for (guint i = 0; i <= iterations; i++)
    {
      if (i == 1)
        start = g_get_monotonic_time ();
      memcpy (img->data, raw, sizeof raw);
      denoise_snapshot_median3x3 (img);
      checksum += enhance_snapshot_image_stretch5 (img, NULL, NULL);
      checksum += stage2_grain_pct_x1000 (img);
    }
  us = (g_get_monotonic_time () - start) / (double) iterations;
  g_log_remove_handler (G_LOG_DOMAIN, handler);
  g_test_minimized_result (us, "Stage-2 preprocessing %.2f us/frame (checksum %u)", us, checksum);
}

static void
test_mixed_signal (void)
{
  const guint8 raw[] = { 95, 94, 125, 126 };
  const guint8 bg[] = { 110, 110, 110, 110 };

  check_heuristics (raw, bg, G_N_ELEMENTS (raw), 50, 16);
}

static void
test_engine_input_background (gconstpointer data)
{
  Egis0575EngineInput input = GPOINTER_TO_UINT (data);
  FpDeviceEgis0575 self = { 0 };
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE], bg[EGIS0575_IMGSIZE];
  guint8 original[EGIS0575_IMGSIZE], expected[EGIS0575_IMGSIZE];
  const guint8 values[] = { 0, 80, 110, 140, 255 };
  const guint8 centered[] = { 18, 98, 128, 158, 255 };
  g_autofree guint8 *prepared = NULL;

  memset (bg, 110, sizeof bg);
  for (guint i = 0; i < sizeof raw; i++)
    {
      raw[i] = original[i] = values[i % G_N_ELEMENTS (values)];
      expected[i] = input == EGIS0575_ENGINE_INPUT_RAW ? raw[i] :
                    centered[i % G_N_ELEMENTS (centered)];
    }
  raw[0] = original[0] = 0;
  bg[0] = 255;
  expected[0] = 0;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  self.background = bg;
  prepared = prepare_engine_raw (&self, &transfer, input);
  g_assert_nonnull (prepared);
  g_assert_true (prepared != raw);
  g_assert_cmpmem (prepared, sizeof raw, expected, sizeof expected);
  g_assert_cmpmem (raw, sizeof raw, original, sizeof original);
  g_assert_cmpuint (bg[0], ==, 255);
  g_assert_cmpuint (bg[EGIS0575_IMGSIZE - 1], ==, 110);

  g_assert_null (prepare_engine_raw (&self, NULL, input));
  transfer.actual_length--;
  g_assert_null (prepare_engine_raw (&self, &transfer, input));
  transfer.actual_length++;
  transfer.buffer = NULL;
  g_assert_null (prepare_engine_raw (&self, &transfer, input));
  transfer.buffer = raw;
  g_assert_null (prepare_engine_raw (&self, &transfer, 255));

  self.background = NULL;
  g_clear_pointer (&prepared, g_free);
  prepared = prepare_engine_raw (&self, &transfer, input);
  if (input == EGIS0575_ENGINE_INPUT_CENTERED)
    g_assert_null (prepared);
  else
    g_assert_cmpmem (prepared, sizeof raw, raw, sizeof raw);
}

static void
test_snapshot_saturation (void)
{
  FpDeviceEgis0575 self = { 0 };
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE], bg[EGIS0575_IMGSIZE];
  g_autoptr(FpImage) img = NULL;

  memset (raw, 255, sizeof raw);
  memset (bg, 0, sizeof bg);
  raw[0] = 0;
  bg[0] = 255;
  self.active_width = EGIS0575_SENSOR_STRIDE_X;
  self.padded_img_width = 104;
  self.background = bg;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  img = create_background_snapshot (&self, &transfer);
  g_assert_cmpuint (img->data[0], ==, 0);
  g_assert_cmpuint (img->data[1], ==, 255);

  g_clear_object (&img);
  self.background = NULL;
  img = create_background_snapshot (&self, &transfer);
  g_assert_cmpmem (img->data, self.active_width, raw, self.active_width);

  g_clear_object (&img);
  transfer.actual_length--;
  g_assert_null (create_background_snapshot (&self, &transfer));
}

static void
test_broken_frames_not_present (void)
{
  FpDeviceEgis0575 self = { 0 };
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE], bg[EGIS0575_IMGSIZE];

  memset (bg, 110, sizeof bg);
  self.background = bg;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  memset (raw, 0, sizeof raw);
  g_assert_false (finger_detected (&self, &transfer));
  memset (raw, 255, sizeof raw);
  g_assert_false (finger_detected (&self, &transfer));
}

static void
test_new_action_rereads_calibration (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);

  seed_test_calibration (self, 0x55);
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_nonnull (self->last_session_cal);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
  assert_calibration_state (&self->cal_state.active, EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good, EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  reset_action_state (self);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
  g_assert_cmpuint (self->cal_state.data_generation, ==, 1);

  seed_test_calibration (self, 0x66);
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x66);
  assert_calibration_state (&self->cal_state.last_good, EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 2);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
}

static void
test_cached_calibration_full_chain (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_START);

  self->calibration = new_calibration ();
  self->background = g_malloc0 (EGIS0575_IMGSIZE);
  self->capture_armed = TRUE;
  fpi_device_report_finger_status (FP_DEVICE (self), FP_FINGER_STATUS_NEEDED);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_false (self->capture_armed);
  g_assert_cmpuint (fp_device_get_finger_status (FP_DEVICE (self)), ==, FP_FINGER_STATUS_NONE);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_CAL_RESET);
  g_assert_null (self->calibration);
  g_assert_nonnull (self->last_session_cal);
  g_assert_null (self->background);
  g_assert_cmpuint (self->background_warmup_remaining, ==, EGIS0575_BACKGROUND_WARMUP_FRAMES);
}

static void
test_cancel_broken_calibration (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_CHECK);

  self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
  self->stop = TRUE;
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
  g_assert_cmpuint (self->cal_read_recoveries, ==, 0);
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_null (self->last_session_cal);
}

static void
test_partial_calibration_not_cached (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);

  self->last_session_cal = new_calibration ();
  self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
  self->calibration[0] = 0x66;
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);

  self->calibration = new_calibration ();
  self->calibration[0] = 0x77;
  self->cal_recovery_adopted = TRUE;
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
}

static void
test_short_calibration_not_cached (gconstpointer data)
{
  int kind = GPOINTER_TO_INT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  FpiSsm *ssm = new_test_ssm (self, SM_CAL_READ_RESP);
  FpiUsbTransfer transfer = { 0 };
  GError *error = kind == 0 ? g_error_new_literal (G_IO_ERROR, G_IO_ERROR_FAILED,
                                                 "synthetic short calibration read") : NULL;

  self->last_session_cal = new_calibration ();
  self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
  transfer.actual_length = kind == 1 ? 0 : EGIS0575_IMGSIZE - 56;
  memset (self->calibration, 0x66, transfer.actual_length);
  transfer.buffer = self->calibration;
  transfer.ssm = ssm;
  /* A near-complete short read passes the tail heuristic. The read callback
   * must discard it before failure frees the SSM, without replacing fallback. */
  cal_block_read_cb (&transfer, FP_DEVICE (self), NULL, error);
  g_assert_null (self->calibration);
  reset_action_state (self);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
}

static void
test_complete_calibration_read (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_READ_RESP);
  FpiUsbTransfer transfer = { 0 };

  self->calibration = new_calibration ();
  transfer.actual_length = EGIS0575_IMGSIZE;
  transfer.buffer = self->calibration;
  transfer.ssm = ssm;
  cal_block_read_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_nonnull (self->calibration);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_CHECK);
  g_assert_cmpint (self->cal_state.active.validity, ==, EGIS0575_CAL_VALID_NONE);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_RESET);
  assert_calibration_state (&self->cal_state.active, EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
  assert_calibration_state (&self->cal_state.last_good, EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
}

static void
test_adopt_calibration (gconstpointer data)
{
  gboolean with_template = GPOINTER_TO_INT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_CHECK);

  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  if (with_template)
    {
      self->embedded_cal = new_calibration ();
      self->embedded_cal[0] = 0x66;
    }
  self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
  self->cal_read_recoveries = 1;
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Calibration block broken*");
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Recovering: uploading*");
  ssm_run_state (ssm, FP_DEVICE (self));
  g_test_assert_expected_messages ();
  g_assert_true (self->cal_recovery_adopted);
  g_assert_cmpuint (self->calibration[0], ==, with_template ? 0x66 : 0x55);
  g_assert_true (self->calibration != self->last_session_cal);
  g_assert_true (self->calibration != self->embedded_cal);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_CAL_RESET);
  assert_calibration_state (&self->cal_state.last_good, EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  assert_calibration_state (&self->cal_state.active,
                            with_template ? EGIS0575_CAL_SOURCE_TEMPLATE : EGIS0575_CAL_SOURCE_PREVIOUS_SESSION,
                            with_template ? EGIS0575_CAL_VALID_NONE : EGIS0575_CAL_VALID_VDM_ONLY,
                            with_template ? 2 : 1);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);

  /* A poll retry must not discard the adopted block, and its read phase
   * must skip USB readout rather than overwrite the fallback. */
  fpi_ssm_jump_to_state (ssm, SM_CAL_START);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_true (self->cal_recovery_adopted);
  g_assert_nonnull (self->calibration);
  fpi_ssm_jump_to_state (ssm, SM_CAL_READ_REQ);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_RESET);
  g_assert_cmpuint (self->cal_state.data_generation, ==, with_template ? 2 : 1);
  reset_action_state (self);
  g_assert_null (self->calibration);
  assert_calibration_state (&self->cal_state.active, EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good, EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
}

static void
test_pre_cal_poll (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_PRE_CAL_POLL_RESP);
  FpiUsbTransfer transfer = { 0 };
  guint8 status[7] = { 0 };

  transfer.ssm = ssm;
  transfer.buffer = status;
  transfer.actual_length = sizeof status;
  fill_synthetic_ack (status, sizeof status, 0);
  cal_status_poll_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_CAL_POLL_REQ);
  fpi_ssm_jump_to_state (ssm, SM_PRE_CAL_POLL_RESP);
  status[5] = 1;
  cal_status_poll_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_PHASE_1);

  fpi_ssm_jump_to_state (ssm, SM_PRE_CAL_POLL_RESP);
  self->stop = TRUE;
  cal_status_poll_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
  g_assert_cmpuint (self->cal_poll_iters, ==, 2);

  fpi_ssm_jump_to_state (ssm, SM_CAL_START);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
}

static void
test_failed_adoption (gconstpointer data)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE];

  memset (raw, GPOINTER_TO_INT (data), sizeof raw);
  self->calibration = new_calibration ();
  self->last_session_cal = new_calibration ();
  self->cal_recovery_adopted = TRUE;
  self->cal_read_recoveries = 2;
  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  transfer.ssm = ssm;
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Adopted calibration produced uniform frames*");
  save_img (&transfer, FP_DEVICE (self));
  g_test_assert_expected_messages ();
  g_assert_null (self->calibration);
  g_assert_null (self->last_session_cal);
  g_assert_null (self->background);
  g_assert_false (self->cal_recovery_adopted);
  g_assert_cmpuint (self->cal_read_recoveries, ==, 2);
  fpi_ssm_cancel_delayed_state_change (ssm);
}

static void
test_dispose_calibration (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);

  reset_test_usb ();
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  seed_test_calibration (self, 0x66);
  upload_test_calibration (self);
  self->embedded_cal = new_calibration ();
  g_object_run_dispose (G_OBJECT (self));
  g_assert_null (self->calibration);
  g_assert_null (self->last_session_cal);
  g_assert_null (self->embedded_cal);
  assert_calibration_state (&self->cal_state.active, EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good, EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  g_assert_cmpuint (self->cal_state.data_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
}

static void
test_calibration_read_metadata (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_READ_RESP);

  reset_test_usb ();
  for (guint generation = 1; generation <= 2; generation++)
    {
      guint8 marker = generation == 1 ? 0x55 : 0x66;
      g_autofree guint8 *cal = new_calibration ();

      cal[0] = marker;
      fpi_ssm_jump_to_state (ssm, SM_CAL_READ_RESP);
      ssm_run_state (ssm, FP_DEVICE (self));
      g_assert_cmpuint (usb.pending->endpoint, ==, EGIS0575_EPIN);
      g_assert_cmpint (usb.pending->length, ==, EGIS0575_IMGSIZE);
      assert_calibration_state (&self->cal_state.active,
                                EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_NONE, 0);
      memcpy (usb.pending->buffer, cal, EGIS0575_IMGSIZE);
      complete_test_transfer (NULL);
      g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_CHECK);
      g_assert_cmpint (self->cal_state.active.validity, ==, EGIS0575_CAL_VALID_NONE);
      ssm_run_state (ssm, FP_DEVICE (self));
      assert_calibration_state (&self->cal_state.active,
                                EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, generation);
      g_assert_cmpuint (self->cal_state.last_good.generation, ==, generation - 1);
      g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
      g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
      reset_action_state (self);
      g_assert_null (self->calibration);
      g_assert_cmpuint (self->last_session_cal[0], ==, marker);
      assert_calibration_state (&self->cal_state.last_good,
                                EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, generation);
    }
  reset_action_state (self);
  g_assert_cmpuint (self->cal_state.data_generation, ==, 2);
  g_assert_cmpuint (usb.submissions, ==, 2);
}

static void
test_calibration_failed_read_metadata (gconstpointer data)
{
  gboolean null_buffer = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_CAL_READ_RESP, &result);
  g_autofree guint8 *cal = new_calibration ();

  reset_test_usb ();
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  ssm_run_state (ssm, FP_DEVICE (self));
  memcpy (usb.pending->buffer, cal, EGIS0575_IMGSIZE);
  if (null_buffer)
    usb.pending->buffer = NULL; /* the device, not the transfer, owns this block */
  complete_test_transfer_length (EGIS0575_IMGSIZE - !null_buffer, NULL);
  g_assert_false (self->transfer_in_flight);
  g_assert_null (self->calibration);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
  g_assert_cmpuint (self->cal_state.data_generation, ==, 1);
  assert_response_result (ssm, &result, FALSE, 0);
}

static void
test_calibration_stopped_read_metadata (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_CAL_READ_RESP, &result);
  g_autofree guint8 *cal = new_calibration ();

  reset_test_usb ();
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  ssm_run_state (ssm, FP_DEVICE (self));
  cal[0] = 0x66;
  memcpy (usb.pending->buffer, cal, EGIS0575_IMGSIZE);
  self->stop = TRUE;
  if (mode == 2)
    complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                "synthetic stopped VDM read"));
  else
    {
      if (mode == 3)
        usb.pending->buffer = NULL;
      complete_test_transfer_length (EGIS0575_IMGSIZE - (mode == 1), NULL);
    }
  g_assert_false (self->transfer_in_flight);
  assert_response_result (ssm, &result, TRUE, SM_DONE);
  reset_action_state (self);
  g_assert_null (self->calibration);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, mode == 0 ? 2 : 1);
  g_assert_cmpuint (self->last_session_cal[0], ==, mode == 0 ? 0x66 : 0x55);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
}

static void
test_calibration_reclaim_metadata (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_INIT);

  reset_test_usb ();
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  seed_test_calibration (self, 0x66);
  frame_time = 2000000;
  upload_test_calibration (self);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 1);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 2);
  self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM;
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpuint (usb.releases, ==, 1);
  g_assert_cmpuint (usb.claims, ==, 1);
  g_assert_cmpuint (self->frame_reads_this_claim, ==, 0);
  g_assert_cmpint (last_delay_state, ==, SM_POST_RESET);
  fpi_ssm_cancel_delayed_state_change (ssm);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 2);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 1);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  g_assert_cmpint (self->last_full_init_time, ==, 2000000);
  frame_time = 3000000;
  upload_test_calibration (self);
  g_assert_cmpuint (self->cal_state.data_generation, ==, 2);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 2);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 2);
  g_assert_cmpint (self->last_full_init_time, ==, frame_time);
  reset_action_state (self);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 2);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x66);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  g_assert_cmpuint (usb.submissions, ==, 6);
  frame_time = 0;
}

static void
test_calibration_adoption_metadata (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean with_template = mode & 1;
  gboolean reject_frame = mode & 2;
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_CAL_CHECK);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };
  guint64 generation = with_template ? 2 : 1;
  Egis0575CalibrationSource source = with_template ? EGIS0575_CAL_SOURCE_TEMPLATE :
                                                   EGIS0575_CAL_SOURCE_PREVIOUS_SESSION;

  reset_test_usb ();
  frame_time = 2000000;
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  if (with_template)
    {
      self->embedded_cal = new_calibration ();
      self->embedded_cal[0] = 0x66;
    }
  self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
  self->cal_read_recoveries = 1;
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Calibration block broken*");
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Recovering: uploading*");
  ssm_run_state (ssm, FP_DEVICE (self));
  g_test_assert_expected_messages ();
  upload_test_calibration (self);
  g_assert_true (self->cal_recovery_adopted);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 1);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, generation);
  g_assert_cmpint (self->cal_state.active.validity, ==,
                   with_template ? EGIS0575_CAL_VALID_NONE : EGIS0575_CAL_VALID_VDM_ONLY);
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = reject_frame ? 0 : 99 + i % 3;
  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  fpi_ssm_jump_to_state (ssm, SM_RESP);
  if (reject_frame)
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Adopted calibration produced uniform frames*");
  save_img (&transfer, FP_DEVICE (self));
  g_assert_false (self->cal_recovery_adopted);
  if (reject_frame)
    {
      g_test_assert_expected_messages ();
      g_assert_null (self->calibration);
      g_assert_null (self->last_session_cal);
      assert_calibration_state (&self->cal_state.active,
                                EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
      assert_calibration_state (&self->cal_state.last_good,
                                EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
      g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
      g_assert_cmpuint (self->cal_state.upload_generation, ==, 1);
      fpi_ssm_cancel_delayed_state_change (ssm);
      frame_time = 0;
      return;
    }
  assert_calibration_state (&self->cal_state.active, source, EGIS0575_CAL_VALID_VDM_ONLY, generation);
  g_assert_cmpuint (self->cal_state.last_good.generation, ==, 1);
  reset_action_state (self);
  assert_calibration_state (&self->cal_state.last_good, source, EGIS0575_CAL_VALID_VDM_ONLY, generation);
  g_assert_cmpuint (self->last_session_cal[0], ==, with_template ? 0x66 : 0x55);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  frame_time = 0;
}

static const Packet *ack_test_packets[] = {
  &EGIS0575_POST_CALIBRATION_PACKETS[0],  /* 60 */
  &EGIS0575_POST_CALIBRATION_PACKETS[1],  /* 61 */
  &EGIS0575_POST_CALIBRATION_PACKETS[15], /* 62 67 03 */
  &EGIS0575_CAL_PHASE_1_PACKETS[7],       /* 63, 9-byte response */
  &EGIS0575_POST_CALIBRATION_PACKETS[6],  /* 63, 13-byte response */
  &EGIS0575_POST_CALIBRATION_PACKETS[5],  /* 63, 18-byte response */
  &EGIS0575_CAL_ENTER_PACKET,            /* 73 final ACK */
};

static void
test_capture_ack (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  ResponseShape shape = mode % RESPONSE_SHAPES;
  const Packet *pkt = ack_test_packets[mode / RESPONSE_SHAPES];
  Packet packets[] = { *pkt, *pkt };
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_RESP, &result);
  guint8 response[32];
  FpiUsbTransfer transfer = { .ssm = ssm };

  self->pkt_array = packets;
  self->pkt_array_len = G_N_ELEMENTS (packets);
  transfer.actual_length = shape_synthetic_ack (response, pkt->response_length, 0xa5, shape);
  transfer.buffer = shape == RESPONSE_NULL ? NULL : response;
  resp_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (self->current_index, ==, shape == RESPONSE_SUCCESS ? 1 : 0);
  assert_response_result (ssm, &result, shape == RESPONSE_SUCCESS, SM_REQ);
}

static void
test_pre_init_required_ack (gconstpointer data)
{
  ResponseShape shape = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_RESP, &result);
  guint8 response[7];
  FpiUsbTransfer transfer = { .buffer = response, .ssm = ssm };

  self->pkt_array = EGIS0575_POST_INIT_PACKETS;
  self->pkt_array_len = EGIS0575_POST_INIT_PACKETS_LENGTH;
  self->current_index = 1;
  self->has_pre_init_run = TRUE;
  transfer.actual_length = shape_synthetic_ack (response, sizeof response, 1, shape);
  response[4] = 1;
  resp_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_true (self->pkt_array == (shape == RESPONSE_SUCCESS ?
                                    EGIS0575_PRE_INIT_PACKETS : EGIS0575_POST_INIT_PACKETS));
  g_assert_cmpint (self->current_index, ==, shape == RESPONSE_SUCCESS ? 0 : 1);
  g_assert_cmpint (self->has_pre_init_run, ==, shape != RESPONSE_SUCCESS);
  assert_response_result (ssm, &result, shape == RESPONSE_SUCCESS, SM_REQ);
}

static void
test_non_ack_response (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  guint kind = mode / 3;
  guint shape = mode % 3;
  const Packet *pkt = kind == 0 ? &EGIS0575_POST_CALIBRATION_PACKETS[EGIS0575_POST_CALIBRATION_PACKETS_LENGTH - 1] :
                      kind == 1 ? &EGIS0575_CAL_READ_REQ_PACKET :
                      kind == 2 ? &EGIS0575_PRE_RESET_PACKETS[2] :
                      &EGIS0575_SHUTDOWN_PACKETS[8];
  Packet packets[] = { *pkt, *pkt };
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_RESP, &result);
  guint8 response[EGIS0575_IMGSIZE + 1] = { 0 };
  FpiUsbTransfer transfer = { .buffer = response, .ssm = ssm };

  /* Raw 64/72 bytes have no ACK header. The 97 revision status and unknown
   * 71 fields must not inherit the confirmed commands' success predicate. */
  if (kind == 2)
    {
      memcpy (response, "SIGE", 4);
      response[5] = 0x42;
      response[6] = 2;
    }
  self->pkt_array = packets;
  self->pkt_array_len = G_N_ELEMENTS (packets);
  transfer.actual_length = pkt->response_length + (shape == 2) - (shape == 1);
  resp_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (self->current_index, ==, shape == 0 ? 1 : 0);
  assert_response_result (ssm, &result, shape == 0, SM_REQ);
}

static void
test_raw_frame_response (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_RESP, &result);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };

  reset_test_usb ();
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + i % 3;
  self->pkt_array = EGIS0575_POST_CALIBRATION_PACKETS;
  self->pkt_array_len = EGIS0575_POST_CALIBRATION_PACKETS_LENGTH;
  self->current_index = self->pkt_array_len - 1;
  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  resp_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (self->current_index, ==, 0);
  g_assert_cmpuint (self->frame_reads_this_claim, ==, 1);
  g_assert_cmpuint (self->background_warmup_remaining, ==, EGIS0575_BACKGROUND_WARMUP_FRAMES - 1);
  g_assert_cmpuint (usb.submissions, ==, 0);
  assert_response_result (ssm, &result, TRUE, SM_INIT);
}

static void
test_raw_frame_stop_response (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_RESP, &result);
  guint8 raw[EGIS0575_IMGSIZE] = { 0 };
  FpiUsbTransfer transfer = { .buffer = mode == 2 ? NULL : raw,
                             .actual_length = sizeof raw - (mode == 1), .ssm = ssm };
  GError *error = mode == 3 ? g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                 "synthetic stopped raw frame") : NULL;

  self->pkt_array = EGIS0575_POST_CALIBRATION_PACKETS;
  self->pkt_array_len = EGIS0575_POST_CALIBRATION_PACKETS_LENGTH;
  self->current_index = self->pkt_array_len - 1;
  self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM - 1;
  self->timeout_recoveries = 2;
  self->stop = TRUE;
  resp_cb (&transfer, FP_DEVICE (self), NULL, error);
  g_assert_cmpuint (self->frame_reads_this_claim, ==, EGIS0575_MAX_FRAMES_PER_CLAIM - (mode == 3));
  g_assert_cmpuint (self->timeout_recoveries, ==, mode == 0 ? 0 : 2);
  assert_response_result (ssm, &result, TRUE, SM_DONE);
  reset_action_state (self);
  g_assert_cmpuint (self->frame_reads_this_claim, ==, EGIS0575_MAX_FRAMES_PER_CLAIM - (mode == 3));
}

static void
test_cal_packet_ack (gconstpointer data)
{
  ResponseShape shape = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, PACKET_SSM_RESP, &result);

  reset_test_usb ();
  self->cal_pkt_array = EGIS0575_CAL_PHASE_3_PACKETS;
  self->cal_pkt_len = EGIS0575_CAL_PHASE_3_PACKETS_LENGTH;
  cal_packet_ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_true (self->transfer_in_flight);
  g_assert_cmpint (self->cal_pkt_index, ==, 0);
  complete_synthetic_ack (shape, 0x7f);
  g_assert_false (self->transfer_in_flight);
  g_assert_null (usb.pending);
  g_assert_cmpint (self->cal_pkt_index, ==, shape == RESPONSE_SUCCESS ? 1 : 0);
  assert_response_result (ssm, &result, shape == RESPONSE_SUCCESS, PACKET_SSM_LOOP);
}

static void
test_cal_poll_ack (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  guint phase = mode / (2 * RESPONSE_SHAPES);
  gboolean ready = (mode / RESPONSE_SHAPES) % 2;
  ResponseShape shape = mode % RESPONSE_SHAPES;
  const int states[] = { SM_PRE_CAL_POLL_RESP, SM_CAL_POLL_2_RESP,
                         SM_CAL_POLL_4_RESP, SM_RESET_POLL_RESP };
  const guint8 progress[] = { ready ? 0x80 : 0, ready ? 5 : 4,
                             ready ? 0 : 1, ready ? 0x42 : 0 };
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, states[phase], &result);
  guint8 response[8];
  FpiUsbTransfer transfer = { .ssm = ssm };

  transfer.actual_length = shape_synthetic_ack (response, 7, progress[phase], shape);
  transfer.buffer = shape == RESPONSE_NULL ? NULL : response;
  cal_status_poll_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpuint (self->cal_poll_iters, ==, shape == RESPONSE_SUCCESS ? 1 : 0);
  assert_response_result (ssm, &result, shape == RESPONSE_SUCCESS,
                          states[phase] + (ready ? 1 : -1));
}

static void
test_cal_upload_ack (gconstpointer data)
{
  ResponseShape shape = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, SM_CAL_CHECK, &result);

  reset_test_usb ();
  frame_time = 2000000;
  self->last_full_init_time = 17;
  self->calibration = new_calibration ();
  self->last_session_cal = new_calibration ();
  self->last_session_cal[0] = 0x66;
  self->capture_action_cancellable = g_cancellable_new ();
  self->shutdown_cancellable = g_cancellable_new ();
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_PRE_RESET);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);

  /* Preserve 73 OUT -> 5356-byte OUT -> IN7, with one transfer at a time.
   * Neither validated bytes nor a submitted read means upload succeeded. */
  fpi_ssm_jump_to_state (ssm, SM_CAL_ENTER_REQ);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpuint (usb.pending->endpoint, ==, EGIS0575_EPOUT);
  g_assert_cmpmem (usb.pending->buffer, usb.pending->length,
                   EGIS0575_CAL_ENTER_PACKET.sequence, EGIS0575_CAL_ENTER_PACKET.length);
  g_assert_true (usb.cancellable == self->capture_action_cancellable);
  complete_test_transfer (NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_WRITE);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpuint (usb.pending->endpoint, ==, EGIS0575_EPOUT);
  g_assert_cmpint (usb.pending->length, ==, EGIS0575_IMGSIZE);
  g_assert_true (usb.pending->buffer == self->calibration);
  complete_test_transfer (NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_CAL_ACK);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpuint (usb.pending->endpoint, ==, EGIS0575_EPIN);
  g_assert_cmpint (usb.pending->length, ==, 7);
  g_assert_cmpint (self->last_full_init_time, ==, 17);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  g_assert_true (self->transfer_in_flight);
  complete_synthetic_ack (shape, 0xfe);
  g_assert_false (self->transfer_in_flight);
  g_assert_cmpint (self->last_full_init_time, ==, shape == RESPONSE_SUCCESS ? frame_time : 17);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, shape == RESPONSE_SUCCESS ? 1 : 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, shape == RESPONSE_SUCCESS ? 1 : 0);
  g_assert_cmpuint (self->cal_state.active.generation, ==, 1);
  g_assert_cmpint (self->cal_state.active.validity, ==, EGIS0575_CAL_VALID_VDM_ONLY);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x66);
  g_assert_cmpuint (self->calibration[0], ==, 0x55);
  g_assert_cmpuint (usb.submissions, ==, 3);
  g_assert_cmpuint (usb.claims, ==, 0);
  g_assert_cmpuint (usb.releases, ==, 0);
  assert_response_result (ssm, &result, shape == RESPONSE_SUCCESS, SM_INIT);
  /* A failed hardware ACK must not turn validated read bytes into a broken
   * fallback or discard the previous good read before the next action. */
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  frame_time = 0;
}

static void
test_ack_stop_priority (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean poll = mode & 1;
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, poll ? SM_CAL_POLL_2_RESP : SM_RESP, &result);
  FpiUsbTransfer transfer = { .actual_length = 7, .ssm = ssm };
  GError *error = (mode & 2) ? g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                  "synthetic cancelled ACK") : NULL;

  self->stop = TRUE;
  self->pkt_array = EGIS0575_POST_CALIBRATION_PACKETS;
  self->pkt_array_len = EGIS0575_POST_CALIBRATION_PACKETS_LENGTH;
  if (poll)
    cal_status_poll_cb (&transfer, FP_DEVICE (self), NULL, error);
  else
    resp_cb (&transfer, FP_DEVICE (self), NULL, error);
  g_assert_cmpint (self->current_index, ==, 0);
  g_assert_cmpuint (self->cal_poll_iters, ==, 0);
  assert_response_result (ssm, &result, TRUE, SM_DONE);
}

static void
test_agc_ack_validation (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean write_ack = mode / RESPONSE_SHAPES;
  ResponseShape shape = mode % RESPONSE_SHAPES;
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, write_ack ? SM_AGC_ACK : SM_AGC_RESP, &result);
  guint8 response[8];
  FpiUsbTransfer transfer = { .ssm = ssm };

  self->agc_level_valid = TRUE;
  self->agc_level = 0x10;
  self->agc_b1 = 0xfc;
  transfer.actual_length = shape_synthetic_ack (response, 7, 0, shape);
  transfer.buffer = shape == RESPONSE_NULL ? NULL : response;
  if (write_ack)
    agc_ack_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  else
    agc_12_read_cb (&transfer, FP_DEVICE (self), NULL, NULL);
  if (shape != RESPONSE_SUCCESS)
    g_assert_cmpuint (self->agc_level, ==, 0x10);
  assert_response_result (ssm, &result, TRUE,
                          !write_ack && shape == RESPONSE_SUCCESS ? SM_AGC_WRITE : SM_INIT);
}

static void
test_agc_stop_priority (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, mode & 1 ? SM_AGC_ACK : SM_AGC_RESP, &result);
  FpiUsbTransfer transfer = { .actual_length = 7, .ssm = ssm };
  GError *error = mode & 2 ? g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                "synthetic stopped AGC ACK") : NULL;

  self->stop = TRUE;
  if (mode & 1)
    agc_ack_cb (&transfer, FP_DEVICE (self), NULL, error);
  else
    agc_12_read_cb (&transfer, FP_DEVICE (self), NULL, error);
  assert_response_result (ssm, &result, TRUE, SM_DONE);
}

static void
test_cal_packet_stop_priority (gconstpointer data)
{
  gboolean cancelled = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, PACKET_SSM_RESP, &result);

  reset_test_usb ();
  self->cal_pkt_array = EGIS0575_CAL_PHASE_3_PACKETS;
  self->cal_pkt_len = EGIS0575_CAL_PHASE_3_PACKETS_LENGTH;
  cal_packet_ssm_run_state (ssm, FP_DEVICE (self));
  self->stop = TRUE;
  if (cancelled)
    complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                "synthetic cancelled calibration packet"));
  else
    complete_synthetic_ack (RESPONSE_ZERO_HEADER, 0);
  g_assert_false (self->transfer_in_flight);
  g_assert_cmpint (self->cal_pkt_index, ==, 0);
  g_assert_cmpuint (result.calls, ==, 1);
  g_assert_no_error (result.error);
}

static void
test_cal_phase3_fill_mean_lifecycle (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  ResponseResult result = { 0 };
  FpiSsm *ssm = new_response_ssm (self, PACKET_SSM_RESP, &result);
  guchar resp10[10] = { 'S', 'I', 'G', 'E', 0x00, 0x11, 0x01, 0x22, 0x33, 0x7A };

  reset_test_usb ();
  self->cal_pkt_array = EGIS0575_CAL_PHASE_3_PACKETS;
  self->cal_pkt_len = EGIS0575_CAL_PHASE_3_PACKETS_LENGTH;
  self->cal_pkt_index = 0;
  cal_packet_ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_nonnull (usb.pending);
  g_assert_cmpint (usb.pending->length, ==, 10);
  memcpy (usb.pending->buffer, resp10, sizeof resp10);
  complete_test_transfer_length (sizeof resp10, NULL);
  g_assert_true (self->cal_state.pending_fill_mean_valid);
  g_assert_cmpuint (self->cal_state.pending_fill_mean, ==, 0x7A);
  g_assert_false (self->cal_state.active.fill_mean_valid);

  /* SM_CAL_READ_RESP clears active but must preserve pending_fill_mean for SM_CAL_CHECK. */
  calibration_clear_active (self);
  g_assert_true (self->cal_state.pending_fill_mean_valid);
  g_assert_cmpuint (self->cal_state.pending_fill_mean, ==, 0x7A);

  /* Valid SM_CAL_CHECK commits pending_fill_mean into active and clears pending. */
  self->calibration = g_malloc0 (EGIS0575_IMGSIZE);
  for (int i = 0; i < EGIS0575_IMGSIZE; i++)
    self->calibration[i] = (guint8) ((i * 7 + 3) & 0xff);
  {
    ResponseResult check_result = { 0 };
    FpiSsm *check_ssm = new_response_ssm (self, SM_CAL_CHECK, &check_result);

    ssm_run_state (check_ssm, FP_DEVICE (self));
    g_assert_no_error (check_result.error);
    g_assert_true (self->cal_state.active.fill_mean_valid);
    g_assert_cmpuint (self->cal_state.active.fill_mean, ==, 0x7A);
    g_assert_false (self->cal_state.pending_fill_mean_valid);
    fpi_ssm_free (check_ssm);
  }

  /* stash_calibration moves active.fill_mean into last_good and clears active. */
  stash_calibration (self);
  g_assert_false (self->cal_state.active.fill_mean_valid);
  g_assert_true (self->cal_state.last_good.fill_mean_valid);
  g_assert_cmpuint (self->cal_state.last_good.fill_mean, ==, 0x7A);

  /* Broken calibration block clears pending_fill_mean instead of committing it. */
  self->cal_state.pending_fill_mean = 0x55;
  self->cal_state.pending_fill_mean_valid = TRUE;
  self->calibration = g_malloc (EGIS0575_IMGSIZE);
  memset (self->calibration, 0x3f, EGIS0575_IMGSIZE);
  self->stop = FALSE;
  self->cal_read_recoveries = 0;
  {
    ResponseResult broken_result = { 0 };
    FpiSsm *broken_ssm = new_response_ssm (self, SM_CAL_CHECK, &broken_result);

    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Calibration block broken*");
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Recovering: immediate re-read*");
    ssm_run_state (broken_ssm, FP_DEVICE (self));
    g_test_assert_expected_messages ();
    g_assert_false (self->cal_state.pending_fill_mean_valid);
    g_assert_false (self->cal_state.active.fill_mean_valid);
    fpi_ssm_cancel_delayed_state_change (broken_ssm);
    fpi_ssm_free (broken_ssm);
  }

  /* Stopping mid-calibration also clears any staged fill_mean at reset_action_state. */
  self->cal_state.pending_fill_mean = 0x33;
  self->cal_state.pending_fill_mean_valid = TRUE;
  reset_action_state (self);
  g_assert_false (self->cal_state.pending_fill_mean_valid);

  /* calibration_clear_cached clears both active, pending and last_good fill_mean. */
  self->cal_state.pending_fill_mean = 0x44;
  self->cal_state.pending_fill_mean_valid = TRUE;
  calibration_clear_cached (self);
  g_assert_false (self->cal_state.pending_fill_mean_valid);
  g_assert_false (self->cal_state.active.fill_mean_valid);
  g_assert_false (self->cal_state.last_good.fill_mean_valid);
  fpi_ssm_free (ssm);
}

/* These frames contain deterministic random descriptors, not biometric data. */
static void
synthetic_features (Egis0575MFeatureSet *set, guint32 seed)
{
  memset (set, 0, sizeof (*set));
  set->n = EGIS0575_M_MIN_FEATURES;
  for (int i = 0; i < set->n; i++)
    {
      set->f[i].x = 24 + (i % 6) * 24;
      set->f[i].y = 24 + (i / 6) * 24;
      for (guint b = 0; b < EGIS0575_M_DESC_BYTES; b++)
        {
          seed ^= seed << 13;
          seed ^= seed >> 17;
          seed ^= seed << 5;
          set->f[i].desc[b] = seed;
        }
    }
}

static void
flip_descriptor_bits (Egis0575MFeatureSet *set, guint n_bits)
{
  for (int i = 0; i < set->n; i++)
    for (guint bit = 0; bit < n_bits; bit++)
      set->f[i].desc[bit / 8] ^= 1 << (bit % 8);
}

static void
test_engine_sample_targets (gconstpointer data)
{
  guint target = data ? GPOINTER_TO_UINT (data) : EGIS0575_E_ENROLL_SAMPLES;
  g_autofree gchar *old_engine = g_strdup (g_getenv ("EGIS0575_ENGINE"));
  g_autofree gchar *old_samples = g_strdup (g_getenv ("EGIS0575_ENGINE_SAMPLES"));
  g_autofree gchar *pattern = g_strdup_printf ("*path=v5 stage=%u/%u candidate=1 reason=stage2-reject *",
                                              target, target);
  g_autoptr(FpDeviceEgis0575) self = NULL;

  if (data)
    {
      g_autofree gchar *value = g_strdup_printf ("%u", target);

      g_setenv ("EGIS0575_ENGINE", "1", TRUE);
      g_setenv ("EGIS0575_ENGINE_SAMPLES", value, TRUE);
    }
  else
    {
      g_unsetenv ("EGIS0575_ENGINE");
      g_unsetenv ("EGIS0575_ENGINE_SAMPLES");
    }
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (self->engine_enroll);
  g_assert_cmpuint (self->engine_enroll_samples, ==, target);
  g_assert_cmpuint (fp_device_get_nr_enroll_stages (FP_DEVICE (self)), ==, target);
  self->engine_quality = EGIS0575_ENGINE_QUALITY_OFF;
  self->enroll_stage = target - 1;
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_DEBUG, pattern);
  enroll_observe_stage2 (self);
  g_test_assert_expected_messages ();
  g_assert_cmpuint (self->enroll_candidate_counts[target - 1], ==, 1);
  g_clear_object (&self);
  if (old_engine)
    g_setenv ("EGIS0575_ENGINE", old_engine, TRUE);
  else
    g_unsetenv ("EGIS0575_ENGINE");
  if (old_samples)
    g_setenv ("EGIS0575_ENGINE_SAMPLES", old_samples, TRUE);
  else
    g_unsetenv ("EGIS0575_ENGINE_SAMPLES");
}

static void
 test_engine_enroll_selection (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *values[] = { NULL, "", "0", "1", "true", "false", " 0" };
  g_autoptr(FpDeviceEgis0575) self = NULL;

  if (values[mode])
    g_setenv ("EGIS0575_ENGINE", values[mode], TRUE);
  else
    g_unsetenv ("EGIS0575_ENGINE");
  if (mode >= 4)
    g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING,
                           "*Ignoring EGIS0575_ENGINE=*must be 0 or 1*using v5*");
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  if (mode >= 4)
    g_test_assert_expected_messages ();
  g_assert_cmpint (self->engine_enroll, ==, mode != 2);
  g_unsetenv ("EGIS0575_ENGINE");
}

static void
 test_experimental_defaults_off (void)
{
  g_autoptr(FpDeviceEgis0575) self = NULL;

  g_unsetenv ("EGIS0575_ENGINE");
  g_unsetenv ("EGIS0575_VERIFY_FEEDBACK");
  g_unsetenv ("EGIS0575_SECOND_CHANCE");
  g_unsetenv ("EGIS0575_FINGER_SETTLE_MS");
  g_unsetenv ("EGIS0575_ADAPTIVE_SETTLE");
  g_unsetenv ("EGIS0575_ENROLL_SELECT");
  g_unsetenv ("EGIS0575_ENGINE_RESCUE");
  g_unsetenv ("EGIS0575_ENGINE_QUALITY");
  g_unsetenv ("EGIS0575_AGC");
  g_unsetenv ("EGIS0575_AGC_71");
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (self->engine_enroll);
  g_assert_false (self->verify_feedback);
  g_assert_false (self->second_chance);
  g_assert_false (self->engine_rescue);
  g_assert_cmpint (self->engine_quality, ==, EGIS0575_ENGINE_QUALITY_OFF);
  g_assert_false (self->agc_enabled);
  g_assert_false (self->agc_patch_71);
  g_assert_false (self->adaptive_settle);
  g_assert_false (self->enroll_select);

  g_clear_object (&self);
  g_setenv ("EGIS0575_ADAPTIVE_SETTLE", "1", TRUE);
  g_setenv ("EGIS0575_ENROLL_SELECT", "true", TRUE);
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (self->adaptive_settle);
  g_assert_false (self->enroll_select);
  g_clear_object (&self);
  g_setenv ("EGIS0575_FINGER_SETTLE_MS", "350", TRUE);
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_false (self->adaptive_settle);
  g_assert_cmpuint (self->finger_settle_ms, ==, 350);
  g_clear_object (&self);
  g_unsetenv ("EGIS0575_FINGER_SETTLE_MS");
  g_setenv ("EGIS0575_ADAPTIVE_SETTLE", "01", TRUE);
  g_setenv ("EGIS0575_ENROLL_SELECT", "1", TRUE);
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_false (self->adaptive_settle);
  g_assert_true (self->enroll_select);
  g_unsetenv ("EGIS0575_ADAPTIVE_SETTLE");
  g_unsetenv ("EGIS0575_ENROLL_SELECT");
}

static void
test_warmup_rejects_structure (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  FpiUsbTransfer transfer = { 0 };
  guint8 raw[EGIS0575_IMGSIZE];

  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 60 + (i % 5) * 30;
  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  transfer.buffer = raw;
  transfer.actual_length = sizeof raw;
  transfer.ssm = ssm;
  save_img (&transfer, FP_DEVICE (self));
  g_assert_null (self->background);
  g_assert_cmpuint (self->background_warmup_remaining, ==, EGIS0575_BACKGROUND_WARMUP_FRAMES);
}

static GVariant *
synthetic_template (guint8 version, const Egis0575MFeatureSet *sets, guint n_sets)
{
  g_autoptr(GVariant) packed = g_variant_ref_sink (pack_feature_frames (sets, n_sets, NULL));
  GVariant *frames = g_variant_get_child_value (packed, 1);
  GVariant *out;

  if (version == 1)
    out = g_variant_ref_sink (g_variant_new ("(y@aa(qqyay))", version, frames));
  else
    out = g_variant_ref_sink (g_variant_new ("(y@aa(qqyay)@ay)", version, frames,
                                             g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, NULL, 0, 1)));
  /* '@' takes its own reference for a non-floating child; release ours. */
  g_variant_unref (frames);
  return out;
}

static void
test_template_legacy_rejected (gconstpointer data)
{
  Egis0575MFeatureSet sets[2];
  Egis0575MFeatureSet *loaded = NULL;
  guint loaded_n = 0;
  guint8 *cal = NULL;
  guint8 version = GPOINTER_TO_INT (data);
  g_autoptr(GVariant) packed = NULL;

  synthetic_features (&sets[0], 1);
  synthetic_features (&sets[1], 2);
  packed = synthetic_template (version, sets, G_N_ELEMENTS (sets));
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*template version*");
  g_assert_false (unpack_feature_frames (packed, &loaded, &loaded_n, &cal));
  g_test_assert_expected_messages ();
  g_assert_null (loaded);
  g_assert_null (cal);
}

static void
test_template_invalid_frames (gconstpointer data)
{
  Egis0575MFeatureSet sets[2];
  Egis0575MFeatureSet *loaded = NULL;
  guint loaded_n = 0;
  g_autoptr(GVariant) packed = NULL;

  synthetic_features (&sets[0], 1);
  synthetic_features (&sets[1], 2);
  switch (GPOINTER_TO_INT (data))
    {
    case 0:
      sets[1].n = EGIS0575_M_MIN_FEATURES - 1;
      break;
    case 1:
      sets[1] = sets[0];
      break;
    case 2:
      sets[1].f[0].x = 104 * EGIS0575_RESIZE;
      break;
    case 3:
      sets[1].f[1].x = sets[1].f[0].x;
      sets[1].f[1].y = sets[1].f[0].y;
      break;
    case 4:
      sets[1].f[0].orient = EGIS0575_M_N_ORIENT;
      break;
    default:
      g_assert_not_reached ();
    }
  packed = g_variant_ref_sink (pack_feature_frames (sets, G_N_ELEMENTS (sets), NULL));
  g_assert_false (unpack_feature_frames (packed, &loaded, &loaded_n, NULL));
  g_assert_null (loaded);
}

static void
test_feedback_requires_own_strict_match (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(GBytes) id = g_bytes_new_static ("synthetic", 9);
  Egis0575MFeatureSet probe, other, gallery[2];
  Egis0575FeedbackEntry *entry;
  int best = 0;

  synthetic_features (&probe, 1);
  synthetic_features (&other, 123);
  gallery[0] = probe;
  flip_descriptor_bits (&gallery[0], 74);
  gallery[1] = other;
  flip_descriptor_bits (&gallery[1], 92);
  memcpy (&gallery[0].f[probe.n], gallery[1].f, other.n * sizeof (other.f[0]));
  gallery[0].n += other.n;
  g_assert_false (probe_matches_gallery (&probe, gallery, 2, FALSE, &best));
  g_assert_cmpint (best, >=, EGIS0575_M_MATCH_THRESHOLD + EGIS0575_VERIFY_FEEDBACK_MIN_MARGIN);
  g_assert_cmpint (best, <, EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT);
  g_assert_true (probe_matches_gallery (&other, gallery, 2, FALSE, NULL));
  entry = feedback_cache_store (self, id, gallery, 2);
  feedback_teach (self, id, &probe);
  g_assert_cmpuint (entry->n_frames, ==, entry->n_enrolled);

  /* The individually passing lower-scoring probe, not the action-wide
   * high-score failure, may teach when feedback is explicitly enabled. */
  g_autoptr(GPtrArray) probes = g_ptr_array_new ();
  g_ptr_array_add (probes, &probe);
  g_ptr_array_add (probes, &other);
  g_assert_true (select_matching_probe (probes, gallery, 2, FALSE, &best) == &other);
  g_assert_cmpint (best, ==, egis0575_m_score (&other, &gallery[1], NULL));
  feedback_teach (self, id, &other);
  g_assert_cmpuint (entry->n_frames, ==, entry->n_enrolled + 1);

  /* Taught frames cannot authorize more teaching without original support. */
  Egis0575MFeatureSet unrelated;
  synthetic_features (&unrelated, 5678);
  entry->frames[entry->n_frames] = unrelated;
  flip_descriptor_bits (&entry->frames[entry->n_frames++], 80);
  entry->frames[entry->n_frames] = unrelated;
  flip_descriptor_bits (&entry->frames[entry->n_frames++], 82);
  g_assert_true (probe_matches_gallery (&unrelated, &entry->frames[entry->n_enrolled],
                                        entry->n_frames - entry->n_enrolled, FALSE, NULL));
  feedback_teach (self, id, &unrelated);
  g_assert_cmpuint (entry->n_frames, ==, entry->n_enrolled + 3);
}

static void
test_feedback_exact_duplicate (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(GBytes) id = g_bytes_new_static ("synthetic", 9);
  Egis0575MFeatureSet probe, gallery[2];
  Egis0575FeedbackEntry *entry;
  int best = 0;

  synthetic_features (&probe, 1);
  for (int i = 6; i < probe.n; i++)
    memcpy (probe.f[i].desc, probe.f[5].desc, EGIS0575_M_DESC_BYTES);
  gallery[0] = gallery[1] = probe;
  flip_descriptor_bits (&gallery[1], 1);
  g_assert_true (probe_matches_gallery (&probe, gallery, 2, FALSE, &best));
  /* Six tied descriptors leave only five votes: even an exact repeat can
   * score below the historical 650 same-placement gate. */
  g_assert_cmpint (best, ==, 640);
  entry = feedback_cache_store (self, id, gallery, 2);
  for (int reordered = 0; reordered < 2; reordered++)
    {
      feedback_teach (self, id, &probe);
      g_assert_cmpuint (entry->n_frames, ==, entry->n_enrolled);
      Egis0575MFeature swap = probe.f[0];
      probe.f[0] = probe.f[probe.n - 1];
      probe.f[probe.n - 1] = swap;
    }
}

static void
test_template_roundtrip (void)
{
  Egis0575MFeatureSet sets[2];
  Egis0575MFeatureSet *loaded = NULL;
  guint loaded_n = 0;
  g_autofree guint8 *calibration = new_calibration ();
  g_autofree guint8 *loaded_cal = NULL;
  g_autoptr(GVariant) packed = NULL;
  g_autoptr(GVariant) version = NULL;

  synthetic_features (&sets[0], 1);
  synthetic_features (&sets[1], 2);
  packed = g_variant_ref_sink (pack_feature_frames (sets, G_N_ELEMENTS (sets), calibration));
  version = g_variant_get_child_value (packed, 0);
  g_assert_cmpuint (g_variant_get_byte (version), ==, 3);
  g_assert_true (unpack_feature_frames (packed, &loaded, &loaded_n, &loaded_cal));
  g_assert_cmpuint (loaded_n, ==, 2);
  g_assert_true (feature_frames_equal (&sets[0], &loaded[0]));
  g_assert_true (feature_frames_equal (&sets[1], &loaded[1]));
  g_assert_cmpmem (loaded_cal, EGIS0575_IMGSIZE, calibration, EGIS0575_IMGSIZE);
  secure_wipe (loaded, loaded_n * sizeof (*loaded));
  g_free (loaded);
}

static void
test_engine_payload_validation (void)
{
  Egis0575EFeatureSet set = { 0 };
  Egis0575EFeatureSet parsed = { 0 };
  guint8 payload[1024] = { 0 };
  int size;

  set.count = 11;
  set.width = 308;
  set.height = 154;
  set.binarize_status = 0x80;
  set.features = g_new0 (Egis0575EFeature, set.count);
  for (int i = 0; i < set.count; i++)
    {
      set.features[i].x = 20 + i * 8;
      set.features[i].y = 20 + i * 4;
      set.features[i].angle = 24;
      set.features[i].flag = i & 1;
      set.features[i].desc[0] = (guint8) i;
    }

  size = egis0575_e_serialize (&set, payload, sizeof payload);
  g_assert_cmpint (size, >, 0);
  g_assert_true (engine_set_parse (payload + 5, size - 5, &parsed));
  g_assert_cmpint (parsed.count, ==, set.count);
  engine_set_clear (&parsed);

  g_assert_false (engine_set_parse (payload + 5, 10, &parsed));
  payload[5 + 1] = 2;
  g_assert_false (engine_set_parse (payload + 5, size - 5, &parsed));
  payload[5 + 1] = 1;
  payload[5 + 4] = 0x2c;
  payload[5 + 5] = 0x01;
  g_assert_false (engine_set_parse (payload + 5, size - 5, &parsed));
  engine_set_clear (&parsed);
  g_free (set.features);
}

static void
test_background_refresh_guards (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw };

  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + (i % 3);
  g_assert_true (update_warm_background (self, &transfer));
  g_assert_cmpmem (self->background, sizeof raw, raw, sizeof raw);
  transfer.actual_length--;
  g_assert_false (update_warm_background (self, &transfer));
  transfer.actual_length++;
  memset (raw, 255, sizeof raw);
  g_assert_false (update_warm_background (self, &transfer));
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 60 + (i % 5) * 30;
  g_assert_false (update_warm_background (self, &transfer));
  g_assert_cmpuint (self->background[0], ==, 99);

  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  transfer.ssm = ssm;
  self->waiting_for_lift = TRUE;
  self->waiting_for_lift_since = g_get_monotonic_time () -
                                 (EGIS0575_PHANTOM_LIFT_TIMEOUT_MS + 1) * 1000;
  save_img (&transfer, FP_DEVICE (self));
  g_assert_true (self->waiting_for_lift);
  g_assert_cmpuint (self->background[0], ==, 99);
}

static void
test_background_averaging_and_recovery (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };

  /* Frames 1..4 accumulate exact rounded integer means. */
  const guint8 bases[4] = { 120, 124, 128, 132 };
  const guint8 expected[4] = { 120, 122, 124, 126 };
  for (guint step = 0; step < 4; step++)
    {
      for (guint i = 0; i < sizeof raw; i++)
        raw[i] = bases[step] + (guint8) (i % 3);
      g_assert_true (update_warm_background (self, &transfer));
      g_assert_cmpuint (self->background_samples, ==, step + 1);
      g_assert_cmpuint (self->background[0], ==, expected[step]);
      g_assert_cmpuint (self->background[1], ==, expected[step] + 1);
      g_assert_cmpuint (self->background[2], ==, expected[step] + 2);
    }

  /* Frame 5 uses the 1/WINDOW fixed-point EMA (504 - 126 + 134 = 512 -> 128). */
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 134 + (guint8) (i % 3);
  g_assert_true (update_warm_background (self, &transfer));
  g_assert_cmpuint (self->background_samples, ==, EGIS0575_BG_AVG_WINDOW);
  g_assert_cmpuint (self->background[0], ==, 128);
  g_assert_cmpuint (self->background[1], ==, 129);

  /* Rejected structured frame leaves background and accumulator untouched. */
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 60 + (guint8) ((i % 5) * 30);
  g_assert_false (update_warm_background (self, &transfer));
  g_assert_cmpuint (self->background_samples, ==, EGIS0575_BG_AVG_WINDOW);
  g_assert_cmpuint (self->background[0], ==, 128);

  /* Stuck-presence recovery snaps immediately to a drifted low-spread idle frame
   * (intensity 80..82 stays within raw_finger_pixels while drifting >15 from 128). */
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 80 + (guint8) (i % 3);
  self->waiting_for_lift = TRUE;
  self->waiting_for_lift_since = g_get_monotonic_time () -
                                 (EGIS0575_PHANTOM_LIFT_TIMEOUT_MS + 1) * 1000;
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*refreshing from low-spread idle data*");
  save_img (&transfer, FP_DEVICE (self));
  g_test_assert_expected_messages ();
  g_assert_false (self->waiting_for_lift);
  g_assert_cmpuint (self->background_samples, ==, 1);
  g_assert_cmpmem (self->background, sizeof raw, raw, sizeof raw);

  /* Warmup failure clears both background and accumulator while preserving start time. */
  gint64 started = g_get_monotonic_time ();
  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  self->background_warmup_started_at = started;
  memset (raw, 0, sizeof raw);
  save_img (&transfer, FP_DEVICE (self));
  g_assert_null (self->background);
  g_assert_null (self->background_sum);
  g_assert_cmpuint (self->background_samples, ==, 0);
  g_assert_cmpint (self->background_warmup_started_at, ==, started);

  clear_background (self);
  g_assert_null (self->background);
  g_assert_null (self->background_sum);
  g_assert_cmpuint (self->background_samples, ==, 0);
  g_assert_cmpint (self->background_warmup_started_at, ==, 0);
}

static void
test_warmup_requires_consecutive_idle (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };

  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + (i % 3);
  save_img (&transfer, FP_DEVICE (self));
  g_assert_cmpuint (self->background_warmup_remaining, ==, 2);
  gint64 started = self->background_warmup_started_at;
  memset (raw, 0, sizeof raw);
  save_img (&transfer, FP_DEVICE (self));
  g_assert_null (self->background);
  g_assert_cmpuint (self->background_warmup_remaining, ==, 3);
  g_assert_cmpint (self->background_warmup_started_at, ==, started);
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + (i % 3);
  for (guint i = 0; i < EGIS0575_BACKGROUND_WARMUP_FRAMES; i++)
    save_img (&transfer, FP_DEVICE (self));
  g_assert_nonnull (self->background);
  g_assert_cmpuint (self->background_warmup_remaining, ==, 0);
  g_assert_cmpint (self->background_warmup_started_at, ==, 0);
}

static void
test_ready_after_recovery (gconstpointer data)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  FpDevice *dev = FP_DEVICE (self);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };
  gint64 last_init;

  reset_test_usb ();
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  seed_test_calibration (self, 0x66);
  self->cal_skip = GPOINTER_TO_INT (data);
  self->capture_armed = TRUE;
  fpi_device_report_finger_status (dev, FP_FINGER_STATUS_NEEDED);
  last_init = g_get_monotonic_time () - (EGIS0575_IDLE_REINIT_MS + 1) * 1000;
  self->last_full_init_time = last_init;
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + i % 3;
  self->background = g_memdup2 (raw, sizeof raw);
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*prophylactic full re-init*");
  save_img (&transfer, dev);
  g_test_assert_expected_messages ();
  g_assert_cmpint (last_delay_state, ==, SM_CAL_START);
  g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_NONE);
  g_assert_cmpint (self->last_full_init_time, ==, last_init);
  g_assert_null (self->calibration);
  g_assert_null (self->last_session_cal);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_NONE, EGIS0575_CAL_VALID_NONE, 0);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  fpi_ssm_cancel_delayed_state_change (ssm);
  fpi_ssm_jump_to_state (ssm, SM_CAL_START);
  ssm_run_state (ssm, dev);
  for (guint i = 0; i < EGIS0575_BACKGROUND_WARMUP_FRAMES; i++)
    {
      g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_NONE);
      save_img (&transfer, dev);
    }
  g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_NEEDED);
}

static void
test_warmup_timeout (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  FpiSsm *ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE] = { 0 };
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };

  self->background_warmup_remaining = EGIS0575_BACKGROUND_WARMUP_FRAMES;
  self->background_warmup_started_at = g_get_monotonic_time () -
                                       (EGIS0575_PHANTOM_LIFT_TIMEOUT_MS + 1) * 1000;
  /* Failure frees this recording SSM synchronously; no USB is submitted. */
  save_img (&transfer, FP_DEVICE (self));
  g_assert_null (self->background);
  g_assert_cmpuint (self->background_warmup_remaining, ==, EGIS0575_BACKGROUND_WARMUP_FRAMES);
}

static void
test_enroll_frame_guards (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575MFeatureSet candidate;
  Egis0575EnrollCandidateCheck check;
  int score;

  self->enroll_feats = g_new0 (Egis0575MFeatureSet, EGIS0575_ENROLL_FRAMES);
  synthetic_features (&self->enroll_feats[0], 1);
  self->enroll_stage = 1;
  candidate = self->enroll_feats[0];
  self->enroll_sim_threshold = 0;
  self->enroll_sim_rejects = EGIS0575_ENROLL_SIM_MAX_REJECTS;
  g_assert_false (enroll_frame_is_usable (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_EXACT_DUPLICATE);
  g_assert_cmpuint (check.matched_stage, ==, 1);
  Egis0575MFeature swap = candidate.f[0];
  candidate.f[0] = candidate.f[1];
  candidate.f[1] = swap;
  g_assert_false (enroll_frame_is_usable (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_EXACT_DUPLICATE);
  synthetic_features (&candidate, 123);
  g_assert_true (enroll_frame_is_usable (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ACCEPT);

  candidate = self->enroll_feats[0];
  flip_descriptor_bits (&candidate, 1);
  score = egis0575_m_score (&candidate, &self->enroll_feats[0], NULL);
  g_assert_cmpint (score, >, EGIS0575_ENROLL_SIM_THRESHOLD_DEFAULT);
  self->enroll_sim_threshold = score;
  g_assert_false (enroll_frame_is_usable (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_SAME_SPOT);
  g_assert_cmpint (check.similarity, ==, score);
  g_assert_cmpuint (check.pairs, ==, candidate.n);
  self->enroll_sim_threshold++;
  g_assert_true (enroll_frame_is_usable (self, &candidate, &check));

  self->enroll_stage = 0;
  candidate.n = EGIS0575_M_MIN_FEATURES - 1;
  g_assert_false (enroll_frame_is_usable (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_FEATURES_LOW);
  candidate.n = EGIS0575_M_MIN_FEATURES;
  g_assert_true (enroll_frame_is_usable (self, &candidate, &check));
  candidate.n = EGIS0575_M_MAX_FEATURES;
  g_assert_true (enroll_frame_is_usable (self, &candidate, &check));
  candidate.n++;
  g_assert_false (enroll_frame_is_usable (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_FEATURES_HIGH);
}

static void
test_enroll_candidate_names (void)
{
  const char *names[] = {
    "accept", "stage2-reject", "features-low", "features-high",
    "exact-duplicate", "same-spot", "highly-similar-pooled", "engine-extract-failed",
    "engine-match-failed", "serialize-failed", "profile-down-failed", "profile-repair-failed",
  };

  for (guint i = 0; i < G_N_ELEMENTS (names); i++)
    g_assert_cmpstr (enroll_candidate_result_name (i), ==, names[i]);
}

static void
test_enroll_stage2_observation (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);

  self->engine_enroll = FALSE;
  self->enroll_sim_rejects = self->engine_enroll_rejects = 2;
  self->quality_stage2_ok = FALSE;
  enroll_observe_stage2 (self);
  g_assert_cmpuint (self->enroll_candidate_counts[0], ==, 1);
  self->quality_stage2_ok = TRUE;
  enroll_observe_stage2 (self);
  g_assert_cmpuint (self->enroll_candidate_counts[0], ==, 2);
  self->enroll_stage = 1;
  self->engine_enroll = TRUE;
  self->quality_stage2_ok = FALSE;
  enroll_observe_stage2 (self);
  g_assert_cmpuint (self->enroll_candidate_counts[1], ==, 1);
  g_assert_cmpuint (self->enroll_stage, ==, 1);
  g_assert_cmpuint (self->enroll_sim_rejects, ==, 2);
  g_assert_cmpuint (self->engine_enroll_rejects, ==, 2);
  g_assert_false (self->stop);
  self->enroll_candidate_counts[1] = G_MAXUINT;
  enroll_observe_stage2 (self);
  g_assert_cmpuint (self->enroll_candidate_counts[1], ==, G_MAXUINT);
  self->enroll_stage = EGIS0575_ENROLL_FRAMES;
  enroll_observe_stage2 (self);
  reset_action_state (self);
  for (guint i = 0; i < EGIS0575_ENROLL_FRAMES; i++)
    g_assert_cmpuint (self->enroll_candidate_counts[i], ==, 0);
}

static void
synthetic_engine_set (Egis0575EFeatureSet *set, guint count)
{
  memset (set, 0, sizeof (*set));
  set->count = count;
  set->width = 308;
  set->height = 154;
  set->binarize_status = 0x80;
  set->features = g_new0 (Egis0575EFeature, count);

  for (guint i = 0; i < count; i++)
    {
      Egis0575EFeature *feature = &set->features[i];

      feature->x = 40 + i * 18;
      feature->y = 40 + i * 9;
      feature->value = 2000 + i;
      feature->flag = i & 1;
      feature->angle = 32;
      feature->desc[i % EGIS0575_E_DESC_BYTES] = (guint8) (0x80u | i);
    }
}

static void
synthetic_engine_descriptors (Egis0575EFeatureSet *set, guint32 seed)
{
  for (int i = 0; i < set->count; i++)
    for (guint b = 0; b < EGIS0575_E_DESC_BYTES; b++)
      {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        set->features[i].desc[b] = seed;
      }
}

static void
test_engine_enroll_invalid_gallery (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet candidate = { 0 };
  Egis0575EnrollCandidateCheck check;

  synthetic_engine_set (&candidate, EGIS0575_M_MIN_FEATURES);
  self->enroll_stage = 1;
  g_assert_true (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED);
  self->engine_enroll_payloads[0] = g_bytes_new_static ("invalid", 7);
  g_assert_true (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED);
  g_clear_pointer (&self->engine_enroll_payloads[0], g_bytes_unref);
  self->engine_enroll_payloads[0] = engine_set_pack (&candidate);
  candidate.features[0].angle = 360;
  g_assert_true (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ENGINE_MATCH_FAILED);
  engine_set_clear (&candidate);
}

static void
test_engine_enroll_overlap (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet stored = { 0 }, candidate = { 0 };
  Egis0575EnrollCandidateCheck check;

  synthetic_engine_set (&stored, EGIS0575_M_MIN_FEATURES);
  synthetic_engine_descriptors (&stored, 1);
  synthetic_engine_set (&candidate, EGIS0575_M_MIN_FEATURES);
  synthetic_engine_descriptors (&candidate, 1);
  self->engine_enroll_payloads[0] = engine_set_pack (&stored);
  self->engine_enroll_payloads[1] = engine_set_pack (&stored);
  self->enroll_stage = 2;

  for (int i = 0; i < candidate.count; i++)
    {
      candidate.features[i].x += 16;
      candidate.features[i].y += 8;
    }
  g_assert_true (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_HIGHLY_SIMILAR_POOLED);
  g_assert_cmpint (check.similarity, ==, 128 * stored.count);
  g_assert_cmpuint (check.pairs, ==, stored.count);
  g_assert_cmpuint (check.matched_stage, ==, 1);

  {
    g_autoptr(GBytes) redundant = NULL;

    self->enroll_diversity = TRUE;
    check = engine_prepare_enroll_candidate (self, &candidate, TRUE, &redundant);
    g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_SAME_SPOT);
    g_assert_null (redundant);
    g_assert_cmpuint (self->enroll_stage, ==, 2);
    self->enroll_diversity = FALSE;
  }

  /* A high matcher score alone does not establish the same placement. */
  for (int i = 0; i < candidate.count; i++)
    candidate.features[i].x += 4;
  g_assert_false (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ACCEPT);
  g_assert_cmpint (check.similarity, ==, 128 * stored.count);

  memcpy (candidate.features, stored.features, stored.count * sizeof *stored.features);
  for (int i = 0; i < stored.count; i++)
    stored.features[i].desc[0] ^= 1;
  g_clear_pointer (&self->engine_enroll_payloads[0], g_bytes_unref);
  self->engine_enroll_payloads[0] = engine_set_pack (&stored);
  g_assert_true (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.similarity, ==, 128 * stored.count);
  g_assert_cmpuint (check.matched_stage, ==, 2);

  /* Report the rejecting frame even when a different placement scores higher. */
  for (int i = 0; i < stored.count; i++)
    {
      stored.features[i] = candidate.features[i];
      stored.features[i].x += 20;
      candidate.features[i].desc[0] ^= 1;
    }
  g_clear_pointer (&self->engine_enroll_payloads[0], g_bytes_unref);
  self->engine_enroll_payloads[0] = engine_set_pack (&stored);
  g_assert_true (engine_frame_too_similar (self, &candidate, &check));
  g_assert_cmpint (check.similarity, ==, 127 * stored.count);
  g_assert_cmpuint (check.matched_stage, ==, 2);
  engine_set_clear (&candidate);
  engine_set_clear (&stored);
}

static void
test_engine_enroll_threshold (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet stored = { 0 }, candidate = { 0 };
  Egis0575EnrollCandidateCheck check;

  synthetic_engine_set (&stored, EGIS0575_M_MIN_FEATURES);
  synthetic_engine_set (&candidate, EGIS0575_M_MIN_FEATURES);
  self->enroll_stage = 1;
  for (int delta = -1; delta <= 1; delta++)
    {
      for (int i = 0; i < candidate.count; i++)
        {
          candidate.features[i] = stored.features[i];
          if (i == 0)
            {
              memset (stored.features[i].desc, 0, EGIS0575_E_DESC_BYTES);
              memset (candidate.features[i].desc, 0, EGIS0575_E_DESC_BYTES);
              for (int bit = 0; bit < 8 - delta; bit++)
                candidate.features[i].desc[bit / 8] ^= 1 << (bit % 8);
            }
          else if (i == 1)
            {
              memset (stored.features[i].desc, 0xff, EGIS0575_E_DESC_BYTES);
              memset (candidate.features[i].desc, 0xff, EGIS0575_E_DESC_BYTES);
              for (int bit = 0; bit < 8; bit++)
                candidate.features[i].desc[bit / 8] ^= 1 << (bit % 8);
            }
          else
            candidate.features[i].flag ^= 0x80;
        }
      g_clear_pointer (&self->engine_enroll_payloads[0], g_bytes_unref);
      self->engine_enroll_payloads[0] = engine_set_pack (&stored);
      gboolean same_placement = engine_frame_too_similar (self, &candidate, &check);

      g_test_message ("enrollment score boundary delta=%d score=%d votes=%u",
                      delta, check.similarity, check.pairs);
      g_assert_cmpint (same_placement, ==, delta >= 0);
      g_assert_cmpint (check.similarity, ==, EGIS0575_E_ENROLL_SAME_SCORE + delta);
      g_assert_cmpuint (check.pairs, ==, 2);
    }
  engine_set_clear (&candidate);
  engine_set_clear (&stored);
}

static void
test_engine_enroll_results (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet set = { 0 };
  Egis0575EnrollCandidateCheck check;
  g_autoptr(GBytes) payload = NULL;
  g_autoptr(GBytes) expected = NULL;

  synthetic_engine_set (&set, EGIS0575_M_MIN_FEATURES);
  check = engine_prepare_enroll_candidate (self, &set, FALSE, &payload);
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ENGINE_EXTRACT_FAILED);
  g_assert_null (payload);
  set.count--;
  check = engine_prepare_enroll_candidate (self, &set, TRUE, &payload);
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_FEATURES_LOW);
  g_assert_null (payload);
  set.count++;
  expected = engine_set_pack (&set);
  check = engine_prepare_enroll_candidate (self, &set, TRUE, &payload);
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_ACCEPT);
  g_assert_true (g_bytes_equal (expected, payload));
  g_clear_pointer (&payload, g_bytes_unref);
  self->engine_enroll_payloads[0] = g_bytes_ref (expected);
  self->enroll_stage = 1;
  check = engine_prepare_enroll_candidate (self, &set, TRUE, &payload);
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_HIGHLY_SIMILAR_POOLED);
  g_assert_nonnull (payload);
  g_clear_pointer (&payload, g_bytes_unref);
  engine_set_clear (&set);

  /* A set beyond the bounded engine feature count cannot be serialized. */
  self->enroll_stage = 0;
  synthetic_engine_set (&set, EGIS0575_E_ENROLL_MAX_FEATURES + 1);
  check = engine_prepare_enroll_candidate (self, &set, TRUE, &payload);
  g_assert_cmpint (check.result, ==, EGIS0575_ENROLL_CANDIDATE_SERIALIZE_FAILED);
  g_assert_null (payload);
  engine_set_clear (&set);
}

static void
test_engine_enroll_group_bounds (void)
{
  Egis0575EFeatureSet groups[2] = { 0 };
  Egis0575EFeatureSet *sets = NULL;
  Egis0575EngineInput input = EGIS0575_ENGINE_INPUT_RAW;
  g_autoptr(GVariant) stored = NULL;
  guint n_sets = 0;

  synthetic_engine_set (&groups[0], EGIS0575_ENGINE_STORED_MIN_FEATURES + 4);
  groups[0].features[0].x = -1;
  groups[0].features[1].x = groups[0].width;
  groups[0].features[2].y = -1;
  groups[0].features[3].y = groups[0].height;
  synthetic_engine_set (&groups[1], EGIS0575_ENGINE_STORED_MIN_FEATURES);
  groups[1].features[0].x = groups[1].width;

  stored = g_variant_ref_sink (pack_engine_groups (groups, G_N_ELEMENTS (groups),
                                                  EGIS0575_ENGINE_INPUT_CENTERED));
  g_assert_true (unpack_engine_frames (stored, &sets, &n_sets, &input));
  g_assert_cmpuint (n_sets, ==, 1);
  g_assert_cmpint (input, ==, EGIS0575_ENGINE_INPUT_CENTERED);
  g_assert_cmpint (sets[0].count, ==, EGIS0575_ENGINE_STORED_MIN_FEATURES);
  g_assert_cmpint (groups[0].count, ==, EGIS0575_ENGINE_STORED_MIN_FEATURES + 4);
  g_assert_cmpint (groups[1].count, ==, EGIS0575_ENGINE_STORED_MIN_FEATURES);
  engine_set_clear (&sets[0]);
  g_free (sets);
  engine_set_clear (&groups[0]);
  engine_set_clear (&groups[1]);
}

static void
test_enroll_observation_payloads (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet set = { 0 };
  Egis0575EnrollCandidateCheck check;
  g_autoptr(GVariant) v3_before = NULL, v3_after = NULL;
  g_autoptr(GVariant) v5_before = NULL, v5_after = NULL;
  g_autoptr(GBytes) payload = NULL;

  self->engine_enroll = FALSE;
  self->enroll_feats = g_new0 (Egis0575MFeatureSet, EGIS0575_ENROLL_FRAMES);
  synthetic_features (&self->enroll_feats[0], 1);
  synthetic_features (&self->enroll_feats[1], 2);
  synthetic_engine_set (&set, EGIS0575_M_MIN_FEATURES);
  self->engine_enroll_payloads[0] = engine_set_pack (&set);
  v3_before = g_variant_ref_sink (pack_feature_frames (self->enroll_feats, 2, NULL));
  v5_before = g_variant_ref_sink (pack_engine_frames (self->engine_enroll_payloads, 1, self->engine_enroll_input));

  self->quality_grain_pct_x1000 = 1234;
  self->quality_ridge_pixels = 19000;
  self->quality_minutiae = 12;
  self->quality_stretch_p5 = 10;
  self->quality_stretch_p99 = 200;
  enroll_observe_stage2 (self);
  self->quality_stage2_ok = TRUE;
  enroll_observe_stage2 (self);
  g_assert_true (enroll_frame_is_usable (self, &self->enroll_feats[0], &check));
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_DEBUG,
                         "*Enroll candidate: action=enroll path=v3 stage=1/12 candidate=2 reason=accept *features=11 binarize=-1 *rejects=0/4*");
  log_enroll_candidate (self, &check, self->enroll_feats[0].n, -1);
  g_test_assert_expected_messages ();
  self->engine_enroll = TRUE;
  check = engine_prepare_enroll_candidate (self, &set, TRUE, &payload);
  g_assert_true (g_bytes_equal (payload, self->engine_enroll_payloads[0]));
  g_autofree gchar *pattern = g_strdup_printf ("*Enroll candidate: action=enroll path=v5 stage=1/%u "
                                              "candidate=2 reason=accept *features=11 binarize=128 *rejects=0/4*",
                                              self->engine_enroll_samples);
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_DEBUG, pattern);
  log_enroll_candidate (self, &check, set.count, set.binarize_status);
  g_test_assert_expected_messages ();

  v3_after = g_variant_ref_sink (pack_feature_frames (self->enroll_feats, 2, NULL));
  v5_after = g_variant_ref_sink (pack_engine_frames (self->engine_enroll_payloads, 1, self->engine_enroll_input));
  g_assert_true (g_variant_equal (v3_before, v3_after));
  g_assert_true (g_variant_equal (v5_before, v5_after));
  engine_set_clear (&set);
}

/* Profile id 1 binds the idle-mask host transform; the next byte is a
 * geometry tag. Neither tag is valid in the older (yyaay) container. */
static void
test_profile_template (void)
{
  for (guint geometry = 0; geometry < 2; geometry++)
    {
      Egis0575EFeatureSet set = { 0 }, *sets = NULL;
      Egis0575EngineInput input;
      guint n = 0;
      g_autoptr(GBytes) payload = NULL;
      g_autoptr(GVariant) stored = NULL;
      g_autoptr(GVariant) frames = NULL;

      synthetic_engine_set (&set, EGIS0575_M_MIN_FEATURES);
      if (geometry)
        {
          set.width = 180;
          set.height = 91;
          for (int i = 0; i < set.count; i++)
            {
              set.features[i].x = i + 1;
              set.features[i].y = 90;
            }
        }
      payload = engine_set_pack (&set);
      stored = pack_engine_frames (&payload, 1, (Egis0575EngineInput) (2 + geometry));
      g_assert_nonnull (stored);
      g_variant_ref_sink (stored);
      g_assert_cmpstr (g_variant_get_type_string (stored), ==, "(yyyaay)");
      g_assert_true (unpack_engine_frames (stored, &sets, &n, &input));
      g_assert_cmpuint (n, ==, 1);
      g_assert_cmpuint (input, ==, 2 + geometry);
      g_assert_cmpint (sets[0].width, ==, set.width);
      g_assert_cmpint (sets[0].height, ==, set.height);
      engine_set_clear (&sets[0]);
      g_free (sets);
      frames = g_variant_get_child_value (stored, 3);
      for (guint i = 0; i < 5; i++)
        {
          g_autoptr(GVariant) bad = g_variant_ref_sink (
            i == 4 ? g_variant_new ("(yy@aay)", 6, 2 + geometry, frames) :
            g_variant_new ("(yyy@aay)", i == 0 ? 6 : 7, i == 1 ? 0 : 1,
                           i == 2 ? 1 - geometry : i == 3 ? 2 : geometry, frames));
          g_assert_false (unpack_engine_frames (bad, &sets, &n, &input));
          g_assert_null (sets);
          g_assert_cmpuint (n, ==, 0);
        }
      g_assert_null (pack_engine_frames (&payload, 1, (Egis0575EngineInput) (3 - geometry)));
      engine_set_clear (&set);
    }
}

static void
test_engine_template_input (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet original = { 0 };
  g_autoptr(GBytes) payload = NULL;
  GBytes *payloads[1];

  synthetic_engine_set (&original, EGIS0575_M_MIN_FEATURES);
  payload = engine_set_pack (&original);
  payloads[0] = payload;
  const struct
  {
    gboolean tagged;
    guint8 version, input;
    gboolean valid;
  } cases[] = {
    { TRUE, 6, EGIS0575_ENGINE_INPUT_RAW, TRUE },
    { TRUE, 6, EGIS0575_ENGINE_INPUT_CENTERED, TRUE },
    { FALSE, 5, EGIS0575_ENGINE_INPUT_RAW, TRUE },
    { TRUE, 6, 255, FALSE },
    { TRUE, 5, EGIS0575_ENGINE_INPUT_RAW, FALSE },
    { TRUE, 7, EGIS0575_ENGINE_INPUT_CENTERED, FALSE },
    { FALSE, 6, EGIS0575_ENGINE_INPUT_RAW, FALSE },
  };

  for (guint mode = 0; mode < G_N_ELEMENTS (cases); mode++)
    {
      Egis0575EngineInput input = EGIS0575_ENGINE_INPUT_CENTERED;
      Egis0575EFeatureSet *sets = NULL;
      guint n = 99;
      GVariant *tagged = g_variant_ref_sink (pack_engine_frames (payloads, 1,
                                                                  EGIS0575_ENGINE_INPUT_CENTERED));
      GVariant *frames = g_variant_get_child_value (tagged, 2);
      GVariant *stored = cases[mode].tagged ?
        g_variant_ref_sink (g_variant_new ("(yy@aay)", cases[mode].version,
                                          cases[mode].input, frames)) :
        g_variant_ref_sink (g_variant_new ("(y@aay)", cases[mode].version, frames));
      GVariant *version = g_variant_get_child_value (tagged, 0);

      g_assert_cmpuint (g_variant_get_byte (version), ==, 6);
      if (!cases[mode].valid)
        {
          g_assert_false (unpack_engine_frames (stored, &sets, &n, &input));
          g_assert_null (sets);
          g_assert_cmpuint (n, ==, 0);
          g_assert_cmpint (input, ==, EGIS0575_ENGINE_INPUT_RAW);
          g_variant_unref (version);
          g_variant_unref (stored);
          g_variant_unref (frames);
          g_variant_unref (tagged);
          continue;
        }
      g_assert_true (unpack_engine_frames (stored, &sets, &n, &input));
      g_assert_cmpuint (n, ==, 1);
      g_assert_cmpint (input, ==, mode == 1 ? EGIS0575_ENGINE_INPUT_CENTERED : EGIS0575_ENGINE_INPUT_RAW);
      g_assert_cmpint (sets[0].count, ==, original.count);
      GBytes *repacked = engine_set_pack (&sets[0]);
      g_assert_true (g_bytes_equal (payload, repacked));
      self->engine_verify_input = input;
      self->engine_enroll_input = input == EGIS0575_ENGINE_INPUT_RAW ?
                                  EGIS0575_ENGINE_INPUT_CENTERED : EGIS0575_ENGINE_INPUT_RAW;
      g_assert_cmpint (engine_action_input (self, FPI_DEVICE_ACTION_VERIFY), ==, input);
      g_assert_cmpint (engine_action_input (self, FPI_DEVICE_ACTION_ENROLL), ==, self->engine_enroll_input);
      g_bytes_unref (repacked);
      engine_set_clear (&sets[0]);
      g_free (sets);
      g_variant_unref (version);
      g_variant_unref (stored);
      g_variant_unref (frames);
      g_variant_unref (tagged);
    }
  g_assert_null (pack_engine_frames (payloads, 1, 255));
  engine_set_clear (&original);
}

static void
test_quality_and_engine_paths (void)
{
  FpDeviceEgis0575 self = { 0 };
  guint8 raw_a[EGIS0575_IMGSIZE], raw_b[EGIS0575_IMGSIZE];
  guint8 bg_a[EGIS0575_IMGSIZE], bg_b[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .actual_length = EGIS0575_IMGSIZE };

  /* The same signed signal on two spatially varying sensor baselines. */
  for (guint i = 0; i < EGIS0575_IMGSIZE; i++)
    {
      guint x = i % EGIS0575_SENSOR_STRIDE_X;
      guint y = i / EGIS0575_SENSOR_STRIDE_X;
      gint signal = (x * 17 + y * 29 + (x * y % 31) * 3) % 81 - 40;

      bg_a[i] = 80 + (x * 5 + y * 3) % 16;
      bg_b[i] = 150 + (x * 11 + y * 7) % 16;
      raw_a[i] = bg_a[i] + signal;
      raw_b[i] = bg_b[i] + signal;
    }
  for (int policy = EGIS0575_ENGINE_INPUT_RAW; policy <= EGIS0575_ENGINE_INPUT_CENTERED; policy++)
    {
      Egis0575EFeatureSet engine_a = { 0 }, engine_b = { 0 };
      g_autofree guint8 *prepared_a = NULL, *prepared_b = NULL;
      g_autoptr(GBytes) payload_a = NULL, payload_b = NULL;

      self.background = bg_a;
      transfer.buffer = raw_a;
      prepared_a = prepare_engine_raw (&self, &transfer, policy);
      self.background = bg_b;
      transfer.buffer = raw_b;
      prepared_b = prepare_engine_raw (&self, &transfer, policy);
      g_assert_cmpint (egis0575_e_extract (prepared_a, &engine_a), ==, 0);
      g_assert_cmpint (egis0575_e_extract (prepared_b, &engine_b), ==, 0);
      g_assert_cmpint (engine_a.count, >=, EGIS0575_M_MIN_FEATURES);
      g_assert_cmpint (engine_b.count, >=, EGIS0575_M_MIN_FEATURES);
      payload_a = engine_set_pack (&engine_a);
      payload_b = engine_set_pack (&engine_b);
      g_assert_nonnull (payload_a);
      g_assert_nonnull (payload_b);
      g_assert_cmpint (g_bytes_equal (payload_a, payload_b), ==,
                       policy == EGIS0575_ENGINE_INPUT_CENTERED);
      if (policy == EGIS0575_ENGINE_INPUT_CENTERED)
        {
          g_assert_cmpmem (prepared_a, EGIS0575_IMGSIZE, prepared_b, EGIS0575_IMGSIZE);
          self.engine_gallery = g_new (Egis0575EFeatureSet, 1);
          self.engine_gallery[0] = engine_a;
          engine_a = (Egis0575EFeatureSet) { 0 };
          self.engine_gallery_n = 1;
          g_assert_true (engine_collect_probe (&self, &engine_b));
          g_assert_true (self.engine_summary.matched);
          engine_state_clear (&self);
        }
      engine_set_clear (&engine_a);
      engine_set_clear (&engine_b);
    }
}

static void
test_engine_verdict_boundaries (void)
{
  Egis0575EngineMatchSummary summary = { 0 };

  g_assert_cmpint (engine_match_verdict (&summary), ==,
                   EGIS0575_ENGINE_VERDICT_RETRY);

  summary.valid_probes = 1;
  /* A valid extraction with zero correspondences is still a no-match. */
  g_assert_cmpint (engine_match_verdict (&summary), ==,
                   EGIS0575_ENGINE_VERDICT_NO_MATCH);
  /* Independent maxima must never combine into a passing pair. */
  engine_record_pair (&summary, 1, (Egis0575EnginePair) { 659, 9 });
  engine_record_pair (&summary, 2, (Egis0575EnginePair) { 660, 4 });
  g_assert_cmpint (engine_match_verdict (&summary), ==, EGIS0575_ENGINE_VERDICT_NO_MATCH);
  g_assert_cmpint (summary.max_votes, ==, 9);
  g_assert_cmpint (summary.best_score, ==, 660);
  g_assert_cmpint (summary.best_votes, ==, 4);
  g_assert_cmpuint (summary.best_probe_index, ==, 1);
  g_assert_cmpuint (summary.best_gallery_index, ==, 2);

  /* Equal score prefers more votes. An exact tie keeps the first pair. */
  summary.valid_probes++;
  engine_record_pair (&summary, 1, (Egis0575EnginePair) { 660, 5 });
  engine_record_pair (&summary, 2, (Egis0575EnginePair) { 660, 5 });
  engine_record_pair (&summary, 3, (Egis0575EnginePair) { 0, 0 });
  g_assert_cmpint (engine_match_verdict (&summary), ==, EGIS0575_ENGINE_VERDICT_MATCH);
  g_assert_cmpint (summary.max_votes, ==, 9);
  g_assert_cmpint (summary.best_votes, ==, 5);
  g_assert_cmpuint (summary.best_probe_index, ==, 2);
  g_assert_cmpuint (summary.best_gallery_index, ==, 1);
}

static void
test_engine_state_reset (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  Egis0575EFeatureSet probe = { 0 };

  self->engine_mode = TRUE;
  self->engine_gallery_n = 1;
  self->engine_gallery = g_new0 (Egis0575EFeatureSet, 1);
  synthetic_engine_set (&self->engine_gallery[0], EGIS0575_M_MIN_FEATURES);
  synthetic_engine_descriptors (self->engine_gallery, 1);
  synthetic_engine_set (&probe, EGIS0575_M_MIN_FEATURES);
  synthetic_engine_descriptors (&probe, 1234);
  probe.count--;
  g_assert_false (engine_collect_probe (self, &probe));
  g_assert_null (self->engine_pairs);
  g_assert_cmpuint (verify_probe_count (self), ==, 0);
  probe.count++;
  g_assert_true (engine_collect_probe (self, &probe));
  synthetic_engine_descriptors (&probe, 1);
  g_assert_true (engine_collect_probe (self, &probe));
  engine_set_clear (&probe);
  g_assert_cmpuint (verify_probe_count (self), ==, 2);
  g_assert_cmpint (self->engine_pairs[0].votes, ==, 0);
  g_assert_cmpint (self->engine_pairs[1].score, ==, self->engine_summary.best_score);
  g_assert_cmpuint (self->engine_summary.best_probe_index, ==, 2);
  g_assert_true (self->engine_summary.matched);
  self->engine_raw = g_malloc (EGIS0575_IMGSIZE);
  memset (self->engine_raw, 0xa5, EGIS0575_IMGSIZE);

  engine_state_clear (self);
  g_assert_null (self->engine_gallery);
  g_assert_cmpuint (self->engine_gallery_n, ==, 0);
  g_assert_null (self->engine_pairs);
  g_assert_cmpuint (self->engine_summary.valid_probes, ==, 0);
  g_assert_cmpint (engine_match_verdict (&self->engine_summary), ==, EGIS0575_ENGINE_VERDICT_RETRY);
  g_assert_null (self->engine_raw);
  g_assert_false (self->engine_mode);
}

static void
mock_open (FpDevice *dev)
{
  fpi_device_open_complete (dev, NULL);
}

static void
mock_close (FpDevice *dev)
{
  fpi_device_close_complete (dev, NULL);
}

static void
test_claim_budget_lifetime (void)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GError) error = NULL;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = dev_open;
  klass->close = dev_close;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);

  for (guint cycle = 0; cycle < 2; cycle++)
    {
      self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM;
      g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
      g_assert_no_error (error);
      g_assert_cmpuint (usb.claims, ==, cycle + 1);
      g_assert_cmpuint (self->frame_reads_this_claim, ==, 0);

      self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM - 1;
      reset_action_state (self);
      g_assert_cmpuint (self->frame_reads_this_claim, ==, EGIS0575_MAX_FRAMES_PER_CLAIM - 1);
      g_assert_false (claim_needs_recycle (self));
      self->frame_reads_this_claim++;
      reset_action_state (self);
      g_assert_true (claim_needs_recycle (self));

      g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
      g_assert_no_error (error);
      g_assert_cmpuint (usb.releases, ==, cycle + 1);
    }
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
mock_enroll_bad_frames (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);

  g_assert_false (self->engine_enroll);
  self->enroll_feats = g_new0 (Egis0575MFeatureSet, EGIS0575_ENROLL_FRAMES);
  for (guint i = 0; i < EGIS0575_ENROLL_SIM_MAX_REJECTS; i++)
    {
      on_frame_accepted_enroll (dev, fp_image_new (208, 104));
      g_assert_cmpuint (self->enroll_stage, ==, 0);
      g_assert_cmpint (self->stop, ==, i + 1 == EGIS0575_ENROLL_SIM_MAX_REJECTS);
    }
}

static void
submit_synthetic_enroll (FpDeviceEgis0575 *self, guint32 seed, guint reject_kind)
{
  self->quality_stage2_ok = TRUE;
  enroll_observe_stage2 (self);
  self->capture_armed = self->turn_open = TRUE;
  self->waiting_for_lift = FALSE;
  if (self->engine_enroll)
    {
      Egis0575EFeatureSet set = { 0 };

      if (reject_kind == 2)
        {
          gsize size;
          const guint8 *bytes = g_bytes_get_data (self->engine_enroll_payloads[0], &size);

          g_assert_true (engine_set_parse (bytes, size, &set));
        }
      else
        {
          synthetic_engine_set (&set, EGIS0575_M_MIN_FEATURES);
          synthetic_engine_descriptors (&set, seed);
          if (reject_kind == 1)
            set.count--;
        }
      engine_enroll_candidate (FP_DEVICE (self), &set, reject_kind != 3);
      engine_set_clear (&set);
    }
  else
    {
      Egis0575MFeatureSet *set = &self->enroll_feats[self->enroll_stage];

      synthetic_features (set, seed);
      if (reject_kind == 1)
        set->n--;
      else if (reject_kind == 2)
        *set = self->enroll_feats[0];
      else if (reject_kind == 3)
        set->n = EGIS0575_M_MAX_FEATURES + 1;
      enroll_feature_frame (FP_DEVICE (self));
    }
  g_assert_false (self->capture_armed);
  g_assert_false (self->turn_open);
  g_assert_true (self->waiting_for_lift);
}

static GVariant *
pack_engine_finalized_frames (FpDeviceEgis0575 *self)
{
  Egis0575EFeatureSet *frames = NULL, *groups = NULL;
  GBytes *payloads[EGIS0575_E_ENROLL_MAX_SAMPLES] = { 0 };
  GVariant *result = NULL;
  guint n_frames = 0;
  int n_groups = 0;

  frames = g_new0 (Egis0575EFeatureSet, self->enroll_stage);
  for (guint i = 0; i < self->enroll_stage; i++)
    {
      gsize len = 0;
      const guint8 *data = g_bytes_get_data (self->engine_enroll_payloads[i], &len);

      if (!engine_set_parse (data, len, &frames[n_frames]))
        goto done;
      n_frames++;
    }
  if (egis0575_e_enroll_finalize (frames, (int) n_frames, &groups, &n_groups) < 0 ||
      n_groups < 1 || n_groups > EGIS0575_E_ENROLL_MAX_SAMPLES)
    goto done;
  for (int i = 0; i < n_groups; i++)
    {
      payloads[i] = engine_set_pack (&groups[i]);
      if (!payloads[i])
        goto done;
    }
  result = pack_engine_frames (payloads, (guint) n_groups, self->engine_enroll_input);

done:
  for (guint i = 0; i < n_frames; i++)
    engine_set_clear (&frames[i]);
  g_free (frames);
  for (int i = 0; i < n_groups; i++)
    engine_set_clear (&groups[i]);
  g_free (groups);
  for (int i = 0; i < n_groups; i++)
    g_clear_pointer (&payloads[i], g_bytes_unref);
  return result;
}

static void
mock_enroll_candidate_sequence (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint mode = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self), "enroll-test-mode"));
  guint *rejects = self->engine_enroll ? &self->engine_enroll_rejects : &self->enroll_sim_rejects;

  reset_action_state (self);
  fpi_device_set_nr_enroll_stages (dev,
                                   self->engine_enroll ? self->engine_enroll_samples :
                                   EGIS0575_ENROLL_FRAMES);
  self->enroll_stage = 0;
  self->enroll_feats = g_new0 (Egis0575MFeatureSet, EGIS0575_ENROLL_FRAMES);
  submit_synthetic_enroll (self, 1, 0);
  g_assert_cmpuint (self->enroll_stage, ==, 1);

  if (self->engine_enroll)
    {
      guint target = self->engine_enroll_samples;

      /* Low feature count still rejects and leaves the stage unchanged. */
      submit_synthetic_enroll (self, 99, 1);
      g_assert_cmpuint (*rejects, ==, 1);
      g_assert_cmpuint (self->enroll_stage, ==, 1);
      g_assert_null (self->engine_enroll_payloads[1]);
      g_assert_false (self->stop);

      /* Windows HIGHLY_SIMILARITY is still pooled and advances progress. */
      submit_synthetic_enroll (self, 99, 2);
      g_assert_cmpuint (*rejects, ==, 0);
      g_assert_cmpuint (self->enroll_stage, ==, 2);
      g_assert_nonnull (self->engine_enroll_payloads[1]);
      g_assert_false (self->stop);

      /* Extraction failure remains a real rejected candidate. */
      submit_synthetic_enroll (self, 99, 3);
      g_assert_cmpuint (*rejects, ==, 1);
      g_assert_cmpuint (self->enroll_stage, ==, 2);
      g_assert_false (self->stop);

      submit_synthetic_enroll (self, 2, 0);
      g_assert_cmpuint (*rejects, ==, 0);
      g_assert_cmpuint (self->enroll_stage, ==, 3);
      if (mode < 2)
        {
          for (guint i = 0; i < EGIS0575_ENGINE_MAX_REJECTS; i++)
            {
              submit_synthetic_enroll (self, 99, 1);
              if (i + 1 < EGIS0575_ENGINE_MAX_REJECTS)
                {
                  g_assert_cmpuint (*rejects, ==, i + 1);
                  g_assert_false (self->stop);
                }
            }
          g_assert_cmpuint (*rejects, ==, EGIS0575_ENGINE_MAX_REJECTS);
          g_assert_cmpuint (self->enroll_stage, ==, 3);
          g_assert_true (self->stop);
          g_assert_cmpuint (self->engine_enroll_attempts, ==, 9);
          g_assert_cmpuint (self->engine_enroll_pooled, ==, 3);
          g_assert_null (self->engine_enroll_payloads[3]);
          return;
        }
      while (self->enroll_stage < target)
        {
          submit_synthetic_enroll (self, self->enroll_stage + 1, 0);
          g_assert_cmpuint (*rejects, ==, 0);
        }
      g_assert_cmpuint (self->enroll_stage, ==, target);
      g_assert_cmpuint (self->engine_enroll_attempts, ==, target + 2);
      g_assert_cmpuint (self->engine_enroll_pooled, ==, target);
      g_assert_true (self->stop);
      return;
    }

  for (guint kind = 1; kind <= 3; kind++)
    {
      submit_synthetic_enroll (self, 99, kind);
      g_assert_cmpuint (*rejects, ==, kind);
      g_assert_cmpuint (self->enroll_stage, ==, 1);
      g_assert_false (self->stop);
    }
  submit_synthetic_enroll (self, 2, 0);
  g_assert_cmpuint (*rejects, ==, 0);
  g_assert_cmpuint (self->enroll_stage, ==, 2);
  for (guint kind = 1; kind <= 3; kind++)
    {
      submit_synthetic_enroll (self, 99, kind);
      g_assert_cmpuint (*rejects, ==, kind);
      g_assert_cmpuint (self->enroll_stage, ==, 2);
      g_assert_false (self->stop);
    }
  if (mode < 2)
    {
      submit_synthetic_enroll (self, 99, 1);
      g_assert_cmpuint (*rejects, ==, 4);
      g_assert_cmpuint (self->enroll_stage, ==, 2);
      g_assert_true (self->stop);
      return;
    }
  while (self->enroll_stage < EGIS0575_ENROLL_FRAMES)
    {
      submit_synthetic_enroll (self, self->enroll_stage + 1, 0);
      g_assert_cmpuint (*rejects, ==, 0);
    }
  g_assert_true (self->stop);
}

typedef struct
{
  guint accepted;
  guint retries;
  GArray *completed;
  GArray *retry_completed;
} EnrollProgressCounts;

static void
count_enroll_progress (FpDevice *dev, gint completed, FpPrint *print,
                       gpointer data, GError *error)
{
  EnrollProgressCounts *counts = data;

  (void) dev;
  if (error)
    {
      g_assert_error (error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_GENERAL);
      g_assert_null (print);
      counts->retries++;
      if (counts->retry_completed)
        g_array_append_val (counts->retry_completed, completed);
    }
  else
    {
      g_assert_nonnull (print);
      g_assert_cmpint (fpi_print_get_type (print), ==, FPI_PRINT_UNDEFINED);
      counts->accepted++;
      if (counts->completed)
        g_array_append_val (counts->completed, completed);
    }
  g_assert_cmpint (completed, ==, error ? completed : counts->accepted);
}

typedef enum
{
  SELECT_SPREAD,
  SELECT_CLIPPING,
  SELECT_TIE,
  SELECT_LIFT,
  SELECT_TIMEOUT,
  SELECT_DEADLINE,
  SELECT_BAD_FRAMES,
  SELECT_RECOVER,
  SELECT_EMPTY,
  SELECT_CANCEL,
  SELECT_USB_TIMEOUT,
  SELECT_CLAIM_LIMIT,
  SELECT_BLANK,
  SELECT_DEFAULT,
  SELECT_COMPLETE,
} SelectionTest;

/* A gap in one stripe gives NBIS two ridge endings. */
static void
fill_stage2_pattern (guint8 *raw)
{
  for (guint i = 0; i < EGIS0575_IMGSIZE; i++)
    {
      guint x = i % EGIS0575_SENSOR_STRIDE_X, y = i / EGIS0575_SENSOR_STRIDE_X;
      gboolean gap = y / 6 == 4 && x >= 36 && x < 68;

      raw[i] = y % 6 < 3 && !gap ? 210 : 40;
    }
}

static gboolean
selection_accepts (SelectionTest mode)
{
  return mode != SELECT_EMPTY && mode != SELECT_CANCEL &&
         mode != SELECT_USB_TIMEOUT && mode != SELECT_BLANK;
}

/* Include the same synthetic sensor offset in both readings. The texture
 * supplies descriptors for the engine in addition to NBIS ridge endings. */
static void
fill_engine_pattern (guint8 *raw, guint8 *idle)
{
  fill_stage2_pattern (raw);
  for (guint i = 0; i < EGIS0575_IMGSIZE; i++)
    {
      guint x = i % EGIS0575_SENSOR_STRIDE_X, y = i / EGIS0575_SENSOR_STRIDE_X;

      idle[i] = 119 + i % 3;
      raw[i] += idle[i] - 120 + (int) ((x * 17 + y * 29 + (x * y % 31) * 3) % 61) - 30;
    }
}

/* Exercise real extraction through finalization. Each pair of frames is
 * followed by an idle frame, including the final press. */
static void
mock_selection_complete (FpDevice *dev, FpiSsm *ssm)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint8 raw[EGIS0575_IMGSIZE], idle[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .actual_length = sizeof raw, .ssm = ssm };

  fill_engine_pattern (raw, idle);
  memcpy (self->background, idle, sizeof idle);
  frame_time = g_get_monotonic_time ();
  self->last_full_init_time = frame_time;
  extract_calls = 0;
  for (guint stage = 0; stage < self->engine_enroll_samples; stage++)
    {
      transfer.buffer = raw;
      g_assert_true (self->capture_armed);
      save_img (&transfer, dev);
      frame_time += 250000;
      save_img (&transfer, dev);
      frame_time += 60000;
      save_img (&transfer, dev);
      g_assert_cmpuint (self->enroll_stage, ==, stage);
      g_assert_nonnull (self->selection.set.features);
      transfer.buffer = idle;
      frame_time += 30000;
      save_img (&transfer, dev);
      g_assert_cmpuint (self->enroll_stage, ==, stage + 1);
      g_assert_null (self->selection.set.features);
      g_assert_cmpuint (self->engine_enroll_attempts, ==, stage + 1);
      if (stage + 1 < self->engine_enroll_samples)
        {
          g_assert_false (self->stop);
          fpi_ssm_cancel_delayed_state_change (ssm);
        }
      frame_time += 200000;
    }
  frame_time = 0;
  g_assert_cmpuint (extract_calls, ==, 2 * self->engine_enroll_samples);
  g_assert_true (self->stop);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
}

static void
mock_selection_verify (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  g_autoptr(GVariant) packed = NULL;
  FpPrint *print = NULL;
  guint8 raw[EGIS0575_IMGSIZE], idle[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = idle, .actual_length = sizeof idle, .ssm = ssm };

  fpi_device_get_verify_data (dev, &print);
  g_object_get (print, "fpi-data", &packed, NULL);
  g_assert_true (unpack_engine_frames (packed, &self->engine_gallery, &self->engine_gallery_n,
                                       &self->engine_verify_input));
  g_assert_cmpint (self->engine_verify_input, ==, EGIS0575_ENGINE_INPUT_CENTERED);
  self->engine_mode = TRUE;
  self->engine_rescue = FALSE;
  reset_action_state (self);
  fill_engine_pattern (raw, idle);
  for (guint i = 0; i < EGIS0575_BACKGROUND_WARMUP_FRAMES; i++)
    save_img (&transfer, dev);
  transfer.buffer = raw;
  frame_time = g_get_monotonic_time ();
  extract_calls = 0;
  save_img (&transfer, dev);
  frame_time += 80000;
  save_img (&transfer, dev);
  g_assert_cmpuint (extract_calls, ==, 0);
  frame_time += 70000;
  save_img (&transfer, dev);
  frame_time = 0;
  g_assert_cmpuint (extract_calls, ==, 1);
  g_assert_true (self->quality_stage2_ok);
  g_assert_true (self->stop);
  g_assert_null (self->settle_reference);
  g_assert_null (self->engine_gallery);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
}

/* Use real NBIS screening, serialization and enrollment progress. The
 * single-press cases override extraction to control feature placement. */
static void
mock_enroll_selection (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  SelectionTest mode = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self), "selection-test"));
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };
  Egis0575EFeatureSet first = { 0 }, second = { 0 };
  g_autoptr(GBytes) expected = NULL;

  reset_test_usb ();
  reset_action_state (self);
  self->engine_enroll = TRUE;
  self->enroll_select = mode != SELECT_DEFAULT;
  self->adaptive_settle = TRUE;
  self->engine_quality = EGIS0575_ENGINE_QUALITY_OFF;
  self->engine_enroll_input = EGIS0575_ENGINE_INPUT_CENTERED;
  self->finger_settle_ms = 250;
  self->background_warmup_remaining = 0;
  self->capture_armed = TRUE;
  self->background = g_malloc (sizeof raw);
  if (mode == SELECT_COMPLETE)
    {
      mock_selection_complete (dev, ssm);
      return;
    }

  memset (self->background, 120, sizeof raw);
  fill_stage2_pattern (raw);
  synthetic_engine_set (&first, EGIS0575_M_MIN_FEATURES);
  synthetic_engine_set (&second, EGIS0575_M_MIN_FEATURES);
  synthetic_engine_descriptors (&first, 1);
  synthetic_engine_descriptors (&second, 2);
  if (mode == SELECT_SPREAD)
    for (int i = 0; i < first.count; i++)
      {
        first.features[i].x = 20 + i;
        first.features[i].y = 30;
      }
  if (mode == SELECT_CLIPPING)
    raw[0] = 255;
  if (mode == SELECT_EMPTY || mode == SELECT_RECOVER)
    first.features[0].angle = -1;
  if (mode == SELECT_EMPTY)
    second.features[0].angle = -1;
  expected = engine_set_pack (mode == SELECT_SPREAD || mode == SELECT_CLIPPING ||
                              mode == SELECT_RECOVER ? &second : &first);
  frame_time = g_get_monotonic_time ();
  extract_calls = 0;
  extract_override = &first;
  for (guint i = 0; i < 3; i++)
    {
      save_img (&transfer, dev);
      g_assert_cmpuint (extract_calls, ==, 0);
      g_assert_null (self->settle_reference);
      frame_time += 80000;
    }
  frame_time += 10000;
  save_img (&transfer, dev);
  g_assert_cmpuint (extract_calls, ==, 1);
  g_assert_null (self->engine_raw);
  if (mode != SELECT_DEFAULT)
    {
      g_assert_cmpuint (self->enroll_stage, ==, 0);
      g_assert_true (self->turn_open);
      g_assert_cmpint (self->selection.set.features != NULL, ==,
                       mode != SELECT_EMPTY && mode != SELECT_RECOVER);
      g_assert_null (self->engine_enroll_payloads[0]);
      if (mode == SELECT_CANCEL)
        dev_cancel (dev);
      else if (mode == SELECT_USB_TIMEOUT)
        {
          self->pkt_array = EGIS0575_POST_INIT_PACKETS;
          g_assert_false (timeout_recover_or_fail (self, ssm, dev));
        }
      else if (mode == SELECT_CLAIM_LIMIT)
        {
          self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM - 1;
          frame_time += 50000;
          save_img (&transfer, dev);
          g_assert_cmpuint (extract_calls, ==, 2);
          g_assert_cmpuint (usb.releases, ==, 1);
          g_assert_cmpuint (usb.claims, ==, 1);
          g_assert_cmpuint (self->frame_reads_this_claim, ==, 0);
          g_assert_cmpuint (last_delay_ms, ==, EGIS0575_POST_CAPTURE_POLL_DELAY_MS);
        }
      else if (mode == SELECT_BLANK || mode == SELECT_LIFT)
        {
          for (guint i = 0; i < sizeof raw; i++)
            raw[i] = mode == SELECT_BLANK ? 0 : 119 + i % 3;
          save_img (&transfer, dev);
          g_assert_true (self->capture_armed);
          g_assert_false (self->waiting_for_lift);
        }
      else if (mode == SELECT_TIMEOUT || mode == SELECT_DEADLINE)
        {
          frame_time += mode == SELECT_TIMEOUT ? 1400000 : 180000;
          save_img (&transfer, dev);
          g_assert_cmpuint (extract_calls, ==, 1);
        }
      else
        {
          if (mode == SELECT_CLIPPING)
            raw[0] = 210;
          if (mode == SELECT_BAD_FRAMES)
            second.features[0].angle = -1;
          extract_override = &second;
          frame_time += 50000;
          save_img (&transfer, dev);
          g_assert_cmpuint (self->enroll_stage, ==, 0);
          g_assert_cmpuint (extract_calls, ==, 2);
          extract_override = &first;
          if (mode == SELECT_BAD_FRAMES)
            memset (raw, 40, sizeof raw); /* present but fails NBIS */
          frame_time += 50000;
          save_img (&transfer, dev);
          g_assert_cmpuint (extract_calls, ==, mode == SELECT_BAD_FRAMES ? 2 : 3);
        }
    }
  extract_override = NULL;
  frame_time = 0;
  engine_set_clear (&first);
  engine_set_clear (&second);
  g_assert_null (self->engine_raw);
  g_assert_null (self->selection.set.features);
  g_assert_cmpuint (self->selection.frames, ==, 0);
  g_assert_cmpuint (self->engine_enroll_rejects, ==, mode == SELECT_EMPTY);
  g_assert_cmpuint (self->engine_enroll_attempts, ==, selection_accepts (mode) || mode == SELECT_EMPTY);
  if (selection_accepts (mode))
    {
      g_assert_cmpuint (self->enroll_stage, ==, 1);
      g_assert_cmpuint (self->engine_enroll_pooled, ==, 1);
      g_assert_true (g_bytes_equal (self->engine_enroll_payloads[0], expected));
      g_assert_cmpint (self->waiting_for_lift, ==, mode != SELECT_LIFT);
    }
  else
    {
      g_assert_cmpuint (self->enroll_stage, ==, 0);
      g_assert_null (self->engine_enroll_payloads[0]);
    }
  if (mode != SELECT_CANCEL)
    fpi_ssm_cancel_delayed_state_change (ssm);
  fpi_device_enroll_complete (dev, NULL, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                             "End of synthetic press"));
}

static void
test_enroll_selection (gconstpointer data)
{
  SelectionTest mode = GPOINTER_TO_UINT (data);
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpPrint) print = NULL, result = NULL;
  g_autoptr(GError) error = NULL;
  EnrollProgressCounts counts = { 0 };

  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = mock_close;
  klass->enroll = mock_enroll_selection;
  klass->verify = mock_selection_verify;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_object_set_data (G_OBJECT (self), "selection-test", (gpointer) data);
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));
  result = fp_device_enroll_sync (FP_DEVICE (self), print, NULL, count_enroll_progress, &counts, &error);
  if (mode == SELECT_COMPLETE)
    {
      gboolean matched = FALSE;

      g_assert_no_error (error);
      g_assert_nonnull (result);
      g_assert_cmpuint (counts.accepted, ==, self->engine_enroll_samples);
      g_assert_true (fp_device_verify_sync (FP_DEVICE (self), result, NULL, NULL, NULL,
                                            &matched, NULL, &error));
      g_assert_no_error (error);
      g_assert_true (matched);
    }
  else
    {
      g_assert_null (result);
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_assert_cmpuint (counts.accepted, ==, selection_accepts (mode));
    }
  g_assert_cmpuint (counts.retries, ==, mode == SELECT_EMPTY);
  g_clear_error (&error);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
mock_enroll_diversity (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint target = self->engine_enroll_samples;
  guint budget = 2 * target;

  reset_action_state (self);
  fpi_device_set_nr_enroll_stages (dev, target);
  submit_synthetic_enroll (self, 1, 0);
  while (self->engine_enroll_attempts < budget)
    {
      guint before = self->enroll_stage;
      gboolean repeated = self->engine_enroll_attempts % 2 == 1 || before == target - 1;

      g_assert_false (self->stop);
      submit_synthetic_enroll (self, before + 1, repeated ? 2 : 0);
      g_assert_cmpuint (self->enroll_stage, ==, before + !repeated);
      g_assert_cmpuint (self->engine_enroll_pooled, ==, self->enroll_stage);
      g_assert_null (self->engine_enroll_payloads[self->enroll_stage]);
    }
  g_assert_true (self->stop);
  g_assert_cmpuint (self->engine_enroll_rejects, ==, 3);
  g_assert_cmpuint (self->engine_enroll_rejects, <, EGIS0575_ENGINE_MAX_REJECTS);
}

static void
test_enroll_diversity (void)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpPrint) print = NULL;
  g_autoptr(GError) error = NULL;
  EnrollProgressCounts counts = { 0 };

  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = mock_close;
  klass->enroll = mock_enroll_diversity;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  self->engine_enroll = TRUE;
  self->enroll_diversity = TRUE;
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));
  g_assert_null (fp_device_enroll_sync (FP_DEVICE (self), print, NULL,
                                        count_enroll_progress, &counts, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL);
  g_clear_error (&error);
  g_assert_cmpuint (counts.accepted, ==, self->engine_enroll_samples - 1);
  g_assert_cmpuint (counts.retries, ==, self->engine_enroll_samples);
  g_assert_cmpint (fpi_print_get_type (print), ==, FPI_PRINT_UNDEFINED);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_enroll_candidate_sequence (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpPrint) print = NULL, result = NULL;
  g_autoptr(GVariant) raw = NULL, expected = NULL;
  g_autoptr(GError) error = NULL;
  EnrollProgressCounts counts = {
    .completed = g_array_new (FALSE, FALSE, sizeof (gint)),
    .retry_completed = g_array_new (FALSE, FALSE, sizeof (gint)),
  };

  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = mock_close;
  klass->enroll = mock_enroll_candidate_sequence;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  self->engine_enroll = mode & 1;
  g_object_set_data (G_OBJECT (self), "enroll-test-mode", GUINT_TO_POINTER (mode));
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));
  result = fp_device_enroll_sync (FP_DEVICE (self), print, NULL,
                                  count_enroll_progress, &counts, &error);
  g_assert_cmpuint (counts.retries, ==,
                    self->engine_enroll ? (mode < 2 ? 5 : 2) : 6);
  g_assert_cmpuint (counts.completed->len, ==, counts.accepted);
  for (guint i = 0; i < counts.completed->len; i++)
    g_assert_cmpint (g_array_index (counts.completed, gint, i), ==, (gint) i + 1);
  if (counts.retries > 0)
    for (guint i = 0; i < counts.retry_completed->len; i++)
      g_assert_cmpint (g_array_index (counts.retry_completed, gint, i), >=, 0);
  if (mode < 2)
    {
      g_assert_null (result);
      g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL);
      g_assert_cmpuint (counts.accepted, ==, self->engine_enroll ? 3 : 2);
      g_assert_cmpint (fpi_print_get_type (print), ==, FPI_PRINT_UNDEFINED);
    }
  else
    {
      g_assert_no_error (error);
      g_assert_nonnull (result);
      g_assert_cmpuint (counts.accepted, ==,
                        self->engine_enroll ? self->engine_enroll_samples : EGIS0575_ENROLL_FRAMES);
      g_assert_cmpint (fpi_print_get_type (result), ==, FPI_PRINT_RAW);
      g_object_get (result, "fpi-data", &raw, NULL);
      if (self->engine_enroll)
        expected = g_variant_ref_sink (pack_engine_finalized_frames (self));
      else
        expected = g_variant_ref_sink (pack_feature_frames (self->enroll_feats, EGIS0575_ENROLL_FRAMES, NULL));
      g_assert_true (g_variant_equal (raw, expected));
    }
  g_array_unref (counts.completed);
  g_array_unref (counts.retry_completed);
  g_clear_error (&error);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_mocked_actions (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpPrint) print = NULL;
  g_autoptr(FpPrint) result = NULL;
  g_autoptr(GError) error = NULL;

  /* Override only transport entry/exit on this in-process class, like the
   * core fake-device tests. All actions below finish before any USB access. */
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = mock_close;
  if (mode == 0)
    klass->enroll = mock_enroll_bad_frames;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  self->engine_enroll = FALSE;
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  /* enroll consumes a floating template; retain our own reference for cleanup. */
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));

  if (mode == 0 || mode == 1)
    {
      if (mode == 1)
        self->active_width--;
      result = fp_device_enroll_sync (FP_DEVICE (self), print, NULL, NULL, NULL, &error);
      g_assert_null (result);
      g_assert_error (error, FP_DEVICE_ERROR, (mode == 0 ? FP_DEVICE_ERROR_GENERAL : FP_DEVICE_ERROR_NOT_SUPPORTED));
    }
  else
    {
      Egis0575MFeatureSet sets[2];
      g_autoptr(GVariant) packed = NULL;
      gboolean match = TRUE;

      synthetic_features (&sets[0], 1);
      synthetic_features (&sets[1], 2);
      packed = synthetic_template (mode == 2 ? 3 : 2, sets, 2);
      fpi_print_set_type (print, FPI_PRINT_RAW);
      g_object_set (print, "fpi-data", packed, NULL);
      if (mode == 2)
        self->active_width--;
      else
        {
          g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*template version*");
          g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*no valid feature gallery*");
        }
      g_assert_false (fp_device_verify_sync (FP_DEVICE (self), print, NULL, NULL, NULL,
                                            &match, NULL, &error));
      g_assert_error (error, FP_DEVICE_ERROR, (mode == 2 ? FP_DEVICE_ERROR_NOT_SUPPORTED : FP_DEVICE_ERROR_DATA_INVALID));
      if (mode != 2)
        g_test_assert_expected_messages ();
      g_assert_false (self->running);
      g_assert_null (self->capture_ssm);
    }
  g_clear_error (&error);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  g_clear_object (&print);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_engine_optin_flags (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  const char *values[] = { "1", "shadow", "native", "true", "0" };
  g_autoptr(FpDeviceEgis0575) self = NULL;

  g_setenv ("EGIS0575_ENGINE_RESCUE", values[mode], TRUE);
  g_setenv ("EGIS0575_ENGINE_QUALITY", values[mode], TRUE);
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_cmpint (self->engine_rescue, ==, mode == 0);
  g_assert_cmpint (self->engine_quality, ==, mode == 1 ? EGIS0575_ENGINE_QUALITY_SHADOW :
                   mode == 2 ? EGIS0575_ENGINE_QUALITY_NATIVE : EGIS0575_ENGINE_QUALITY_OFF);
  g_unsetenv ("EGIS0575_ENGINE_RESCUE");
  g_unsetenv ("EGIS0575_ENGINE_QUALITY");
}

static void
test_engine_quality_routing (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw };
  guint stats[5], baseline_stats[5];
  gboolean baseline;
  g_autoptr(FpImage) baseline_image = NULL;

  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = (i * 17 + i / 103 * 29 + (i % 31) * 3) & 0xff;
  self->engine_mode = TRUE;
  self->engine_enroll = TRUE;
  self->engine_verify_input = EGIS0575_ENGINE_INPUT_RAW;
  self->engine_enroll_input = EGIS0575_ENGINE_INPUT_RAW;
  self->engine_quality = EGIS0575_ENGINE_QUALITY_OFF;
  baseline_image = create_processed_snapshot (self, &transfer);
  baseline = frame_quality_gate (self, FPI_DEVICE_ACTION_VERIFY, &transfer, baseline_image,
                                 &baseline_stats[0], &baseline_stats[1], &baseline_stats[2],
                                 &baseline_stats[3], &baseline_stats[4]);
  g_assert_false (baseline); /* make shadow's rejected-frame observation explicit */
  for (int mode = EGIS0575_ENGINE_QUALITY_OFF; mode <= EGIS0575_ENGINE_QUALITY_NATIVE; mode++)
    {
      self->engine_quality = mode;
      for (int image_type = EGIS0575_Q_ERROR_STATISTICS; image_type < EGIS0575_Q_CLASSES; image_type++)
        {
          g_autoptr(FpImage) image = NULL;
          gboolean accepted;

          quality_override = image_type;
          quality_calls = 0;
          if (mode != EGIS0575_ENGINE_QUALITY_NATIVE)
            image = create_processed_snapshot (self, &transfer);
          /* A NULL image in native mode proves the Stage-2/NBIS image path
           * is bypassed, not merely ignored after an admission decision. */
          accepted = frame_quality_gate (self, FPI_DEVICE_ACTION_VERIFY, &transfer, image,
                                          &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]);
          g_assert_cmpuint (quality_calls, ==, mode == EGIS0575_ENGINE_QUALITY_OFF ? 0 : 1);
          if (accepted)
            g_assert_cmpmem (self->engine_raw, sizeof raw, raw, sizeof raw);
          else
            g_assert_null (self->engine_raw);
          if (mode == EGIS0575_ENGINE_QUALITY_NATIVE)
            {
              g_assert_cmpint (accepted, ==, image_type == EGIS0575_Q_WINDOWS_ACCEPT_CLASS);
              g_assert_false (self->quality_stage2_evaluated);
              for (guint i = 0; i < G_N_ELEMENTS (stats); i++)
                g_assert_cmpuint (stats[i], ==, 0);
            }
          else
            {
              g_assert_cmpint (accepted, ==, baseline);
              g_assert_true (self->quality_stage2_evaluated);
              g_assert_cmpmem (stats, sizeof stats, baseline_stats, sizeof baseline_stats);
              g_assert_cmpmem (image->data, image->width * image->height,
                               baseline_image->data, baseline_image->width * baseline_image->height);
            }
        }
    }
  /* A new frame replaces the previous input, even across input policies. */
  quality_override = EGIS0575_Q_WINDOWS_ACCEPT_CLASS;
  self->engine_verify_input = EGIS0575_ENGINE_INPUT_CENTERED;
  self->background = g_memdup2 (raw, sizeof raw);
  g_assert_true (frame_quality_gate (self, FPI_DEVICE_ACTION_VERIFY, &transfer, NULL,
                                     &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]));
  g_assert_nonnull (self->engine_raw);
  for (guint i = 0; i < sizeof raw; i++)
    g_assert_cmpuint (self->engine_raw[i], ==, 128);
  raw[0]++;
  g_assert_true (frame_quality_gate (self, FPI_DEVICE_ACTION_VERIFY, &transfer, NULL,
                                     &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]));
  g_assert_cmpuint (self->engine_raw[0], ==, 129);

  /* Invalid geometry must also discard the previously accepted input. */
  quality_calls = 0;
  transfer.actual_length--;
  g_assert_false (frame_quality_gate (self, FPI_DEVICE_ACTION_VERIFY, &transfer, NULL,
                                      &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]));
  g_assert_cmpuint (quality_calls, ==, 0);
  g_assert_null (self->engine_raw);
  transfer.actual_length++;
  raw[0]--;

  /* Native enrollment is an opt-in v5 path; v3 and CAPTURE never classify. */
  g_assert_true (frame_quality_gate (self, FPI_DEVICE_ACTION_ENROLL, &transfer, NULL,
                                     &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]));
  g_assert_cmpmem (self->engine_raw, sizeof raw, raw, sizeof raw);
  clear_background (self);
  self->engine_mode = self->engine_enroll = FALSE;
  for (guint i = 0; i < 3; i++)
    {
      FpiDeviceAction actions[] = { FPI_DEVICE_ACTION_VERIFY, FPI_DEVICE_ACTION_ENROLL, FPI_DEVICE_ACTION_CAPTURE };
      g_autoptr(FpImage) image = create_processed_snapshot (self, &transfer);

      quality_calls = 0;
      g_assert_cmpint (frame_quality_gate (self, actions[i], &transfer, image,
                                           &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]), ==, baseline);
      g_assert_cmpuint (quality_calls, ==, 0);
      g_assert_null (self->engine_raw);
      g_assert_cmpmem (stats, sizeof stats, baseline_stats, sizeof baseline_stats);
    }
  quality_override = G_MININT;
}

/* Both the default and shadow paths must hand extraction the original
 * centered input. */
static void
test_engine_stage2_input (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  guint8 raw[EGIS0575_IMGSIZE], expected[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw };
  guint stats[5], baseline[5];

  self->engine_mode = TRUE;
  self->engine_verify_input = EGIS0575_ENGINE_INPUT_CENTERED;
  self->background = g_malloc (sizeof raw);
  memset (self->background, 120, sizeof raw);
  fill_stage2_pattern (raw);
  for (guint i = 0; i < sizeof raw; i++)
    expected[i] = raw[i] + 8;

  quality_override = EGIS0575_Q_ERROR_STATISTICS;
  for (int mode = EGIS0575_ENGINE_QUALITY_OFF; mode <= EGIS0575_ENGINE_QUALITY_SHADOW; mode++)
    {
      g_autoptr(FpImage) image = create_processed_snapshot (self, &transfer);

      self->engine_quality = mode;
      quality_calls = 0;
      g_assert_true (frame_quality_gate (self, FPI_DEVICE_ACTION_VERIFY, &transfer, image,
                                         &stats[0], &stats[1], &stats[2], &stats[3], &stats[4]));
      g_assert_true (self->quality_stage2_evaluated);
      g_assert_cmpuint (quality_calls, ==, mode == EGIS0575_ENGINE_QUALITY_SHADOW ? 1 : 0);
      g_assert_cmpmem (self->engine_raw, sizeof raw, expected, sizeof expected);
      if (mode == EGIS0575_ENGINE_QUALITY_OFF)
        memcpy (baseline, stats, sizeof stats);
      else
        g_assert_cmpmem (stats, sizeof stats, baseline, sizeof baseline);
    }
  quality_override = G_MININT;
}

static void
test_engine_rescue_routing (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  guint8 raw[EGIS0575_IMGSIZE];
  Egis0575EFeatureSet set = { 0 };

  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = (i * 17 + i / 103 * 29 + (i % 31) * 3) & 0xff;
  extract_calls = extract_live_calls = 0;
  self->engine_rescue = TRUE;
  g_assert_cmpint (extract_engine_probe (self, raw, &set), ==, 0);
  g_assert_cmpuint (extract_calls, ==, 1);
  g_assert_cmpuint (extract_live_calls, ==, 0);
  g_assert_null (set.match_image.data);
  engine_set_clear (&set);
  self->engine_mode = TRUE;
  self->engine_rescue = FALSE;
  g_assert_cmpint (extract_engine_probe (self, raw, &set), ==, 0);
  g_assert_cmpuint (extract_calls, ==, 2);
  g_assert_cmpuint (extract_live_calls, ==, 0);
  g_assert_null (set.match_image.data);
  engine_set_clear (&set);
  self->engine_rescue = TRUE;
  g_assert_cmpint (extract_engine_probe (self, raw, &set), ==, 0);
  g_assert_cmpuint (extract_calls, ==, 2);
  g_assert_cmpuint (extract_live_calls, ==, 1);
  g_assert_nonnull (set.match_image.data);
  g_assert_cmpint (set.match_image.width, ==, set.width);
  g_assert_cmpint (set.match_image.height, ==, set.height);
  engine_set_clear (&set);
}

static void
test_engine_payload_bounds (gconstpointer data)
{
  guint kind = GPOINTER_TO_UINT (data);
  Egis0575EFeatureSet original = { 0 }, parsed = { 0 };
  g_autoptr(GBytes) packed = NULL;
  g_autofree guint8 *payload = NULL;
  gsize len;

  synthetic_engine_set (&original, EGIS0575_M_MIN_FEATURES);
  packed = engine_set_pack (&original);
  payload = g_memdup2 (g_bytes_get_data (packed, &len), g_bytes_get_size (packed));
  if (kind <= 3 || kind == 9)
    {
      guint x = kind == 0 ? 308 : 307;
      guint y = kind == 1 ? 154 : 153;
      guint angle = kind == 2 ? 360 : kind == 3 ? 511 : 359;
      guint32 bits = (2000 | ((angle >> 8) << 13) | ((y >> 8) << 14) | ((x >> 8) << 18));
      guint8 *record = payload + 11;

      record[0] = x;
      record[1] = y;
      record[2] = angle;
      for (guint k = 0; k < 4; k++)
        record[3 + k] = bits >> (k * 8);
      record[7] = 0xfd;
    }
  else if (kind == 4)
    payload[1] = 0;
  else if (kind == 5)
    payload[2] = 0, payload[3] = 9;
  else if (kind == 6)
    len--;
  else if (kind == 7)
    len = 0;
  else if (kind == 8)
    payload[8] = EGIS0575_E_CHANNELS + 1;

  if (kind == 9)
    {
      g_assert_true (engine_set_parse (payload, len, &parsed));
      g_assert_cmpint (parsed.features[0].x, ==, 307);
      g_assert_cmpint (parsed.features[0].y, ==, 153);
      g_assert_cmpint (parsed.features[0].angle, ==, 359);
      g_assert_cmpint (parsed.features[0].priority, ==, -3);
      g_assert_null (parsed.match_image.data);
    }
  else
    {
      Egis0575EFeatureSet *sets = NULL;
      guint n_sets = 99;
      Egis0575EngineInput input;
      g_autoptr(GBytes) invalid = g_bytes_new (payload, len);
      GBytes *frames[] = { packed, invalid };
      g_autoptr(GVariant) variant = g_variant_ref_sink (pack_engine_frames (frames, 2, EGIS0575_ENGINE_INPUT_CENTERED));

      g_assert_false (engine_set_parse (payload, len, &parsed));
      g_assert_null (parsed.features);
      g_assert_cmpint (parsed.count, ==, 0);
      /* A bad second frame must also dispose of the first parsed frame. */
      g_assert_false (unpack_engine_frames (variant, &sets, &n_sets, &input));
      g_assert_null (sets);
      g_assert_cmpuint (n_sets, ==, 0);
    }
  engine_set_clear (&parsed);
  engine_set_clear (&original);

  /* Finalized model-5 groups may contain five to ten oriented records;
   * stored-gallery parsing accepts them, while live probes remain >=11. */
  for (guint count = 5; count < EGIS0575_M_MIN_FEATURES; count++)
    {
      Egis0575EFeatureSet small = { 0 }, roundtrip = { 0 };
      g_autoptr(GBytes) small_payload = NULL;

      synthetic_engine_set (&small, count);
      small_payload = engine_set_pack (&small);
      g_assert_nonnull (small_payload);
      g_assert_true (engine_set_parse (g_bytes_get_data (small_payload, NULL),
                                       g_bytes_get_size (small_payload), &roundtrip));
      g_assert_cmpint (roundtrip.count, ==, count);
      engine_set_clear (&roundtrip);
      engine_set_clear (&small);
    }
}

static void
test_idle_claim_budget (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };
  guint delay = (mode & 2) ? EGIS0575_IDLE_FRAME_DELAY_DEEP_MS : EGIS0575_IDLE_FRAME_DELAY_MS;

  reset_test_usb ();
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + i % 3;
  self->background = g_memdup2 (raw, sizeof raw);
  self->last_full_init_time = g_get_monotonic_time ();
  self->last_finger_activity_ms = self->last_full_init_time / 1000 - ((mode & 2) ? 31000 : 0);
  self->cal_skip = mode & 1;
  self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM - ((mode & 4) ? 2 : 1);
  save_img (&transfer, FP_DEVICE (self));
  g_assert_cmpuint (usb.releases, ==, (mode & 4) ? 0 : 1);
  g_assert_cmpuint (usb.claims, ==, usb.releases);
  g_assert_cmpuint (self->frame_reads_this_claim, ==,
                    (mode & 4) ? EGIS0575_MAX_FRAMES_PER_CLAIM - 1 : 0);
  g_assert_cmpuint (last_delay_ms, ==, delay);
  g_assert_cmpint (last_delay_state, ==, (mode & 4) || self->cal_skip ? SM_INIT : SM_POST_RESET);
  fpi_ssm_cancel_delayed_state_change (ssm);
  g_assert_true (self->capture_armed);
}

static void
test_capture_start_claim_budget (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean exhausted = mode & 2;
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_INIT);

  reset_test_usb ();
  self->cal_skip = mode & 1;
  self->frame_reads_this_claim = EGIS0575_MAX_FRAMES_PER_CLAIM - !exhausted;
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpuint (usb.releases, ==, exhausted ? 1 : 0);
  g_assert_cmpuint (usb.claims, ==, usb.releases);
  g_assert_cmpuint (self->frame_reads_this_claim, ==,
                    exhausted ? 0 : EGIS0575_MAX_FRAMES_PER_CLAIM - 1);
  if (exhausted)
    g_assert_cmpint (last_delay_state, ==, self->cal_skip ? SM_INIT : SM_POST_RESET);
  else if (self->cal_skip)
    g_assert_cmpint (last_delay_state, ==, SM_START);
  else
    g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_START);
  if (exhausted || self->cal_skip)
    fpi_ssm_cancel_delayed_state_change (ssm);
}

static guint recovery_failures;

static void
recovery_failed (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  (void) ssm;
  (void) dev;
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO);
  g_clear_error (&error);
  recovery_failures++;
}

static void
test_timeout_budget (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  FpiSsm *ssm = fpi_ssm_new (FP_DEVICE (self), record_state, SM_STATES_NUM);
  guint8 response[EGIS0575_IMGSIZE] = { 0 };
  FpiUsbTransfer transfer = { .buffer = response, .actual_length = 7, .ssm = ssm };

  fill_synthetic_ack (response, 7, 0);
  reset_test_usb ();
  recovery_failures = 0;
  fpi_ssm_start (ssm, recovery_failed);
  self->cal_skip = TRUE;
  self->pkt_array = EGIS0575_POST_INIT_PACKETS;
  self->pkt_array_len = EGIS0575_POST_INIT_PACKETS_LENGTH;
  for (guint i = 1; i <= EGIS0575_TIMEOUT_RECOVERY_MAX; i++)
    {
      g_assert_false (timeout_recover_or_fail (self, ssm, FP_DEVICE (self)));
      fpi_ssm_cancel_delayed_state_change (ssm);
      self->current_index = 0;
      fpi_ssm_jump_to_state (ssm, SM_REQ);
      req_cb (&transfer, FP_DEVICE (self), NULL, NULL);
      resp_cb (&transfer, FP_DEVICE (self), NULL, NULL);
      g_assert_cmpuint (self->timeout_recoveries, ==, i);
    }
  g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*Sensor wedged mid-action*");
  g_assert_true (timeout_recover_or_fail (self, ssm, FP_DEVICE (self)));
  g_test_assert_expected_messages ();
  g_assert_cmpuint (recovery_failures, ==, 1);
  g_assert_cmpuint (usb.claims, ==, EGIS0575_TIMEOUT_RECOVERY_MAX);

  ssm = new_test_ssm (self, SM_RESP);
  transfer.ssm = ssm;
  self->stop = TRUE;
  self->timeout_recoveries = 2;
  transfer.actual_length = sizeof response - 1;
  save_img (&transfer, FP_DEVICE (self));
  g_assert_cmpuint (self->timeout_recoveries, ==, 2);
  transfer.actual_length = sizeof response;
  save_img (&transfer, FP_DEVICE (self));
  g_assert_cmpuint (self->timeout_recoveries, ==, 0);
  fpi_ssm_free (ssm);
}

static void
test_agc_snapshot (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_INIT);
  guint8 measurement[10] = { 0 }, level[7] = { 0 }, row[7] = { 0 };
  FpiUsbTransfer mt = { .buffer = measurement, .actual_length = sizeof measurement };
  FpiUsbTransfer lt = { .buffer = level, .actual_length = sizeof level };
  FpiUsbTransfer rt = { .buffer = row, .actual_length = sizeof row, .ssm = ssm };
  const Packet *mp = &EGIS0575_POST_CALIBRATION_PACKETS[15];
  const Packet *lp = &EGIS0575_POST_CALIBRATION_PACKETS[16];

  fill_synthetic_ack (measurement, sizeof measurement, 0);
  fill_synthetic_ack (level, sizeof level, 0);
  fill_synthetic_ack (row, sizeof row, 0);
  self->agc_enabled = self->agc_patch_71 = TRUE;
  self->agc_level_valid = self->agc_pending = TRUE;
  self->agc_level = 0x30;
  measurement[8] = 0xfc;
  agc_parse_response (self, mp, &mt);
  g_assert_true (self->agc_meas_fresh);
  g_assert_false (self->agc_level_valid);
  g_assert_false (self->agc_pending);
  g_assert_cmpuint (self->shutdown_seqs[8][8], ==, 0xb9);
  level[5] = 0x10;
  agc_parse_response (self, lp, &lt);
  g_assert_false (self->agc_meas_fresh);
  g_assert_true (self->agc_level_valid);
  g_assert_true (self->agc_pending);
  g_assert_cmpuint (self->agc_level, ==, 0x10);
  g_assert_cmpuint (self->shutdown_seqs[8][8], ==, 0);
  /* A duplicate level cannot mutate the snapshot already queued for SM_INIT. */
  level[5] = 0x25;
  agc_parse_response (self, lp, &lt);
  g_assert_cmpuint (self->agc_level, ==, 0x10);
  ssm_run_state (ssm, FP_DEVICE (self));
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_AGC_REQ);
  g_assert_false (self->agc_pending);
  fpi_ssm_jump_to_state (ssm, SM_AGC_RESP);
  agc_12_read_cb (&rt, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_AGC_WRITE);
  g_assert_cmpuint (self->agc_write_seq[5], ==, 0x0f);
  g_assert_cmpuint (self->agc_write_seq[6], ==, 0x11);

  mt.actual_length = 9;
  agc_parse_response (self, mp, &mt);
  agc_parse_response (self, lp, &lt);
  g_assert_false (self->agc_level_valid);
  g_assert_false (self->agc_pending);
  mt.actual_length = 10;
  agc_parse_response (self, mp, &mt);
  level[5] = 0x41;
  agc_parse_response (self, lp, &lt);
  g_assert_false (self->agc_level_valid);
  g_assert_false (self->agc_pending);
  agc_parse_response (self, mp, &mt);
  lt.actual_length = 6;
  agc_parse_response (self, lp, &lt);
  g_assert_false (self->agc_meas_fresh);
  g_assert_false (self->agc_level_valid);
  reset_action_state (self);
  g_assert_false (self->agc_meas_fresh);
  g_assert_false (self->agc_level_valid);
  g_assert_false (self->agc_pending);
  g_assert_cmpuint (self->agc_level, ==, 0);
  for (guint i = 0; i < EGIS0575_SHUTDOWN_PACKETS_LENGTH; i++)
    g_assert_cmpmem (self->shutdown_packets[i].sequence, self->shutdown_packets[i].length,
                     EGIS0575_SHUTDOWN_PACKETS[i].sequence, EGIS0575_SHUTDOWN_PACKETS[i].length);
}

static void
test_agc_walk (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_AGC_RESP);
  guint8 row[7] = { 0 };
  FpiUsbTransfer rt = { .buffer = row, .actual_length = sizeof row, .ssm = ssm };

  fill_synthetic_ack (row, sizeof row, 0);
  self->agc_mode = mode;
  self->agc_level_valid = TRUE;
  self->agc_level = 0x10;
  self->agc_b0 = mode == AGC_LOWER ? 4 : 0;
  self->agc_b1 = mode == AGC_RAISE ? 0xfc : 0xff;
  row[5] = mode == AGC_DECR_ROW ? 3 : 0;
  agc_12_read_cb (&rt, FP_DEVICE (self), NULL, NULL);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_AGC_WRITE);
  g_assert_cmpuint (self->agc_write_seq[5], ==, mode == AGC_DECR_ROW ? 0x12 : 0x0f);
  g_assert_cmpuint (self->agc_write_seq[6], ==, mode == AGC_RAISE ? 0x11 : mode == AGC_LOWER ? 0x0e : 2);
}

typedef enum
{
  VERIFY_MISS,
  VERIFY_LIFT,
  VERIFY_TIMEOUT,
  VERIFY_IDLE,
  VERIFY_HIT,
  VERIFY_QUICK_LIFT,
  VERIFY_ZERO_FRAME,
  VERIFY_MISS_TIMEOUT,
  VERIFY_MISS_LIFT,
  VERIFY_LEGACY = 1 << 8,
  VERIFY_ADAPTIVE = 1 << 9,
  VERIFY_EARLY_REJECT = 1 << 10,
  VERIFY_MOVING = 1 << 11,
} VerifyTurn;

/* Drive the capture callback through early success or a full turn of misses.
 * Only the native quality decision is forced. Extraction and matching are real. */
static void
mock_engine_frames (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint mode = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self), "verify-turn-mode"));
  VerifyTurn kind = mode & 0xff;
  gboolean hit = kind == VERIFY_HIT;
  gboolean early = (mode & VERIFY_ADAPTIVE) && !(mode & VERIFY_MOVING);
  gboolean reject = (mode & VERIFY_EARLY_REJECT) != 0;
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };
  guint probes = hit ? 1 : EGIS0575_VERIFY_PROBE_FRAMES;
  const guint galleries = 3;

  reset_action_state (self);
  self->finger_settle_ms = EGIS0575_FINGER_SETTLE_MS_DEFAULT;
  self->engine_mode = TRUE;
  self->engine_verify_input = EGIS0575_ENGINE_INPUT_RAW;
  self->engine_quality = EGIS0575_ENGINE_QUALITY_NATIVE;
  self->engine_rescue = hit;
  self->engine_gallery = g_new0 (Egis0575EFeatureSet, galleries);
  self->engine_gallery_n = galleries;

  /* Land on the very first frame after warmup, without an extra idle poll. */
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 99 + i % 3;
  for (guint i = 0; i < EGIS0575_BACKGROUND_WARMUP_FRAMES; i++)
    {
      g_assert_false (self->capture_armed);
      g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_NONE);
      save_img (&transfer, dev);
    }
  g_assert_cmpuint (self->background_warmup_remaining, ==, 0);
  g_assert_true (self->capture_armed);
  g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_NEEDED);
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = (i * 17 + i / 103 * 29 + (i % 31) * 3) & 0xff;
  for (guint g = 0; g < galleries; g++)
    if (hit && g == 0)
      g_assert_cmpint (egis0575_e_extract (raw, &self->engine_gallery[g]), ==, 0);
    else
      {
        synthetic_engine_set (&self->engine_gallery[g], EGIS0575_M_MIN_FEATURES);
        synthetic_engine_descriptors (&self->engine_gallery[g], g + 1);
      }

  self->adaptive_settle = (mode & VERIFY_ADAPTIVE) != 0;
  quality_override = reject ? 2 : EGIS0575_Q_WINDOWS_ACCEPT_CLASS;
  match_calls = quality_calls = 0;
  frame_time = g_get_monotonic_time ();
  save_img (&transfer, dev);
  g_assert_true (self->turn_open);
  g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_PRESENT);
  frame_time += 80000;
  raw[0] ^= 1;
  save_img (&transfer, dev);
  raw[0] ^= 1;
  frame_time += 69999;
  save_img (&transfer, dev);
  g_assert_cmpuint (quality_calls, ==, 0);
  if (mode & VERIFY_MOVING)
    for (guint i = 0; i < 160; i++)
      raw[i] ^= 32;
  frame_time++;
  save_img (&transfer, dev);
  g_assert_cmpuint (quality_calls, ==, early);
  g_assert_cmpuint (match_calls, ==, early && !reject ? galleries : 0);
  if (kind == VERIFY_LIFT || kind == VERIFY_MISS_LIFT)
    {
      /* Lift after the early check but before the fixed settle deadline. */
      g_assert_true (self->early_evaluated);
      g_assert_cmpuint (self->engine_summary.valid_probes, ==, kind == VERIFY_MISS_LIFT);
      for (guint i = 0; i < sizeof raw; i++)
        raw[i] = 99 + i % 3;
      frame_time += 50000;
      save_img (&transfer, dev);
      frame_time = 0;
      quality_override = G_MININT;
      g_assert_true (self->stop);
      g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
      g_assert_cmpuint (quality_calls, ==, 1);
      g_assert_cmpuint (match_calls, ==, reject ? 0 : galleries);
      g_assert_null (self->engine_pairs);
      return;
    }
  if (mode & VERIFY_MOVING)
    for (guint i = 0; i < 160; i++)
      raw[i] ^= 32;
  quality_override = EGIS0575_Q_WINDOWS_ACCEPT_CLASS;
  if (!self->stop)
    {
      frame_time += 99999;
      save_img (&transfer, dev);
      g_assert_cmpuint (quality_calls, ==, early);
      frame_time++;
    }
  for (guint p = early && !reject ? 1 : 0; p < probes; p++)
    {
      g_assert_false (self->stop);
      save_img (&transfer, dev);
      g_assert_cmpuint (quality_calls, ==, p + 1 + reject);
      g_assert_null (self->engine_raw);
      g_assert_cmpuint (match_calls, ==, (p + 1) * galleries);
    }
  frame_time = 0;
  quality_override = G_MININT;
  g_assert_true (self->stop);
  g_assert_null (self->engine_pairs);
  g_assert_cmpuint (self->engine_summary.valid_probes, ==, 0);
  g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
  g_assert_cmpuint (match_calls, ==, probes * galleries);
}

static void
mock_verify_turn (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint mode = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self), "verify-turn-mode"));
  gboolean legacy = (mode & VERIFY_LEGACY) != 0;
  VerifyTurn kind = mode & 0xff;
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw, .ssm = ssm };

  reset_action_state (self);
  self->background_warmup_remaining = 0;
  self->last_full_init_time = g_get_monotonic_time ();
  self->background = g_malloc (sizeof raw);
  memset (self->background, 100, sizeof raw);
  memset (raw, 100, sizeof raw);
  self->engine_mode = !legacy;
  if (legacy)
    {
      self->verify_probes = g_ptr_array_new_with_free_func (feature_set_free);
      self->verify_gallery = g_new0 (Egis0575MFeatureSet, 2);
      self->verify_gallery_n = 2;
      synthetic_features (&self->verify_gallery[0], 1);
      synthetic_features (&self->verify_gallery[1], 2);
    }
  else
    {
      self->engine_gallery = g_new0 (Egis0575EFeatureSet, 1);
      self->engine_gallery_n = 1;
      synthetic_engine_set (&self->engine_gallery[0], EGIS0575_M_MIN_FEATURES);
      synthetic_engine_descriptors (&self->engine_gallery[0], 1);
      if (kind == VERIFY_MISS || kind == VERIFY_MISS_TIMEOUT || kind == VERIFY_HIT)
        {
          Egis0575EFeatureSet probe = { 0 };

          synthetic_engine_set (&probe, EGIS0575_M_MIN_FEATURES);
          synthetic_engine_descriptors (&probe, kind == VERIFY_HIT ? 1 : 1234);
          g_assert_true (engine_collect_probe (self, &probe));
          engine_set_clear (&probe);
          g_assert_cmpuint (self->engine_summary.valid_probes, ==, 1);
          if (kind != VERIFY_HIT)
            g_assert_cmpint (self->engine_summary.max_votes, ==, 0);
        }
    }
  self->finger_settle_ms = EGIS0575_FINGER_SETTLE_MS_DEFAULT;
  self->capture_armed = TRUE;
  if (kind != VERIFY_IDLE)
    {
      for (guint i = 0; i < sizeof raw; i++)
        raw[i] = 50 + i % 5 * 40;
      save_img (&transfer, dev);
      g_assert_true (self->turn_open);
      g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_PRESENT);
    }
  if (kind == VERIFY_TIMEOUT || kind == VERIFY_MISS_TIMEOUT)
    self->finger_first_detected_time -= (EGIS0575_TURN_TIMEOUT_MS + 1) * 1000;
  else
    {
      for (guint i = 0; i < sizeof raw; i++)
        raw[i] = kind == VERIFY_ZERO_FRAME ? 0 : 99 + i % 3;
      if (kind == VERIFY_LIFT)
        self->finger_first_detected_time -= self->finger_settle_ms * 1000;
    }
  save_img (&transfer, dev);
  if (kind == VERIFY_IDLE)
    {
      /* Truly idle: no report or completion until a touch or caller cancel. */
      g_assert_false (self->stop);
      g_assert_cmpuint (fp_device_get_finger_status (dev), ==, FP_FINGER_STATUS_NEEDED);
      g_assert_cmpint (fpi_device_get_current_action (dev), ==, FPI_DEVICE_ACTION_VERIFY);
      fpi_ssm_cancel_delayed_state_change (ssm);
      fpi_device_verify_complete (dev, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                          "synthetic end of idle wait"));
    }
  else
    {
      g_assert_true (self->stop);
      g_assert_cmpint (fpi_ssm_get_cur_state (ssm), ==, SM_DONE);
    }
}

typedef struct
{
  guint reports;
  int retry_code;
} VerifyReports;

static void
count_verify_report (FpDevice *dev, FpPrint *match, FpPrint *print, gpointer data, GError *error)
{
  VerifyReports *reports = data;

  (void) dev;
  (void) match;
  g_assert_null (print);
  reports->reports++;
  if (error)
    {
      g_assert_cmpuint (error->domain, ==, FP_DEVICE_RETRY);
      reports->retry_code = error->code;
    }
}

static void
run_verify_turn (guint mode, void (*verify) (FpDevice *dev))
{
  VerifyTurn kind = mode & 0xff;
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpPrint) print = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) packed = NULL;
  Egis0575MFeatureSet frames[2];
  gboolean matched = TRUE;
  VerifyReports reports = { .retry_code = -1 };
  int expected_retry = -1;
  gboolean success;

  if (kind == VERIFY_LIFT || kind == VERIFY_ZERO_FRAME)
    expected_retry = FP_DEVICE_RETRY_GENERAL;
  else if (kind == VERIFY_QUICK_LIFT)
    expected_retry = FP_DEVICE_RETRY_TOO_FAST;
  else if (kind == VERIFY_TIMEOUT)
    expected_retry = FP_DEVICE_RETRY_REMOVE_FINGER;

  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = mock_close;
  klass->verify = verify;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_object_set_data (G_OBJECT (self), "verify-turn-mode", GUINT_TO_POINTER (mode));
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));
  synthetic_features (&frames[0], 1);
  synthetic_features (&frames[1], 2);
  packed = g_variant_ref_sink (pack_feature_frames (frames, 2, NULL));
  fpi_print_set_type (print, FPI_PRINT_RAW);
  g_object_set (print, "fpi-data", packed, NULL);
  success = fp_device_verify_sync (FP_DEVICE (self), print, NULL, count_verify_report, &reports,
                                   &matched, NULL, &error);
  g_assert_cmpuint (fp_device_get_finger_status (FP_DEVICE (self)), ==, FP_FINGER_STATUS_NONE);
  g_assert_cmpuint (reports.reports, ==, kind == VERIFY_IDLE ? 0 : 1);
  g_assert_cmpint (reports.retry_code, ==, expected_retry);
  if (kind == VERIFY_IDLE)
    g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  else if (expected_retry != -1)
    {
      g_assert_false (success);
      g_assert_error (error, FP_DEVICE_RETRY, expected_retry);
    }
  else
    {
      g_assert_true (success);
      g_assert_no_error (error);
      g_assert_cmpint (matched, ==, kind == VERIFY_HIT);
    }
  g_clear_error (&error);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
mock_settle_reset (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  guint8 raw[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = raw, .actual_length = sizeof raw };

  self->adaptive_settle = TRUE;
  self->finger_settle_ms = 250;
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] = 40 + i % 5 * 30;
  g_assert_false (press_settled (self, &transfer, 0));
  g_assert_null (self->settle_reference); /* legacy */
  self->engine_mode = TRUE;
  g_assert_false (press_settled (self, &transfer, 0));
  g_assert_false (press_settled (self, &transfer, 150000)); /* just two frames */
  for (guint i = 0; i < sizeof raw; i++)
    raw[i] += 5;
  g_assert_false (press_settled (self, &transfer, 151000)); /* drift */
  g_assert_false (press_settled (self, &transfer, 152000));
  g_assert_false (press_settled (self, &transfer, 230999));
  g_assert_true (press_settled (self, &transfer, 231000));
  g_assert_null (self->settle_reference);
  g_assert_false (press_settled (self, &transfer, 249999));
  g_assert_true (press_settled (self, &transfer, 250000));
  reset_action_state (self);
  g_assert_false (self->early_evaluated);
  g_assert_false (press_settled (self, &transfer, 0));
  transfer.actual_length--;
  g_assert_false (press_settled (self, &transfer, 100000));
  g_assert_null (self->settle_reference);
  transfer.actual_length++;
  g_assert_false (press_settled (self, &transfer, 150000));
  g_assert_nonnull (self->settle_reference);
  dev_cancel (dev);
  g_assert_null (self->settle_reference);
  fpi_device_verify_complete (dev, g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                        "Cancelled during settling"));
}

static void
test_settle_reset (void)
{
  run_verify_turn (VERIFY_IDLE, mock_settle_reset);
}

static void
test_verify_turn (gconstpointer data)
{
  run_verify_turn (GPOINTER_TO_UINT (data), mock_verify_turn);
}

static void
test_engine_match_once (gconstpointer data)
{
  run_verify_turn (GPOINTER_TO_UINT (data), mock_engine_frames);
}

typedef struct
{
  GAsyncResult *result;
  guint calls;
} ActionResult;

static void
collect_action_result (GObject *object, GAsyncResult *result, gpointer data)
{
  ActionResult *out = data;

  (void) object;
  g_assert_null (out->result);
  out->result = g_object_ref (result);
  out->calls++;
}

static void
await_action_result (ActionResult *result)
{
  gint64 deadline = g_get_monotonic_time () + G_TIME_SPAN_SECOND;

  while (!result->result && g_get_monotonic_time () < deadline)
    {
      g_main_context_iteration (NULL, FALSE);
      g_usleep (100);
    }
  g_assert_nonnull (result->result);
  g_assert_cmpuint (result->calls, ==, 1);
}

static void
lifecycle_state (FpiSsm *ssm, FpDevice *dev)
{
  if (g_object_get_data (G_OBJECT (dev), "record-start"))
    return;
  if (fpi_ssm_get_cur_state (ssm) == SM_SHUTDOWN &&
      g_object_get_data (G_OBJECT (dev), "inject-old-error"))
    {
      fpi_ssm_mark_failed (ssm, fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO,
                                                        "synthetic error from an old loop"));
      return;
    }
  ssm_run_state (ssm, dev);
}

static FpiSsm *
new_lifecycle_ssm (FpDeviceEgis0575 *self)
{
  FpDevice *dev = FP_DEVICE (self);
  FpiSsm *ssm = fpi_ssm_new_full (dev, lifecycle_state, SM_STATES_NUM, SM_DONE, "synthetic-lifecycle");

  self->capture_action = fpi_device_get_current_action (dev);
  self->capture_action_cancellable = g_object_ref (fpi_device_get_cancellable (dev));
  self->shutdown_cancellable = g_cancellable_new ();
  self->capture_ssm = ssm;
  self->running = TRUE;
  fpi_ssm_set_data (ssm, g_object_ref (dev), g_object_unref);
  g_object_set_data (G_OBJECT (dev), "record-start", GUINT_TO_POINTER (1));
  fpi_ssm_start (ssm, loop_complete);
  g_object_set_data (G_OBJECT (dev), "record-start", NULL);
  return ssm;
}

static void
mock_capture_shutdown (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiSsm *ssm = new_lifecycle_ssm (self);

  self->background = g_malloc0 (EGIS0575_IMGSIZE);
  on_frame_accepted_capture (dev, fp_image_new (208, 104));
  fpi_ssm_jump_to_state (ssm, SM_DONE);
}

static void
drain_test_shutdown_shape (ResponseShape shape)
{
  guint count = 0;

  while (usb.pending)
    {
      g_assert_cmpuint (++count, <=, 2 * EGIS0575_SHUTDOWN_PACKETS_LENGTH);
      if (usb.pending->endpoint == EGIS0575_EPIN)
        complete_synthetic_ack (shape, 0x42);
      else
        complete_test_transfer (NULL);
    }
  g_assert_cmpuint (count, ==, 2 * EGIS0575_SHUTDOWN_PACKETS_LENGTH);
}

static void
drain_test_shutdown (void)
{
  drain_test_shutdown_shape (RESPONSE_SUCCESS);
}

static void
fire_close_poll (FpDeviceEgis0575 *self)
{
  g_assert_nonnull (self->close_poll_source);
  g_source_destroy (self->close_poll_source);
  self->close_poll_source = NULL;
  close_poll_cb (FP_DEVICE (self), NULL);
}

static void
test_close_lifecycle (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  gboolean deadline = mode == 1;
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpImage) image = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GCancellable) origin = NULL, shutdown = NULL;
  ActionResult close = { 0 };

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  klass->capture = mock_capture_shutdown;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  image = fp_device_capture_sync (FP_DEVICE (self), TRUE, NULL, &error);
  g_assert_nonnull (image);
  g_assert_no_error (error);
  g_assert_true (self->running);
  g_assert_nonnull (usb.pending);
  origin = g_object_ref (self->capture_action_cancellable);
  shutdown = g_object_ref (self->shutdown_cancellable);
  g_assert_true (origin != shutdown);
  g_assert_true (usb.cancellable == shutdown);
  g_object_set_data (G_OBJECT (self), "inject-old-error", GUINT_TO_POINTER (1));
  fp_device_close (FP_DEVICE (self), NULL, collect_action_result, &close);
  g_assert_true (self->close_pending);
  g_assert_cmpint (g_source_get_ready_time (self->close_poll_source), >, 0);
  g_assert_cmpuint (usb.releases, ==, 0);
  g_assert_false (g_cancellable_is_cancelled (shutdown));
  if (deadline)
    {
      self->close_poll_retries = EGIS0575_CLOSE_POLL_MAX_RETRIES - 1;
      g_test_expect_message (G_LOG_DOMAIN, G_LOG_LEVEL_WARNING, "*shutdown deadline reached*cancelling*drain*");
      fire_close_poll (self);
      g_test_assert_expected_messages ();
      g_assert_true (self->shutdown_aborted);
      g_assert_true (g_cancellable_is_cancelled (shutdown));
      g_assert_true (self->running);
      g_assert_true (self->transfer_in_flight);
      g_assert_nonnull (self->capture_ssm);
      g_assert_nonnull (self->background);
      g_assert_null (close.result);
      g_assert_cmpuint (usb.releases, ==, 0);
      complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "deadline"));
    }
  else
    drain_test_shutdown_shape (mode == 2 ? RESPONSE_BAD_MAGIC : RESPONSE_SUCCESS);
  g_assert_false (self->running);
  g_assert_false (self->transfer_in_flight);
  g_assert_null (self->capture_ssm);
  g_assert_nonnull (self->background);
  g_assert_cmpuint (usb.releases, ==, 0);
  g_assert_null (close.result);
  g_assert_cmpint (fpi_device_get_current_action (FP_DEVICE (self)), ==, FPI_DEVICE_ACTION_CLOSE);
  g_assert_cmpint (g_source_get_ready_time (self->close_poll_source), ==, 0);
  await_action_result (&close);
  g_assert_true (fp_device_close_finish (FP_DEVICE (self), close.result, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (usb.releases, ==, 1);
  g_assert_cmpuint (close.calls, ==, 1);
  g_assert_null (self->close_poll_source);
  g_assert_null (self->background);
  /* A stale callback cannot release the interface or complete close twice. */
  close_poll_cb (FP_DEVICE (self), NULL);
  g_assert_cmpuint (usb.releases, ==, 1);
  g_assert_cmpuint (close.calls, ==, 1);
  g_clear_object (&close.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_close_calibration_metadata (void)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GError) error = NULL;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  seed_test_calibration (self, 0x55);
  stash_calibration (self);
  seed_test_calibration (self, 0x66);
  upload_test_calibration (self);
  self->embedded_cal = new_calibration ();
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (usb.releases, ==, 1);
  g_assert_null (self->embedded_cal);
  g_assert_cmpuint (self->calibration[0], ==, 0x66);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
  assert_calibration_state (&self->cal_state.active,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 2);
  assert_calibration_state (&self->cal_state.last_good,
                            EGIS0575_CAL_SOURCE_SENSOR, EGIS0575_CAL_VALID_VDM_ONLY, 1);
  g_assert_cmpuint (self->cal_state.data_generation, ==, 2);
  g_assert_cmpuint (self->cal_state.upload_generation, ==, 1);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  reset_action_state (self);
  g_assert_null (self->calibration);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x66);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
mock_verify_wait (FpDevice *dev)
{
  start_capture_action (dev);
}

static void
test_old_loop_new_action (gconstpointer data)
{
  gboolean cancel_wait = GPOINTER_TO_INT (data) == 1;
  gboolean remove_wait = GPOINTER_TO_INT (data) == 2;
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpImage) image = NULL;
  g_autoptr(FpPrint) print = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GCancellable) shutdown = NULL;
  ActionResult verify = { 0 };
  FpiSsm *old;
  gboolean match = TRUE;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  klass->capture = mock_capture_shutdown;
  klass->verify = mock_verify_wait;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  image = fp_device_capture_sync (FP_DEVICE (self), TRUE, NULL, &error);
  g_assert_nonnull (image);
  old = self->capture_ssm;
  shutdown = g_object_ref (self->shutdown_cancellable);
  g_object_set_data (G_OBJECT (self), "inject-old-error", GUINT_TO_POINTER (1));
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));
  fpi_print_set_type (print, FPI_PRINT_RAW);
  g_object_set (print, "fpi-data", g_variant_new_byte (1), NULL);
  fp_device_verify (FP_DEVICE (self), print, cancel, NULL, NULL, NULL, collect_action_result, &verify);
  g_assert_nonnull (self->action_start_source);
  g_assert_cmpint (g_source_get_ready_time (self->action_start_source), >, 0);
  g_assert_true (self->capture_ssm == old);
  g_assert_true (usb.cancellable == shutdown);
  if (remove_wait)
    {
      guint submitted = usb.submissions;

      fpi_device_remove (FP_DEVICE (self));
      g_assert_true (g_cancellable_is_cancelled (shutdown));
      await_action_result (&verify);
      g_assert_false (fp_device_verify_finish (FP_DEVICE (self), verify.result, &match, NULL, &error));
      g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_REMOVED);
      g_clear_error (&error);
      g_assert_null (self->action_start_source);
      g_assert_true (self->capture_ssm == old);
      complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "removed"));
      g_assert_cmpuint (usb.submissions, ==, submitted);
    }
  else if (cancel_wait)
    {
      g_cancellable_cancel (cancel);
      await_action_result (&verify);
      g_assert_false (fp_device_verify_finish (FP_DEVICE (self), verify.result, &match, NULL, &error));
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error (&error);
      g_assert_null (self->action_start_source);
      g_assert_null (self->action_start_cancellable);
      g_assert_true (self->capture_ssm == old);
      g_assert_false (g_cancellable_is_cancelled (shutdown));
      drain_test_shutdown ();
    }
  else
    {
      drain_test_shutdown ();
      g_assert_null (verify.result);
      g_assert_cmpint (fpi_device_get_current_action (FP_DEVICE (self)), ==, FPI_DEVICE_ACTION_VERIFY);
      g_assert_nonnull (self->action_start_source);
      g_assert_cmpint (g_source_get_ready_time (self->action_start_source), ==, 0);
      while (!usb.pending)
        g_main_context_iteration (NULL, FALSE);
      g_assert_true (self->running);
      g_assert_cmpint (self->capture_action, ==, FPI_DEVICE_ACTION_VERIFY);
      g_assert_true (usb.cancellable == fpi_device_get_cancellable (FP_DEVICE (self)));
      g_assert_false (usb.cancellable == shutdown);
      g_cancellable_cancel (cancel);
      while (!g_cancellable_is_cancelled (usb.cancellable))
        g_main_context_iteration (NULL, FALSE);
      complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "new action cancel"));
      g_assert_true (self->shutdown_started);
      g_assert_false (g_cancellable_is_cancelled (usb.cancellable));
      drain_test_shutdown ();
      await_action_result (&verify);
      g_assert_false (fp_device_verify_finish (FP_DEVICE (self), verify.result, &match, NULL, &error));
      g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
      g_clear_error (&error);
    }
  g_assert_false (self->running);
  g_assert_cmpuint (verify.calls, ==, 1);
  g_assert_cmpint (fp_device_close_sync (FP_DEVICE (self), NULL, &error), ==, !remove_wait);
  if (remove_wait)
    g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_REMOVED);
  else
    g_assert_no_error (error);
  g_clear_object (&verify.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
mock_capture_delayed (FpDevice *dev)
{
  FpiSsm *ssm = new_lifecycle_ssm (FPI_DEVICE_EGIS0575 (dev));

  fpi_ssm_jump_to_state_delayed (ssm, SM_INIT, 500);
}

static void
test_cancel_delayed_lifecycle (void)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GError) error = NULL;
  ActionResult capture = { 0 };

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  klass->capture = mock_capture_delayed;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  fp_device_capture (FP_DEVICE (self), TRUE, cancel, collect_action_result, &capture);
  g_cancellable_cancel (cancel);
  while (!self->cancel_watchdog_armed)
    g_main_context_iteration (NULL, FALSE);
  g_assert_nonnull (self->cancel_watchdog_source);
  g_source_destroy (self->cancel_watchdog_source);
  self->cancel_watchdog_source = NULL;
  cancel_watchdog_cb (FP_DEVICE (self), NULL);
  g_assert_true (self->running);
  g_assert_nonnull (self->capture_ssm);
  /* Let the actual delayed transition fire: the watchdog must not remove it
   * or free its SSM just because there is currently no outstanding URB. */
  while (!usb.pending)
    g_main_context_iteration (NULL, TRUE);
  g_assert_true (self->shutdown_started);
  g_assert_false (g_cancellable_is_cancelled (usb.cancellable));
  drain_test_shutdown ();
  await_action_result (&capture);
  g_assert_null (fp_device_capture_finish (FP_DEVICE (self), capture.result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  g_assert_false (self->running);
  g_assert_null (self->cancel_watchdog_source);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  g_clear_object (&capture.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
mock_capture_pending_ack (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  FpiSsm *ssm = new_lifecycle_ssm (self);
  guint mode = GPOINTER_TO_UINT (g_object_get_data (G_OBJECT (self), "pending-ack-mode"));
  const int states[] = { SM_RESP, SM_CAL_POLL_2_RESP, SM_CAL_ACK, SM_CAL_PHASE_3 };

  self->pkt_array = EGIS0575_POST_CALIBRATION_PACKETS;
  self->pkt_array_len = EGIS0575_POST_CALIBRATION_PACKETS_LENGTH;
  self->calibration = new_calibration ();
  self->last_full_init_time = 17;
  fpi_ssm_jump_to_state (ssm, states[mode]);
}

static void
test_cancel_pending_ack (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GCancellable) cancel = g_cancellable_new ();
  g_autoptr(GCancellable) shutdown = NULL;
  g_autoptr(GError) error = NULL;
  ActionResult capture = { 0 };

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  klass->capture = mock_capture_pending_ack;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_object_set_data (G_OBJECT (self), "pending-ack-mode", GUINT_TO_POINTER (mode & 3));
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  fp_device_capture (FP_DEVICE (self), TRUE, cancel, collect_action_result, &capture);
  while (!usb.pending)
    g_main_context_iteration (NULL, FALSE);
  if (usb.pending->endpoint == EGIS0575_EPOUT)
    complete_test_transfer (NULL);
  g_assert_cmpuint (usb.pending->endpoint, ==, EGIS0575_EPIN);
  g_assert_true (usb.cancellable == self->capture_action_cancellable);
  shutdown = g_object_ref (self->shutdown_cancellable);
  g_assert_true (usb.cancellable != shutdown);
  g_assert_cmpint (self->last_full_init_time, ==, 17);
  g_cancellable_cancel (cancel);
  while (!self->stop)
    g_main_context_iteration (NULL, FALSE);
  g_assert_true (self->transfer_in_flight);
  g_assert_null (capture.result);
  g_assert_cmpuint (usb.releases, ==, 0);
  if (mode & 4)
    complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                                "synthetic cancelled pending ACK"));
  else
    complete_synthetic_ack (RESPONSE_ZERO_HEADER, 0);
  g_assert_true (self->shutdown_started);
  g_assert_true (usb.cancellable == shutdown);
  g_assert_false (g_cancellable_is_cancelled (shutdown));
  g_assert_null (capture.result);
  g_assert_cmpint (self->current_index, ==, 0);
  g_assert_cmpuint (self->cal_poll_iters, ==, 0);
  g_assert_cmpint (self->last_full_init_time, ==, 17);
  drain_test_shutdown ();
  await_action_result (&capture);
  g_assert_null (fp_device_capture_finish (FP_DEVICE (self), capture.result, &error));
  g_assert_error (error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_clear_error (&error);
  g_assert_false (self->running);
  g_assert_false (self->transfer_in_flight);
  g_assert_null (self->capture_ssm);
  g_assert_cmpuint (capture.calls, ==, 1);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  g_assert_cmpuint (usb.releases, ==, 1);
  g_clear_object (&capture.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

/* Sloping stripes with a gap and deterministic synthetic texture. */
static void
profile_test_frames (guint8 *idle, guint8 *raw)
{
  for (int i = 0; i < EGIS0575_IMGSIZE; i++)
    {
      int x = i % 103, y = i / 103;
      int ridge = y * 9 + x + (x - 51) * (x - 51) / 30 +
                  ((x >= 36 && x < 68 && y >= 21 && y < 31) ? 8 : 0);

      idle[i] = 119 + i % 3;
      raw[i] = (ridge % 32 < 16 ? 210 : 40) + idle[i] - 120 +
               (x * 17 + y * 29 + (x * y % 31) * 3) % 61 - 30;
    }
}

static void
mock_profile_action (FpDevice *dev)
{
  FpDeviceEgis0575 *self = FPI_DEVICE_EGIS0575 (dev);
  g_autoptr(FpiSsm) ssm = new_test_ssm (self, SM_RESP);
  gboolean verify = fpi_device_get_current_action (dev) == FPI_DEVICE_ACTION_VERIFY;
  guint8 raw[EGIS0575_IMGSIZE], idle[EGIS0575_IMGSIZE];
  FpiUsbTransfer transfer = { .buffer = idle, .actual_length = sizeof idle, .ssm = ssm };

  if (verify)
    {
      g_autoptr(GVariant) data = NULL;
      FpPrint *print;

      fpi_device_get_verify_data (dev, &print);
      g_object_get (print, "fpi-data", &data, NULL);
      g_assert_true (unpack_engine_frames (data, &self->engine_gallery, &self->engine_gallery_n,
                                           &self->engine_verify_input));
      self->engine_mode = TRUE;
    }
  reset_action_state (self);
  self->calibration = new_calibration ();
  self->cal_state.active.source = EGIS0575_CAL_SOURCE_SENSOR;
  self->cal_state.active.fill_mean_valid = TRUE;
  self->cal_state.active.fill_mean = 120;
  g_assert_true (profile_check_vdm (self));
  calibration_mark_vdm_valid (self);
  self->cal_state.uploaded_data_generation = self->cal_state.active.generation;
  profile_test_frames (idle, raw);
  frame_time = g_get_monotonic_time ();
  self->last_full_init_time = frame_time;
  /* A press between idle reads invalidates the partial mask. */
  save_img (&transfer, dev);
  g_assert_nonnull (self->profile);
  g_assert_false (profile_ready (self));
  transfer.buffer = raw;
  save_img (&transfer, dev);
  g_assert_null (self->profile);
  transfer.buffer = idle;
  for (guint i = 0; i < 3; i++)
    save_img (&transfer, dev);
  g_assert_true (profile_ready (self));
  g_assert_cmpuint (self->profile->bad_count, ==, 0);
  g_assert_true (self->capture_armed);
  for (guint stage = 0; stage < (verify ? 1 : self->engine_enroll_samples); stage++)
    {
      transfer.buffer = raw;
      save_img (&transfer, dev);
      frame_time += 250000;
      save_img (&transfer, dev);
      g_assert_true (self->profile->press.select.has_best);
      g_assert_cmpint (self->profile->press.select.best_index, ==, 1);
      frame_time += 40000;
      if (stage % 2 == 0)
        transfer.buffer = idle; /* short turn: finish the winner on lift */
      for (guint i = 0; i < 10 && self->profile->press.select.has_best; i++)
        {
          save_img (&transfer, dev);
          frame_time += 40000;
        }
      g_assert_false (self->profile->press.select.has_best);
      if (verify)
        break;
      g_assert_cmpuint (self->enroll_stage, ==, stage + 1);
      g_assert_cmpuint (self->engine_enroll_attempts, ==, stage + 1);
      if (!self->stop)
        {
          fpi_ssm_cancel_delayed_state_change (ssm);
          /* Simulated success of the re-arm upload, same VDM generation. */
          g_assert_false (profile_ready (self));
          self->cal_state.uploaded_data_generation = self->cal_state.active.generation;
          if (self->waiting_for_lift)
            {
              guint8 blank[EGIS0575_IMGSIZE] = { 0 };

              transfer.buffer = blank;
              save_img (&transfer, dev);
              g_assert_true (self->waiting_for_lift);
              g_assert_false (self->capture_armed);
              fpi_ssm_cancel_delayed_state_change (ssm);
              transfer.buffer = idle;
              save_img (&transfer, dev);
              fpi_ssm_cancel_delayed_state_change (ssm);
            }
          g_assert_true (self->capture_armed);
        }
    }
  frame_time = 0;
  g_assert_true (self->stop);
}

static void
test_profile_action (gconstpointer data)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(FpPrint) print = NULL, result = NULL;
  g_autoptr(GError) error = NULL;
  EnrollProgressCounts counts = { 0 };
  gboolean matched = FALSE;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = mock_close;
  klass->enroll = mock_profile_action;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  self->engine_enroll_input = GPOINTER_TO_UINT (data);
  self->enroll_select = TRUE; /* v7 owns its own window */
  self->finger_settle_ms = 250;
  self->allow_v7 = TRUE;
  g_assert_true (profile_supported (self));
  self->engine_rescue = TRUE;
  g_assert_false (profile_supported (self));
  self->engine_rescue = FALSE;
  self->agc_enabled = TRUE;
  g_assert_false (profile_supported (self));
  self->agc_enabled = FALSE;
  self->cal_skip = TRUE;
  g_assert_false (profile_supported (self));
  self->cal_skip = FALSE;
  self->engine_quality = EGIS0575_ENGINE_QUALITY_NATIVE;
  g_assert_false (profile_supported (self));
  self->engine_quality = EGIS0575_ENGINE_QUALITY_OFF;
  self->adaptive_settle = TRUE;
  g_assert_false (profile_supported (self));
  self->adaptive_settle = FALSE;
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  print = g_object_ref_sink (fp_print_new (FP_DEVICE (self)));
  result = fp_device_enroll_sync (FP_DEVICE (self), print, NULL, count_enroll_progress, &counts, &error);
  g_assert_no_error (error);
  g_assert_nonnull (result);
  g_assert_cmpuint (counts.accepted, ==, self->engine_enroll_samples);
  g_assert_cmpuint (counts.retries, ==, 0);
  self->engine_enroll_input = EGIS0575_ENGINE_INPUT_RAW;
  self->allow_v7 = FALSE;
  g_assert_false (fp_device_verify_sync (FP_DEVICE (self), result, NULL, NULL, NULL,
                                         &matched, NULL, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED);
  g_assert_null (usb.pending);
  g_clear_error (&error);
  self->allow_v7 = TRUE;
  klass->verify = mock_profile_action;
  g_assert_true (fp_device_verify_sync (FP_DEVICE (self), result, NULL, NULL, NULL,
                                        &matched, NULL, &error));
  g_assert_no_error (error);
  g_assert_true (matched);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_profile_mask (void)
{
  g_autoptr(FpDeviceEgis0575) self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  guint8 idle[EGIS0575_IMGSIZE], zeros[3 * EGIS0575_IMGSIZE] = { 0 };

  for (guint i = 0; i < sizeof idle; i++)
    idle[i] = 120 + i % 3;
  self->calibration = new_calibration ();
  self->background_warmup_remaining = 3;
  calibration_mark_vdm_valid (self);
  self->cal_state.active.source = EGIS0575_CAL_SOURCE_SENSOR;
  g_assert_false (profile_sample_idle (self, idle));
  self->cal_state.active.fill_mean_valid = TRUE;
  g_assert_false (profile_sample_idle (self, idle));
  self->cal_state.uploaded_data_generation = self->cal_state.active.generation;
  self->cal_state.active.source = EGIS0575_CAL_SOURCE_PREVIOUS_SESSION;
  g_assert_true (profile_check_vdm (self));
  g_assert_false (profile_sample_idle (self, idle));
  self->cal_state.active.source = EGIS0575_CAL_SOURCE_SENSOR;
  g_assert_true (profile_sample_idle (self, idle));
  self->background_warmup_remaining--;
  self->cal_state.active.generation++;
  self->cal_state.uploaded_data_generation++;
  g_assert_false (profile_sample_idle (self, idle));
  g_assert_null (self->profile);
  for (int reject = 1; reject >= 0; reject--)
    {
      int index = reject ? EGIS0575_P_BAD_CENTER : 123;

      for (int i = 0; i < 3; i++)
        {
          self->background_warmup_remaining = 3 - i;
          idle[index] = i == 1 ? 220 : 120;
          g_assert_cmpint (profile_sample_idle (self, idle), ==, !(reject && i == 2));
        }
      if (reject)
        g_assert_null (self->profile);
    }
  g_assert_true (profile_ready (self));
  g_assert_cmpmem (self->profile->samples, sizeof self->profile->samples, zeros, sizeof zeros);
  g_assert_cmpuint (self->profile->bad_count, ==, 2);
  g_assert_cmpuint (self->profile->mask[123], ==, 1);
  g_assert_cmpuint (self->profile->mask[124], ==, 1);
  stash_calibration (self);
  g_assert_null (self->profile);
  /* A high-AD80 VDM must not displace last_good via stash_calibration. */
  self->calibration = new_calibration ();
  for (int i = 0; i < EGIS0575_IMGSIZE; i++)
    {
      int x = i % 103, y = i / 103;
      int ridge = y * 9 + x + (x - 51) * (x - 51) / 30;

      self->calibration[i] = (ridge % 32 < 16 ? 210 : 40) + (x * 17 + y * 29 + (x * y % 31) * 3) % 61 - 30;
    }
  self->cal_state.active.source = EGIS0575_CAL_SOURCE_SENSOR;
  self->cal_state.active.fill_mean_valid = TRUE;
  calibration_mark_vdm_valid (self);
  self->cal_state.uploaded_data_generation = self->cal_state.active.generation;
  self->background_warmup_remaining = 3;
  g_assert_false (profile_check_vdm (self));
  g_assert_null (self->calibration);
  stash_calibration (self);
  g_assert_cmpuint (self->last_session_cal[0], ==, 0x55);
}

static void
check_idle_message (const gchar *domain, GLogLevelFlags level, const gchar *message, gpointer data)
{
  guint *counts = data;

  if (g_str_has_prefix (message, "EH575 ACK:"))
    {
      g_assert_true (g_regex_match_simple ("^EH575 ACK: command=(60|61|62|63|73) address=[0-9a-f]{2} "
                                           "response=53494745[0-9a-f]{4}01([0-9a-f]{2}){0,11}$",
                                           message, 0, 0));
      counts[0]++;
    }
  else
    {
      g_assert_cmpstr (message, ==, "EH575 idle-only: frames=3 bad_pixels=0");
      counts[1]++;
    }
}

/* Exercise the real action entry points, all USB state transitions, read
 * and upload generations and shutdown. Only open and USB I/O are mocked. */
static void
drive_profile_usb (FpDeviceEgis0575 *self, guint presses, gboolean interrupted)
{
  guint frames = 0, uploads = 0, reads = 0;
  guint8 idle[EGIS0575_IMGSIZE], raw[EGIS0575_IMGSIZE];
  guint8 command = 0, address = 0;

  profile_test_frames (idle, raw);
  frame_time = g_get_monotonic_time ();
  g_assert_true (self->running);
  while (!self->shutdown_started)
    {
      if (!usb.pending)
        {
          /* Skip the 20ms inter-press timer; leave its target unchanged. */
          g_assert_true (self->running);
          g_assert_cmpint (last_delay_state, ==, SM_POST_RESET);
          g_assert_cmpuint (last_delay_ms, ==, EGIS0575_POST_CAPTURE_POLL_DELAY_MS);
          fpi_ssm_cancel_delayed_state_change (self->capture_ssm);
          fpi_ssm_jump_to_state (self->capture_ssm, last_delay_state);
        }
      g_assert_nonnull (usb.pending);
      g_assert_cmpuint (frames, <=, 3 + 3 * presses);
      g_assert_cmpuint (usb.submissions, <, 6000);
      if (frames < 3)
        g_assert_false (self->capture_armed);
      if (usb.pending->endpoint == EGIS0575_EPOUT)
        {
          if (usb.pending->length == EGIS0575_IMGSIZE)
            {
              g_assert_cmpuint (command, ==, 0x73);
              g_assert_true (usb.pending->buffer == self->calibration);
              uploads++;
            }
          else
            {
              command = usb.pending->buffer[4];
              address = usb.pending->buffer[5];
            }
        }
      else if (command == 0x72 || command == 0x64)
        {
          g_assert_cmpint (usb.pending->length, ==, EGIS0575_IMGSIZE);
          if (command == 0x72)
            {
              reads++;
              memset (usb.pending->buffer, 0, EGIS0575_IMGSIZE);
              usb.pending->buffer[EGIS0575_IMGSIZE - 1] = 1;
            }
          else
            {
              g_assert_cmpuint (uploads, ==, frames < 3 ? 1 : frames / 3);
              g_assert_true (profile_calibration_valid (self));
              g_assert_cmpuint (self->cal_state.active.fill_mean, ==, 120);
              frame_time += 250000;
              if (frames < 3 || frames % 3 == 2)
                memcpy (usb.pending->buffer, idle, sizeof idle);
              else
                memcpy (usb.pending->buffer, raw, sizeof raw);
              if (interrupted && frames == 5)
                {
                  g_assert_true (self->profile->press.select.has_best);
                  memset (usb.pending->buffer, 60, EGIS0575_IMGSIZE);
                  usb.pending->actual_length = EGIS0575_IMGSIZE;
                  g_assert_true (finger_detected (self, usb.pending));
                }
              frames++;
            }
        }
      else
        {
          guint8 status = address == 0x2d ? 5 : address == 0x35 ? 0 : 1;

          fill_synthetic_ack (usb.pending->buffer, usb.pending->length, status);
          usb.pending->buffer[4] = address;
          if (command == 0x62)
            usb.pending->buffer[9] = frames ? 99 : 120;
        }
      complete_test_transfer (NULL);
    }
  drain_test_shutdown ();
  frame_time = 0;
  g_assert_cmpuint (reads, ==, 1);
  g_assert_cmpuint (uploads, ==, MAX (1u, presses));
  g_assert_cmpuint (frames, ==, 3 + 3 * presses);
  g_assert_null (self->profile);
}

static void
test_idle_diagnostic (void)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GError) error = NULL;
  ActionResult capture = { 0 };
  guint counts[2] = { 0 }, handler;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  self->mask_diagnostic = TRUE;
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  handler = g_log_set_handler (G_LOG_DOMAIN, G_LOG_LEVEL_MESSAGE, check_idle_message, counts);
  fp_device_capture (FP_DEVICE (self), TRUE, NULL, collect_action_result, &capture);
  drive_profile_usb (self, 0, FALSE);
  await_action_result (&capture);
  g_log_remove_handler (G_LOG_DOMAIN, handler);
  g_assert_null (fp_device_capture_finish (FP_DEVICE (self), capture.result, &error));
  g_assert_error (error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_GENERAL);
  g_assert_cmpstr (error->message, ==, "EH575 idle-only check complete");
  g_clear_error (&error);
  g_assert_cmpuint (counts[0], ==, 101);
  g_assert_cmpuint (counts[1], ==, 1);
  g_assert_null (self->profile);
  g_assert_false (self->capture_armed);
  g_assert_true (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_clear_object (&capture.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_profile_usb (gconstpointer data)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(FpPrint) print = NULL, enrolled = NULL, restored = NULL;
  g_autofree guint8 *bytes = NULL;
  gsize size = 0;
  ActionResult enroll = { 0 };
  FpDevice *dev;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  dev = FP_DEVICE (self);
  self->allow_v7 = TRUE;
  self->engine_enroll_input = GPOINTER_TO_UINT (data);
  self->engine_enroll_samples = EGIS0575_E_ENROLL_MIN_SAMPLES;
  self->finger_settle_ms = 250;
  g_assert_true (fp_device_open_sync (dev, NULL, &error));
  print = g_object_ref_sink (fp_print_new (dev));
  fp_device_enroll (dev, print, NULL, NULL, NULL, NULL, collect_action_result, &enroll);
  drive_profile_usb (self, self->engine_enroll_samples, FALSE);
  await_action_result (&enroll);
  enrolled = fp_device_enroll_finish (dev, enroll.result, &error);
  g_assert_no_error (error);
  g_assert_true (fp_print_serialize (enrolled, &bytes, &size, &error));
  restored = fp_print_deserialize (bytes, size, &error);
  g_assert_no_error (error);
  g_assert_nonnull (restored);
  g_clear_object (&enroll.result);

  self->engine_enroll_input = EGIS0575_ENGINE_INPUT_CENTERED;
  for (guint i = 0; i < 2; i++)
    {
      ActionResult verify = { 0 };
      gboolean matched = FALSE;
      guint groups;

      match_calls = 0;
      fp_device_verify (dev, restored, NULL, NULL, NULL, NULL, collect_action_result, &verify);
      g_assert_cmpint (self->engine_verify_input, ==, GPOINTER_TO_UINT (data));
      groups = self->engine_gallery_n;
      g_assert_cmpuint (groups, >, 0);
      drive_profile_usb (self, 1, i == 0);
      await_action_result (&verify);
      g_assert_cmpuint (self->engine_gallery_n, ==, 0);
      if (i == 0)
        {
          g_assert_false (fp_device_verify_finish (dev, verify.result, &matched, NULL, &error));
          g_assert_error (error, FP_DEVICE_RETRY, FP_DEVICE_RETRY_GENERAL);
          g_assert_cmpuint (match_calls, ==, 0);
          g_clear_error (&error);
        }
      else
        {
          g_assert_true (fp_device_verify_finish (dev, verify.result, &matched, NULL, &error));
          g_assert_no_error (error);
          g_assert_true (matched);
          g_assert_cmpuint (match_calls, ==, groups);
        }
      g_clear_object (&verify.result);
    }
  g_assert_true (fp_device_close_sync (dev, NULL, &error));
  g_assert_no_error (error);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_suspend_resume_capture (void)
{
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GError) error = NULL;
  ActionResult capture = { 0 }, suspend = { 0 }, next = { 0 };

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  klass->capture = mock_capture_pending_ack;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  fp_device_capture (FP_DEVICE (self), TRUE, NULL, collect_action_result, &capture);
  self->profile = g_new0 (Egis0575Profile, 1);
  self->profile->collected = 2;
  fp_device_suspend (FP_DEVICE (self), NULL, collect_action_result, &suspend);
  while (!self->stop)
    g_main_context_iteration (NULL, TRUE);
  g_assert_true (g_cancellable_is_cancelled (usb.cancellable));
  g_assert_null (suspend.result);
  complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "suspending"));
  g_assert_true (self->shutdown_started);
  g_assert_false (g_cancellable_is_cancelled (usb.cancellable));
  drain_test_shutdown ();
  await_action_result (&suspend);
  g_assert_cmpuint (capture.calls, ==, 1);
  g_assert_null (fp_device_capture_finish (FP_DEVICE (self), capture.result, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_BUSY);
  g_clear_error (&error);
  g_assert_false (fp_device_suspend_finish (FP_DEVICE (self), suspend.result, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_NOT_SUPPORTED);
  g_clear_error (&error);
  g_assert_null (self->profile);
  g_assert_null (usb.pending);
  g_assert_true (fp_device_resume_sync (FP_DEVICE (self), NULL, &error));
  g_assert_no_error (error);
  klass->capture = dev_capture;
  fp_device_capture (FP_DEVICE (self), TRUE, NULL, collect_action_result, &next);
  while (!usb.pending)
    g_main_context_iteration (NULL, TRUE);
  g_assert_cmpint (fpi_ssm_get_cur_state (self->capture_ssm), ==, SM_PRE_CAL_RESET);
  g_assert_cmpuint (self->background_warmup_remaining, ==, 3);
  g_assert_cmpuint (self->cal_state.uploaded_data_generation, ==, 0);
  g_assert_false (self->capture_armed);
  g_assert_null (self->background);
  fpi_device_remove (FP_DEVICE (self));
  complete_test_transfer (g_error_new_literal (G_IO_ERROR, G_IO_ERROR_CANCELLED, "removed"));
  await_action_result (&next);
  g_assert_null (fp_device_capture_finish (FP_DEVICE (self), next.result, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_REMOVED);
  g_clear_error (&error);
  g_assert_false (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_REMOVED);
  g_clear_object (&next.result);
  g_clear_object (&capture.result);
  g_clear_object (&suspend.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

static void
test_removed_lifecycle (gconstpointer data)
{
  guint mode = GPOINTER_TO_UINT (data);
  FpDeviceClass *klass = g_type_class_ref (fpi_device_egis0575_get_type ());
  FpDeviceClass saved = *klass;
  g_autoptr(FpDeviceEgis0575) self = NULL;
  g_autoptr(GError) error = NULL;
  ActionResult capture = { 0 };
  guint submitted;

  reset_test_usb ();
  klass->type = FP_DEVICE_TYPE_VIRTUAL;
  klass->open = mock_open;
  klass->close = dev_close;
  klass->capture = mode == 4 ? mock_capture_shutdown : mode == 5 ? mock_capture_delayed : mock_capture_pending_ack;
  self = g_object_new (fpi_device_egis0575_get_type (), NULL);
  g_object_set_data (G_OBJECT (self), "pending-ack-mode", GUINT_TO_POINTER (mode & 3));
  g_assert_true (fp_device_open_sync (FP_DEVICE (self), NULL, &error));
  fp_device_capture (FP_DEVICE (self), TRUE, NULL, collect_action_result, &capture);
  if (mode == 4)
    {
      g_autoptr(FpImage) image = NULL;

      await_action_result (&capture);
      image = fp_device_capture_finish (FP_DEVICE (self), capture.result, &error);
      g_assert_no_error (error);
      g_assert_nonnull (image);
    }
  submitted = usb.submissions;
  if (mode != 1)
    fpi_device_remove (FP_DEVICE (self));
  if (mode != 5)
    {
      g_assert_true (self->transfer_in_flight);
      if (mode != 1)
        g_assert_true (g_cancellable_is_cancelled (usb.cancellable));
      complete_test_transfer (g_error_new_literal (G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_NO_DEVICE,
                                                   "synthetic disconnect"));
    }
  if (mode != 4)
    {
      await_action_result (&capture);
      g_assert_null (fp_device_capture_finish (FP_DEVICE (self), capture.result, &error));
      g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_REMOVED);
      g_clear_error (&error);
    }
  g_assert_false (self->running);
  g_assert_null (self->capture_ssm);
  g_assert_null (usb.pending);
  g_assert_cmpuint (usb.submissions, ==, submitted);
  g_assert_cmpuint (capture.calls, ==, 1);
  if (mode == 1)
    fpi_device_remove (FP_DEVICE (self));
  g_assert_false (fp_device_close_sync (FP_DEVICE (self), NULL, &error));
  g_assert_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_REMOVED);
  g_clear_object (&capture.result);
  g_clear_object (&self);
  *klass = saved;
  g_type_class_unref (klass);
}

int
main (int argc, char **argv)
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/egis0575/protocol/linux-short-acks", test_linux_short_acks);
  g_test_add_func ("/egis0575/enroll/diversity-budget", test_enroll_diversity);
  g_test_add_func ("/egis0575/profile/idle-diagnostic", test_idle_diagnostic);
  g_test_add_data_func ("/egis0575/profile/usb-local", GUINT_TO_POINTER (EGIS0575_ENGINE_INPUT_PROFILE_LOCAL), test_profile_usb);
  g_test_add_data_func ("/egis0575/profile/usb-sensor", GUINT_TO_POINTER (EGIS0575_ENGINE_INPUT_PROFILE_SENSOR), test_profile_usb);
  g_test_add_func ("/egis0575/lifecycle/suspend-resume-capture", test_suspend_resume_capture);
  g_test_add_data_func ("/egis0575/disconnect/waiting-action", GINT_TO_POINTER (2), test_old_loop_new_action);
  g_test_add_func ("/egis0575/profile/idle-mask", test_profile_mask);
  g_test_add_data_func ("/egis0575/profile/local", GUINT_TO_POINTER (EGIS0575_ENGINE_INPUT_PROFILE_LOCAL), test_profile_action);
  g_test_add_data_func ("/egis0575/profile/sensor", GUINT_TO_POINTER (EGIS0575_ENGINE_INPUT_PROFILE_SENSOR), test_profile_action);
  for (guint i = 0; i < 6; i++)
    {
      g_autofree char *name = g_strdup_printf ("/egis0575/disconnect/phase-%u", i);

      g_test_add_data_func (name, GUINT_TO_POINTER (i), test_removed_lifecycle);
    }
  const char *ack_commands[] = { "60", "61", "62-67-03", "63-9", "63-13", "63-18", "73" };
  const char *response_shapes[] = { "success", "bad-magic", "bad-status", "short", "null", "zero-header", "long" };
  for (guint command = 0; command < G_N_ELEMENTS (ack_test_packets); command++)
    for (guint shape = 0; shape < RESPONSE_SHAPES; shape++)
      {
        g_autofree gchar *path = g_strdup_printf ("/egis0575/protocol/ack-%s-%s",
                                                 ack_commands[command], response_shapes[shape]);
        g_test_add_data_func (path, GUINT_TO_POINTER (command * RESPONSE_SHAPES + shape), test_capture_ack);
      }
  for (guint shape = 0; shape < RESPONSE_SHAPES; shape++)
    {
      g_autofree gchar *packet = g_strdup_printf ("/egis0575/calibration/packet-ack-%s", response_shapes[shape]);
      g_autofree gchar *upload = g_strdup_printf ("/egis0575/calibration/upload-ack-%s", response_shapes[shape]);

      g_test_add_data_func (packet, GUINT_TO_POINTER (shape), test_cal_packet_ack);
      g_test_add_data_func (upload, GUINT_TO_POINTER (shape), test_cal_upload_ack);
      for (guint write_ack = 0; write_ack < 2; write_ack++)
        {
          g_autofree gchar *path = g_strdup_printf ("/egis0575/agc/%s-ack-%s",
                                                   write_ack ? "write" : "row", response_shapes[shape]);
          g_test_add_data_func (path, GUINT_TO_POINTER (write_ack * RESPONSE_SHAPES + shape), test_agc_ack_validation);
        }
    }
  for (guint shape = 0; shape <= RESPONSE_BAD_STATUS; shape++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/protocol/pre-init-required-%s", response_shapes[shape]);
      g_test_add_data_func (path, GUINT_TO_POINTER (shape), test_pre_init_required_ack);
    }
  const char *non_acks[] = { "raw-64", "raw-72", "revision-97", "unknown-71" };
  const char *lengths[] = { "exact", "short", "long" };
  for (guint kind = 0; kind < G_N_ELEMENTS (non_acks); kind++)
    for (guint shape = 0; shape < G_N_ELEMENTS (lengths); shape++)
      {
        g_autofree gchar *path = g_strdup_printf ("/egis0575/protocol/%s-%s", non_acks[kind], lengths[shape]);
        g_test_add_data_func (path, GUINT_TO_POINTER (kind * 3 + shape), test_non_ack_response);
      }
  const char *polls[] = { "pre-reset", "phase-2", "phase-4", "reset" };
  for (guint phase = 0; phase < G_N_ELEMENTS (polls); phase++)
    for (guint ready = 0; ready < 2; ready++)
      for (guint shape = 0; shape < RESPONSE_SHAPES; shape++)
        {
          if (shape != RESPONSE_SUCCESS && (phase != 1 || !ready))
            continue;
          g_autofree gchar *path = g_strdup_printf ("/egis0575/calibration/poll-%s-%s-%s",
                                                   polls[phase], ready ? "ready" : "wait", response_shapes[shape]);
          g_test_add_data_func (path, GUINT_TO_POINTER ((phase * 2 + ready) * RESPONSE_SHAPES + shape), test_cal_poll_ack);
        }
  for (guint mode = 0; mode < 4; mode++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/protocol/stop-%s-%s",
                                               mode & 1 ? "poll" : "capture", mode & 2 ? "cancelled" : "null");
      g_test_add_data_func (path, GUINT_TO_POINTER (mode), test_ack_stop_priority);
    }
  g_test_add_func ("/egis0575/protocol/raw-frame-response", test_raw_frame_response);
  const char *stopped_frames[] = { "complete", "short", "null", "cancelled" };
  for (guint mode = 0; mode < G_N_ELEMENTS (stopped_frames); mode++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/protocol/stop-raw-frame-%s", stopped_frames[mode]);
      g_test_add_data_func (path, GUINT_TO_POINTER (mode), test_raw_frame_stop_response);
    }
  for (guint mode = 0; mode < 4; mode++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/agc/stop-%s-%s",
                                               mode & 1 ? "write" : "row", mode & 2 ? "cancelled" : "null");
      g_test_add_data_func (path, GUINT_TO_POINTER (mode), test_agc_stop_priority);
    }
  g_test_add_data_func ("/egis0575/calibration/packet-stop-zero-header", GUINT_TO_POINTER (FALSE), test_cal_packet_stop_priority);
  g_test_add_data_func ("/egis0575/calibration/packet-stop-cancelled", GUINT_TO_POINTER (TRUE), test_cal_packet_stop_priority);
  const char *pending_acks[] = { "capture", "poll", "upload", "cal-packet" };
  for (guint mode = 0; mode < 8; mode++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/lifecycle/cancel-pending-%s-%s",
                                               pending_acks[mode & 3], mode & 4 ? "cancelled" : "bad-ack");
      g_test_add_data_func (path, GUINT_TO_POINTER (mode), test_cancel_pending_ack);
    }
  g_test_add_func ("/egis0575/capture/positive", test_positive_signal);
  g_test_add_func ("/egis0575/capture/negative", test_negative_signal);
  g_test_add_func ("/egis0575/capture/idle", test_idle_signal);
  g_test_add_func ("/egis0575/capture/no-background", test_no_background);
  g_test_add_func ("/egis0575/capture/empty", test_empty_signal);
  g_test_add_func ("/egis0575/capture/padding", test_snapshot_padding);
  g_test_add_func ("/egis0575/capture/signed", test_snapshot_signed);
  g_test_add_func ("/egis0575/capture/median-windows", test_median_windows);
  g_test_add_func ("/egis0575/capture/stage2-pixels", test_stage2_pixels);
  if (g_test_perf ())
    g_test_add_func ("/egis0575/perf/stage2-pixels", benchmark_stage2_pixels);
  g_test_add_func ("/egis0575/calibration/new-action", test_new_action_rereads_calibration);
  g_test_add_func ("/egis0575/calibration/cached-full-chain", test_cached_calibration_full_chain);
  g_test_add_func ("/egis0575/calibration/cancel-broken", test_cancel_broken_calibration);
  g_test_add_func ("/egis0575/capture/mixed", test_mixed_signal);
  g_test_add_data_func ("/egis0575/capture/engine-input-raw", GUINT_TO_POINTER (EGIS0575_ENGINE_INPUT_RAW), test_engine_input_background);
  g_test_add_data_func ("/egis0575/capture/engine-input-centered", GUINT_TO_POINTER (EGIS0575_ENGINE_INPUT_CENTERED), test_engine_input_background);
  g_test_add_func ("/egis0575/capture/saturation-invalid", test_snapshot_saturation);
  g_test_add_func ("/egis0575/capture/broken-not-present", test_broken_frames_not_present);
  g_test_add_func ("/egis0575/calibration/partial-not-cached", test_partial_calibration_not_cached);
  g_test_add_data_func ("/egis0575/calibration/short-read-error", GINT_TO_POINTER (0), test_short_calibration_not_cached);
  g_test_add_data_func ("/egis0575/calibration/zero-read", GINT_TO_POINTER (1), test_short_calibration_not_cached);
  g_test_add_data_func ("/egis0575/calibration/short-read-no-error", GINT_TO_POINTER (2), test_short_calibration_not_cached);
  g_test_add_func ("/egis0575/calibration/complete-read", test_complete_calibration_read);
  g_test_add_func ("/egis0575/calibration/metadata-read-generations", test_calibration_read_metadata);
  g_test_add_data_func ("/egis0575/calibration/metadata-short-keeps-fallback", GUINT_TO_POINTER (FALSE), test_calibration_failed_read_metadata);
  g_test_add_data_func ("/egis0575/calibration/metadata-null-keeps-fallback", GUINT_TO_POINTER (TRUE), test_calibration_failed_read_metadata);
  g_test_add_func ("/egis0575/calibration/metadata-reclaim-upload-generations", test_calibration_reclaim_metadata);
  const char *stopped_reads[] = { "complete", "short", "cancelled", "null" };
  for (guint mode = 0; mode < G_N_ELEMENTS (stopped_reads); mode++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/calibration/metadata-stop-read-%s", stopped_reads[mode]);
      g_test_add_data_func (path, GUINT_TO_POINTER (mode), test_calibration_stopped_read_metadata);
    }
  for (guint mode = 0; mode < 4; mode++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/calibration/metadata-%s-%s",
                                               mode & 1 ? "template" : "previous", mode & 2 ? "erase" : "confirm");
      g_test_add_data_func (path, GUINT_TO_POINTER (mode), test_calibration_adoption_metadata);
    }
  g_test_add_data_func ("/egis0575/calibration/adopt-previous", GINT_TO_POINTER (FALSE), test_adopt_calibration);
  g_test_add_data_func ("/egis0575/calibration/prefer-template", GINT_TO_POINTER (TRUE), test_adopt_calibration);
  g_test_add_func ("/egis0575/calibration/pre-reset-poll-cancel", test_pre_cal_poll);
  g_test_add_data_func ("/egis0575/calibration/reject-zero", GINT_TO_POINTER (0), test_failed_adoption);
  g_test_add_data_func ("/egis0575/calibration/reject-ff", GINT_TO_POINTER (255), test_failed_adoption);
  g_test_add_func ("/egis0575/calibration/dispose", test_dispose_calibration);
  g_test_add_func ("/egis0575/security/defaults-off", test_experimental_defaults_off);
  g_test_add_func ("/egis0575/security/warmup-structure", test_warmup_rejects_structure);
  g_test_add_data_func ("/egis0575/security/template-v1", GINT_TO_POINTER (1), test_template_legacy_rejected);
  g_test_add_data_func ("/egis0575/security/template-v2", GINT_TO_POINTER (2), test_template_legacy_rejected);
  g_test_add_data_func ("/egis0575/security/template-low-features", GINT_TO_POINTER (0), test_template_invalid_frames);
  g_test_add_data_func ("/egis0575/security/template-duplicate", GINT_TO_POINTER (1), test_template_invalid_frames);
  g_test_add_func ("/egis0575/security/feedback-own-match", test_feedback_requires_own_strict_match);
  g_test_add_func ("/egis0575/security/feedback-exact-duplicate", test_feedback_exact_duplicate);
  g_test_add_data_func ("/egis0575/security/template-coordinates", GINT_TO_POINTER (2), test_template_invalid_frames);
  g_test_add_data_func ("/egis0575/security/template-duplicate-coordinates", GINT_TO_POINTER (3), test_template_invalid_frames);
  g_test_add_data_func ("/egis0575/security/template-orientation", GINT_TO_POINTER (4), test_template_invalid_frames);
  g_test_add_func ("/egis0575/security/template-v3-roundtrip", test_template_roundtrip);
  g_test_add_func ("/egis0575/security/template-v5-payload", test_engine_payload_validation);
  g_test_add_func ("/egis0575/security/background-refresh", test_background_refresh_guards);
  g_test_add_func ("/egis0575/security/background-averaging", test_background_averaging_and_recovery);
  g_test_add_func ("/egis0575/security/warmup-consecutive-idle", test_warmup_requires_consecutive_idle);
  g_test_add_func ("/egis0575/security/warmup-timeout", test_warmup_timeout);
  g_test_add_data_func ("/egis0575/capture/ready-after-recovery", GINT_TO_POINTER (FALSE), test_ready_after_recovery);
  g_test_add_data_func ("/egis0575/capture/ready-after-recovery-skip-cal", GINT_TO_POINTER (TRUE), test_ready_after_recovery);
  g_test_add_func ("/egis0575/security/enroll-frame-guards", test_enroll_frame_guards);
  g_test_add_func ("/egis0575/engine/template-input", test_engine_template_input);
  g_test_add_func ("/egis0575/engine/quality-paths", test_quality_and_engine_paths);
  g_test_add_func ("/egis0575/engine/verdict-boundaries", test_engine_verdict_boundaries);
  g_test_add_func ("/egis0575/engine/state-reset", test_engine_state_reset);
  g_test_add_data_func ("/egis0575/enroll/stage-count", NULL, test_engine_sample_targets);
  g_test_add_func ("/egis0575/enroll/candidate-names", test_enroll_candidate_names);
  g_test_add_func ("/egis0575/enroll/stage2-observation", test_enroll_stage2_observation);
  g_test_add_func ("/egis0575/enroll/engine-invalid-gallery", test_engine_enroll_invalid_gallery);
  g_test_add_func ("/egis0575/enroll/engine-overlap", test_engine_enroll_overlap);
  g_test_add_func ("/egis0575/enroll/engine-threshold", test_engine_enroll_threshold);
  g_test_add_func ("/egis0575/enroll/engine-results", test_engine_enroll_results);
  g_test_add_func ("/egis0575/enroll/engine-group-bounds", test_engine_enroll_group_bounds);
  g_test_add_func ("/egis0575/profile/template-v7", test_profile_template);
  g_test_add_func ("/egis0575/enroll/observation-payloads", test_enroll_observation_payloads);
  g_test_add_data_func ("/egis0575/enroll/v3-mixed-reject-cap", GUINT_TO_POINTER (0), test_enroll_candidate_sequence);
  g_test_add_data_func ("/egis0575/enroll/v5-mixed-reject-cap", GUINT_TO_POINTER (1), test_enroll_candidate_sequence);
  g_test_add_data_func ("/egis0575/enroll/v3-accept-resets-budget", GUINT_TO_POINTER (2), test_enroll_candidate_sequence);
  g_test_add_data_func ("/egis0575/enroll/v5-accept-resets-budget", GUINT_TO_POINTER (3), test_enroll_candidate_sequence);
  g_test_add_data_func ("/egis0575/selection/default", GUINT_TO_POINTER (SELECT_DEFAULT), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/complete", GUINT_TO_POINTER (SELECT_COMPLETE), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/spread", GUINT_TO_POINTER (SELECT_SPREAD), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/clipping", GUINT_TO_POINTER (SELECT_CLIPPING), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/tie", GUINT_TO_POINTER (SELECT_TIE), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/lift", GUINT_TO_POINTER (SELECT_LIFT), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/turn-timeout", GUINT_TO_POINTER (SELECT_TIMEOUT), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/deadline", GUINT_TO_POINTER (SELECT_DEADLINE), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/bad-frames", GUINT_TO_POINTER (SELECT_BAD_FRAMES), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/recover", GUINT_TO_POINTER (SELECT_RECOVER), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/empty", GUINT_TO_POINTER (SELECT_EMPTY), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/usb-timeout", GUINT_TO_POINTER (SELECT_USB_TIMEOUT), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/claim-limit", GUINT_TO_POINTER (SELECT_CLAIM_LIMIT), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/cancel", GUINT_TO_POINTER (SELECT_CANCEL), test_enroll_selection);
  g_test_add_data_func ("/egis0575/selection/blank", GUINT_TO_POINTER (SELECT_BLANK), test_enroll_selection);
  g_test_add_data_func ("/egis0575/security/enroll-retry-cap", GUINT_TO_POINTER (0), test_mocked_actions);
  g_test_add_data_func ("/egis0575/security/enroll-experimental-width", GUINT_TO_POINTER (1), test_mocked_actions);
  g_test_add_data_func ("/egis0575/security/verify-experimental-width", GUINT_TO_POINTER (2), test_mocked_actions);
  g_test_add_data_func ("/egis0575/security/verify-old-template-error", GUINT_TO_POINTER (3), test_mocked_actions);
  const char *bounds[] = { "x", "y", "angle-360", "angle-511", "subtype", "count", "truncated", "empty", "channels", "canonical" };
  for (guint i = 0; i < G_N_ELEMENTS (bounds); i++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/security/v5-%s", bounds[i]);
      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_engine_payload_bounds);
    }
  for (guint i = 0; i < 8; i++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/capture/idle-claim-budget-%u", i);
      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_idle_claim_budget);
    }
  g_test_add_func ("/egis0575/capture/timeout-recovery-budget", test_timeout_budget);
  g_test_add_func ("/egis0575/capture/claim-budget-lifetime", test_claim_budget_lifetime);
  for (guint i = 0; i < 4; i++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/capture/start-claim-budget-%u", i);
      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_capture_start_claim_budget);
    }
  g_test_add_func ("/egis0575/agc/coherent-snapshot-reset", test_agc_snapshot);
  g_test_add_data_func ("/egis0575/agc/raise-walk", GUINT_TO_POINTER (AGC_RAISE), test_agc_walk);
  g_test_add_data_func ("/egis0575/agc/lower-walk", GUINT_TO_POINTER (AGC_LOWER), test_agc_walk);
  g_test_add_data_func ("/egis0575/agc/row-walk", GUINT_TO_POINTER (AGC_DECR_ROW), test_agc_walk);
  g_test_add_data_func ("/egis0575/verify/v5-match-once-miss", GUINT_TO_POINTER (VERIFY_MISS), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/v5-match-once-hit", GUINT_TO_POINTER (VERIFY_HIT), test_engine_match_once);
  g_test_add_func ("/egis0575/verify/adaptive-reset", test_settle_reset);
  g_test_add_data_func ("/egis0575/verify/adaptive-hit", GUINT_TO_POINTER (VERIFY_ADAPTIVE | VERIFY_HIT), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/adaptive-miss", GUINT_TO_POINTER (VERIFY_ADAPTIVE | VERIFY_MISS), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/adaptive-reject", GUINT_TO_POINTER (VERIFY_ADAPTIVE | VERIFY_EARLY_REJECT | VERIFY_HIT), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/adaptive-motion", GUINT_TO_POINTER (VERIFY_ADAPTIVE | VERIFY_MOVING | VERIFY_HIT), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/adaptive-reject-lift", GUINT_TO_POINTER (VERIFY_ADAPTIVE | VERIFY_EARLY_REJECT | VERIFY_LIFT), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/adaptive-miss-lift", GUINT_TO_POINTER (VERIFY_ADAPTIVE | VERIFY_MISS_LIFT), test_engine_match_once);
  g_test_add_data_func ("/egis0575/verify/v5-low-votes-no-match", GUINT_TO_POINTER (VERIFY_MISS), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-timeout-no-match", GUINT_TO_POINTER (VERIFY_MISS_TIMEOUT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-match", GUINT_TO_POINTER (VERIFY_HIT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-empty-lift-retry", GUINT_TO_POINTER (VERIFY_LIFT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-empty-timeout-retry", GUINT_TO_POINTER (VERIFY_TIMEOUT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-quick-lift", GUINT_TO_POINTER (VERIFY_QUICK_LIFT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-zero-frame", GUINT_TO_POINTER (VERIFY_ZERO_FRAME), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v5-idle-pending", GUINT_TO_POINTER (VERIFY_IDLE), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v3-empty-lift-retry", GUINT_TO_POINTER (VERIFY_LEGACY | VERIFY_LIFT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v3-empty-timeout-retry", GUINT_TO_POINTER (VERIFY_LEGACY | VERIFY_TIMEOUT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v3-quick-lift", GUINT_TO_POINTER (VERIFY_LEGACY | VERIFY_QUICK_LIFT), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v3-zero-frame", GUINT_TO_POINTER (VERIFY_LEGACY | VERIFY_ZERO_FRAME), test_verify_turn);
  g_test_add_data_func ("/egis0575/verify/v3-idle-pending", GUINT_TO_POINTER (VERIFY_LEGACY | VERIFY_IDLE), test_verify_turn);
  g_test_add_data_func ("/egis0575/lifecycle/close-drains-once", GINT_TO_POINTER (FALSE), test_close_lifecycle);
  g_test_add_data_func ("/egis0575/lifecycle/close-deadline-cancels-drains", GINT_TO_POINTER (TRUE), test_close_lifecycle);
  g_test_add_data_func ("/egis0575/lifecycle/close-bad-ack-best-effort", GUINT_TO_POINTER (2), test_close_lifecycle);
  g_test_add_func ("/egis0575/lifecycle/close-calibration-metadata", test_close_calibration_metadata);
  g_test_add_func ("/egis0575/calibration/phase3-fill-mean-lifecycle", test_cal_phase3_fill_mean_lifecycle);
  g_test_add_data_func ("/egis0575/lifecycle/old-loop-new-action", GINT_TO_POINTER (FALSE), test_old_loop_new_action);
  g_test_add_data_func ("/egis0575/lifecycle/cancel-waiting-action", GINT_TO_POINTER (TRUE), test_old_loop_new_action);
  g_test_add_func ("/egis0575/lifecycle/cancel-with-delayed-state", test_cancel_delayed_lifecycle);
  for (guint target = EGIS0575_E_ENROLL_MIN_SAMPLES;
       target <= EGIS0575_E_ENROLL_MAX_SAMPLES;
       target += target == EGIS0575_E_ENROLL_MIN_SAMPLES ? 2 : EGIS0575_E_ENROLL_MAX_SAMPLES - 10)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/engine/sample-target-%u", target);
      g_test_add_data_func (path, GUINT_TO_POINTER (target), test_engine_sample_targets);
    }
  const char *engine_values[] = { "unset", "empty", "legacy", "v5", "true", "false", "whitespace" };
  for (guint i = 0; i < G_N_ELEMENTS (engine_values); i++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/engine/enroll-selection-%s", engine_values[i]);
      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_engine_enroll_selection);
    }
  for (guint i = 0; i < 5; i++)
    {
      g_autofree gchar *path = g_strdup_printf ("/egis0575/engine/optin-flags-%u", i);
      g_test_add_data_func (path, GUINT_TO_POINTER (i), test_engine_optin_flags);
    }
  g_test_add_func ("/egis0575/engine/quality-optin-routing", test_engine_quality_routing);
  g_test_add_func ("/egis0575/engine/stage2-input", test_engine_stage2_input);
  g_test_add_func ("/egis0575/engine/rescue-optin-routing", test_engine_rescue_routing);
  return g_test_run ();
}
