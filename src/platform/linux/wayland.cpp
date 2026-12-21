/**
 * @file src/platform/linux/wayland.cpp
 * @brief Definitions for Wayland capture.
 */
// platform includes
#include <drm_fourcc.h>
#include <fcntl.h>
#include <gbm.h>
#include <poll.h>
#include <unistd.h>
#include <utility>
#include <wayland-client.h>
#include <wayland-util.h>
#include <xf86drm.h>

// lib includes
#include <lizardbyte/common/env.h>

// local includes
#include "dmabuf_sync.h"
#include "graphics.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/round_robin.h"
#include "src/utility.h"
#include "wayland.h"

extern const wl_interface wl_output_interface;  ///< Wayland output interface.

using namespace std::literals;

// Disable warning for converting incompatible functions
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wpmf-conversions"

namespace wl {

  // Helper to call C++ method from wayland C callback
  template<class T, class Method, Method m, class... Params>
  static auto classCall(void *data, Params... params) -> decltype(((*reinterpret_cast<T *>(data)).*m)(params...)) {
    return ((*reinterpret_cast<T *>(data)).*m)(params...);
  }

/**
 * @def CLASS_CALL(c, m)
 * @brief Macro for CLASS CALL.
 */
#define CLASS_CALL(c, m) classCall<c, decltype(&c::m), &c::m>

  // Define buffer params listener
  static const struct zwp_linux_buffer_params_v1_listener params_listener = {
    .created = dmabuf_t::buffer_params_created,
    .failed = dmabuf_t::buffer_params_failed
  };

  int display_t::init(const char *display_name) {
    std::string env_display_name;
    if (!display_name) {
      if (lizardbyte::common::get_env("WAYLAND_DISPLAY", env_display_name)) {
        display_name = env_display_name.c_str();
      }
    }

    if (!display_name) {
      BOOST_LOG(error) << "[wayland] Environment variable WAYLAND_DISPLAY has not been defined"sv;
      return -1;
    }

    display_internal.reset(wl_display_connect(display_name));
    if (!display_internal) {
      BOOST_LOG(error) << "[wayland] Couldn't connect to Wayland display: "sv << display_name;
      return -1;
    }

    BOOST_LOG(info) << "[wayland] Found display ["sv << display_name << ']';

    return 0;
  }

  bool display_t::roundtrip() {
    bool done = false;
    static const wl_callback_listener listener = {
      .done = [](void *data, wl_callback *, uint32_t) {
        *static_cast<bool *>(data) = true;
      },
    };
    auto callback = wl_display_sync(display_internal.get());
    wl_callback_add_listener(callback, &listener, &done);
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (!done) {
      const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (remaining <= 0ms || !dispatch(remaining)) {
        break;
      }
    }
    wl_callback_destroy(callback);
    return done;
  }

  /**
   * @brief Waits up to the specified timeout to dispatch new events on the wl_display.
   * @param timeout The timeout in milliseconds.
   * @return `true` if new events were dispatched or `false` if the timeout expired.
   */
  bool display_t::dispatch(std::chrono::milliseconds timeout) {
    // Check if any events are queued already. If not, flush
    // outgoing events, and prepare to wait for readability.
    if (wl_display_prepare_read(display_internal.get()) == 0) {
      if (wl_display_flush(display_internal.get()) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(display_internal.get());
        return false;
      }

      // Wait for an event to come in
      struct pollfd pfd = {};
      pfd.fd = wl_display_get_fd(display_internal.get());
      pfd.events = POLLIN;
      if (poll(&pfd, 1, timeout.count()) == 1 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
        // Read the new event(s)
        if (wl_display_read_events(display_internal.get()) < 0) {
          return false;
        }
      } else {
        // We timed out, so unlock the queue now
        wl_display_cancel_read(display_internal.get());
        return false;
      }
    }

    // Dispatch any existing or new pending events
    return wl_display_dispatch_pending(display_internal.get()) >= 0;
  }

  wl_registry *display_t::registry() {
    return wl_display_get_registry(display_internal.get());
  }

