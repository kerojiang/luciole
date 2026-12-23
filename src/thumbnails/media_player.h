#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace luciole {
  // One decoded video frame: RGBA8 pixels, tightly packed rows.
  struct MediaFrame {
    std::vector<std::uint8_t> rgba;
    int width = 0;
    int height = 0;
    std::uint64_t serial = 0;
  };

  // The playback state the preview UI shows. Plain data copied to the main thread.
  struct MediaState {
    bool active = false;
    bool video = false;
    bool loaded = false;
    bool playing = false;
    bool ended = false;
    bool frameReady = false;
    double position = 0.0;
    double duration = 0.0;
    int width = 0;
    int height = 0;
    std::string error;
  };

  // In-window audio and video playback with FFmpeg: libavformat/libavcodec decode, libswresample feeds PulseAudio
  // and libswscale delivers RGBA frames for the preview stage. Entry points and callbacks run on the main thread;
  // decoding and audio output run on an internal worker thread.
  class MediaPlayer {
  public:
    MediaPlayer();
    ~MediaPlayer();
    MediaPlayer(const MediaPlayer&) = delete;
    MediaPlayer& operator=(const MediaPlayer&) = delete;

    // Callbacks are invoked on the main thread from the GLib main loop.
    void setChangedCallback(std::function<void()> changed);
    void setFrameCallback(std::function<void()> frame);
    // Starts loading `path`. `video` enables video output; `autoplay` starts playback once loaded. `side` bounds the
    // longer edge of rendered video frames in pixels.
    void open(const std::string& path, bool video, bool autoplay, int side);
    // Stops playback and releases the player and its render thread. Safe to call more than once.
    void close();
    void setPaused(bool paused);
    void togglePause();
    void seek(double seconds);
    // Updates the rendered frame size bound; the current frame is redrawn at the new size.
    void setSide(int side);
    MediaState state() const;
    // The most recent rendered frame, or null for audio or before the first video frame.
    std::shared_ptr<const MediaFrame> frame() const;

  private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
  };
} // namespace luciole
