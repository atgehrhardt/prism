/**
 * @file tests/unit/test_video.cpp
 * @brief Test src/video.*.
 */
// test includes
#include "../tests_common.h"

// standard includes
#include <algorithm>
#include <array>
#include <tuple>
#include <utility>

// lib includes
#include <ffnvcodec/nvEncodeAPI.h>

extern "C" {
#include <libavutil/opt.h>
}

// local includes
#include <src/config.h>
#include <src/video.h>

using namespace std::literals;

struct EncoderTest: PlatformTestSuite, testing::WithParamInterface<video::encoder_t *> {
  void SetUp() override {
    BaseTest::SetUp();
    auto &encoder = *GetParam();
    if (!video::validate_encoder(encoder, false)) {
      // Encoder failed validation,
      // if it's software - fail, otherwise skip
      if (encoder.name == "software") {
        FAIL() << "Software encoder not available";
      } else {
        GTEST_SKIP() << "Encoder not available";
      }
    }
  }
};

INSTANTIATE_TEST_SUITE_P(
  EncoderVariants,
  EncoderTest,
  testing::Values(
    &video::nvenc,
    &video::vaapi,
    &video::software
  ),
  [](const auto &info) {
    return std::string(info.param->name);
  }
);

TEST_P(EncoderTest, ValidateEncoder) {
  // todo:: test something besides fixture setup
}

/**
 * @brief Check the numeric SDK options Prism sends to FFmpeg without opening a GPU session.
 */
TEST(NvencOptions, MatchLinkedFFmpeg) {
  for (const auto *codec : {&video::nvenc.h264, &video::nvenc.hevc, &video::nvenc.av1}) {
    SCOPED_TRACE(codec->name);
    const auto *encoder = avcodec_find_encoder_by_name(codec->name.c_str());
    if (!encoder) {
      continue;  // Custom FFmpeg builds can omit NVENC codecs.
    }

    video::avcodec_ctx_t context {avcodec_alloc_context3(encoder)};
    ASSERT_NE(context, nullptr);
    ASSERT_NE(context->priv_data, nullptr);
    auto check_option = [&](const char *unit, const char *name, int expected) {
      const auto *option = av_opt_find(context->priv_data, name, unit, 0, 0);
      ASSERT_NE(option, nullptr) << name;
      EXPECT_EQ(option->default_val.i64, expected) << name;
    };
    check_option("tune", "ull", NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY);
    check_option("rc", "cbr", NV_ENC_PARAMS_RC_CBR);
    check_option("multipass", "disabled", NV_ENC_MULTI_PASS_DISABLED);
    check_option("multipass", "qres", NV_ENC_TWO_PASS_QUARTER_RESOLUTION);
    check_option("multipass", "fullres", NV_ENC_TWO_PASS_FULL_RESOLUTION);
    if (codec == &video::nvenc.h264) {
      check_option("coder", "cabac", NV_ENC_H264_ENTROPY_CODING_MODE_CABAC);
      check_option("coder", "cavlc", NV_ENC_H264_ENTROPY_CODING_MODE_CAVLC);
    }
  }
}

/** @brief Preserve the default and the full range of NVENC quality selections. */
TEST(NvencPreset, SelectsNamedQualityLevels) {
  EXPECT_EQ(config::nv::ffmpeg_preset_from_quality(nvenc::nvenc_config {}.quality_preset), "p1");
  const std::array presets {"p1", "p2", "p3", "p4", "p5", "p6", "p7"};
  for (int quality = 1; quality <= 7; ++quality) {
    EXPECT_EQ(config::nv::ffmpeg_preset_from_quality(quality), presets[quality - 1]);
  }
}

/** @brief Check the linked FFmpeg option tables without opening a hardware encoder. */
TEST(NvencPreset, AcceptedByFfmpeg) {
  bool available = false;
  for (const auto *format : {&video::nvenc.h264, &video::nvenc.hevc, &video::nvenc.av1}) {
    SCOPED_TRACE(format->name);
    const auto codec = avcodec_find_encoder_by_name(format->name.c_str());
    if (!codec) {
      continue;  // Custom FFmpeg builds can omit NVENC codecs.
    }
    available = true;
    video::avcodec_ctx_t ctx {avcodec_alloc_context3(codec)};
    ASSERT_NE(ctx, nullptr);
    ASSERT_NE(ctx->priv_data, nullptr);
    for (int quality = 1; quality <= 7; ++quality) {
      const auto preset = config::nv::ffmpeg_preset_from_quality(quality);
      EXPECT_EQ(av_opt_set(ctx->priv_data, "preset", preset.c_str(), 0), 0) << preset;
    }
  }
  if (!available) {
    GTEST_SKIP() << "FFmpeg was built without NVENC support";
  }
}

