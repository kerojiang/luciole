#pragma once

#include "operations/archive_service.h"
#include "operations/archive_volume.h"
#include "ui/controls/flex.h"

#include <functional>
#include <string>

class Label;
class Input;
class InputArea;
class ScrollView;
class Select;

class ArchiveDialog final : public Flex {
public:
  // `format` and `level` are the opening choice; a format this build cannot write opens on the first writable one.
  ArchiveDialog(
      bool compress, std::string name, std::string destination,
      std::function<std::string(
          const std::string&, const std::string&, luciole::ArchiveFormat, luciole::ArchiveCompressionLevel,
          const std::string&, const std::string&
      )>
          submit,
      std::function<void()> cancel, std::size_t archiveCount, luciole::ArchiveFormat format,
      luciole::ArchiveCompressionLevel level
  );
  InputArea* focusArea() const;
  void reveal(const Node* node);

private:
  void submit();
  void showPassword(bool visible);
  void showCompression(bool visible);
  void showVolume(bool visible);
  void showPasswordHint(luciole::ArchiveFormat format);
  // Keeps only ASCII digits (up to 9) in the volume field so the unit comes from the selector.
  void filterVolumeDigits(const std::string& value);
  Input *m_name = nullptr, *m_destination = nullptr;
  Flex* m_compressionSection = nullptr;
  Flex* m_volumeSection = nullptr;
  Flex* m_passwordSection = nullptr;
  Input *m_password = nullptr, *m_confirmation = nullptr, *m_volume = nullptr;
  Select* m_volumeUnit = nullptr;
  luciole::ArchiveVolumeUnit m_volumeUnitValue = luciole::ArchiveVolumeUnit::Megabyte;
  Label* m_passwordHint = nullptr;
  ScrollView* m_scroll = nullptr;
  Label* m_error = nullptr;
  std::size_t m_format = 0;
  luciole::ArchiveCompressionLevel m_level;
  std::function<std::string(
      const std::string&, const std::string&, luciole::ArchiveFormat, luciole::ArchiveCompressionLevel,
      const std::string&, const std::string&
  )>
      m_submit;
};
class ArchivePasswordDialog final : public Flex {
public:
  ArchivePasswordDialog(
      std::string name, bool retry, std::function<bool(std::string)> submit, std::function<void()> cancel,
      luciole::ArchiveFormat format = luciole::ArchiveFormat::Zip
  );
  InputArea* focusArea() const;

private:
  void submit();
  Input* m_password = nullptr;
  Label* m_error = nullptr;
  std::function<bool(std::string)> m_submit;
  luciole::ArchiveFormat m_format = luciole::ArchiveFormat::Zip;
};
