#include "operations/archive_volume.h"

#include "i18n/i18n.h"

namespace {
  // Keeps a RAR volume size within a range that cannot overflow a 64-bit byte count in GB.
  constexpr std::size_t kMaxVolumeDigits = 9;

  std::string_view trimSpace(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\n' || text.front() == '\r')) {
      text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\n' || text.back() == '\r')) {
      text.remove_suffix(1);
    }
    return text;
  }
} // namespace

namespace luciole {
  std::string_view archiveVolumeUnitSuffix(ArchiveVolumeUnit unit) {
    switch (unit) {
      case ArchiveVolumeUnit::Kilobyte:
        return "k";
      case ArchiveVolumeUnit::Megabyte:
        return "m";
      case ArchiveVolumeUnit::Gigabyte:
        return "g";
    }
    return "m";
  }

  std::string_view archiveVolumeUnitLabel(ArchiveVolumeUnit unit) {
    switch (unit) {
      case ArchiveVolumeUnit::Kilobyte:
        return "KB";
      case ArchiveVolumeUnit::Megabyte:
        return "MB";
      case ArchiveVolumeUnit::Gigabyte:
        return "GB";
    }
    return "MB";
  }

  std::expected<std::string, std::string> archiveVolumeSpec(std::string_view digits, ArchiveVolumeUnit unit) {
    const std::string_view text = trimSpace(digits);
    if (text.empty()) {
      return std::string{};
    }
    if (text.size() > kMaxVolumeDigits) {
      return std::unexpected(i18n::tr("archive.dialog.volume-invalid"));
    }
    for (const char c : text) {
      if (c < '0' || c > '9') {
        return std::unexpected(i18n::tr("archive.dialog.volume-invalid"));
      }
    }
    const std::size_t firstNonZero = text.find_first_not_of('0');
    if (firstNonZero == std::string_view::npos) {
      return std::unexpected(i18n::tr("archive.dialog.volume-invalid"));
    }
    std::string spec(text.substr(firstNonZero));
    spec += archiveVolumeUnitSuffix(unit);
    return spec;
  }
} // namespace luciole