TEST(VideoFrameScale, ConvertsExternallyOwnedBgr0Pixels) {
  constexpr int width = 2;
  constexpr int height = 2;
  constexpr int row_pitch = width * 4;
  const std::array<std::uint8_t, row_pitch * height> pixels = {
    0,
    0,
    255,
    0,
    0,
    255,
    0,
    0,
    255,
    0,
    0,
    0,
    255,
    255,
    255,
    0,
  };

  video::sws_t scaler {
    sws_getContext(
      width,
      height,
      AV_PIX_FMT_BGR0,
      width,
      height,
      AV_PIX_FMT_NV12,
      SWS_POINT,
      nullptr,
      nullptr,
      nullptr
    )
  };
  ASSERT_NE(scaler, nullptr);

  video::avcodec_frame_t destination {av_frame_alloc()};
  ASSERT_NE(destination, nullptr);
  destination->width = width;
  destination->height = height;
  destination->format = AV_PIX_FMT_NV12;

  EXPECT_EQ(
    video::scale_bgr0_frame(
      scaler.get(),
      destination.get(),
      pixels.data(),
      width,
      height,
      row_pitch
    ),
    height
  );
  EXPECT_NE(destination->data[0], nullptr);
  EXPECT_EQ(
    video::scale_bgr0_frame(
      scaler.get(),
      destination.get(),
      pixels.data(),
      width,
      height,
      row_pitch
    ),
    height
  );
  EXPECT_LT(
    video::scale_bgr0_frame(
      scaler.get(),
      destination.get(),
      pixels.data(),
      width,
      height,
      row_pitch - 1
    ),
    0
  );
}

/**
 * @brief Parameterized coverage for effective H.264 profile selection.
 */
struct H264ProfileTest: testing::TestWithParam<std::tuple<int, int>> {};

TEST_P(H264ProfileTest, SelectProfile) {
  const auto &[chroma_sampling_type, expected_profile] = GetParam();
  video::config_t config {};
  config.chromaSamplingType = chroma_sampling_type;

  EXPECT_EQ(expected_profile, video::select_h264_profile(config));
}

INSTANTIATE_TEST_SUITE_P(
  H264ProfileTests,
  H264ProfileTest,
  testing::Values(
    std::make_tuple(0, AV_PROFILE_H264_HIGH),
    std::make_tuple(1, AV_PROFILE_H264_HIGH_444_PREDICTIVE)
  )
);

struct FramerateX100Test: BaseTest, testing::WithParamInterface<std::tuple<std::int32_t, AVRational>> {};

TEST_P(FramerateX100Test, Run) {
  const auto &[x100, expected] = GetParam();
  auto res = video::framerateX100_to_rational(x100);
  ASSERT_EQ(0, av_cmp_q(res, expected)) << "expected "
                                        << expected.num << "/" << expected.den
                                        << ", got "
                                        << res.num << "/" << res.den;
}

INSTANTIATE_TEST_SUITE_P(
  FramerateX100Tests,
  FramerateX100Test,
  testing::Values(
    std::make_tuple(2397, AVRational {24000, 1001}),
    std::make_tuple(2398, AVRational {24000, 1001}),
    std::make_tuple(2500, AVRational {25, 1}),
    std::make_tuple(2997, AVRational {30000, 1001}),
    std::make_tuple(3000, AVRational {30, 1}),
    std::make_tuple(5994, AVRational {60000, 1001}),
    std::make_tuple(6000, AVRational {60, 1}),
    std::make_tuple(11988, AVRational {120000, 1001}),
    std::make_tuple(23976, AVRational {240000, 1001}),  // future NTSC 240hz?
    std::make_tuple(9498, AVRational {4749, 50})  // from my LG 27GN950
  )
);

struct FramerateToRationalTest: testing::TestWithParam<std::tuple<int, int, AVRational>> {};

TEST_P(FramerateToRationalTest, Run) {
  const auto &[framerate, framerateX100, expected] = GetParam();
  video::config_t config {};
  config.framerate = framerate;
  config.framerateX100 = framerateX100;
  auto res = video::framerate_to_rational(config);
  ASSERT_EQ(0, av_cmp_q(res, expected)) << "expected "
                                        << expected.num << "/" << expected.den
                                        << ", got "
                                        << res.num << "/" << res.den;
}

INSTANTIATE_TEST_SUITE_P(
  FramerateToRationalTests,
  FramerateToRationalTest,
  testing::Values(
    std::make_tuple(60, 0, AVRational {60, 1}),  // no X100 value, fall back to integer framerate
    std::make_tuple(60, 5994, AVRational {60000, 1001}),
    std::make_tuple(120, 11988, AVRational {120000, 1001}),
    std::make_tuple(24, 2398, AVRational {24000, 1001})
  )
);

struct CaptureFrameIntervalTest: testing::TestWithParam<std::tuple<int, int, std::chrono::nanoseconds>> {};

TEST_P(CaptureFrameIntervalTest, Run) {
  const auto &[framerate, framerateX100, expected] = GetParam();
  video::config_t config {};
  config.framerate = framerate;
  config.framerateX100 = framerateX100;
  ASSERT_EQ(expected, video::capture_frame_interval(config));
}

INSTANTIATE_TEST_SUITE_P(
  CaptureFrameIntervalTests,
  CaptureFrameIntervalTest,
  testing::Values(
    std::make_tuple(60, 0, std::chrono::nanoseconds {16666666}),
    std::make_tuple(60, 5994, std::chrono::nanoseconds {16683333}),  // 1e9 * 1001 / 60000
    std::make_tuple(120, 11988, std::chrono::nanoseconds {8341666})  // 1e9 * 1001 / 120000
  )
);
