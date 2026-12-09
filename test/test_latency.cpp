#include "cubeb/cubeb.h"
#include "gtest/gtest.h"
#include <atomic>
#include <functional>
#include <memory>
#include <stdlib.h>
#include <string.h>
#include <string>
// #define ENABLE_NORMAL_LOG
// #define ENABLE_VERBOSE_LOG
#include "common.h"
#ifdef _WIN32
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#endif

TEST(cubeb, latency)
{
  cubeb * ctx = NULL;
  int r;
  uint32_t max_channels;
  uint32_t preferred_rate;
  uint32_t latency_frames;

  r = common_init(&ctx, "Cubeb audio test");
  ASSERT_EQ(r, CUBEB_OK);

  std::unique_ptr<cubeb, decltype(&cubeb_destroy)> cleanup_cubeb_at_exit(
      ctx, cubeb_destroy);

  r = cubeb_get_max_channel_count(ctx, &max_channels);
  ASSERT_TRUE(r == CUBEB_OK || r == CUBEB_ERROR_NOT_SUPPORTED);
  if (r == CUBEB_OK) {
    ASSERT_GT(max_channels, 0u);
  }

  r = cubeb_get_preferred_sample_rate(ctx, &preferred_rate);
  ASSERT_TRUE(r == CUBEB_OK || r == CUBEB_ERROR_NOT_SUPPORTED);
  if (r == CUBEB_OK) {
    ASSERT_GT(preferred_rate, 0u);
  }

  cubeb_stream_params params = {
      CUBEB_SAMPLE_FLOAT32NE, preferred_rate,
      max_channels,           CUBEB_LAYOUT_UNDEFINED,
      CUBEB_STREAM_PREF_NONE, CUBEB_INPUT_PROCESSING_PARAM_NONE};
  r = cubeb_get_min_latency(ctx, &params, &latency_frames);
  ASSERT_TRUE(r == CUBEB_OK || r == CUBEB_ERROR_NOT_SUPPORTED);
  if (r == CUBEB_OK) {
    ASSERT_GT(latency_frames, 0u);
  }
}

static long
data_cb_silence(cubeb_stream * /*stream*/, void * user,
                const void * /*inputbuffer*/, void * outputbuffer, long nframes)
{
  std::atomic<long> * frames = static_cast<std::atomic<long> *>(user);
  memset(outputbuffer, 0, nframes * sizeof(float));
  *frames += nframes;
  return nframes;
}

static void
state_cb_noop(cubeb_stream * /*stream*/, void * /*user*/, cubeb_state /*state*/)
{
}

#ifdef __IAudioClient3_INTERFACE_DEFINED__
static Microsoft::WRL::ComPtr<IAudioClient3>
lock_engine_period(cubeb_devid device_id)
{
  using Microsoft::WRL::ComPtr;
  auto id = static_cast<const char *>(device_id);
  int id_length = MultiByteToWideChar(CP_UTF8, 0, id, -1, nullptr, 0);
  if (!id_length) {
    return {};
  }
  std::wstring wide_id(id_length, L'\0');
  if (!MultiByteToWideChar(CP_UTF8, 0, id, -1, &wide_id[0], id_length)) {
    return {};
  }

  ComPtr<IMMDeviceEnumerator> enumerator;
  ComPtr<IMMDevice> endpoint;
  ComPtr<IAudioClient3> client;
  WAVEFORMATEX * format = nullptr;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr,
                              CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(enumerator.GetAddressOf()))) ||
      FAILED(enumerator->GetDevice(wide_id.c_str(), endpoint.GetAddressOf())) ||
      FAILED(endpoint->Activate(
          __uuidof(IAudioClient3), CLSCTX_INPROC_SERVER, nullptr,
          reinterpret_cast<void **>(client.GetAddressOf()))) ||
      FAILED(client->GetMixFormat(&format))) {
    return {};
  }
  std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> mix(format,
                                                              CoTaskMemFree);
  UINT32 default_period, fundamental_period, min_period, max_period;
  if (FAILED(client->GetSharedModeEnginePeriod(mix.get(), &default_period,
                                               &fundamental_period, &min_period,
                                               &max_period)) ||
      min_period >= default_period ||
      FAILED(client->InitializeSharedAudioStream(
          0, min_period + fundamental_period, mix.get(), nullptr)) ||
      FAILED(client->Start())) {
    return {};
  }
  return client;
}
#endif

