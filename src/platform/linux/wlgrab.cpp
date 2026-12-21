/**
 * @file src/platform/linux/wlgrab.cpp
 * @brief Definitions for wlgrab capture.
 */
// standard includes
#include <thread>

// local includes
#include "cuda.h"
#include "dmabuf_sync.h"
#include "src/headless_hdr.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/video.h"
#include "vaapi.h"
#include "wayland.h"

using namespace std::literals;

namespace wl {
  static int env_width;
  static int env_height;

  /**
   * @brief Captured frame buffer shared between capture and encode stages.
   */
  struct img_t: public platf::img_t {
    /**
     * @brief Destroy the Wayland capture image.
     */
    ~img_t() override {
      delete[] data;
      data = nullptr;
    }
  };

  /**
   * @brief Wayland screencopy capture backend shared by RAM and VRAM paths.
   */
  class wlr_t: public platf::display_t {
  public:
    /**
     * @brief Initialize Wayland screencopy capture for the selected output.
     *
     * @param hwdevice_type Hardware device type requested for capture or encode.
     * @param display_name Display name.
     * @param config Configuration values to apply.
     * @param wayland_display Explicit compositor socket, or empty for the
     *        process environment.
     * @param expected_width Required output width, or zero to accept the
     *        compositor mode.
     * @param expected_height Required output height, or zero to accept the
     *        compositor mode.
     * @return 0 on success; nonzero or negative platform status on failure.
     */
    int init(
      platf::mem_type_e hwdevice_type,
      const std::string &display_name,
      const ::video::config_t &config,
      const std::string &wayland_display = {},
      int expected_width = 0,
      int expected_height = 0
    ) {
      // calculate frame interval we should capture at
      delay = ::video::capture_frame_interval(config);
      const AVRational fps = ::video::framerate_to_rational(config);
      if (fps.den != 1) {
        BOOST_LOG(info) << "[wlgrab] Requested frame rate [" << fps.num << "/" << fps.den << ", approx. " << av_q2d(fps) << " fps]";
      } else {
        BOOST_LOG(info) << "[wlgrab] Requested frame rate [" << fps.num << "fps]";
      }

      mem_type = hwdevice_type;

      if (display.init(wayland_display.empty() ? nullptr : wayland_display.c_str())) {
        return -1;
      }

      interface.listen(display.registry());

      if (!display.roundtrip()) {
        return -1;
      }

      if (!interface[wl::interface_t::XDG_OUTPUT]) {
        BOOST_LOG(error) << "[wlgrab] Missing Wayland wire for xdg_output"sv;
        return -1;
      }

      if (!interface[wl::interface_t::WLR_EXPORT_DMABUF] || !interface[wl::interface_t::LINUX_DMABUF]) {
        BOOST_LOG(error) << "[wlgrab] Capture requires screencopy v3 and linux-dmabuf"sv;
        return -1;
      }

      // Populate xdg_output info (name, viewport) for every monitor up
      // front so we can match by stable name in addition to index.
      for (auto &m : interface.monitors) {
        m->listen(interface.output_manager);
      }
      if (!display.roundtrip()) {
        return -1;
      }

      if (interface.monitors.empty()) {
        BOOST_LOG(error) << "[wlgrab] Compositor did not advertise an output"sv;
        return -1;
      }
      auto monitor = interface.monitors[0].get();

      if (!display_name.empty()) {
        // Match by xdg_output name first (stable across hotplug, e.g.
        // "eDP-1", "HEADLESS-2"). Fall back to numeric index for
        // backward compatibility with existing configs.
        bool matched = false;
        for (auto &m : interface.monitors) {
          if (m->name == display_name) {
            monitor = m.get();
            matched = true;
            break;
          }
        }
        if (!matched && expected_width == 0 &&
            std::all_of(display_name.begin(), display_name.end(), [](unsigned char c) {
              return std::isdigit(c);
            })) {
          auto streamedMonitor = util::from_view(display_name);
          if (streamedMonitor >= 0 && streamedMonitor < interface.monitors.size()) {
            monitor = interface.monitors[streamedMonitor].get();
            matched = true;
          }
        }
        if (!matched) {
          BOOST_LOG(error) << "[wlgrab] Requested output ["sv << display_name
                           << "] is unavailable"sv;
          return -1;
        }
      }

      output = monitor->output;
      if (expected_width > 0) {
        // Prism's private compositor exports the output's encoded pixels.
        // Other compositors may tone-map their screencopy buffers to SDR.
        hdr_metadata = read_output_hdr_metadata(display, interface.color_manager, output);
        if (hdr_metadata) {
          const char *runtime = std::getenv("XDG_RUNTIME_DIR");
          const auto directory = runtime ? std::string(runtime) : "/run/user/" + std::to_string(getuid());
          hdr_profile_path = directory + "/prism-headless-hdr";
          const auto profile = prism::hdr::read(hdr_profile_path).value_or(prism::hdr::profile_t {});
          hdr_metadata->maxDisplayLuminance = profile.peak;
          BOOST_LOG(info) << "[wlgrab] Headless HDR calibration: SDR white " << profile.sdr_white
                          << " nits, display peak " << profile.peak << " nits";
        }
      }
      if (expected_width > 0 && config.dynamicRange && !hdr_metadata) {
        BOOST_LOG(error) << "[wlgrab] Headless HDR requested but the output is not BT.2020/PQ; check prism-labwc and Vulkan support"sv;
        return -1;
      }
      if (hdr_metadata && hwdevice_type == platf::mem_type_e::system) {
        BOOST_LOG(error) << "[wlgrab] HDR requires a GPU encode path that preserves 10-bit DMA-BUF pixels"sv;
        return -1;
      }

      offset_x = monitor->viewport.offset_x;
      offset_y = monitor->viewport.offset_y;
      width = monitor->viewport.width;
      height = monitor->viewport.height;

      if ((expected_width > 0 && width != expected_width) ||
          (expected_height > 0 && height != expected_height)) {
        BOOST_LOG(error) << "[wlgrab] Private output mode "sv << width << 'x' << height
                         << " does not match required mode "sv
                         << expected_width << 'x' << expected_height;
        return -1;
      }

      this->env_width = expected_width > 0 ? width : ::wl::env_width;
      this->env_height = expected_height > 0 ? height : ::wl::env_height;

      this->logical_width = monitor->viewport.logical_width;
      this->logical_height = monitor->viewport.logical_height;

      int desktop_logical_width = 0;
      int desktop_logical_height = 0;
      for (auto &monitor_entry : interface.monitors) {
        auto output_monitor = monitor_entry.get();
        desktop_logical_width = std::max(desktop_logical_width, output_monitor->viewport.offset_x + output_monitor->viewport.logical_width);
        desktop_logical_height = std::max(desktop_logical_height, output_monitor->viewport.offset_y + output_monitor->viewport.logical_height);
      }

      this->env_logical_width = desktop_logical_width;
      this->env_logical_height = desktop_logical_height;

      BOOST_LOG(info) << "[wlgrab] Selected monitor ["sv << monitor->description << "] for streaming"sv;
      BOOST_LOG(debug) << "[wlgrab] Offset: "sv << offset_x << 'x' << offset_y;
      BOOST_LOG(debug) << "[wlgrab] Resolution: "sv << width << 'x' << height;
      BOOST_LOG(debug) << "[wlgrab] Logical Resolution: "sv << logical_width << 'x' << logical_height;
      BOOST_LOG(debug) << "[wlgrab] Desktop Resolution: "sv << env_width << 'x' << env_height;
      BOOST_LOG(debug) << "[wlgrab] Logical Desktop Resolution: "sv << env_logical_width << 'x' << env_logical_height;

      // Validate actual capture before advertising HDR to the encoder/client.
      if (hdr_metadata) {
        if (snapshot(1000ms, true) != platf::capture_e::ok) {
          return -1;
        }
      }

      hdr_live_ready = true;
      return 0;
    }

