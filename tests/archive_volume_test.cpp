#include "operations/archive_volume.h"
#include "test_check.h"

#include <print>
#include <string>

namespace {
  using luciole::ArchiveVolumeUnit;
  using luciole::archiveVolumeSpec;

  void testEmptyMeansNoSplit() {
    TEST_CHECK(archiveVolumeSpec("", ArchiveVolumeUnit::Megabyte).value().empty());
    TEST_CHECK(archiveVolumeSpec("   ", ArchiveVolumeUnit::Gigabyte).value().empty());
  }

  void testUnitSuffixes() {
    TEST_CHECK(archiveVolumeSpec("500", ArchiveVolumeUnit::Kilobyte).value() == "500k");
    TEST_CHECK(archiveVolumeSpec("100", ArchiveVolumeUnit::Megabyte).value() == "100m");
    TEST_CHECK(archiveVolumeSpec("2", ArchiveVolumeUnit::Gigabyte).value() == "2g");
    TEST_CHECK(luciole::archiveVolumeUnitLabel(ArchiveVolumeUnit::Kilobyte) == "KB");
    TEST_CHECK(luciole::archiveVolumeUnitLabel(ArchiveVolumeUnit::Megabyte) == "MB");
    TEST_CHECK(luciole::archiveVolumeUnitLabel(ArchiveVolumeUnit::Gigabyte) == "GB");
  }

  void testTrimsAndNormalises() {
    TEST_CHECK(archiveVolumeSpec(" 100 ", ArchiveVolumeUnit::Megabyte).value() == "100m");
    TEST_CHECK(archiveVolumeSpec("0100", ArchiveVolumeUnit::Megabyte).value() == "100m");
    TEST_CHECK(archiveVolumeSpec("999999999", ArchiveVolumeUnit::Gigabyte).value() == "999999999g");
  }

  void testRejectsInvalidValues() {
    for (const char* bad : {"0", "000", "100MB", "100m", "-5", "1.5", "1 00", "abc", "12x", "1000000000"}) {
      const auto result = archiveVolumeSpec(bad, ArchiveVolumeUnit::Megabyte);
      TEST_CHECK(!result.has_value());
      TEST_CHECK(!result.error().empty());
    }
  }
} // namespace

int main() {
  try {
    testEmptyMeansNoSplit();
    testUnitSuffixes();
    testTrimsAndNormalises();
    testRejectsInvalidValues();
    std::println("archive volume checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "archive volume test: {}", error.what());
    return 1;
  }
}
