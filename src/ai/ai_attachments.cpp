#include "ai/ai_attachments.h"

#include "i18n/i18n.h"
#include "thumbnails/document_preview.h"

#include <algorithm>
#include <cctype>
#include <expected>
#include <filesystem>
#include <fstream>
#include <glib.h>
#include <optional>
#include <string>
#include <string_view>

namespace luciole::ai {
  namespace {
    std::string lowerAscii(std::string_view text) {
      std::string result(text);
      for (char& character : result) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
      }
      return result;
    }

    std::string normalizeExtension(std::string_view extension) {
      if (!extension.empty() && extension.front() == '.') {
        extension.remove_prefix(1);
      }
      return lowerAscii(extension);
    }

    std::optional<std::string_view> imageMimeForExtension(std::string_view normalizedExtension) {
      if (normalizedExtension == "png") {
        return "image/png";
      }
      if (normalizedExtension == "jpg" || normalizedExtension == "jpeg") {
        return "image/jpeg";
      }
      if (normalizedExtension == "webp") {
        return "image/webp";
      }
      if (normalizedExtension == "gif") {
        return "image/gif";
      }
      return std::nullopt;
    }

    // Image formats recognized as images but not accepted by OpenAI-compatible vision backends.
    bool isUnsupportedImageExtension(std::string_view normalizedExtension) {
      return normalizedExtension == "bmp"
          || normalizedExtension == "tif"
          || normalizedExtension == "tiff"
          || normalizedExtension == "svg"
          || normalizedExtension == "ico"
          || normalizedExtension == "heic"
          || normalizedExtension == "avif"
          || normalizedExtension == "jxl";
    }

    std::string sanitizedUtf8(std::string_view text) {
      if (g_utf8_validate(text.data(), static_cast<gssize>(text.size()), nullptr)) {
        return std::string(text);
      }
      gchar* valid = g_utf8_make_valid(text.data(), static_cast<gssize>(text.size()));
      std::string result = valid != nullptr ? std::string(valid) : std::string();
      g_free(valid);
      return result;
    }

    std::string encodeBase64(const std::string& bytes) {
      gchar* encoded = g_base64_encode(reinterpret_cast<const guchar*>(bytes.data()), bytes.size());
      if (encoded == nullptr) {
        return {};
      }
      std::string result(encoded);
      g_free(encoded);
      return result;
    }

    bool isUtf8Text(const std::string& bytes) {
      if (bytes.contains('\0')) {
        return false;
      }
      return bytes.empty() || g_utf8_validate(bytes.data(), static_cast<gssize>(bytes.size()), nullptr) != 0;
    }

    std::expected<std::string, std::string> readWholeFile(const std::filesystem::path& file) {
      std::ifstream stream(file, std::ios::binary);
      if (!stream) {
        return std::unexpected(i18n::tr("ai.attachment.error.read", "path", file.string()));
      }
      std::string bytes;
      char buffer[65536];
      while (stream) {
        stream.read(buffer, sizeof(buffer));
        bytes.append(buffer, static_cast<std::size_t>(stream.gcount()));
      }
      if (!stream.eof()) {
        return std::unexpected(i18n::tr("ai.attachment.error.read", "path", file.string()));
      }
      return bytes;
    }
  } // namespace

  std::expected<AiAttachment, std::string>
  makeImageAttachment(std::string name, std::string_view extension, const std::string& bytes) {
    const std::string normalized = normalizeExtension(extension);
    const auto mime = imageMimeForExtension(normalized);
    if (!mime) {
      return std::unexpected(i18n::tr("ai.attachment.error.unsupported-image", "name", name));
    }
    if (bytes.size() > kMaxAttachmentImageBytes) {
      return std::unexpected(
          i18n::tr(
              "ai.attachment.error.too-large", "name", name, "size", static_cast<long>(bytes.size()), "limit",
              static_cast<long>(kMaxAttachmentImageBytes)
          )
      );
    }
    const std::string encoded = encodeBase64(bytes);
    if (encoded.empty() && !bytes.empty()) {
      return std::unexpected(i18n::tr("ai.attachment.error.read", "path", name));
    }
    return AiAttachment{
        .kind = AiAttachmentKind::Image,
        .name = std::move(name),
        .mimeType = std::string(*mime),
        .data = encoded,
    };
  }

  std::expected<AiAttachment, std::string> loadAttachmentFromFile(const std::string& path) {
    std::error_code ec;
    const std::filesystem::path file(path);
    if (!std::filesystem::exists(file, ec) || ec) {
      return std::unexpected(i18n::tr("ai.attachment.error.not-found", "path", path));
    }
    if (std::filesystem::is_directory(file, ec) && !ec) {
      return std::unexpected(i18n::tr("ai.attachment.error.is-directory", "path", path));
    }
    if (!std::filesystem::is_regular_file(file, ec) || ec) {
      return std::unexpected(i18n::tr("ai.attachment.error.unsupported", "name", file.filename().string()));
    }
    const std::uintmax_t size = std::filesystem::file_size(file, ec);
    if (ec) {
      return std::unexpected(i18n::tr("ai.attachment.error.read", "path", path));
    }

    std::string name = file.filename().string();
    if (name.empty()) {
      name = path;
    }
    // Filenames are arbitrary bytes on Linux; labels and JSON payloads need valid UTF-8.
    name = sanitizedUtf8(name);
    const std::string extension = normalizeExtension(file.extension().string());
    if (imageMimeForExtension(extension)) {
      if (size > kMaxAttachmentImageBytes) {
        return std::unexpected(
            i18n::tr(
                "ai.attachment.error.too-large", "name", name, "size", static_cast<long>(size), "limit",
                static_cast<long>(kMaxAttachmentImageBytes)
            )
        );
      }
      auto bytes = readWholeFile(file);
      if (!bytes) {
        return std::unexpected(bytes.error());
      }
      return makeImageAttachment(name, extension, *bytes);
    }
    if (isUnsupportedImageExtension(extension)) {
      return std::unexpected(i18n::tr("ai.attachment.error.unsupported-image", "name", name));
    }
    if (extension == "doc" || extension == "docx" || extension == "odt" || extension == "epub" || extension == "pdf") {
      const auto extracted = luciole::extractDocumentText(path, nullptr);
      if (!extracted.shown) {
        return std::unexpected(
            extracted.message.empty() ? i18n::tr("ai.attachment.error.unsupported", "name", name) : extracted.message
        );
      }
      std::string text = extracted.text;
      if (text.size() > kMaxAttachmentTextBytes) {
        text.resize(kMaxAttachmentTextBytes);
        text += "\n…（文档文本过长，已截断）";
      }
      return AiAttachment{
          .kind = AiAttachmentKind::Text,
          .name = std::move(name),
          .mimeType = "text/plain",
          .data = std::move(text),
      };
    }

    if (size > kMaxAttachmentTextBytes) {
      return std::unexpected(
          i18n::tr(
              "ai.attachment.error.too-large", "name", name, "size", static_cast<long>(size), "limit",
              static_cast<long>(kMaxAttachmentTextBytes)
          )
      );
    }
    auto bytes = readWholeFile(file);
    if (!bytes) {
      return std::unexpected(bytes.error());
    }
    if (!isUtf8Text(*bytes)) {
      return std::unexpected(i18n::tr("ai.attachment.error.unsupported", "name", name));
    }
    return AiAttachment{
        .kind = AiAttachmentKind::Text,
        .name = std::move(name),
        .mimeType = "text/plain",
        .data = std::move(*bytes),
    };
  }

} // namespace luciole::ai