    /** @brief Report HDR only after verifying the output's color description. */
    bool is_hdr() override {
      return hdr_metadata.has_value();
    }

    /**
     * @brief Return mastering metadata reported by the selected compositor output.
     * @param metadata Destination for the verified HDR10 metadata.
     * @return True for a verified BT.2020/PQ output.
     */
    bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
      if (!hdr_metadata) {
        return false;
      }
      metadata = *hdr_metadata;
      return true;
    }

    /**
     * @brief Populate a fallback image when real capture data is unavailable.
     *
     * @param img Image or frame object to read from or populate.
     * @return Capture status reported to the streaming pipeline.
     */
    int dummy_img(platf::img_t *img) override {
      return 0;
    }

    /**
     * @brief Capture a display frame and wait for compositor GPU writes to finish.
     *
     * @param timeout Maximum time to wait for the operation.
     * @param cursor Cursor image or visibility state to composite.
     * @param image Optional free pool image for the next screencopy request.
     * @return Capture status reported to the streaming pipeline.
     */
    inline platf::capture_e snapshot(std::chrono::milliseconds timeout, bool cursor, const std::shared_ptr<egl::img_descriptor_t> &image = {}) {
      const auto now = std::chrono::steady_clock::now();
      if (hdr_metadata && hdr_live_ready && now >= next_hdr_profile_check) {
        next_hdr_profile_check = now + 250ms;
        const auto profile = prism::hdr::read(hdr_profile_path);
        if (profile && profile->peak != hdr_metadata->maxDisplayLuminance) {
          // Recreate the encoder so both bitstream and client metadata follow
          // live calibration. Pixels stay PQ; no second transfer is applied.
          return platf::capture_e::reinit;
        }
      }
      auto to = std::chrono::steady_clock::now() + timeout;

      // Dispatch events until we get a new frame or the timeout expires
      dmabuf.listen(interface.screencopy_manager, interface.dmabuf_interface, &interface.supported_modifiers, output, cursor, image);
      do {
        auto remaining_time_ms = std::chrono::duration_cast<std::chrono::milliseconds>(to - std::chrono::steady_clock::now());
        if (remaining_time_ms.count() < 0 || !display.dispatch(remaining_time_ms)) {
          return display.has_error() ? platf::capture_e::reinit : platf::capture_e::timeout;
        }
      } while (dmabuf.status == dmabuf_t::WAITING);

      auto current_frame = dmabuf.current_frame;

      if (
        dmabuf.status == dmabuf_t::REINIT ||
        current_frame->sd.width != width ||
        current_frame->sd.height != height
      ) {
        return platf::capture_e::reinit;
      }

      // The ready event acknowledges submission, but NVIDIA GL imports can
      // still observe black pixels until the compositor's GPU writes finish.
      switch (wait_for_dmabuf(current_frame->sd.fds, to)) {
        case dmabuf_sync_e::timeout:
          return platf::capture_e::timeout;
        case dmabuf_sync_e::error:
          BOOST_LOG(error) << "[wlgrab] Failed to wait for captured DMA-BUF writes"sv;
          return platf::capture_e::reinit;
        case dmabuf_sync_e::ready:
          break;
      }

      if (hdr_metadata && !is_hdr_capture_format(current_frame->sd.fourcc)) {
        BOOST_LOG(error) << "[wlgrab] Refusing HDR capture from a buffer without 10-bit RGB pixels"sv;
        return platf::capture_e::error;
      }

      return platf::capture_e::ok;
    }

