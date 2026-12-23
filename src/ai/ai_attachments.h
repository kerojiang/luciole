#pragma once

#include "ai/ai_types.h"

#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

namespace luciole::ai {

  // Original image bytes accepted for one attachment (base64 adds ~33% on the wire).
  inline constexpr std::size_t kMaxAttachmentImageBytes = 8 * 1024 * 1024;
  // Largest UTF-8 text file attached to one message.
  inline constexpr std::size_t kMaxAttachmentTextBytes = 256 * 1024;

  // Builds an image attachment from raw bytes (e.g. a clipboard image). `extension` selects the MIME type;
  // only PNG, JPEG, WebP and GIF are accepted by common OpenAI-compatible vision backends.
  // Error strings are localized and ready for the panel.
  std::expected<AiAttachment, std::string>
  makeImageAttachment(std::string name, std::string_view extension, const std::string& bytes);

  // Loads a local file as an attachment: supported images are base64 encoded, UTF-8 text files are kept
  // as text. Directories, binaries, oversized files and non-UTF-8 text return a localized error.
  std::expected<AiAttachment, std::string> loadAttachmentFromFile(const std::string& path);

} // namespace luciole::ai
