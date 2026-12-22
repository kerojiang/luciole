#pragma once

#include "model/directory_options.h"
#include "thumbnails/preview_service.h"
#include "ui/browser/file_icon.h"
#include "ui/controls/flex.h"
#include "ui/signal.h"

#include <cstdint>
#include <memory>

class Label;
class Button;
class ScrollView;
class Slider;
class FileMetadataView;
class SelectableLabel;
class FilePreviewView final : public Flex {
public:
  // `quick` builds the quick preview dialog (dialog chrome, the file name as title, Open as the primary action);
  // otherwise the flush docked pane. Both show the file facts in a Details card.
  FilePreviewView(
      luciole::FileIconCache& icons, bool quick, std::function<void()> close, std::function<void()> open,
      std::function<void()> openWith, std::function<void()> toggleExpanded, std::function<void()> togglePlayback,
      std::function<void(double)> seek
  );
  void sync(
      const luciole::PreviewSnapshot& snapshot, float width, float height, std::string_view typeLabel = {},
      luciole::TimeFormat timeFormat = luciole::TimeFormat::Hour24, bool expanded = false
  );
  // False while the image row is hidden (no selection, or a text preview); only then may its texture be released.
  [[nodiscard]] bool showsImage() const;
  void clear(Renderer& renderer);
  bool selectionKey(std::uint32_t sym, std::uint32_t modifiers);

private:
  void updateTextHighlights();
  void onMediaSliderChanged(double value);
  void onMediaSliderDragEnd();

  luciole::FileIcon* m_image;
  Label *m_heading, *m_name, *m_status;
  SelectableLabel* m_text;
  FileMetadataView* m_metadata;
  Button* m_expandPreview = nullptr;
  // In-window media playback: transport row under the stage, plus the latest uploaded video frame.
  Flex* m_mediaBar = nullptr;
  Button* m_playPause = nullptr;
  Slider* m_mediaSlider = nullptr;
  Label* m_mediaTime = nullptr;
  std::function<void()> m_togglePlayback;
  std::function<void(double)> m_seek;
  std::shared_ptr<const luciole::FileIconImage> m_mediaImage;
  std::uint64_t m_mediaFrameSerial = 0;
  double m_mediaDuration = 0.0;
  bool m_mediaPlaying = false;
  bool m_updatingSlider = false;
  bool m_scrubbing = false;
  bool m_expanded = false;
  // The fixed preview box, the text page shown in it in place of the image, and the status badge on Details.
  Flex *m_details, *m_stage, *m_page, *m_statusPill;
  Button *m_open, *m_openWith;
  ScrollView *m_scroll, *m_textScroll;
  std::string m_location;
  bool m_quick;
  std::shared_ptr<const std::vector<luciole::PreviewHighlightSpan>> m_highlights;
  std::string m_sourceText;
  Signal<>::ScopedConnection m_paletteConn;
};