static void
test_wasapi_output_streams(cubeb_stream_prefs prefs, bool lock_period = false)
{
  cubeb * ctx = NULL;
  int r = common_init(&ctx, "Cubeb latency_lo test");
  ASSERT_EQ(r, CUBEB_OK);

  std::unique_ptr<cubeb, decltype(&cubeb_destroy)> cleanup_cubeb_at_exit(
      ctx, cubeb_destroy);

  // IAudioClient3 is specific to the WASAPI backend.
  if (strcmp(cubeb_get_backend_id(ctx), "wasapi") != 0) {
    return;
  }

  cubeb_device_collection collection;
  r = cubeb_enumerate_devices(ctx, CUBEB_DEVICE_TYPE_OUTPUT, &collection);
  ASSERT_EQ(r, CUBEB_OK);
  std::unique_ptr<cubeb_device_collection,
                  std::function<void(cubeb_device_collection *)>>
      cleanup_collection_at_exit(&collection,
                                 [ctx](cubeb_device_collection * c) {
                                   cubeb_device_collection_destroy(ctx, c);
                                 });

  for (size_t i = 0; i < collection.count; i++) {
    const cubeb_device_info & device = collection.device[i];
    if (device.state != CUBEB_DEVICE_STATE_ENABLED) {
      continue;
    }
#ifdef __IAudioClient3_INTERFACE_DEFINED__
    Microsoft::WRL::ComPtr<IAudioClient3> locking_client;
    if (lock_period) {
      locking_client = lock_engine_period(device.devid);
      if (!locking_client) {
        continue;
      }
    }
#endif
    SCOPED_TRACE(device.friendly_name);
    fprintf(stderr, "%s: rate=%u latency_lo=%u latency_hi=%u\n",
            device.friendly_name, device.default_rate, device.latency_lo,
            device.latency_hi);
    // The opt-in must work with a default-period request. A minimum-period
    // request without the opt-in must use legacy initialization.
    uint32_t latency_frames = prefs == CUBEB_STREAM_PREF_LOW_LATENCY
                                  ? device.latency_hi
                                  : device.latency_lo;
    ASSERT_GT(latency_frames, 0u);

    cubeb_stream_params params = {CUBEB_SAMPLE_FLOAT32NE,
                                  device.default_rate,
                                  1,
                                  CUBEB_LAYOUT_MONO,
                                  prefs,
                                  CUBEB_INPUT_PROCESSING_PARAM_NONE};
    std::atomic<long> frames{0};
    cubeb_stream * stream = nullptr;
    r = cubeb_stream_init(ctx, &stream, "Cubeb latency", NULL, NULL,
                          device.devid, &params, latency_frames,
                          data_cb_silence, state_cb_noop, &frames);
    ASSERT_EQ(r, CUBEB_OK);
    std::unique_ptr<cubeb_stream, decltype(&cubeb_stream_destroy)>
        cleanup_stream_at_exit(stream, cubeb_stream_destroy);

    ASSERT_EQ(cubeb_stream_start(stream), CUBEB_OK);
    delay(500);
    ASSERT_EQ(cubeb_stream_stop(stream), CUBEB_OK);

    uint32_t latency = 0;
    if (cubeb_stream_get_latency(stream, &latency) == CUBEB_OK) {
      fprintf(stderr, "  stream latency: %u frames\n", latency);
    }
    ASSERT_GT(frames.load(), 0);
    if (lock_period) {
      return;
    }
  }
  if (lock_period) {
    GTEST_SKIP() << "Requires an output device with a lockable engine period";
  }
}

TEST(cubeb, latency_without_opt_in)
{
  test_wasapi_output_streams(CUBEB_STREAM_PREF_NONE);
}

TEST(cubeb, latency_with_opt_in)
{
  test_wasapi_output_streams(CUBEB_STREAM_PREF_LOW_LATENCY);
}

#ifdef __IAudioClient3_INTERFACE_DEFINED__
TEST(cubeb, latency_with_locked_period)
{
  test_wasapi_output_streams(CUBEB_STREAM_PREF_LOW_LATENCY, true);
}
#endif
