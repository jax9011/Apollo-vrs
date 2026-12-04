/**
 * @file src/platform/windows/world_background.cpp
 * @brief Windows 3D world desktop background rendering and recovery.
 */
#define NOMINMAX

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <objbase.h>
#include <wincodec.h>

#include <boost/algorithm/string.hpp>
#define CGLTF_IMPLEMENTATION
#include <cgltf.h>
#undef CGLTF_IMPLEMENTATION

#include <nlohmann/json.hpp>

#include "src/config.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/platform/windows/misc.h"
#include "src/platform/windows/world_background.h"

using namespace std::literals;

namespace world_background {
  namespace {
    constexpr auto state_file_name = "world_background.state";
    constexpr auto window_class_name = L"ApolloWorldBackgroundWindow";
    constexpr std::size_t max_scene_depth = 128;

    std::mutex phone_camera_mutex;
    std::vector<std::uint8_t> phone_camera_frame;
    std::chrono::steady_clock::time_point phone_camera_last_frame;

    struct camera_t {
      std::array<float, 3> position {0.0f, 0.0f, 3.0f};
      float yaw {3.14159265f};
      float pitch {};
      float speed {3.0f};
      float fov {60.0f};
      bool forward {};
      bool backward {};
      bool left {};
      bool right {};
      bool down {};
      bool up {};
      bool fast {};
      bool dragging {};
    };

    std::mutex camera_mutex;
    camera_t camera;
    std::atomic<bool> camera_mode {};
    std::atomic<bool> renderer_running {};
    enum class renderer_state_e {
      stopped,
      disabled,
      starting,
      running,
      failed
    };
    std::atomic<renderer_state_e> renderer_state {renderer_state_e::stopped};
    std::mutex renderer_error_mutex;
    std::string renderer_error;

    void set_renderer_failure(const std::string &reason) {
      {
        std::lock_guard lock(renderer_error_mutex);
        renderer_error = reason;
      }
      renderer_state.store(renderer_state_e::failed);
    }

    std::string current_desktop_name() {
      const auto desktop = GetThreadDesktop(GetCurrentThreadId());
      std::array<wchar_t, 256> name {};
      DWORD bytes_needed {};
      if (!desktop || !GetUserObjectInformationW(desktop, UOI_NAME, name.data(), sizeof(name), &bytes_needed)) {
        return "unknown";
      }
      return platf::to_utf8(name.data());
    }

    struct desktop_state_t {
      std::wstring wallpaper;
      RECT work_area {};
      std::vector<bool> primary_taskbar_visibility;
      std::vector<bool> secondary_taskbar_visibility;
    };

    struct vertex_t {
      float position[3];
      float normal[3];
      float uv[2];
    };

    struct draw_t {
      ID3D11Buffer *vertices {};
      ID3D11Buffer *indices {};
      ID3D11ShaderResourceView *texture {};
      ID3D11Buffer *material {};
      UINT index_count {};
    };

    struct material_t {
      float color[4] {1.0f, 1.0f, 1.0f, 1.0f};
    };

    struct scene_constants_t {
      float view_projection[16] {};
      float light_direction[4] {0.4f, -0.8f, -0.5f, 0.0f};
    };

    struct material_constants_t {
      float base_color[4] {};
    };

    template<typename T>
    void release(T *&resource) {
      if (resource) {
        resource->Release();
        resource = nullptr;
      }
    }

    std::wstring widen(const std::string &value) {
      return platf::from_utf8(value);
    }

    std::filesystem::path state_file_path() {
      return platf::appdata() / state_file_name;
    }

    std::vector<HWND> windows_by_class(const wchar_t *class_name) {
      std::vector<HWND> windows;
      for (HWND window = FindWindowW(class_name, nullptr); window; window = FindWindowExW(nullptr, window, class_name, nullptr)) {
        windows.push_back(window);
      }
      return windows;
    }

    desktop_state_t capture_desktop_state() {
      desktop_state_t state;
      std::array<wchar_t, MAX_PATH> wallpaper {};
      if (SystemParametersInfoW(SPI_GETDESKWALLPAPER, static_cast<UINT>(wallpaper.size()), wallpaper.data(), 0)) {
        state.wallpaper = wallpaper.data();
      } else {
        throw std::runtime_error("Unable to read the current desktop wallpaper");
      }

      if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &state.work_area, 0)) {
        throw std::runtime_error("Unable to read the desktop work area");
      }

