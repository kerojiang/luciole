#include "clipboard/file_payload.h"
#include "event_loop/glib_poll_source.h"
#include "fs/gio_interop.h"
#include "operations/transfer_service.h"
#include "test_check.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <poll.h>
#include <print>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
  namespace fs = std::filesystem;
  using namespace std::chrono_literals;

  class Pump {
  public:
    void until(const std::function<bool()>& done) {
      const auto deadline = std::chrono::steady_clock::now() + 20s;
      while (!done()) {
        TEST_CHECK(std::chrono::steady_clock::now() < deadline);
        std::vector<pollfd> fds;
        const auto start = m_source.addPollFds(fds);
        const int timeout = m_source.pollTimeoutMs();
        TEST_CHECK(::poll(fds.data(), fds.size(), timeout < 0 ? 20 : std::min(timeout, 20)) >= 0);
        m_source.dispatch(fds, start);
      }
    }

  private:
    GlibPollSource m_source;
  };

  void write(const fs::path& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    TEST_CHECK(out.good());
  }
  std::string read(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
  }
  luciole::Location location(const fs::path& path) { return luciole::Location::fromPath(path.native()); }

  struct Fixture {
    fs::path root;
    Fixture() {
      std::string name = "/tmp/luciole-daily-XXXXXX";
      TEST_CHECK(::mkdtemp(name.data()) != nullptr);
      root = name;
      fs::create_directory(root / "source");
      fs::create_directory(root / "destination");
    }
    ~Fixture() {
      std::error_code error;
      fs::remove_all(root, error);
    }
    fs::path source(const std::string& name) const { return root / "source" / name; }
    fs::path destination(const std::string& name) const { return root / "destination" / name; }
  };

  std::vector<luciole::TransferResult> runTransfer(
      Pump& pump, const std::vector<luciole::Location>& sources, const luciole::Location& destination,
      luciole::TransferAction action
  ) {
    luciole::TransferService service;
    TEST_CHECK(service.start({sources, destination, action}));
    pump.until([&] { return !service.busy(); });
    const auto results = service.results();
    TEST_CHECK(std::ranges::all_of(results, [](const auto& r) { return !r.error.has_value(); }));
    return results;
  }

  // Mirrors the clipboard wire format used by Ctrl+X/Ctrl+C and Ctrl+V on the same local mount.
  luciole::FilePayload clipboardRoundTrip(const luciole::FilePayload& payload) {
    const auto encoded = luciole::encodeFilePayload(payload, luciole::kGnomeFilesMime);
    TEST_CHECK(encoded.has_value());
    const auto parsed = luciole::parseFilePayload(luciole::kGnomeFilesMime, *encoded);
    TEST_CHECK(parsed.has_value());
    TEST_CHECK(parsed->cut == payload.cut);
    TEST_CHECK(parsed->locations == payload.locations);
    return *parsed;
  }

  void testCopyAndCutPaste(const Fixture& fixture, Pump& pump) {
    const std::string first = "first payload\n";
    const std::string nested = "nested payload\n";
    write(fixture.source("first.txt"), first);
    fs::create_directories(fixture.source("folder"));
    write(fixture.source("folder/nested.txt"), nested);

    // Ctrl+C then Ctrl+V: both sources stay, clipboard cut flag stays false.
    const std::vector<luciole::Location> copySources{
        location(fixture.source("first.txt")), location(fixture.source("folder"))
    };
    const auto copyPayload = clipboardRoundTrip({copySources, false});
    TEST_CHECK(!copyPayload.cut);
    const auto copyResults =
        runTransfer(pump, copyPayload.locations, location(fixture.root / "destination"), luciole::TransferAction::Copy);
    TEST_CHECK(copyResults.size() == 2);
    TEST_CHECK(std::ranges::all_of(copyResults, [](const auto& r) {
      return r.outcome == luciole::TransferOutcome::Copied;
    }));
    TEST_CHECK(fs::exists(fixture.source("first.txt")) && read(fixture.destination("first.txt")) == first);
    TEST_CHECK(
        fs::exists(fixture.source("folder/nested.txt")) && read(fixture.destination("folder/nested.txt")) == nested
    );
    TEST_CHECK(luciole::remainingCutFiles(copyPayload, copyResults).locations.size() == 2);

    fs::remove_all(fixture.destination("first.txt"));
    fs::remove_all(fixture.destination("folder"));

    // Ctrl+X then Ctrl+V on the same mount: both sources must disappear, and the cut clipboard clears.
    const auto cutPayload = clipboardRoundTrip({copySources, true});
    TEST_CHECK(cutPayload.cut);
    const auto cutResults =
        runTransfer(pump, cutPayload.locations, location(fixture.root / "destination"), luciole::TransferAction::Move);
    TEST_CHECK(cutResults.size() == 2);
    TEST_CHECK(std::ranges::all_of(cutResults, [](const auto& r) {
      return r.outcome == luciole::TransferOutcome::Moved;
    }));
    TEST_CHECK(!fs::exists(fixture.source("first.txt")) && read(fixture.destination("first.txt")) == first);
    TEST_CHECK(!fs::exists(fixture.source("folder")) && read(fixture.destination("folder/nested.txt")) == nested);
    TEST_CHECK(luciole::remainingCutFiles(cutPayload, cutResults).locations.empty());
  }
} // namespace

int main() {
  try {
    Fixture fixture;
    Pump pump;
    testCopyAndCutPaste(fixture, pump);
    std::println("daily operations tests passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "{}", error.what());
    return 1;
  }
}
