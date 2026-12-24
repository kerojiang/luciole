#pragma once

#include "fs/interned_text.h"

#include <cstdint>
#include <optional>
#include <string>

namespace luciole {
  enum class FileType : std::uint8_t { Unknown, Regular, Directory, Symlink, Special, Shortcut, Mountable };

  // Shared presentation for list, tooltip, preview and Properties. Does not inspect file contents.
  std::string fileTypeDescription(FileType type, bool symlink, InternedText contentType);
  // MIME inheritance includes application-based text formats; image/media renderers take precedence.
  bool contentTypeIsText(const std::string& contentType);
  // Filename-only GIO content type guess, without reading contents.
  // Both fields are empty when GIO cannot guess; genericIconName may be empty on its own.
  struct ContentTypeGuess {
    std::string mime;
    std::string genericIconName;
  };
  ContentTypeGuess guessContentType(const std::string& name);

  // Provider-reported access facts, not promises that an operation will succeed.
  // nullopt is unknown; false is a reported negative, not a missing attribute.
  struct FileIdentity {
    std::string filesystem;
    std::string file;
    bool operator==(const FileIdentity&) const = default;
  };

  // Native kernel device and inode pair for matching folder symlink and bind-mount aliases.
  struct FolderIdentity {
    std::uint64_t device = 0;
    std::uint64_t inode = 0;
    bool operator==(const FolderIdentity&) const = default;
  };

  // A provider's change time (ctime), with subsecond precision; detects edits that restore the modification time.
  struct ChangeRevision {
    std::uint64_t seconds = 0;
    std::uint32_t nanoseconds = 0;
    bool operator==(const ChangeRevision&) const = default;
    // "<seconds>:<nanoseconds>", for cache keys and persisted records.
    std::string text() const;
  };

  struct EntryMetadata {
    std::optional<std::uint64_t> accessedSeconds, createdSeconds;
    InternedText owner = nullptr, group = nullptr;
    std::optional<std::uint32_t> mode;
    bool operator==(const EntryMetadata&) const = default;
  };
  struct FileAccess {
    std::optional<bool> read;
    std::optional<bool> write;
    std::optional<bool> execute;
    std::optional<bool> rename;
    std::optional<bool> trash;
    std::optional<bool> remove;
    bool operator==(const FileAccess&) const = default;
  };
  // GVfs backends report false for can-write/rename/delete when they have no permission facts (GVfs 1.62 FTP reports
  // false without even inspecting the server), so denied mutation rights from a remote provider are unknown, not
  // denials; the backend still rejects a real permission failure when the operation runs.
  FileAccess remoteFileAccess(FileAccess access);

  struct FilesystemInfo {
    std::optional<bool> readOnly;
    std::optional<bool> remote;
    std::optional<std::string> type;
    std::optional<std::uint64_t> freeBytes = std::nullopt;
    bool operator==(const FilesystemInfo&) const = default;
  };

  struct DirectoryMetadata {
    FileAccess access;
    FilesystemInfo filesystem;
    bool operator==(const DirectoryMetadata&) const = default;
  };
} // namespace luciole