      for (auto window : windows_by_class(L"Shell_TrayWnd")) {
        state.primary_taskbar_visibility.push_back(IsWindowVisible(window) != FALSE);
      }
      for (auto window : windows_by_class(L"Shell_SecondaryTrayWnd")) {
        state.secondary_taskbar_visibility.push_back(IsWindowVisible(window) != FALSE);
      }
      if (config::world_background.hide_taskbar && state.primary_taskbar_visibility.empty()) {
        throw std::runtime_error("Unable to find the primary taskbar");
      }
      return state;
    }

    nlohmann::json serialize_state(const desktop_state_t &state) {
      return {
        {"wallpaper", platf::to_utf8(state.wallpaper)},
        {"work_area", {state.work_area.left, state.work_area.top, state.work_area.right, state.work_area.bottom}},
        {"primary_taskbar_visibility", state.primary_taskbar_visibility},
        {"secondary_taskbar_visibility", state.secondary_taskbar_visibility}
      };
    }

    desktop_state_t deserialize_state(const nlohmann::json &value) {
      desktop_state_t state;
      state.wallpaper = widen(value.at("wallpaper").get<std::string>());
      const auto &work_area = value.at("work_area");
      if (!work_area.is_array() || work_area.size() != 4) {
        throw std::runtime_error("Invalid work area in recovery state");
      }
      state.work_area = {
        work_area.at(0).get<LONG>(),
        work_area.at(1).get<LONG>(),
        work_area.at(2).get<LONG>(),
        work_area.at(3).get<LONG>()
      };
      state.primary_taskbar_visibility = value.at("primary_taskbar_visibility").get<std::vector<bool>>();
      state.secondary_taskbar_visibility = value.at("secondary_taskbar_visibility").get<std::vector<bool>>();
      return state;
    }

    bool write_recovery_state(const desktop_state_t &state) {
      const auto path = state_file_path();
      const auto temporary_path = path.wstring() + L".tmp";
      {
        std::ofstream output(std::filesystem::path {temporary_path}, std::ios::binary | std::ios::trunc);
        const auto contents = serialize_state(state).dump();
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!output) {
          BOOST_LOG(error) << "3D World: Unable to write crash recovery state";
          return false;
        }
      }
      if (!MoveFileExW(temporary_path.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        BOOST_LOG(error) << "3D World: Unable to install crash recovery state: "sv << GetLastError();
        std::error_code ec;
        std::filesystem::remove(temporary_path, ec);
        return false;
      }
      return true;
    }

    bool restore_desktop_state(const desktop_state_t &state) {
      bool success = true;
      const auto restore_windows = [](const wchar_t *class_name, const std::vector<bool> &visibility) {
        auto windows = windows_by_class(class_name);
        if (windows.size() < visibility.size()) {
          return false;
        }
        for (std::size_t index = 0; index < windows.size(); ++index) {
          const bool was_visible = index < visibility.size() ? visibility[index] : true;
          ShowWindow(windows[index], was_visible ? SW_SHOW : SW_HIDE);
        }
        return true;
      };

      if (!restore_windows(L"Shell_TrayWnd", state.primary_taskbar_visibility)) {
        BOOST_LOG(error) << "3D World: Unable to restore the primary taskbar state";
        success = false;
      }
      if (!restore_windows(L"Shell_SecondaryTrayWnd", state.secondary_taskbar_visibility)) {
        BOOST_LOG(error) << "3D World: Unable to restore secondary taskbar state";
        success = false;
      }
      if (!SystemParametersInfoW(SPI_SETWORKAREA, 0, const_cast<RECT *>(&state.work_area), SPIF_SENDCHANGE)) {
        BOOST_LOG(error) << "3D World: Unable to restore the desktop work area: "sv << GetLastError();
        success = false;
      }
      if (!SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, const_cast<wchar_t *>(state.wallpaper.c_str()), SPIF_SENDCHANGE)) {
        BOOST_LOG(error) << "3D World: Unable to restore the desktop wallpaper: "sv << GetLastError();
        success = false;
      }
      return success;
    }

    void hide_taskbars() {
      for (auto window : windows_by_class(L"Shell_TrayWnd")) {
        ShowWindow(window, SW_HIDE);
      }
      for (auto window : windows_by_class(L"Shell_SecondaryTrayWnd")) {
        ShowWindow(window, SW_HIDE);
      }
    }

    void expand_work_area() {
      RECT full_area {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
      if (!SystemParametersInfoW(SPI_SETWORKAREA, 0, &full_area, SPIF_SENDCHANGE)) {
        throw std::runtime_error("Unable to expand the desktop work area");
      }
    }

    HWND find_worker_window() {
      HWND program_manager = FindWindowW(L"Progman", nullptr);
      if (!program_manager) {
        BOOST_LOG(error) << "3D World: WorkerW lookup failed: Progman was not found";
        throw std::runtime_error("Unable to find Progman");
      }
      BOOST_LOG(info) << "3D World: WorkerW lookup found Progman";
      DWORD_PTR result {};
      if (!SendMessageTimeoutW(program_manager, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result)) {
        BOOST_LOG(warning) << "3D World: Progman did not respond to the WorkerW creation message: "sv << GetLastError();
      }

      HWND worker = nullptr;
      bool found_after_desktop_view = false;
      struct worker_search_t {
        HWND *worker;
        bool *found_after_desktop_view;
      } search {&worker, &found_after_desktop_view};
      EnumWindows(
        [](HWND window, LPARAM parameter) -> BOOL {
          auto *result = reinterpret_cast<worker_search_t *>(parameter);
          auto desktop_view = FindWindowExW(window, nullptr, L"SHELLDLL_DefView", nullptr);
          if (desktop_view) {
            auto next_worker = FindWindowExW(nullptr, window, L"WorkerW", nullptr);
            if (next_worker) {
              *result->worker = next_worker;
              *result->found_after_desktop_view = true;
              return FALSE;
            }
          }
          return TRUE;
        },
        reinterpret_cast<LPARAM>(&search)
      );
      if (!worker) {
        worker = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr);
        if (worker) {
          BOOST_LOG(warning) << "3D World: WorkerW lookup is using the first WorkerW fallback; "
                             << "its relationship to SHELLDLL_DefView was not found";
        }
      } else if (found_after_desktop_view) {
        BOOST_LOG(info) << "3D World: WorkerW lookup found the window following SHELLDLL_DefView";
      }
      if (!worker) {
        BOOST_LOG(error) << "3D World: WorkerW lookup failed: no desktop WorkerW window was found";
        throw std::runtime_error("Unable to find the desktop WorkerW window");
      }
      BOOST_LOG(info) << "3D World: WorkerW lookup found desktop window "sv << static_cast<const void *>(worker);
      return worker;
    }

    std::array<float, 3> parse_camera_position(const std::string &text) {
      std::array<float, 3> result {0.0f, 0.0f, 3.0f};
      float x, y, z;
      if (std::sscanf(text.c_str(), "%f,%f,%f", &x, &y, &z) == 3 &&
          std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
        result = {x, y, z};
      } else {
        BOOST_LOG(warning) << "3D World: Invalid camera start position; using the default";
      }
      return result;
    }

    camera_t initial_camera() {
      camera_t result;
      result.position = parse_camera_position(config::world_background.camera_start_position);
      result.speed = static_cast<float>(config::world_background.camera_speed);
      result.fov = static_cast<float>(config::world_background.fov);
      return result;
    }

    struct vec3_t {
      float x;
      float y;
      float z;
    };

    vec3_t operator+(vec3_t lhs, vec3_t rhs) {
      return {lhs.x + rhs.x, lhs.y + rhs.y, lhs.z + rhs.z};
    }

    vec3_t operator-(vec3_t lhs, vec3_t rhs) {
      return {lhs.x - rhs.x, lhs.y - rhs.y, lhs.z - rhs.z};
    }

    vec3_t operator*(vec3_t value, float scalar) {
      return {value.x * scalar, value.y * scalar, value.z * scalar};
    }

    float dot(vec3_t lhs, vec3_t rhs) {
      return lhs.x * rhs.x + lhs.y * rhs.y + lhs.z * rhs.z;
    }

    vec3_t cross(vec3_t lhs, vec3_t rhs) {
      return {
        lhs.y * rhs.z - lhs.z * rhs.y,
        lhs.z * rhs.x - lhs.x * rhs.z,
        lhs.x * rhs.y - lhs.y * rhs.x
      };
    }

    vec3_t normalize(vec3_t value) {
      const auto length = std::sqrt(dot(value, value));
      if (length <= 0.00001f) {
        return {};
      }
      return value * (1.0f / length);
    }

    using matrix_t = std::array<float, 16>;

    matrix_t multiply(const matrix_t &left, const matrix_t &right) {
      matrix_t result {};
      for (int row = 0; row < 4; ++row) {
        for (int column = 0; column < 4; ++column) {
          for (int index = 0; index < 4; ++index) {
            result[row * 4 + column] += left[row * 4 + index] * right[index * 4 + column];
          }
        }
      }
      return result;
    }

    matrix_t view_projection(const camera_t &state, float aspect_ratio) {
      const float cos_pitch = std::cos(state.pitch);
      const vec3_t forward {
        std::sin(state.yaw) * cos_pitch,
        std::sin(state.pitch),
        std::cos(state.yaw) * cos_pitch
      };
      const vec3_t right = normalize(cross(forward, {0.0f, 1.0f, 0.0f}));
      const vec3_t up = normalize(cross(right, forward));
      const vec3_t eye {state.position[0], state.position[1], state.position[2]};

      matrix_t view {
        right.x, up.x, -forward.x, 0.0f,
        right.y, up.y, -forward.y, 0.0f,
        right.z, up.z, -forward.z, 0.0f,
        -dot(eye, right), -dot(eye, up), dot(eye, forward), 1.0f
      };

      const float f = 1.0f / std::tan(state.fov * 0.00872664626f);
      constexpr float near_plane = 0.01f;
      constexpr float far_plane = 10000.0f;
      matrix_t projection {
        f / aspect_ratio, 0.0f, 0.0f, 0.0f,
        0.0f, f, 0.0f, 0.0f,
        0.0f, 0.0f, far_plane / (far_plane - near_plane), 1.0f,
        0.0f, 0.0f, -near_plane * far_plane / (far_plane - near_plane), 0.0f
      };
      return multiply(view, projection);
    }

    void check_hr(HRESULT result, const char *action) {
      if (FAILED(result)) {
        throw std::runtime_error(std::string {action} + " failed (HRESULT " + std::to_string(static_cast<unsigned long>(result)) + ")");
      }
    }

    class com_apartment_t {
    public:
      com_apartment_t() {
        const auto result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (result == RPC_E_CHANGED_MODE) {
          BOOST_LOG(info) << "3D World: Renderer thread already has a COM apartment with a different model";
          return;
        }
        check_hr(result, "CoInitializeEx");
        initialized = true;
      }

      ~com_apartment_t() {
        if (initialized) {
          CoUninitialize();
        }
      }

    private:
      bool initialized {};
    };

    const char *vertex_shader_source = R"(
      cbuffer SceneConstants : register(b0) {
        row_major float4x4 viewProjection;
        float4 lightDirection;
      };
      struct VertexInput {
        float3 position : POSITION;
        float3 normal : NORMAL;
        float2 uv : TEXCOORD0;
      };
      struct PixelInput {
        float4 position : SV_POSITION;
        float3 normal : NORMAL;
        float2 uv : TEXCOORD0;
      };
      PixelInput main(VertexInput input) {
        PixelInput output;
        output.position = mul(float4(input.position, 1.0), viewProjection);
        output.normal = input.normal;
        output.uv = input.uv;
        return output;
      }
    )";

    const char *pixel_shader_source = R"(
      cbuffer MaterialConstants : register(b1) {
        float4 baseColor;
      };
      Texture2D baseColorTexture : register(t0);
      SamplerState baseColorSampler : register(s0);
      struct PixelInput {
        float4 position : SV_POSITION;
        float3 normal : NORMAL;
        float2 uv : TEXCOORD0;
      };
      float4 main(PixelInput input) : SV_TARGET {
        float3 light = normalize(float3(0.4, 0.8, 0.5));
        float lighting = max(0.2, dot(normalize(input.normal), light));
        return baseColorTexture.Sample(baseColorSampler, input.uv) * baseColor * float4(lighting, lighting, lighting, 1.0);
      }
    )";

    class renderer_t {
    public:
      explicit renderer_t(int stream_fps):
          stream_fps {stream_fps},
          stop_requested {false} {
      }

      ~renderer_t() {
        stop();
        release_resources();
      }

      void start() {
        worker = std::thread([this]() {
          run();
        });
      }

      void stop() {
        stop_requested.store(true);
        if (worker.joinable()) {
          worker.join();
        }
      }

    private:
      void run() {
        bool state_written = false;
        bool failed = false;
        try {
          com_apartment_t com_apartment;
          BOOST_LOG(info) << "3D World: Switching renderer thread to the interactive desktop";
          if (!platf::syncThreadDesktop()) {
            throw std::runtime_error("Unable to switch the renderer to the interactive desktop");
          }
          DWORD session_id {};
          const auto session_known = ProcessIdToSessionId(GetCurrentProcessId(), &session_id) != FALSE;
          BOOST_LOG(info) << "3D World: Renderer thread desktop is ["sv << current_desktop_name()
                         << "], Windows session "sv << (session_known ? std::to_string(session_id) : "unknown");
          create_window_and_device();
          load_world();

          desktop_state = capture_desktop_state();
          if (!write_recovery_state(desktop_state)) {
            throw std::runtime_error("Unable to create the desktop recovery state");
          }
          state_written = true;

          attach_to_desktop();
          apply_desktop_changes();
          renderer_running.store(true);
          render_loop();
          BOOST_LOG(info) << "3D World: Render loop stopped";
        }
        catch (const std::exception &e) {
          BOOST_LOG(error) << "3D World: "sv << e.what();
          failed = true;
          set_renderer_failure(e.what());
        }

        renderer_running.store(false);
        camera_mode.store(false);
        destroy_window();
        if (state_written) {
          if (!restore_desktop_state(desktop_state)) {
            BOOST_LOG(error) << "3D World: Desktop restoration failed; recovery state retained";
            if (!failed) {
              set_renderer_failure("Desktop restoration failed; recovery state retained");
            }
          } else {
            remove_recovery_state();
          }
        }
        if (!failed && renderer_state.load() != renderer_state_e::failed) {
          renderer_state.store(renderer_state_e::stopped);
        }
      }

      void load_world() {
        const auto &world_name = config::world_background.selected_world;
        BOOST_LOG(info) << "3D World: Selected world ["sv << world_name << "] in ["sv << worlds_directory() << ']';
        const std::filesystem::path file_name {world_name};
        if (world_name.empty() || file_name.filename() != file_name || file_name == "." || file_name == "..") {
          throw std::runtime_error("The selected world filename is invalid");
        }

        auto world_folder = worlds_directory();
        std::filesystem::path file_path;
        if (boost::iequals(file_name.extension().string(), ".glb")) {
          file_path = worlds_directory() / file_name;
        } else {
          world_folder /= file_name;
          const auto model_file = find_model_file(world_folder);
          if (!model_file) {
            throw std::runtime_error("The selected world directory contains no GLB or GLTF model");
          }
          file_path = *model_file;
        }
        world_folder = file_path.parent_path();
        BOOST_LOG(info) << "3D World: Loading world file ["sv << file_path << ']';
        std::ifstream input(file_path, std::ios::binary);
        if (!input) {
          throw std::runtime_error("Unable to open the selected world");
        }
        std::string contents {std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {}};
        if (contents.empty()) {
          throw std::runtime_error("The selected world is empty");
        }

        cgltf_options options {};
        options.type = boost::iequals(file_path.extension().string(), ".glb") ? cgltf_file_type_glb : cgltf_file_type_gltf;
        cgltf_data *data = nullptr;
        auto result = cgltf_parse(&options, contents.data(), contents.size(), &data);
        BOOST_LOG(info) << "3D World: GLB/GLTF parse result for ["sv << file_path << "] is "sv
                        << static_cast<int>(result);
        if (result != cgltf_result_success || !data) {
          throw std::runtime_error("cgltf could not parse the selected GLB world");
        }
        const auto data_guard = std::unique_ptr<cgltf_data, decltype(&cgltf_free)> {data, cgltf_free};
        for (cgltf_size index = 0; index < data->buffers_count; ++index) {
          if (data->buffers[index].uri && data->buffers[index].uri[0] != '\0') {
            const std::string uri {data->buffers[index].uri};
            if (uri.find("://") != std::string::npos || uri.find("data:") == 0 ||
                uri.find('\\') != std::string::npos || uri.find("..") != std::string::npos ||
                uri.find(':') != std::string::npos || uri.front() == '/') {
              throw std::runtime_error("The world references an unsafe external buffer");
            }
            const auto resolved = std::filesystem::weakly_canonical(world_folder / uri);
            auto folder = std::filesystem::weakly_canonical(world_folder);
            auto relative = std::filesystem::relative(resolved, folder);
            if (relative.empty() || *relative.begin() == "..") {
              throw std::runtime_error("The world references a buffer outside its folder");
            }
          }
        }
        for (cgltf_size index = 0; index < data->images_count; ++index) {
          const auto uri = data->images[index].uri;
          if (uri && uri[0] != '\0') {
            const std::string image_uri {uri};
            if (image_uri.find("://") != std::string::npos || image_uri.find("data:") == 0 ||
                image_uri.find('\\') != std::string::npos || image_uri.find("..") != std::string::npos ||
                image_uri.find(':') != std::string::npos || image_uri.front() == '/') {
              throw std::runtime_error("The world references an unsafe external texture");
            }
            const auto resolved = std::filesystem::weakly_canonical(world_folder / image_uri);
            auto folder = std::filesystem::weakly_canonical(world_folder);
            auto relative = std::filesystem::relative(resolved, folder);
            if (relative.empty() || *relative.begin() == "..") {
              throw std::runtime_error("The world references a texture outside its folder");
            }
          }
        }
        result = cgltf_load_buffers(&options, data, file_path.string().c_str());
        const auto validation_result = result == cgltf_result_success ? cgltf_validate(data) : result;
        BOOST_LOG(info) << "3D World: Buffer load result="sv << static_cast<int>(result)
                        << ", validation result="sv << static_cast<int>(validation_result);
        if (result != cgltf_result_success || validation_result != cgltf_result_success) {
          throw std::runtime_error("The selected GLB world has invalid or incomplete data");
        }

        if (!data->scene && data->scenes_count == 0) {
          throw std::runtime_error("The selected GLB world contains no scene");
        }
        const auto scene = data->scene ? data->scene : &data->scenes[0];
        for (cgltf_size index = 0; index < scene->nodes_count; ++index) {
          load_node(data, scene->nodes[index], 0, world_folder);
        }
        if (draws.empty()) {
          throw std::runtime_error("The selected GLB world contains no triangle meshes");
        }
        BOOST_LOG(info) << "3D World: Loaded world ["sv << file_path << "] with "sv << draws.size() << " draw(s)";
      }

      void load_node(cgltf_data *data, cgltf_node *node, std::size_t depth, const std::filesystem::path &world_folder) {
        if (depth > max_scene_depth) {
          throw std::runtime_error("The GLB scene hierarchy is too deep");
        }
        if (node->mesh) {
          float transform[16];
          cgltf_node_transform_world(node, transform);
          for (cgltf_size primitive_index = 0; primitive_index < node->mesh->primitives_count; ++primitive_index) {
            const auto &primitive = node->mesh->primitives[primitive_index];
            if (primitive.type != cgltf_primitive_type_triangles) {
              BOOST_LOG(warning) << "3D World: Skipping a non-triangle mesh primitive";
              continue;
            }
            load_primitive(data, primitive, transform, world_folder);
          }
        }
        for (cgltf_size index = 0; index < node->children_count; ++index) {
          load_node(data, node->children[index], depth + 1, world_folder);
        }
      }

      void load_primitive(cgltf_data *data, const cgltf_primitive &primitive, const float transform[16], const std::filesystem::path &world_folder) {
        const cgltf_accessor *positions = nullptr;
        const cgltf_accessor *normals = nullptr;
        const cgltf_accessor *texcoords = nullptr;
        for (cgltf_size index = 0; index < primitive.attributes_count; ++index) {
          const auto &attribute = primitive.attributes[index];
          if (attribute.type == cgltf_attribute_type_position) {
            positions = attribute.data;
          } else if (attribute.type == cgltf_attribute_type_normal) {
            normals = attribute.data;
          } else if (attribute.type == cgltf_attribute_type_texcoord && attribute.index == 0) {
            texcoords = attribute.data;
          }
        }
        if (!positions || positions->type != cgltf_type_vec3 || positions->count > UINT_MAX / sizeof(vertex_t)) {
          BOOST_LOG(warning) << "3D World: Skipping a mesh primitive with missing, invalid, or oversized positions";
          return;
        }

        std::vector<float> source_positions(positions->count * 3);
        cgltf_accessor_unpack_floats(positions, source_positions.data(), source_positions.size());
        std::vector<float> source_normals;
        if (normals && normals->count == positions->count) {
          source_normals.resize(positions->count * 3);
          cgltf_accessor_unpack_floats(normals, source_normals.data(), source_normals.size());
        }
        std::vector<float> source_uvs;
        if (texcoords && texcoords->count == positions->count) {
          source_uvs.resize(positions->count * 2);
          cgltf_accessor_unpack_floats(texcoords, source_uvs.data(), source_uvs.size());
        }

        std::vector<vertex_t> vertices(positions->count);
        for (cgltf_size index = 0; index < positions->count; ++index) {
          const auto x = source_positions[index * 3];
          const auto y = source_positions[index * 3 + 1];
          const auto z = source_positions[index * 3 + 2];
          vertices[index].position[0] = transform[0] * x + transform[4] * y + transform[8] * z + transform[12];
          vertices[index].position[1] = transform[1] * x + transform[5] * y + transform[9] * z + transform[13];
          vertices[index].position[2] = transform[2] * x + transform[6] * y + transform[10] * z + transform[14];
          if (!source_normals.empty()) {
            vertices[index].normal[0] = transform[0] * source_normals[index * 3] + transform[4] * source_normals[index * 3 + 1] + transform[8] * source_normals[index * 3 + 2];
            vertices[index].normal[1] = transform[1] * source_normals[index * 3] + transform[5] * source_normals[index * 3 + 1] + transform[9] * source_normals[index * 3 + 2];
            vertices[index].normal[2] = transform[2] * source_normals[index * 3] + transform[6] * source_normals[index * 3 + 1] + transform[10] * source_normals[index * 3 + 2];
          } else {
            vertices[index].normal[0] = 0.0f;
            vertices[index].normal[1] = 1.0f;
            vertices[index].normal[2] = 0.0f;
          }
          if (!source_uvs.empty()) {
            vertices[index].uv[0] = source_uvs[index * 2];
            vertices[index].uv[1] = source_uvs[index * 2 + 1];
          } else {
            vertices[index].uv[0] = 0.0f;
            vertices[index].uv[1] = 0.0f;
          }
        }

        std::vector<std::uint32_t> indices;
        const auto index_count = primitive.indices ? primitive.indices->count : positions->count;
        if (index_count > UINT_MAX / sizeof(std::uint32_t)) {
          BOOST_LOG(warning) << "3D World: Skipping an oversized mesh primitive";
          return;
        }
        indices.resize(index_count);
        for (cgltf_size index = 0; index < index_count; ++index) {
          const auto source_index = primitive.indices ? cgltf_accessor_read_index(primitive.indices, index) : index;
          if (source_index >= vertices.size()) {
            throw std::runtime_error("The GLB mesh contains an out-of-range vertex index");
          }
          indices[index] = static_cast<std::uint32_t>(source_index);
        }
        if (indices.empty() || indices.size() % 3 != 0) {
          BOOST_LOG(warning) << "3D World: Skipping a mesh primitive with an invalid triangle index count";
          return;
        }

        draws.emplace_back();
        auto &draw = draws.back();
        D3D11_BUFFER_DESC buffer_desc {};
        buffer_desc.Usage = D3D11_USAGE_DEFAULT;
        buffer_desc.ByteWidth = static_cast<UINT>(vertices.size() * sizeof(vertex_t));
        buffer_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA vertex_data {};
        vertex_data.pSysMem = vertices.data();
        check_hr(device->CreateBuffer(&buffer_desc, &vertex_data, &draw.vertices), "CreateBuffer(vertex)");

        buffer_desc.ByteWidth = static_cast<UINT>(indices.size() * sizeof(std::uint32_t));
        buffer_desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA index_data {};
        index_data.pSysMem = indices.data();
        check_hr(device->CreateBuffer(&buffer_desc, &index_data, &draw.indices), "CreateBuffer(index)");
        draw.index_count = static_cast<UINT>(indices.size());

        material_t material;
        if (primitive.material && primitive.material->has_pbr_metallic_roughness) {
          std::copy(
            std::begin(primitive.material->pbr_metallic_roughness.base_color_factor),
            std::end(primitive.material->pbr_metallic_roughness.base_color_factor),
            material.color
          );
          const auto texture = primitive.material->pbr_metallic_roughness.base_color_texture.texture;
          if (texture && texture->image) {
            draw.texture = load_texture(texture->image, world_folder);
          }
        }

        material_constants_t constants;
        std::copy(std::begin(material.color), std::end(material.color), constants.base_color);
        buffer_desc = {};
        buffer_desc.Usage = D3D11_USAGE_DEFAULT;
        buffer_desc.ByteWidth = sizeof(constants);
        buffer_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA material_data {};
        material_data.pSysMem = &constants;
        check_hr(device->CreateBuffer(&buffer_desc, &material_data, &draw.material), "CreateBuffer(material)");
      }

      ID3D11ShaderResourceView *load_texture(const cgltf_image *image, const std::filesystem::path &world_folder) {
        const BYTE *bytes = nullptr;
        std::vector<BYTE> file_bytes;
        std::size_t byte_count = 0;
        if (image->uri && image->uri[0] != '\0') {
          const auto resolved = std::filesystem::weakly_canonical(world_folder / image->uri);
          std::ifstream input(resolved, std::ios::binary);
          file_bytes.assign(std::istreambuf_iterator<char> {input}, std::istreambuf_iterator<char> {});
          if (!input && file_bytes.empty()) {
            BOOST_LOG(warning) << "3D World: Skipping a missing base-color texture";
            return nullptr;
          }
          bytes = file_bytes.data();
          byte_count = file_bytes.size();
        } else if (image->buffer_view && image->buffer_view->buffer && image->buffer_view->buffer->data) {
          const auto *buffer_view = image->buffer_view;
          if (buffer_view->offset > buffer_view->buffer->size ||
              buffer_view->size > buffer_view->buffer->size - buffer_view->offset ||
              buffer_view->size > UINT_MAX) {
            BOOST_LOG(warning) << "3D World: Skipping an invalid base-color texture";
            return nullptr;
          }
          bytes = static_cast<const BYTE *>(buffer_view->buffer->data) + buffer_view->offset;
          byte_count = buffer_view->size;
        } else {
          BOOST_LOG(warning) << "3D World: Skipping an unsupported base-color texture";
          return nullptr;
        }
        auto *factory = static_cast<IWICImagingFactory *>(nullptr);
        check_hr(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)), "CoCreateInstance(WIC)");
        IWICStream *stream = nullptr;
        IWICBitmapDecoder *decoder = nullptr;
        IWICBitmapFrameDecode *frame = nullptr;
        IWICFormatConverter *converter = nullptr;
        ID3D11Texture2D *texture = nullptr;
        ID3D11ShaderResourceView *view = nullptr;
        const auto cleanup = [&]() {
          release(view);
          release(texture);
          release(converter);
          release(frame);
          release(decoder);
          release(stream);
          release(factory);
        };

        try {
          check_hr(factory->CreateStream(&stream), "WIC CreateStream");
          check_hr(stream->InitializeFromMemory(const_cast<BYTE *>(bytes), static_cast<DWORD>(byte_count)), "WIC InitializeFromMemory");
          check_hr(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder), "WIC CreateDecoderFromStream");
          check_hr(decoder->GetFrame(0, &frame), "WIC GetFrame");
          check_hr(factory->CreateFormatConverter(&converter), "WIC CreateFormatConverter");
          check_hr(converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom), "WIC Initialize converter");

          UINT width = 0;
          UINT height = 0;
          check_hr(converter->GetSize(&width, &height), "WIC GetSize");
          if (width == 0 || height == 0 || width > UINT_MAX / 4 || height > UINT_MAX / (width * 4)) {
            throw std::runtime_error("The GLB contains an invalid texture size");
          }
          std::vector<BYTE> pixels(static_cast<std::size_t>(width) * height * 4);
          check_hr(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()), "WIC CopyPixels");

          D3D11_TEXTURE2D_DESC texture_desc {};
          texture_desc.Width = width;
          texture_desc.Height = height;
          texture_desc.MipLevels = 1;
          texture_desc.ArraySize = 1;
          texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
          texture_desc.SampleDesc.Count = 1;
          texture_desc.Usage = D3D11_USAGE_DEFAULT;
          texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
          D3D11_SUBRESOURCE_DATA image_data {};
          image_data.pSysMem = pixels.data();
          image_data.SysMemPitch = width * 4;
          check_hr(device->CreateTexture2D(&texture_desc, &image_data, &texture), "CreateTexture2D");
          check_hr(device->CreateShaderResourceView(texture, nullptr, &view), "CreateShaderResourceView");
        }
        catch (...) {
          cleanup();
          throw;
        }
        cleanup();
        return view;
      }

      ID3D11ShaderResourceView *load_phone_texture(const std::vector<std::uint8_t> &bytes) {
        if (bytes.empty()) return nullptr;
        auto *factory = static_cast<IWICImagingFactory *>(nullptr);
        check_hr(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)), "CoCreateInstance(WIC)");
        IWICStream *stream = nullptr;
        IWICBitmapDecoder *decoder = nullptr;
        IWICBitmapFrameDecode *frame = nullptr;
        IWICFormatConverter *converter = nullptr;
        ID3D11Texture2D *texture = nullptr;
        ID3D11ShaderResourceView *view = nullptr;
        try {
          check_hr(factory->CreateStream(&stream), "WIC CreateStream");
          check_hr(stream->InitializeFromMemory(const_cast<BYTE *>(bytes.data()), static_cast<DWORD>(bytes.size())), "WIC InitializeFromMemory");
          check_hr(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &decoder), "WIC CreateDecoderFromStream");
          check_hr(decoder->GetFrame(0, &frame), "WIC GetFrame");
          check_hr(factory->CreateFormatConverter(&converter), "WIC CreateFormatConverter");
          check_hr(converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom), "WIC Initialize converter");
          UINT width = 0;
          UINT height = 0;
          check_hr(converter->GetSize(&width, &height), "WIC GetSize");
          if (!width || !height || width > UINT_MAX / 4 || height > UINT_MAX / (width * 4)) throw std::runtime_error("Invalid phone camera frame size");
          std::vector<BYTE> pixels(static_cast<std::size_t>(width) * height * 4);
          check_hr(converter->CopyPixels(nullptr, width * 4, static_cast<UINT>(pixels.size()), pixels.data()), "WIC CopyPixels");
          D3D11_TEXTURE2D_DESC desc {};
          desc.Width = width;
          desc.Height = height;
          desc.MipLevels = 1;
          desc.ArraySize = 1;
          desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
          desc.SampleDesc.Count = 1;
          desc.Usage = D3D11_USAGE_DEFAULT;
          desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
          D3D11_SUBRESOURCE_DATA data {};
          data.pSysMem = pixels.data();
          data.SysMemPitch = width * 4;
          check_hr(device->CreateTexture2D(&desc, &data, &texture), "CreateTexture2D(phone)");
          check_hr(device->CreateShaderResourceView(texture, nullptr, &view), "CreateShaderResourceView(phone)");
        }
        catch (...) {
          release(view);
          release(texture);
          release(converter);
          release(frame);
          release(decoder);
          release(stream);
          release(factory);
          throw;
        }
        release(texture);
        release(converter);
        release(frame);
        release(decoder);
        release(stream);
        release(factory);
        return view;
      }

      void create_window_and_device() {
        BOOST_LOG(info) << "3D World: Creating renderer window on desktop ["sv << current_desktop_name() << ']';
        static std::once_flag class_registered;
        std::call_once(class_registered, []() {
          WNDCLASSEXW window_class {};
          window_class.cbSize = sizeof(window_class);
          window_class.lpfnWndProc = DefWindowProcW;
          window_class.hInstance = GetModuleHandleW(nullptr);
          window_class.lpszClassName = window_class_name;
          if (!RegisterClassExW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            throw std::runtime_error("Unable to register the world renderer window class");
          }
        });

        const auto width = static_cast<UINT>(GetSystemMetrics(SM_CXVIRTUALSCREEN));
        const auto height = static_cast<UINT>(GetSystemMetrics(SM_CYVIRTUALSCREEN));
        if (!width || !height) {
          throw std::runtime_error("The desktop has invalid dimensions");
        }

        window = CreateWindowExW(
          0,
          window_class_name,
          L"Apollo 3D World",
          WS_POPUP,
          GetSystemMetrics(SM_XVIRTUALSCREEN),
          GetSystemMetrics(SM_YVIRTUALSCREEN),
          static_cast<int>(width),
          static_cast<int>(height),
          nullptr,
          nullptr,
          GetModuleHandleW(nullptr),
          nullptr
        );
        if (!window) {
          throw std::runtime_error("Unable to create the world renderer window");
        }
        BOOST_LOG(info) << "3D World: Renderer window created "sv << static_cast<const void *>(window)
                        << " at "sv << GetSystemMetrics(SM_XVIRTUALSCREEN) << ','
                        << GetSystemMetrics(SM_YVIRTUALSCREEN) << " size "sv << width << 'x' << height;

        DXGI_SWAP_CHAIN_DESC swap_desc {};
        swap_desc.BufferCount = 2;
        swap_desc.BufferDesc.Width = width;
        swap_desc.BufferDesc.Height = height;
        swap_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        swap_desc.OutputWindow = window;
        swap_desc.SampleDesc.Count = 1;
        swap_desc.Windowed = TRUE;
        swap_desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        [[maybe_unused]] D3D_FEATURE_LEVEL feature_level {};
        const std::array feature_levels {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
        auto result = D3D11CreateDeviceAndSwapChain(
          nullptr,
          D3D_DRIVER_TYPE_HARDWARE,
          nullptr,
          D3D11_CREATE_DEVICE_BGRA_SUPPORT,
          feature_levels.data(),
          static_cast<UINT>(feature_levels.size()),
          D3D11_SDK_VERSION,
          &swap_desc,
          &swap_chain,
          &device,
          &feature_level,
          &context
        );
        auto driver_type = D3D_DRIVER_TYPE_HARDWARE;
        if (FAILED(result)) {
          BOOST_LOG(warning) << "3D World: Hardware D3D11 device creation failed with HRESULT "
                             << static_cast<unsigned long>(result) << "; trying WARP";
          driver_type = D3D_DRIVER_TYPE_WARP;
          result = D3D11CreateDeviceAndSwapChain(
            nullptr,
            D3D_DRIVER_TYPE_WARP,
            nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            feature_levels.data(),
            static_cast<UINT>(feature_levels.size()),
            D3D11_SDK_VERSION,
            &swap_desc,
            &swap_chain,
            &device,
            &feature_level,
            &context
          );
        }
        check_hr(result, "D3D11CreateDeviceAndSwapChain");
        BOOST_LOG(info) << "3D World: D3D11 device created using "
                        << (driver_type == D3D_DRIVER_TYPE_HARDWARE ? "hardware" : "WARP")
                        << " driver; feature level " << static_cast<unsigned int>(feature_level);
        BOOST_LOG(info) << "3D World: D3D11 swap chain created";

        ID3D11Texture2D *back_buffer = nullptr;
        check_hr(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)), "GetBuffer");
        result = device->CreateRenderTargetView(back_buffer, nullptr, &render_target);
        release(back_buffer);
        check_hr(result, "CreateRenderTargetView");

        D3D11_TEXTURE2D_DESC depth_desc {};
        depth_desc.Width = width;
        depth_desc.Height = height;
        depth_desc.MipLevels = 1;
        depth_desc.ArraySize = 1;
        depth_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        depth_desc.SampleDesc.Count = 1;
        depth_desc.Usage = D3D11_USAGE_DEFAULT;
        depth_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D *depth_buffer = nullptr;
        check_hr(device->CreateTexture2D(&depth_desc, nullptr, &depth_buffer), "CreateTexture2D(depth)");
        result = device->CreateDepthStencilView(depth_buffer, nullptr, &depth_view);
        release(depth_buffer);
        check_hr(result, "CreateDepthStencilView");

        compile_shaders();
        create_pipeline_state();
        create_white_texture();
      }

      void compile_shaders() {
        ID3DBlob *vertex_blob = nullptr;
        ID3DBlob *pixel_blob = nullptr;
        ID3DBlob *errors = nullptr;
        auto result = D3DCompile(vertex_shader_source, std::strlen(vertex_shader_source), nullptr, nullptr, nullptr, "main", "vs_4_0", 0, 0, &vertex_blob, &errors);
        if (FAILED(result)) {
          std::string details = errors ? static_cast<const char *>(errors->GetBufferPointer()) : "";
          release(errors);
          throw std::runtime_error("World vertex shader compilation failed: " + details);
        }
        release(errors);
        result = D3DCompile(pixel_shader_source, std::strlen(pixel_shader_source), nullptr, nullptr, nullptr, "main", "ps_4_0", 0, 0, &pixel_blob, &errors);
        if (FAILED(result)) {
          std::string details = errors ? static_cast<const char *>(errors->GetBufferPointer()) : "";
          release(errors);
          release(vertex_blob);
          throw std::runtime_error("World pixel shader compilation failed: " + details);
        }
        release(errors);

        check_hr(device->CreateVertexShader(vertex_blob->GetBufferPointer(), vertex_blob->GetBufferSize(), nullptr, &vertex_shader), "CreateVertexShader");
        check_hr(device->CreatePixelShader(pixel_blob->GetBufferPointer(), pixel_blob->GetBufferSize(), nullptr, &pixel_shader), "CreatePixelShader");
        constexpr D3D11_INPUT_ELEMENT_DESC elements[] {
          {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(vertex_t, position), D3D11_INPUT_PER_VERTEX_DATA, 0},
          {"NORMAL", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(vertex_t, normal), D3D11_INPUT_PER_VERTEX_DATA, 0},
          {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(vertex_t, uv), D3D11_INPUT_PER_VERTEX_DATA, 0}
        };
        check_hr(device->CreateInputLayout(elements, static_cast<UINT>(std::size(elements)), vertex_blob->GetBufferPointer(), vertex_blob->GetBufferSize(), &input_layout), "CreateInputLayout");
        release(vertex_blob);
        release(pixel_blob);
      }

      void create_pipeline_state() {
        D3D11_BUFFER_DESC buffer_desc {};
        buffer_desc.Usage = D3D11_USAGE_DEFAULT;
        buffer_desc.ByteWidth = sizeof(scene_constants_t);
        buffer_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        check_hr(device->CreateBuffer(&buffer_desc, nullptr, &scene_constants), "CreateBuffer(scene)");

        D3D11_SAMPLER_DESC sampler_desc {};
        sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
        sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
        sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
        check_hr(device->CreateSamplerState(&sampler_desc, &sampler), "CreateSamplerState");

        D3D11_DEPTH_STENCIL_DESC depth_desc {};
        depth_desc.DepthEnable = TRUE;
        depth_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        depth_desc.DepthFunc = D3D11_COMPARISON_LESS;
        check_hr(device->CreateDepthStencilState(&depth_desc, &depth_state), "CreateDepthStencilState");

        D3D11_BLEND_DESC blend_desc {};
        blend_desc.AlphaToCoverageEnable = FALSE;
        blend_desc.IndependentBlendEnable = FALSE;
        blend_desc.RenderTarget[0].BlendEnable = TRUE;
        blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        check_hr(device->CreateBlendState(&blend_desc, &blend_state), "CreateBlendState");

        constexpr vertex_t phone_vertices[] {
          {{-1.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f}},
          {{1.0f, -1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f}},
          {{-1.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}},
          {{1.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 0.0f}},
        };
        constexpr std::uint32_t phone_indices[] {0, 1, 2, 2, 1, 3};
        D3D11_BUFFER_DESC phone_buffer {};
        phone_buffer.Usage = D3D11_USAGE_DEFAULT;
        phone_buffer.ByteWidth = sizeof(phone_vertices);
        phone_buffer.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        D3D11_SUBRESOURCE_DATA phone_data {};
        phone_data.pSysMem = phone_vertices;
        check_hr(device->CreateBuffer(&phone_buffer, &phone_data, &phone_draw.vertices), "CreateBuffer(phone vertex)");
        phone_buffer.ByteWidth = sizeof(phone_indices);
        phone_buffer.BindFlags = D3D11_BIND_INDEX_BUFFER;
        phone_data.pSysMem = phone_indices;
        check_hr(device->CreateBuffer(&phone_buffer, &phone_data, &phone_draw.indices), "CreateBuffer(phone index)");
        phone_draw.index_count = 6;
        material_constants_t phone_material {};
        phone_material.base_color[0] = 1.0f;
        phone_material.base_color[1] = 1.0f;
        phone_material.base_color[2] = 1.0f;
        phone_material.base_color[3] = 1.0f;
        phone_buffer = {};
        phone_buffer.Usage = D3D11_USAGE_DEFAULT;
        phone_buffer.ByteWidth = sizeof(phone_material);
        phone_buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        phone_data.pSysMem = &phone_material;
        check_hr(device->CreateBuffer(&phone_buffer, &phone_data, &phone_draw.material), "CreateBuffer(phone material)");
      }

      void create_white_texture() {
        const std::array<std::uint32_t, 1> white_pixel {0xFFFFFFFF};
        D3D11_TEXTURE2D_DESC texture_desc {};
        texture_desc.Width = 1;
        texture_desc.Height = 1;
        texture_desc.MipLevels = 1;
        texture_desc.ArraySize = 1;
        texture_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        texture_desc.SampleDesc.Count = 1;
        texture_desc.Usage = D3D11_USAGE_DEFAULT;
        texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data {};
        data.pSysMem = white_pixel.data();
        data.SysMemPitch = sizeof(std::uint32_t);
        ID3D11Texture2D *texture = nullptr;
        check_hr(device->CreateTexture2D(&texture_desc, &data, &texture), "CreateTexture2D(white)");
        const auto result = device->CreateShaderResourceView(texture, nullptr, &white_texture);
        release(texture);
        check_hr(result, "CreateShaderResourceView(white)");
      }

      void attach_to_desktop() {
        const auto worker_window = find_worker_window();
        SetLastError(ERROR_SUCCESS);
        const auto old_parent = SetParent(window, worker_window);
        if (!old_parent && GetLastError() != ERROR_SUCCESS) {
          throw std::runtime_error("Unable to attach the world window to WorkerW");
        }

        const auto style = GetWindowLongPtrW(window, GWL_STYLE);
        SetLastError(ERROR_SUCCESS);
        if (!SetWindowLongPtrW(window, GWL_STYLE, (style & ~static_cast<LONG_PTR>(WS_POPUP)) | WS_CHILD | WS_VISIBLE) &&
            GetLastError() != ERROR_SUCCESS) {
          throw std::runtime_error("Unable to set the world window style");
        }
        if (config::world_background.opacity < 1.0) {
          const auto ex_style = GetWindowLongPtrW(window, GWL_EXSTYLE);
          SetWindowLongPtrW(window, GWL_EXSTYLE, ex_style | WS_EX_LAYERED | WS_EX_COMPOSITED | WS_EX_NOACTIVATE);
          const auto alpha = static_cast<BYTE>(std::clamp(config::world_background.opacity, 0.0, 1.0) * 255.0);
          if (!SetLayeredWindowAttributes(window, 0, alpha, LWA_ALPHA)) {
            throw std::runtime_error("Unable to enable desktop background opacity");
          }
        }

        POINT origin {GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN)};
        if (!ScreenToClient(worker_window, &origin)) {
          throw std::runtime_error("Unable to locate the virtual desktop in WorkerW");
        }
        if (!SetWindowPos(
              window,
              HWND_BOTTOM,
              origin.x,
              origin.y,
              GetSystemMetrics(SM_CXVIRTUALSCREEN),
              GetSystemMetrics(SM_CYVIRTUALSCREEN),
              SWP_SHOWWINDOW
            )) {
          throw std::runtime_error("Unable to position the world background window");
        }
        BOOST_LOG(info) << "3D World: Renderer window attached to WorkerW "
                        << static_cast<const void *>(worker_window);
      }

      void apply_desktop_changes() {
        if (config::world_background.hide_taskbar) {
          hide_taskbars();
          expand_work_area();
        }
      }

      void render_loop() {
        const auto display_hz = [&]() {
          DEVMODEW mode {};
          mode.dmSize = sizeof(mode);
          if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1) {
            return static_cast<int>(mode.dmDisplayFrequency);
          }
          return 60;
        }();
        const auto target_hz = std::max(1, std::min(display_hz, stream_fps > 0 ? stream_fps : display_hz));
        const auto frame_interval = std::chrono::duration<double> {1.0 / target_hz};
        auto next_frame = std::chrono::steady_clock::now();

        while (!stop_requested.load()) {
          MSG message {};
          while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
          }

          auto elapsed = std::chrono::steady_clock::now() - previous_frame;
          previous_frame = std::chrono::steady_clock::now();
          update_camera(std::chrono::duration<float> {elapsed}.count());
          render_frame();
          next_frame += std::chrono::duration_cast<std::chrono::steady_clock::duration>(frame_interval);
          const auto now = std::chrono::steady_clock::now();
          if (next_frame > now) {
            std::this_thread::sleep_until(next_frame);
          } else {
            next_frame = now;
          }
        }

      }

      void update_camera(float elapsed) {
        std::lock_guard lock(camera_mutex);
        if (!camera_mode.load()) {
          return;
        }
        const float multiplier = camera.fast ? 3.0f : 1.0f;
        const float distance = std::clamp(elapsed, 0.0f, 0.1f) * camera.speed * multiplier;
        const float cos_pitch = std::cos(camera.pitch);
        const vec3_t forward {
          std::sin(camera.yaw) * cos_pitch,
          std::sin(camera.pitch),
          std::cos(camera.yaw) * cos_pitch
        };
        const vec3_t right = normalize(cross(forward, {0.0f, 1.0f, 0.0f}));
        vec3_t position {camera.position[0], camera.position[1], camera.position[2]};
        if (camera.forward) {
          position = position + forward * distance;
        }
        if (camera.backward) {
          position = position - forward * distance;
        }
        if (camera.right) {
          position = position + right * distance;
        }
        if (camera.left) {
          position = position - right * distance;
        }
        if (camera.down) {
          position.y -= distance;
        }
        if (camera.up) {
          position.y += distance;
        }
        camera.position = {position.x, position.y, position.z};
      }

      void render_frame() {
        const float opacity = static_cast<float>(std::clamp(config::world_background.opacity, 0.0, 1.0));
        const float clear_color[] {0.0f, 0.0f, 0.0f, opacity};
        context->OMSetRenderTargets(1, &render_target, depth_view);
        context->ClearRenderTargetView(render_target, clear_color);
        context->ClearDepthStencilView(depth_view, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);

        D3D11_VIEWPORT viewport {};
        viewport.Width = static_cast<float>(GetSystemMetrics(SM_CXVIRTUALSCREEN));
        viewport.Height = static_cast<float>(GetSystemMetrics(SM_CYVIRTUALSCREEN));
        viewport.MaxDepth = 1.0f;
        context->RSSetViewports(1, &viewport);
        context->IASetInputLayout(input_layout);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vertex_shader, nullptr, 0);
        context->PSSetShader(pixel_shader, nullptr, 0);
        context->PSSetSamplers(0, 1, &sampler);
        context->OMSetDepthStencilState(depth_state, 0);
        context->OMSetBlendState(blend_state, nullptr, 0xffffffff);

        const auto background_source = config::world_background.background_source;
        bool phone_feed_visible = false;
        if (background_source == "phone") {
          std::vector<std::uint8_t> latest;
          bool fresh = false;
          {
            std::lock_guard lock(phone_camera_mutex);
            fresh = !phone_camera_frame.empty() &&
                    std::chrono::steady_clock::now() - phone_camera_last_frame < std::chrono::seconds(5);
            if (fresh) latest = phone_camera_frame;
          }
          if (fresh) {
            if (latest != phone_frame_snapshot) {
              phone_frame_snapshot = latest;
              release(phone_draw.texture);
              try {
                phone_draw.texture = load_phone_texture(phone_frame_snapshot);
              }
              catch (const std::exception &e) {
                BOOST_LOG(warning) << "3D World: Unable to decode phone camera frame: "sv << e.what();
                phone_frame_snapshot.clear();
              }
            }
            phone_feed_visible = phone_draw.texture != nullptr;
          } else {
            phone_frame_snapshot.clear();
            release(phone_draw.texture);
          }
        }

        camera_t current_camera;
        {
          std::lock_guard lock(camera_mutex);
          current_camera = camera;
        }
        const float aspect = viewport.Width / viewport.Height;
        const matrix_t identity {
          1.0f, 0.0f, 0.0f, 0.0f,
          0.0f, 1.0f, 0.0f, 0.0f,
          0.0f, 0.0f, 1.0f, 0.0f,
          0.0f, 0.0f, 0.0f, 1.0f
        };
        const auto transform = (background_source == "phone" && phone_feed_visible)
                                 ? identity
                                 : view_projection(current_camera, aspect);
        if (background_source == "phone" && phone_feed_visible) {
          auto &draw = phone_draw;
          const UINT stride = sizeof(vertex_t);
          const UINT offset = 0;
          context->IASetVertexBuffers(0, 1, &draw.vertices, &stride, &offset);
          context->IASetIndexBuffer(draw.indices, DXGI_FORMAT_R32_UINT, 0);
          context->PSSetConstantBuffers(1, 1, &draw.material);
          auto *texture = draw.texture ? draw.texture : white_texture;
          context->PSSetShaderResources(0, 1, &texture);
          context->DrawIndexed(draw.index_count, 0, 0);
          present_frame();
          return;
        }
        scene_constants_t constants;
        std::copy(std::begin(transform), std::end(transform), constants.view_projection);
        context->UpdateSubresource(scene_constants, 0, nullptr, &constants, 0, 0);
        context->VSSetConstantBuffers(0, 1, &scene_constants);

        if (background_source != "wallpaper" && !(background_source == "phone" && phone_feed_visible)) {
          for (const auto &draw : draws) {
            const UINT stride = sizeof(vertex_t);
            const UINT offset = 0;
            context->IASetVertexBuffers(0, 1, &draw.vertices, &stride, &offset);
            context->IASetIndexBuffer(draw.indices, DXGI_FORMAT_R32_UINT, 0);
            context->PSSetConstantBuffers(1, 1, &draw.material);
            auto *texture = draw.texture ? draw.texture : white_texture;
            context->PSSetShaderResources(0, 1, &texture);
            context->DrawIndexed(draw.index_count, 0, 0);
          }
        }

        present_frame();
      }

      void present_frame() {
        check_hr(swap_chain->Present(1, 0), "Present");
        if (!first_frame_presented) {
          first_frame_presented = true;
          renderer_state.store(renderer_state_e::running);
          BOOST_LOG(info) << "3D World: Renderer is running";
          BOOST_LOG(info) << "3D World: First frame presented";
        }
      }

      void destroy_window() {
        if (window) {
          ShowWindow(window, SW_HIDE);
          DestroyWindow(window);
          window = nullptr;
        }
      }

      void remove_recovery_state() {
        std::error_code ec;
        std::filesystem::remove(state_file_path(), ec);
        if (ec) {
          BOOST_LOG(warning) << "3D World: Unable to delete recovery state: "sv << ec.message();
        }
      }

      void release_resources() {
        release(phone_draw.vertices);
        release(phone_draw.indices);
        release(phone_draw.texture);
        release(phone_draw.material);
        for (auto &draw : draws) {
          release(draw.vertices);
          release(draw.indices);
          release(draw.texture);
          release(draw.material);
        }
        release(white_texture);
        release(sampler);
        release(depth_state);
        release(blend_state);
        release(scene_constants);
        release(input_layout);
        release(vertex_shader);
        release(pixel_shader);
        release(render_target);
        release(depth_view);
        release(swap_chain);
        release(context);
        release(device);
      }

      int stream_fps;
      std::atomic<bool> stop_requested;
      std::thread worker;
      std::chrono::steady_clock::time_point previous_frame {std::chrono::steady_clock::now()};
      bool first_frame_presented {};
      desktop_state_t desktop_state;
      HWND window {};
      ID3D11Device *device {};
      ID3D11DeviceContext *context {};
      IDXGISwapChain *swap_chain {};
      ID3D11RenderTargetView *render_target {};
      ID3D11DepthStencilView *depth_view {};
      ID3D11VertexShader *vertex_shader {};
      ID3D11PixelShader *pixel_shader {};
      ID3D11InputLayout *input_layout {};
      ID3D11Buffer *scene_constants {};
      ID3D11SamplerState *sampler {};
      ID3D11DepthStencilState *depth_state {};
      ID3D11BlendState *blend_state {};
      ID3D11ShaderResourceView *white_texture {};
      draw_t phone_draw;
      std::vector<std::uint8_t> phone_frame_snapshot;
      std::vector<draw_t> draws;
    };

    std::mutex renderer_mutex;
    std::unique_ptr<renderer_t> renderer;
  }  // namespace

  std::filesystem::path worlds_directory() {
    return platf::appdata() / "worlds";
  }

  std::optional<std::filesystem::path> find_model_file(const std::filesystem::path &directory) {
    for (const auto &entry : std::filesystem::recursive_directory_iterator(directory)) {
      if (entry.is_regular_file() &&
          (boost::iequals(entry.path().extension().string(), ".glb") ||
           boost::iequals(entry.path().extension().string(), ".gltf"))) {
        return entry.path();
      }
    }
    return std::nullopt;
  }

  void recover() {
    try {
      const auto path = state_file_path();
      if (!std::filesystem::exists(path)) {
        return;
      }
      std::ifstream input(path, std::ios::binary);
      const nlohmann::json value = nlohmann::json::parse(input);
      if (!restore_desktop_state(deserialize_state(value))) {
        BOOST_LOG(error) << "3D World: Startup recovery was incomplete; recovery state retained";
        return;
      }
      std::filesystem::remove(path);
      BOOST_LOG(info) << "3D World: Recovered desktop state after an unclean shutdown";
    }
    catch (const std::exception &e) {
      BOOST_LOG(error) << "3D World: Unable to recover desktop state: "sv << e.what();
    }
  }

  void start(int stream_fps) {
    if (!config::world_background.enabled || config::world_background.selected_world.empty()) {
      renderer_state.store(renderer_state_e::disabled);
      BOOST_LOG(info) << "3D World: Not starting renderer; enabled="
                      << (config::world_background.enabled ? "true" : "false")
                      << ", selected world=[" << config::world_background.selected_world << ']';
      return;
    }

    std::lock_guard lock(renderer_mutex);
    if (renderer) {
      BOOST_LOG(info) << "3D World: Renderer start skipped because a renderer instance already exists";
      return;
    }
    try {
      {
        std::lock_guard error_lock(renderer_error_mutex);
        renderer_error.clear();
      }
      renderer_state.store(renderer_state_e::starting);
      BOOST_LOG(info) << "3D World: Starting renderer for selected world ["
                      << config::world_background.selected_world << "] at " << stream_fps << " FPS";
      {
        std::lock_guard camera_lock(camera_mutex);
        camera = initial_camera();
      }
      auto active_renderer = std::make_unique<renderer_t>(stream_fps);
      active_renderer->start();
      renderer = std::move(active_renderer);
      camera_mode.store(false);
    }
    catch (const std::exception &e) {
      set_renderer_failure(e.what());
      BOOST_LOG(error) << "3D World: Renderer startup failed: "sv << e.what();
    }
  }

  void stop() {
    std::lock_guard lock(renderer_mutex);
    if (!renderer) {
      BOOST_LOG(info) << "3D World: Stop skipped because no renderer instance exists";
      return;
    }
    BOOST_LOG(info) << "3D World: Stopping renderer";
    renderer->stop();
    renderer.reset();
    if (renderer_state.load() != renderer_state_e::failed) {
      renderer_state.store(renderer_state_e::stopped);
    }
  }

  std::string status() {
    switch (renderer_state.load()) {
      case renderer_state_e::disabled:
        return "disabled: enable the world background and select a world";
      case renderer_state_e::starting:
        return "starting";
      case renderer_state_e::running:
        return "running";
      case renderer_state_e::failed: {
        std::lock_guard lock(renderer_error_mutex);
        return "failed: " + renderer_error;
      }
      case renderer_state_e::stopped:
        return "stopped";
    }
    return "unknown";
  }

  bool camera_mode_enabled() {
    return camera_mode.load();
  }

  bool toggle_camera_mode() {
    if (!renderer_running.load()) {
      return false;
    }
    bool enabled;
    {
      std::lock_guard lock(camera_mutex);
      enabled = !camera_mode.load();
      camera_mode.store(enabled);
      if (!enabled) {
        camera.forward = false;
        camera.backward = false;
        camera.left = false;
        camera.right = false;
        camera.down = false;
        camera.up = false;
        camera.fast = false;
        camera.dragging = false;
      }
    }
    BOOST_LOG(info) << "3D World: Free camera mode "sv << (enabled ? "enabled"sv : "disabled"sv);
    return true;
  }

  void camera_key_event(std::uint16_t key_code, bool pressed) {
    if (!camera_mode.load()) {
      return;
    }
    std::lock_guard lock(camera_mutex);
    switch (key_code) {
      case 'W':
        camera.forward = pressed;
        break;
      case 'S':
        camera.backward = pressed;
        break;
      case 'A':
        camera.left = pressed;
        break;
      case 'D':
        camera.right = pressed;
        break;
      case 'Q':
        camera.down = pressed;
        break;
      case 'E':
        camera.up = pressed;
        break;
      case VK_SHIFT:
      case VK_LSHIFT:
      case VK_RSHIFT:
        camera.fast = pressed;
        break;
    }
  }

  void camera_mouse_motion(int delta_x, int delta_y) {
    if (!camera_mode.load()) {
      return;
    }
    std::lock_guard lock(camera_mutex);
    if (camera.dragging) {
      camera.yaw += static_cast<float>(delta_x) * 0.0025f;
      camera.pitch = std::clamp(camera.pitch - static_cast<float>(delta_y) * 0.0025f, -1.55f, 1.55f);
    }
  }

  void camera_mouse_button(unsigned int button, bool pressed) {
    if (!camera_mode.load() || button != 1) {
      return;
    }
    std::lock_guard lock(camera_mutex);
    camera.dragging = pressed;
  }

  void camera_scroll(int delta) {
    if (!camera_mode.load()) {
      return;
    }
    std::lock_guard lock(camera_mutex);
    camera.speed = std::clamp(camera.speed * std::pow(1.1f, static_cast<float>(delta) / 120.0f), 0.1f, 100.0f);
  }

  bool reset_camera() {
    if (!renderer_running.load()) {
      return false;
    }
    std::lock_guard lock(camera_mutex);
    const auto speed = camera.speed;
    const auto fov = camera.fov;
    camera = initial_camera();
    camera.speed = speed;
    camera.fov = fov;
    return true;
  }

  std::optional<std::array<float, 3>> camera_position() {
    if (!renderer_running.load()) {
      return std::nullopt;
    }
    std::lock_guard lock(camera_mutex);
    return camera.position;
  }

  void update_phone_camera_frame(const void *bytes, std::size_t size) {
    if (!bytes || size == 0) return;
    std::lock_guard lock(phone_camera_mutex);
    const auto *begin = static_cast<const std::uint8_t *>(bytes);
    phone_camera_frame.assign(begin, begin + size);
    phone_camera_last_frame = std::chrono::steady_clock::now();
  }

  void clear_phone_camera_frame() {
    std::lock_guard lock(phone_camera_mutex);
    phone_camera_frame.clear();
  }

  bool phone_camera_feed_active() {
    std::lock_guard lock(phone_camera_mutex);
    return !phone_camera_frame.empty() &&
           std::chrono::steady_clock::now() - phone_camera_last_frame < std::chrono::seconds(5);
  }
}  // namespace world_background
