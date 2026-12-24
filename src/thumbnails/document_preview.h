#pragma once

#include <cstdint>
#include <gio/gio.h>
#include <memory>
#include <string>

namespace luciole {
  struct DirectoryEntry;
  struct FileIconImage;

  // How preview shows an item: text directly, a rendered PDF page, a document's text, or audio/video played in place.
  enum class PreviewKind : std::uint8_t { None, PlainText, DocumentText, Pdf, Audio, Video };

  PreviewKind previewKind(const DirectoryEntry& entry);
  // Preview kinds whose content is text and can grow into the expanded quick preview dialog.
  bool previewShowsText(const DirectoryEntry& entry);

  struct DocumentPreview {
    std::string text, message;
    std::shared_ptr<const FileIconImage> image;
    // The preview has content (text or an image): the item is Ready rather than Unavailable.
    bool shown = false;
    bool error = false;
  };
  // Runs on a preview worker thread: extracts text from doc/docx/odt/epub, or renders the first PDF page to pixels.
  DocumentPreview renderDocumentPreview(const DirectoryEntry& entry, int pixels, GCancellable* cancel);
  // Extracts plain text from a doc/docx/odt/epub/pdf file path (worker thread, no DirectoryEntry required).
  DocumentPreview extractDocumentText(const std::string& path, GCancellable* cancel = nullptr);
} // namespace luciole