    platf::mem_type_e mem_type;  ///< Mem type.

    std::chrono::nanoseconds delay;  ///< Delay before the timer task becomes eligible to run.

    wl::display_t display;  ///< Wayland display connection used for capture.
    interface_t interface;  ///< Wayland registry interfaces required by screencopy.
    dmabuf_t dmabuf;  ///< DMA-BUF feedback and format state advertised by the compositor.

    wl_output *output;  ///< Wayland output selected for capture.
    std::optional<SS_HDR_METADATA> hdr_metadata;  ///< Verified output colorimetry and mastering metadata.
    std::filesystem::path hdr_profile_path;  ///< Session-local calibration file.
    bool hdr_live_ready = false;  ///< Initial precision probe has finished; live reinitialization is safe.
    std::chrono::steady_clock::time_point next_hdr_profile_check {};  ///< Bounded live metadata polling deadline.
  };

  /**
   * @brief Wayland screencopy backend that copies frames into system memory.
   */
  class wlr_ram_t: public wlr_t {
  public:
    platf::capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      auto next_frame = std::chrono::steady_clock::now();

      sleep_overshoot_logger.reset();

      while (true) {
        auto now = std::chrono::steady_clock::now();

        if (next_frame > now) {
          std::this_thread::sleep_for(next_frame - now);
          sleep_overshoot_logger.first_point(next_frame);
          sleep_overshoot_logger.second_point_now_and_log();
        }

        next_frame += delay;
        if (next_frame < now) {  // some major slowdown happened; we couldn't keep up
          next_frame = now + delay;
        }

        std::shared_ptr<platf::img_t> img_out;
        auto status = snapshot(pull_free_image_cb, img_out, 1000ms, *cursor);
        switch (status) {
          case platf::capture_e::reinit:
          case platf::capture_e::error:
          case platf::capture_e::interrupted:
            return status;
          case platf::capture_e::timeout:
            if (!push_captured_image_cb(std::move(img_out), false)) {
              return platf::capture_e::ok;
            }
            break;
          case platf::capture_e::ok:
            if (!push_captured_image_cb(std::move(img_out), true)) {
              return platf::capture_e::ok;
            }
            break;
          default:
            BOOST_LOG(error) << "[wlgrab] Unrecognized capture status ["sv << std::to_underlying(status) << ']';
            return status;
        }
      }

      return platf::capture_e::ok;
    }

    /**
     * @brief Capture a display frame into the provided image object.
     *
     * @param pull_free_image_cb Callback that provides an available image buffer.
     * @param img_out Captured wlroots image returned to the streaming pipeline.
     * @param timeout Maximum time to wait for the operation.
     * @param cursor Cursor image or visibility state to composite.
     * @return Capture status reported to the streaming pipeline.
     */
    platf::capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor) {
      auto status = wlr_t::snapshot(timeout, cursor);
      if (status != platf::capture_e::ok) {
        return status;
      }

      auto current_frame = dmabuf.current_frame;

      auto rgb_opt = egl::import_source(egl_display.get(), current_frame->sd);

      if (!rgb_opt) {
        return platf::capture_e::reinit;
      }

      if (!pull_free_image_cb(img_out)) {
        return platf::capture_e::interrupted;
      }

      gl::ctx.BindTexture(GL_TEXTURE_2D, (*rgb_opt)->tex[0]);

      // Don't remove these lines, see https://github.com/LizardByte/Sunshine/issues/453
      int h;
      int w;
      gl::ctx.GetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
      gl::ctx.GetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
      BOOST_LOG(debug) << "[wlgrab] width and height: w "sv << w << " h "sv << h;

      gl::ctx.GetTextureSubImage((*rgb_opt)->tex[0], 0, 0, 0, 0, width, height, 1, GL_BGRA, GL_UNSIGNED_BYTE, img_out->height * img_out->row_pitch, img_out->data);
      gl::ctx.BindTexture(GL_TEXTURE_2D, 0);

      if (current_frame->y_invert) {
        for (int row = 0; row < img_out->height / 2; ++row) {
          auto top = img_out->data + row * img_out->row_pitch;
          auto bottom = img_out->data + (img_out->height - 1 - row) * img_out->row_pitch;
          std::swap_ranges(top, top + img_out->row_pitch, bottom);
        }
      }
      img_out->frame_timestamp = current_frame->frame_timestamp;

      return platf::capture_e::ok;
    }

    /**
     * @brief Initialize Wayland capture that copies frames into system memory.
     *
     * @param hwdevice_type Hardware device type requested for capture or encode.
     * @param display_name Display name.
     * @param config Configuration values to apply.
     * @param wayland_display Explicit compositor socket, or empty for the
     *        process environment.
     * @param expected_width Required output width, or zero for no check.
     * @param expected_height Required output height, or zero for no check.
     * @return 0 on success; nonzero or negative platform status on failure.
     */
    int init(
      platf::mem_type_e hwdevice_type,
      const std::string &display_name,
      const ::video::config_t &config,
      const std::string &wayland_display = {},
      int expected_width = 0,
      int expected_height = 0
    ) {
      if (wlr_t::init(
            hwdevice_type,
            display_name,
            config,
            wayland_display,
            expected_width,
            expected_height
          )) {
        return -1;
      }

      egl_display = egl::make_display(display.get());
      if (!egl_display) {
        return -1;
      }

      auto ctx_opt = egl::make_ctx(egl_display.get());
      if (!ctx_opt) {
        return -1;
      }

      ctx = std::move(*ctx_opt);

      return 0;
    }

    /**
     * @brief Create AVCodec encode device.
     *
     * @param pix_fmt Prism pixel format to convert or allocate for.
     * @return Constructed AVCodec encode device object.
     */
    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e pix_fmt) override {
#ifdef PRISM_BUILD_VAAPI
      if (mem_type == platf::mem_type_e::vaapi) {
        return va::make_avcodec_encode_device(width, height, false);
      }
#endif

#ifdef PRISM_BUILD_CUDA
      if (mem_type == platf::mem_type_e::cuda) {
        return cuda::make_avcodec_encode_device(width, height, false);
      }
#endif

      return std::make_unique<platf::avcodec_encode_device_t>();
    }

    /**
     * @brief Allocate an image buffer compatible with this display backend.
     *
     * @return Allocated img object, or null when unavailable.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      auto img = std::make_shared<img_t>();
      img->width = width;
      img->height = height;
      img->pixel_pitch = 4;
      img->row_pitch = img->pixel_pitch * width;
      img->data = new std::uint8_t[height * img->row_pitch];

      return img;
    }

    egl::display_t egl_display;  ///< EGL display.
    egl::ctx_t ctx;  ///< EGL context used for wlroots capture conversion.
  };

  /**
   * @brief Wayland screencopy backend that exports frames as GPU resources.
   */
  class wlr_vram_t: public wlr_t {
  public:
    /**
     * @brief Expose screencopy DMA-BUF frames directly to the PyroWave Vulkan encoder.
     *
     * @return True when this display was created for Vulkan capture.
     */
    bool supports_pyrowave() const override {
      return mem_type == platf::mem_type_e::vulkan;
    }

    platf::capture_e capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *cursor) override {
      auto next_frame = std::chrono::steady_clock::now();

      sleep_overshoot_logger.reset();

      while (true) {
        auto now = std::chrono::steady_clock::now();

        if (next_frame > now) {
          std::this_thread::sleep_for(next_frame - now);
          sleep_overshoot_logger.first_point(next_frame);
          sleep_overshoot_logger.second_point_now_and_log();
        }

        next_frame += delay;
        if (next_frame < now) {  // some major slowdown happened; we couldn't keep up
          next_frame = now + delay;
        }

        std::shared_ptr<platf::img_t> img_out;
        auto status = snapshot(pull_free_image_cb, img_out, 1000ms, *cursor);
        switch (status) {
          case platf::capture_e::reinit:
          case platf::capture_e::error:
          case platf::capture_e::interrupted:
            return status;
          case platf::capture_e::timeout:
            if (!push_captured_image_cb(std::move(img_out), false)) {
              return platf::capture_e::ok;
            }
            break;
          case platf::capture_e::ok:
            if (!push_captured_image_cb(std::move(img_out), true)) {
              return platf::capture_e::ok;
            }
            break;
          default:
            BOOST_LOG(error) << "[wlgrab] Unrecognized capture status ["sv << std::to_underlying(status) << ']';
            return status;
        }
      }

      return platf::capture_e::ok;
    }

    /**
     * @brief Capture a display frame into the provided image object.
     *
     * @param pull_free_image_cb Callback that provides an available image buffer.
     * @param img_out Captured wlroots image returned to the streaming pipeline.
     * @param timeout Maximum time to wait for the operation.
     * @param cursor Cursor image or visibility state to composite.
     * @return Capture status reported to the streaming pipeline.
     */
    platf::capture_e snapshot(const pull_free_image_cb_t &pull_free_image_cb, std::shared_ptr<platf::img_t> &img_out, std::chrono::milliseconds timeout, bool cursor) {
      // Importing a fresh 4K buffer every frame makes wlroots recreate a Vulkan
      // render target and wait for its queue on destruction. Reserve a free
      // image before copying so the compositor can reuse its existing import.
      if (hdr_metadata && mem_type == platf::mem_type_e::cuda && dmabuf.status != dmabuf_t::WAITING) {
        pending_image.reset();
        if (!pull_free_image_cb(pending_image)) {
          return platf::capture_e::interrupted;
        }
      }

      auto status = wlr_t::snapshot(timeout, cursor, std::static_pointer_cast<egl::img_descriptor_t>(pending_image));
      if (status != platf::capture_e::ok) {
        return status;
      }

      if (pending_image) {
        img_out = std::move(pending_image);
      } else if (!pull_free_image_cb(img_out)) {
        return platf::capture_e::interrupted;
      }
      auto img = (egl::img_descriptor_t *) img_out.get();
      img->reset();

      auto current_frame = dmabuf.current_frame;

      ++sequence;
      img->sequence = sequence;

      img->sd = current_frame->sd;
      img->buffer_owner = current_frame->buffer;
      img->y_invert = current_frame->y_invert;
      img->frame_timestamp = current_frame->frame_timestamp;

      // Prevent dmabuf from closing the file descriptors.
      std::fill_n(current_frame->sd.fds, 4, -1);

      return platf::capture_e::ok;
    }

    /**
     * @brief Allocate an image buffer compatible with this display backend.
     *
     * @return Allocated img object, or null when unavailable.
     */
    std::shared_ptr<platf::img_t> alloc_img() override {
      auto img = std::make_shared<egl::img_descriptor_t>();

      img->width = width;
      img->height = height;
      img->sequence = 0;
      img->serial = std::numeric_limits<decltype(img->serial)>::max();
      img->data = nullptr;

      // File descriptors aren't open
      std::fill_n(img->sd.fds, 4, -1);

      return img;
    }

    /**
     * @brief Create AVCodec encode device.
     *
     * @param pix_fmt Prism pixel format to convert or allocate for.
     * @return Constructed AVCodec encode device object.
     */
    std::unique_ptr<platf::avcodec_encode_device_t> make_avcodec_encode_device(platf::pix_fmt_e pix_fmt) override {
#ifdef PRISM_BUILD_VAAPI
      if (mem_type == platf::mem_type_e::vaapi) {
        return va::make_avcodec_encode_device(width, height, 0, 0, true);
      }
#endif

#ifdef PRISM_BUILD_CUDA
      if (mem_type == platf::mem_type_e::cuda) {
        return cuda::make_avcodec_gl_encode_device(width, height, 0, 0);
      }
#endif

      return std::make_unique<platf::avcodec_encode_device_t>();
    }

    /**
     * @brief Populate a fallback image when real capture data is unavailable.
     *
     * @param img Image or frame object to read from or populate.
     * @return Capture status reported to the streaming pipeline.
     */
    int dummy_img(platf::img_t *img) override {
      // Empty images are recognized as dummies by the zero sequence number
      return 0;
    }

    std::shared_ptr<platf::img_t> pending_image;  ///< Reserved pool image retained across screencopy timeouts.
    std::uint64_t sequence {};  ///< Monotonic capture sequence assigned to Wayland frames.
  };

}  // namespace wl

