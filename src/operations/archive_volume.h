#pragma once

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace luciole {
  // Units offered next to the RAR volume size field. The order matches the selector (KB, MB, GB).
  enum class ArchiveVolumeUnit : std::uint8_t {
    Kilobyte = 0,
    Megabyte = 1,
    Gigabyte = 2,
  };

  // Short suffix rar accepts after -v: k (KB), m (MB), g (GB).
  std::string_view archiveVolumeUnitSuffix(ArchiveVolumeUnit unit);
  // Label shown in the unit selector: KB, MB, GB.
  std::string_view archiveVolumeUnitLabel(ArchiveVolumeUnit unit);

  // Converts the numeric field and chosen unit into the value rar takes after -v ("100m", "500k", "1g").
  // Empty input means no split and yields an empty string. Anything but ASCII digits, zero, or more than
  // nine digits is rejected with a localized message.
  std::expected<std::string, std::string> archiveVolumeSpec(std::string_view digits, ArchiveVolumeUnit unit);
} // namespace luciole
