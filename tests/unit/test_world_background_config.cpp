#include "../tests_common.h"

#include <fstream>
#include <sstream>
#include <string>

#ifdef _WIN32
  #include <chrono>
  #include <filesystem>

  #include "src/platform/windows/world_background.h"
#endif

namespace {
  std::string read_test_file(const char *path) {
    std::ifstream input(path);
    std::ostringstream output;
    output << input.rdbuf();
    return output.str();
  }
}

TEST(WorldBackgroundConfigTest, DocumentsNewDefaults) {
  const auto docs = read_test_file("docs/configuration.md");
  EXPECT_NE(docs.find("world_background_opacity"), std::string::npos);
  EXPECT_NE(docs.find("`0.0` to `1.0`"), std::string::npos);
  EXPECT_NE(docs.find("defaults to `1.0`"), std::string::npos);
  EXPECT_NE(docs.find("world_background_phone_camera_enabled"), std::string::npos);
  EXPECT_NE(docs.find("defaults to `false`"), std::string::npos);
  EXPECT_NE(docs.find("world_background_source"), std::string::npos);
  EXPECT_NE(docs.find("defaults to `world`"), std::string::npos);
}

TEST(WorldBackgroundConfigTest, WebUiExposesZipAndPhoneControls) {
  const auto page = read_test_file("src_assets/common/assets/web/world.html");
  EXPECT_NE(page.find("accept=\".glb,.zip"), std::string::npos);
  EXPECT_NE(page.find("world_background_opacity"), std::string::npos);
  EXPECT_NE(page.find("phoneCameraEnabled"), std::string::npos);
  EXPECT_NE(page.find("backgroundSource"), std::string::npos);
  EXPECT_NE(page.find("./api/world/status"), std::string::npos);
  EXPECT_NE(page.find("Renderer status:"), std::string::npos);
  EXPECT_NE(page.find("Upload rejected:"), std::string::npos);

  const auto phone_page = read_test_file("src_assets/common/assets/web/phone-camera.html");
  EXPECT_NE(phone_page.find("navigator.mediaDevices.getUserMedia"), std::string::npos);
  EXPECT_NE(phone_page.find("./api/world/camera/frame"), std::string::npos);
  EXPECT_NE(phone_page.find("./api/world/camera/stop"), std::string::npos);
}

#ifdef _WIN32
TEST(WorldBackgroundConfigTest, FindsModelInNestedWorldDirectory) {
  const auto test_directory = std::filesystem::temp_directory_path() /
                              ("apollo-world-model-test-" +
                               std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  const auto model_path = test_directory / "wrapper" / "scene" / "world.gltf";
  std::filesystem::create_directories(model_path.parent_path());
  std::ofstream(model_path) << "{}";

  const auto found_model = world_background::find_model_file(test_directory);
  ASSERT_TRUE(found_model);
  EXPECT_EQ(*found_model, model_path);

  std::filesystem::remove_all(test_directory);
}
#endif