namespace platf {
  /**
   * @brief Create a Wayland capture backend for the requested compositor.
   *
   * @param hwdevice_type Hardware memory type requested by the encoder.
   * @param display_name Output name or index to capture.
   * @param config Video configuration for the stream.
   * @param wayland_display Explicit compositor socket, or empty for the
   *        process environment.
   * @param expected_width Required output width, or zero for no check.
   * @param expected_height Required output height, or zero for no check.
   * @return Initialized display backend, or null on failure.
   */
  std::shared_ptr<display_t> wl_display(
    mem_type_e hwdevice_type,
    const std::string &display_name,
    const video::config_t &config,
    const std::string &wayland_display,
    int expected_width,
    int expected_height
  ) {
    if (hwdevice_type != platf::mem_type_e::system && hwdevice_type != platf::mem_type_e::vaapi && hwdevice_type != platf::mem_type_e::cuda && hwdevice_type != platf::mem_type_e::vulkan) {
      BOOST_LOG(error) << "[wlgrab] Could not initialize display with the given hw device type."sv;
      return nullptr;
    }

    if (hwdevice_type == platf::mem_type_e::vaapi || hwdevice_type == platf::mem_type_e::cuda || hwdevice_type == platf::mem_type_e::vulkan) {
      auto wlr = std::make_shared<wl::wlr_vram_t>();
      if (wlr->init(
            hwdevice_type,
            display_name,
            config,
            wayland_display,
            expected_width,
            expected_height
          )) {
        return nullptr;
      }

      return wlr;
    }

    auto wlr = std::make_shared<wl::wlr_ram_t>();
    if (wlr->init(
          hwdevice_type,
          display_name,
          config,
          wayland_display,
          expected_width,
          expected_height
        )) {
      return nullptr;
    }

    return wlr;
  }

