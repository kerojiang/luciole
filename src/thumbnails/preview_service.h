#pragma once

#include "fs/folder_totals.h"
#include "model/directory_options.h"
#include "thumbnails/media_player.h"
#include "thumbnails/preview_highlight.h"
#include "thumbnails/preview_metadata.h"
#include "thumbnails/thumbnail_service.h"

namespace luciole {
  enum class PreviewStatus { Empty, Loading, Ready, Unavailable, Error };
  struct PreviewSnapshot {
    std::optional<DirectoryEntry> entry;
    PreviewStatus status = PreviewStatus::Empty;
    std::string text, message;
    std::shared_ptr<const std::vector<PreviewHighlightSpan>> highlights;
    std::shared_ptr<const FileIconImage> image;
    bool imageUpgradeFailed = false;
    // Media playback: audio and video preview in place through FFmpeg instead of opening an external player.
    std::shared_ptr<MediaPlayer> media;
    MediaState mediaState;
    MetadataFields metadata;
    FolderTotalsSnapshot totals;
  };
  // One current selection, at most one text worker and, when folder totals are enabled, one folder-totals walk for a
  // selected directory. Superseded work never publishes. Images come from the shared ThumbnailService, whose owner
  // forwards its change notifications to thumbnailsChanged().
  class PreviewService {
  public:
    explicit PreviewService(ThumbnailService& thumbnails);
    ~PreviewService();
    // `mediaAutoplay` starts audio/video playback (quick preview); `mediaSide` bounds rendered video frames in pixels.
    void show(
        std::optional<DirectoryEntry> entry, int pixels, std::shared_ptr<const FileIconImage> prepared = {},
        bool mediaAutoplay = false, int mediaSide = 0
    );
    void toggleMediaPlayback();
    void seekMedia(double seconds);
    void clear();
    void thumbnailsChanged();
    void setFolderTotals(bool enabled);
    void setChangedCallback(std::function<void()> callback);
    // Called on the main thread whenever a new video frame is ready: repaint without relayout.
    void setFrameCallback(std::function<void()> callback);
    // Counts the shown folder again under the new limit.
    void setFolderSizeLimit(std::size_t items);
    // Formats the shown entry's dates again under the new clock.
    void setTimeFormat(TimeFormat timeFormat);
    const PreviewSnapshot& snapshot() const;
    bool busy() const;

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
