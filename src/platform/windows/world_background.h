/**
 * @file src/platform/windows/world_background.h
 * @brief Declarations for the Windows 3D world desktop background.
 */
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace world_background {
  std::filesystem::path worlds_directory();
  std::optional<std::filesystem::path> find_model_file(const std::filesystem::path &directory);
  void recover();
  void start(int stream_fps);
  void stop();
  std::string status();

  bool camera_mode_enabled();
  bool toggle_camera_mode();
  void camera_key_event(std::uint16_t key_code, bool pressed);
  void camera_mouse_motion(int delta_x, int delta_y);
  void camera_mouse_button(unsigned int button, bool pressed);
  void camera_scroll(int delta);
  bool reset_camera();
  std::optional<std::array<float, 3>> camera_position();
  void update_phone_camera_frame(const void *bytes, std::size_t size);
  void clear_phone_camera_frame();
  bool phone_camera_feed_active();
}  // namespace world_background
