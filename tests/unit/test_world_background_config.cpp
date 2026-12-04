#include "../tests_common.h"

#include <fstream>
#include <sstream>
#include <string>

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

  const auto phone_page = read_test_file("src_assets/common/assets/web/phone-camera.html");
  EXPECT_NE(phone_page.find("navigator.mediaDevices.getUserMedia"), std::string::npos);
  EXPECT_NE(phone_page.find("./api/world/camera/frame"), std::string::npos);
  EXPECT_NE(phone_page.find("./api/world/camera/stop"), std::string::npos);
}