  /**
   * @brief Enumerate capture display names reported by the Wayland compositor.
   */
  std::vector<std::string> wl_display_names() {
    std::vector<std::string> display_names;

    wl::display_t display;
    if (display.init()) {
      return {};
    }

    wl::interface_t interface;
    interface.listen(display.registry());

    display.roundtrip();

    if (!interface[wl::interface_t::XDG_OUTPUT]) {
      BOOST_LOG(warning) << "[wlgrab] Missing Wayland wire for xdg_output"sv;
      return {};
    }

    if (!interface[wl::interface_t::WLR_EXPORT_DMABUF]) {
      BOOST_LOG(warning) << "[wlgrab] Missing Wayland wire for wlr-export-dmabuf"sv;
      return {};
    }

    wl::env_width = 0;
    wl::env_height = 0;

    for (auto &monitor : interface.monitors) {
      monitor->listen(interface.output_manager);
    }

    display.roundtrip();

    BOOST_LOG(info) << "[wlgrab] -------- Start of Wayland monitor list --------"sv;

    for (int x = 0; x < interface.monitors.size(); ++x) {
      auto monitor = interface.monitors[x].get();

      wl::env_width = std::max(wl::env_width, monitor->viewport.offset_x + monitor->viewport.width);
      wl::env_height = std::max(wl::env_height, monitor->viewport.offset_y + monitor->viewport.height);

      BOOST_LOG(info) << "[wlgrab] Monitor " << x << " is "sv << monitor->name << ": "sv << monitor->description;

      display_names.emplace_back(monitor->name.empty() ? std::to_string(x) : monitor->name);
    }

    BOOST_LOG(info) << "[wlgrab] --------- End of Wayland monitor list ---------"sv;

    return display_names;
  }

}  // namespace platf
