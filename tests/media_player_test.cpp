#include "test_check.h"
#include "thumbnails/media_player.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <glib.h>
#include <print>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
  void waitFor(auto predicate, int timeoutMs = 5000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!predicate()) {
      while (g_main_context_iteration(nullptr, false)) {
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        throw std::runtime_error("media player timed out");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  void pumpFor(int milliseconds) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) {
      while (g_main_context_iteration(nullptr, false)) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  void checks(const std::filesystem::path& root) {
    const auto clip = root / "clip.mp4";
    const std::string command = "ffmpeg -y -loglevel error -f lavfi -i testsrc=size=320x180:rate=10:duration=1 "
                                "-c:v mpeg4 -pix_fmt yuv420p '"
        + clip.string()
        + "'";
    TEST_CHECK(std::system(command.c_str()) == 0);

    luciole::MediaPlayer player;
    int frameCallbacks = 0;
    int changedCallbacks = 0;
    player.setChangedCallback([&changedCallbacks] { ++changedCallbacks; });
    player.setFrameCallback([&frameCallbacks] { ++frameCallbacks; });
    player.open(clip.string(), true, true, 640);
    waitFor([&] {
      const auto state = player.state();
      return state.loaded && state.frameReady && player.frame() != nullptr;
    });
    const auto state = player.state();
    TEST_CHECK(state.active);
    TEST_CHECK(state.video);
    TEST_CHECK(state.loaded);
    TEST_CHECK(state.error.empty());
    TEST_CHECK(state.width == 320);
    TEST_CHECK(state.height == 180);
    TEST_NEAR(state.duration, 1.0, 0.25);
    TEST_CHECK(frameCallbacks > 0);
    TEST_CHECK(changedCallbacks > 0);

    const auto frame = player.frame();
    TEST_CHECK(frame->width == 320);
    TEST_CHECK(frame->height == 180);
    TEST_CHECK(frame->rgba.size() == static_cast<std::size_t>(320) * 180 * 4U);
    TEST_CHECK(frame->rgba[3] == 255);

    player.setSide(160);
    waitFor([&] {
      const auto resized = player.frame();
      return resized != nullptr && resized->width == 160 && resized->height == 90;
    });

    player.setPaused(true);
    waitFor([&] { return !player.state().playing; });
    const double pausedPosition = player.state().position;
    pumpFor(150);
    TEST_NEAR(player.state().position, pausedPosition, 0.05);

    const auto serialBefore = player.frame()->serial;
    player.seek(0.55);
    waitFor([&] {
      const auto seeked = player.state();
      return std::abs(seeked.position - 0.55) < 0.08 && !seeked.playing;
    });
    waitFor([&] {
      const auto seeked = player.frame();
      return seeked != nullptr && seeked->serial > serialBefore;
    });

    player.setPaused(false);
    waitFor([&] {
      const auto resumed = player.state();
      return resumed.playing || resumed.ended;
    });
    waitFor([&] { return player.state().ended; }, 4000);
    player.close();
    TEST_CHECK(!player.state().active);

    luciole::MediaPlayer audio;
    const auto wav = root / "tone.wav";
    const std::string audioCommand =
        "ffmpeg -y -loglevel error -f lavfi -i sine=frequency=440:duration=0.6 -c:a pcm_s16le '" + wav.string() + "'";
    TEST_CHECK(std::system(audioCommand.c_str()) == 0);
    audio.open(wav.string(), false, true, 320);
    waitFor([&] {
      const auto state = audio.state();
      return state.loaded || !state.error.empty();
    });
    if (audio.state().loaded) {
      const auto loaded = audio.state();
      TEST_CHECK(loaded.active && !loaded.video);
      TEST_NEAR(loaded.duration, 0.6, 0.2);
      waitFor([&] { return audio.state().position > 0.05 || audio.state().ended; });
      audio.togglePause();
      waitFor([&] { return !audio.state().playing; });
      const double pausedPosition = audio.state().position;
      pumpFor(100);
      TEST_NEAR(audio.state().position, pausedPosition, 0.08);
      audio.togglePause();
      waitFor([&] { return audio.state().ended; }, 4000);
    } else {
      TEST_CHECK(!audio.state().error.empty());
    }
    audio.close();

    luciole::MediaPlayer combined;
    const auto movie = root / "movie.mp4";
    const std::string movieCommand =
        "ffmpeg -y -loglevel error -f lavfi -i testsrc=size=160x120:rate=10:duration=0.8 "
        "-f lavfi -i sine=frequency=440:duration=0.8 -c:v mpeg4 -pix_fmt yuv420p -c:a aac -shortest '"
        + movie.string()
        + "'";
    TEST_CHECK(std::system(movieCommand.c_str()) == 0);
    combined.open(movie.string(), true, true, 320);
    waitFor([&] {
      const auto state = combined.state();
      return state.loaded && state.frameReady && combined.frame() != nullptr;
    });
    TEST_NEAR(combined.state().duration, 0.8, 0.3);
    combined.togglePause();
    waitFor([&] { return !combined.state().playing; });
    combined.seek(0.35);
    waitFor([&] { return std::abs(combined.state().position - 0.35) < 0.1; });
    combined.togglePause();
    waitFor([&] { return combined.state().ended; }, 5000);
    combined.close();

    luciole::MediaPlayer broken;
    broken.open((root / "missing.mp4").string(), true, true, 320);
    waitFor([&] { return !broken.state().error.empty(); }, 3000);
    TEST_CHECK(!broken.state().loaded);
  }
} // namespace

int main() {
  gchar* directory = g_dir_make_tmp("luciole-media-test-XXXXXX", nullptr);
  if (directory == nullptr) {
    return 1;
  }
  const std::filesystem::path root(directory);
  g_free(directory);
  int status = 0;
  try {
    checks(root);
    std::println("media player checks passed");
  } catch (const std::exception& error) {
    std::println(stderr, "media: {}", error.what());
    status = 1;
  }
  std::error_code ignored;
  std::filesystem::remove_all(root, ignored);
  return status;
}