  inline monitor_t::monitor_t(wl_output *output):
      output {output},
      wl_listener {
        &CLASS_CALL(monitor_t, wl_geometry),
        &CLASS_CALL(monitor_t, wl_mode),
        &CLASS_CALL(monitor_t, wl_done),
        &CLASS_CALL(monitor_t, wl_scale),
      },
      xdg_listener {
        &CLASS_CALL(monitor_t, xdg_position),
        &CLASS_CALL(monitor_t, xdg_size),
        &CLASS_CALL(monitor_t, xdg_done),
        &CLASS_CALL(monitor_t, xdg_name),
        &CLASS_CALL(monitor_t, xdg_description)
      } {
  }

  monitor_t::~monitor_t() {
    detach();
  }

  void monitor_t::detach() {
    if (xdg_output) {
      zxdg_output_v1_destroy(std::exchange(xdg_output, nullptr));
    }
    if (output) {
      wl_output_destroy(std::exchange(output, nullptr));
    }
  }

  inline void monitor_t::xdg_name(zxdg_output_v1 *, const char *name) {
    this->name = name;

    BOOST_LOG(info) << "[wayland] Name: "sv << this->name;
  }

  void monitor_t::xdg_description(zxdg_output_v1 *, const char *description) {
    this->description = description;

    BOOST_LOG(info) << "[wayland] Found monitor: "sv << this->description;
  }

  void monitor_t::xdg_position(zxdg_output_v1 *, std::int32_t x, std::int32_t y) {
    viewport.offset_x = x;
    viewport.offset_y = y;

    BOOST_LOG(info) << "[wayland] Offset: "sv << x << 'x' << y;
  }

  void monitor_t::xdg_size(zxdg_output_v1 *, std::int32_t width, std::int32_t height) {
    viewport.logical_width = width;
    viewport.logical_height = height;
    BOOST_LOG(info) << "[wayland] Logical size: "sv << width << 'x' << height;
  }

  void monitor_t::wl_mode(
    wl_output *wl_output,
    std::uint32_t flags,
    std::int32_t width,
    std::int32_t height,
    std::int32_t refresh
  ) {
    if (!(flags & WL_OUTPUT_MODE_CURRENT)) {
      return;
    }
    viewport.width = width;
    viewport.height = height;

    BOOST_LOG(info) << "[wayland] Resolution: "sv << width << 'x' << height;
  }

  void monitor_t::listen(zxdg_output_manager_v1 *output_manager) {
    xdg_output = zxdg_output_manager_v1_get_xdg_output(output_manager, output);
    zxdg_output_v1_add_listener(xdg_output, &xdg_listener, this);
    wl_output_add_listener(output, &wl_listener, this);
  }

  interface_t::interface_t() noexcept
      :
      screencopy_manager {nullptr},
      dmabuf_interface {nullptr},
      output_manager {nullptr},
      listener {
        &CLASS_CALL(interface_t, add_interface),
        &CLASS_CALL(interface_t, del_interface)
      },
      dmabuf_listener {
        &CLASS_CALL(interface_t, dmabuf_format),
        &CLASS_CALL(interface_t, dmabuf_modifier)
      } {
  }

  interface_t::~interface_t() {
    monitors.clear();
    if (output_manager) {
      zxdg_output_manager_v1_destroy(output_manager);
    }
    if (screencopy_manager) {
      zwlr_screencopy_manager_v1_destroy(screencopy_manager);
    }
    if (dmabuf_interface) {
      zwp_linux_dmabuf_v1_destroy(dmabuf_interface);
    }
    if (color_manager) {
      wp_color_manager_v1_destroy(color_manager);
    }
    if (registry) {
      wl_registry_destroy(registry);
    }
  }

  void interface_t::listen(wl_registry *registry) {
    this->registry = registry;
    wl_registry_add_listener(registry, &listener, this);
  }

  void interface_t::dmabuf_format(zwp_linux_dmabuf_v1 *zwp_linux_dmabuf, uint32_t format) {
  }

  void interface_t::dmabuf_modifier(zwp_linux_dmabuf_v1 *zwp_linux_dmabuf, uint32_t format, uint32_t modifier_hi, uint32_t modifier_lo) {
    uint64_t modifier = ((uint64_t) modifier_hi << 32) | modifier_lo;
    supported_modifiers[format].push_back(modifier);
  }

  void interface_t::add_interface(
    wl_registry *registry,
    std::uint32_t id,
    const char *interface,
    std::uint32_t version
  ) {
    BOOST_LOG(debug) << "[wayland] Available interface: "sv << interface << '(' << id << ") version "sv << version;

    if (!std::strcmp(interface, wl_output_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      monitors.emplace_back(
        std::make_unique<monitor_t>(
          (wl_output *) wl_registry_bind(registry, id, &wl_output_interface, 2)
        )
      );
    } else if (!std::strcmp(interface, zxdg_output_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      output_manager = (zxdg_output_manager_v1 *) wl_registry_bind(registry, id, &zxdg_output_manager_v1_interface, std::min(version, 3u));

      this->interface[XDG_OUTPUT] = true;
    } else if (!std::strcmp(interface, zwlr_screencopy_manager_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      if (version < 3) {
        return;  // DMA-BUF capture and buffer_done require screencopy version 3.
      }
      screencopy_manager = (zwlr_screencopy_manager_v1 *) wl_registry_bind(registry, id, &zwlr_screencopy_manager_v1_interface, 3);

      this->interface[WLR_EXPORT_DMABUF] = true;
    } else if (!std::strcmp(interface, zwp_linux_dmabuf_v1_interface.name)) {
      BOOST_LOG(info) << "[wayland] Found interface: "sv << interface << '(' << id << ") version "sv << version;
      dmabuf_interface = (zwp_linux_dmabuf_v1 *) wl_registry_bind(registry, id, &zwp_linux_dmabuf_v1_interface, std::min(version, 3u));
      zwp_linux_dmabuf_v1_add_listener(dmabuf_interface, &dmabuf_listener, this);

      this->interface[LINUX_DMABUF] = true;
    } else if (!std::strcmp(interface, wp_color_manager_v1_interface.name)) {
      static const wp_color_manager_v1_listener color_listener = {
        .supported_intent = [](void *, wp_color_manager_v1 *, uint32_t) {
        },
        .supported_feature = [](void *, wp_color_manager_v1 *, uint32_t) {
        },
        .supported_tf_named = [](void *, wp_color_manager_v1 *, uint32_t) {
        },
        .supported_primaries_named = [](void *, wp_color_manager_v1 *, uint32_t) {
        },
        .done = [](void *, wp_color_manager_v1 *) {
        },
      };
      color_manager = (wp_color_manager_v1 *) wl_registry_bind(registry, id, &wp_color_manager_v1_interface, 1);
      wp_color_manager_v1_add_listener(color_manager, &color_listener, nullptr);
    }
  }

  void interface_t::del_interface(wl_registry *registry, uint32_t id) {
    BOOST_LOG(info) << "[wayland] Delete: "sv << id;
  }

  // Initialize GBM
  bool dmabuf_t::init_gbm() {
    if (gbm_device) {
      return true;
    }

    auto render_path = platf::resolve_render_device();
    int drm_fd = open(render_path.c_str(), O_RDWR | O_CLOEXEC);
    if (drm_fd < 0) {
      BOOST_LOG(error) << "[wayland] Failed to open DRM render node: "sv << render_path;
      return false;
    }

    gbm_device = gbm_create_device(drm_fd);
    if (!gbm_device) {
      close(drm_fd);
      BOOST_LOG(error) << "[wayland] Failed to create GBM device"sv;
      return false;
    }

    return true;
  }

  // Cleanup GBM
  void dmabuf_t::cleanup_gbm() {
    if (current_bo) {
      gbm_bo_destroy(current_bo);
      current_bo = nullptr;
    }

    if (current_wl_buffer) {
      wl_buffer_destroy(current_wl_buffer);
      current_wl_buffer = nullptr;
    }
  }

  dmabuf_t::dmabuf_t():
      status {READY},
      frames {},
      current_frame {&frames[0]},
      listener {
        &CLASS_CALL(dmabuf_t, buffer),
        &CLASS_CALL(dmabuf_t, flags),
        &CLASS_CALL(dmabuf_t, ready),
        &CLASS_CALL(dmabuf_t, failed),
        &CLASS_CALL(dmabuf_t, damage),
        &CLASS_CALL(dmabuf_t, linux_dmabuf),
        &CLASS_CALL(dmabuf_t, buffer_done),
      } {
  }

  // Start capture
  void dmabuf_t::listen(
    zwlr_screencopy_manager_v1 *screencopy_manager,
    zwp_linux_dmabuf_v1 *dmabuf_interface,
    const std::map<std::uint32_t, std::vector<std::uint64_t>> *supported_modifiers,
    wl_output *output,
    bool blend_cursor,
    const std::shared_ptr<egl::img_descriptor_t> &image
  ) {
    // A timeout does not cancel the server's request. Reuse it until a
    // terminal callback arrives instead of letting two captures share buffers.
    if (status == WAITING) {
      return;
    }
    if (image) {
      // Keep proxies on the Wayland thread, even when an encoder outlives the display.
      std::erase_if(buffers, [](const auto &entry) {
        return entry.first.expired();
      });
      prepared_buffer = &buffers[image];
      if (prepared_buffer->buffer) {
        auto next = get_next_frame();
        next->destroy();
        std::swap(next->sd, image->sd);
      }
    }

    this->dmabuf_interface = dmabuf_interface;
    this->supported_modifiers = supported_modifiers;
    y_invert = false;
    // Reset state
    shm_info.supported = false;
    dmabuf_info.supported = false;

    // Create new frame
    auto frame = active_frame = zwlr_screencopy_manager_v1_capture_output(
      screencopy_manager,
      blend_cursor ? 1 : 0,
      output
    );

    // Store frame data pointer for callbacks
    zwlr_screencopy_frame_v1_set_user_data(frame, this);

    // Add listener
    zwlr_screencopy_frame_v1_add_listener(frame, &listener, this);

    status = WAITING;
  }

  void dmabuf_t::finish_frame() {
    prepared_buffer = nullptr;
    if (active_params) {
      zwp_linux_buffer_params_v1_destroy(active_params);
      active_params = nullptr;
    }
    if (active_frame) {
      zwlr_screencopy_frame_v1_destroy(active_frame);
      active_frame = nullptr;
    }
  }

  dmabuf_t::~dmabuf_t() {
    finish_frame();
    cleanup_gbm();

    for (auto &frame : frames) {
      frame.destroy();
    }

    if (gbm_device) {
      // GBM borrows the descriptor; the caller retains ownership.
      const int drm_fd = gbm_device_get_fd(gbm_device);
      gbm_device_destroy(gbm_device);
      gbm_device = nullptr;
      close(drm_fd);
    }
  }

  // Buffer format callback
  void dmabuf_t::buffer(
    zwlr_screencopy_frame_v1 *frame,
    uint32_t format,
    uint32_t width,
    uint32_t height,
    uint32_t stride
  ) {
    shm_info.supported = true;
    shm_info.format = format;
    shm_info.width = width;
    shm_info.height = height;
    shm_info.stride = stride;
  }

  // DMA-BUF format callback
  void dmabuf_t::linux_dmabuf(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t format,
    std::uint32_t width,
    std::uint32_t height
  ) {
    dmabuf_info.supported = true;
    dmabuf_info.format = format;
    dmabuf_info.width = width;
    dmabuf_info.height = height;
  }

  // Flags callback
  void dmabuf_t::flags(zwlr_screencopy_frame_v1 *frame, std::uint32_t flags) {
    y_invert = flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT;
    BOOST_LOG(verbose) << "Frame flags: "sv << flags << (y_invert ? " (y_invert)" : "");
  }

  std::optional<implicit_dmabuf_allocation_t> implicit_dmabuf_allocation(const std::vector<uint64_t> &modifiers) {
    if (modifiers.size() == 1 && modifiers.front() == DRM_FORMAT_MOD_LINEAR) {
      return implicit_dmabuf_allocation_t {GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR, DRM_FORMAT_MOD_LINEAR};
    }
    if (modifiers.empty() || std::find(modifiers.begin(), modifiers.end(), DRM_FORMAT_MOD_INVALID) != modifiers.end()) {
      return implicit_dmabuf_allocation_t {GBM_BO_USE_RENDERING, DRM_FORMAT_MOD_INVALID};
    }
    return std::nullopt;
  }

  // DMA-BUF creation helper
  void dmabuf_t::create_and_copy_dmabuf(zwlr_screencopy_frame_v1 *frame) {
    if (!init_gbm()) {
      BOOST_LOG(error) << "Failed to initialize GBM"sv;
      finish_frame();
      status = REINIT;
      return;
    }

    // Match the compositor's import capabilities. Legacy GBM allocation must
    // not choose an unadvertised layout after an explicit allocation fails.
    std::vector<uint64_t> modifiers;
    if (supported_modifiers) {
      auto it = supported_modifiers->find(dmabuf_info.format);
      if (it != supported_modifiers->end() && !it->second.empty()) {
        modifiers = it->second;
        current_bo = gbm_bo_create_with_modifiers(gbm_device, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, modifiers.data(), modifiers.size());
      }
    }

    uint64_t modifier = DRM_FORMAT_MOD_INVALID;
    if (current_bo) {
      modifier = gbm_bo_get_modifier(current_bo);
    }
    if (!current_bo) {
      if (const auto fallback = implicit_dmabuf_allocation(modifiers)) {
        current_bo = gbm_bo_create(gbm_device, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, fallback->usage);
        modifier = fallback->modifier;
      }
    }

    if (!current_bo) {
      BOOST_LOG(error) << "Failed to create GBM buffer"sv;
      finish_frame();
      status = REINIT;
      return;
    }

    // Export every plane: tiled/compressed RGB modifiers can carry auxiliary
    // planes even though the image has only RGB channels.
    const int plane_count = gbm_bo_get_plane_count(current_bo);
    if (plane_count < 1 || plane_count > 4) {
      failed(frame);
      return;
    }
    auto next_frame = get_next_frame();
    next_frame->destroy();
    next_frame->sd.modifier = modifier;
    auto params = active_params = zwp_linux_dmabuf_v1_create_params(dmabuf_interface);
    for (int plane = 0; plane < plane_count; ++plane) {
      const int fd = gbm_bo_get_fd_for_plane(current_bo, plane);
      if (fd < 0) {
        failed(frame);
        return;
      }
      const auto stride = gbm_bo_get_stride_for_plane(current_bo, plane);
      const auto offset = gbm_bo_get_offset(current_bo, plane);
      next_frame->sd.fds[plane] = fd;
      next_frame->sd.pitches[plane] = stride;
      next_frame->sd.offsets[plane] = offset;
      zwp_linux_buffer_params_v1_add(params, fd, plane, offset, stride, modifier >> 32, modifier & 0xffffffff);
    }

    // Add listener for buffer creation
    zwp_linux_buffer_params_v1_add_listener(params, &params_listener, frame);

    // Create Wayland buffer (async - callback will handle copy)
    zwp_linux_buffer_params_v1_create(params, dmabuf_info.width, dmabuf_info.height, dmabuf_info.format, 0);
  }

  // Buffer done callback - time to create buffer
  void dmabuf_t::buffer_done(zwlr_screencopy_frame_v1 *frame) {
    auto next_frame = get_next_frame();

    // Prefer DMA-BUF if supported
    if (dmabuf_info.supported && dmabuf_interface) {
      if (prepared_buffer && prepared_buffer->buffer) {
        const auto &sd = next_frame->sd;
        if (prepared_buffer->released && sd.fourcc == dmabuf_info.format &&
            sd.width == dmabuf_info.width && sd.height == dmabuf_info.height &&
            dmabuf_writable(sd.fds)) {
          prepared_buffer->released = false;
          zwlr_screencopy_frame_v1_copy(frame, prepared_buffer->buffer.get());
          return;
        }
        // A busy or incompatible buffer must never be overwritten.
        prepared_buffer->buffer.reset();
      }

      // Store format info first
      next_frame->sd.fourcc = dmabuf_info.format;
      next_frame->sd.width = dmabuf_info.width;
      next_frame->sd.height = dmabuf_info.height;

      // Create and start copy
      create_and_copy_dmabuf(frame);
    } else if (shm_info.supported) {
      // SHM fallback would go here
      BOOST_LOG(warning) << "[wayland] SHM capture not implemented"sv;
      finish_frame();
      status = REINIT;
    } else {
      BOOST_LOG(error) << "[wayland] No supported buffer types"sv;
      finish_frame();
      status = REINIT;
    }
  }

  // Buffer params created callback
  void dmabuf_t::buffer_params_created(
    void *data,
    struct zwp_linux_buffer_params_v1 *params,
    struct wl_buffer *buffer
  ) {
    auto frame = static_cast<zwlr_screencopy_frame_v1 *>(data);
    auto self = static_cast<dmabuf_t *>(zwlr_screencopy_frame_v1_get_user_data(frame));

    if (self->prepared_buffer) {
      static const wl_buffer_listener listener = {
        .release = [](void *data, wl_buffer *) {
          static_cast<buffer_t *>(data)->released = true;
        },
      };
      self->prepared_buffer->buffer.reset(buffer, wl_buffer_destroy);
      self->prepared_buffer->released = false;
      wl_buffer_add_listener(buffer, &listener, self->prepared_buffer);
    } else {
      self->current_wl_buffer = buffer;
    }

    // Start the actual copy
    zwp_linux_buffer_params_v1_destroy(params);
    self->active_params = nullptr;
    zwlr_screencopy_frame_v1_copy(frame, buffer);
  }

  // Buffer params failed callback
  void dmabuf_t::buffer_params_failed(
    void *data,
    struct zwp_linux_buffer_params_v1 *params
  ) {
    auto frame = static_cast<zwlr_screencopy_frame_v1 *>(data);
    auto self = static_cast<dmabuf_t *>(zwlr_screencopy_frame_v1_get_user_data(frame));

    BOOST_LOG(error) << "[wayland] Failed to create buffer from params"sv;
    self->cleanup_gbm();

    zwp_linux_buffer_params_v1_destroy(params);
    self->active_params = nullptr;
    self->finish_frame();
    self->get_next_frame()->destroy();
    self->status = REINIT;
  }

  // Ready callback
  void dmabuf_t::ready(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t tv_sec_hi,
    std::uint32_t tv_sec_lo,
    std::uint32_t tv_nsec
  ) {
    // Frame is ready for use, GBM buffer now contains screen content
    current_frame->destroy();
    current_frame = get_next_frame();
    current_frame->y_invert = y_invert;
    if (prepared_buffer) {
      current_frame->buffer = prepared_buffer->buffer;
    }

    std::uint64_t sec = (std::uint64_t(tv_sec_hi) << 32) | tv_sec_lo;
    auto ready_ts = std::chrono::seconds(sec) + std::chrono::nanoseconds(tv_nsec);
    current_frame->frame_timestamp = std::chrono::steady_clock::time_point {
      std::chrono::duration_cast<std::chrono::steady_clock::duration>(ready_ts)
    };

    // Plane descriptors keep the storage alive for the encoder. Only pooled
    // imports retain their Wayland proxy for a future copy.
    cleanup_gbm();

    finish_frame();
    status = READY;
  }

  // Failed callback
  void dmabuf_t::failed(zwlr_screencopy_frame_v1 *frame) {
    BOOST_LOG(error) << "[wayland] Frame capture failed"sv;

    // Clean up resources
    cleanup_gbm();
    auto next_frame = get_next_frame();
    next_frame->destroy();

    finish_frame();
    status = REINIT;
  }

  // Only called if using zwlr_screencopy_frame_v1_copy_with_damage()
  void dmabuf_t::damage(
    zwlr_screencopy_frame_v1 *frame,
    std::uint32_t x,
    std::uint32_t y,
    std::uint32_t width,
    std::uint32_t height
  ) {};

  void frame_t::destroy() {
    buffer.reset();
    for (auto x = 0; x < 4; ++x) {
      if (sd.fds[x] >= 0) {
        close(sd.fds[x]);

        sd.fds[x] = -1;
      }
    }
  }

  frame_t::frame_t() {
    // File descriptors aren't open
    std::fill_n(sd.fds, 4, -1);
  };

  /**
   * @brief Refresh the monitor list reported by the display server.
   */
  std::vector<std::unique_ptr<monitor_t>> monitors(const char *display_name) {
    display_t display;

    if (display.init(display_name)) {
      return {};
    }

    interface_t interface;
    interface.listen(display.registry());

    display.roundtrip();

    if (!interface[interface_t::XDG_OUTPUT]) {
      BOOST_LOG(error) << "[wayland] Missing Wayland wire XDG_OUTPUT"sv;
      return {};
    }

    for (auto &monitor : interface.monitors) {
      monitor->listen(interface.output_manager);
    }

    display.roundtrip();

    // Only the snapshot of the monitor metadata outlives this connection.
    for (auto &monitor : interface.monitors) {
      monitor->detach();
    }
    return std::move(interface.monitors);
  }

  static bool validate() {
    display_t display;

    return display.init() == 0;
  }

  /**
   * @brief Initialize Wayland registry interfaces required for capture.
   */
  int init() {
    static bool validated = validate();

    return !validated;
  }

}  // namespace wl

#pragma GCC diagnostic pop
