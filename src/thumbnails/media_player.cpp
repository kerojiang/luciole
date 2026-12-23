#include "thumbnails/media_player.h"

#include "core/log.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <glib.h>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <pulse/error.h>
#include <pulse/simple.h>

namespace {
  constexpr Logger kLog("media");
  constexpr int kTickMs = 100;
  constexpr int kMinSide = 160;
  constexpr int kMaxSide = 1920;
  constexpr int kAudioRate = 48000;
  constexpr int kAudioChannels = 2;
  constexpr std::size_t kMaxQueuedVideoFrames = 24;
  constexpr double kFrameLeadSeconds = 0.005;
  constexpr double kSeekEpsilon = 0.0005;

  // Video frame target size: fit the display size inside `side`, never upscaling past the source.
  std::pair<int, int> fitTarget(int width, int height, int side) {
    if (width <= 0 || height <= 0) {
      return {320, 180};
    }
    const auto longest = static_cast<double>(std::max(width, height));
    const double scale = std::min(1.0, static_cast<double>(std::clamp(side, kMinSide, kMaxSide)) / longest);
    const int outWidth = std::max(2, static_cast<int>(std::lround(static_cast<double>(width) * scale)));
    const int outHeight = std::max(2, static_cast<int>(std::lround(static_cast<double>(height) * scale)));
    return {outWidth, outHeight};
  }

  bool sameState(const luciole::MediaState& a, const luciole::MediaState& b) {
    return a.active == b.active
        && a.video == b.video
        && a.loaded == b.loaded
        && a.playing == b.playing
        && a.ended == b.ended
        && a.frameReady == b.frameReady
        && a.width == b.width
        && a.height == b.height
        && a.error == b.error
        && std::abs(a.duration - b.duration) < 0.001
        && std::abs(a.position - b.position) < 0.018;
  }

  double streamStartSeconds(const AVStream* stream) {
    if (stream == nullptr || stream->start_time == AV_NOPTS_VALUE) {
      return 0.0;
    }
    return static_cast<double>(stream->start_time) * av_q2d(stream->time_base);
  }

  // Frame timestamp in seconds relative to the start of the stream, or a negative value when unknown.
  double frameSeconds(const AVFrame* frame, const AVStream* stream, double startOffset) {
    const std::int64_t raw = frame->best_effort_timestamp != AV_NOPTS_VALUE ? frame->best_effort_timestamp : frame->pts;
    if (raw == AV_NOPTS_VALUE || stream == nullptr) {
      return -1.0;
    }
    const double seconds = static_cast<double>(raw) * av_q2d(stream->time_base) - startOffset;
    return std::max(0.0, seconds);
  }
} // namespace

struct luciole::MediaPlayer::Impl : std::enable_shared_from_this<MediaPlayer::Impl> {
  struct QueuedFrame {
    AVFrame* frame = nullptr;
    double pts = 0.0;
  };

  std::thread worker;
  std::mutex wakeMutex;
  std::condition_variable wakeCv;
  std::atomic<bool> stop{false};
  std::atomic<bool> closed{false};
  std::atomic<bool> paused{true};
  std::atomic<int> side{720};

  std::atomic<std::uint64_t> serialCounter{0};
  std::atomic<bool> framePostPending{false};
  mutable std::mutex frameMutex;
  std::shared_ptr<const MediaFrame> latestFrame;

  mutable std::mutex stateMutex;
  MediaState state;
  bool loadedFlag = false;
  bool playingFlag = false;
  bool endedFlag = false;
  double sharedPosition = 0.0;
  double sharedDuration = 0.0;
  int sharedWidth = 0;
  int sharedHeight = 0;
  std::string errorText;

  bool videoWanted = false;

  std::mutex seekMutex;
  bool seekPending = false;
  double seekTarget = 0.0;

  // Decoder resources, owned by the worker thread for the lifetime of one open().
  AVFormatContext* format = nullptr;
  AVCodecContext* videoCodec = nullptr;
  AVCodecContext* audioCodec = nullptr;
  int videoIndex = -1;
  int audioIndex = -1;
  AVPacket* packet = nullptr;
  AVFrame* decoded = nullptr;
  AVFrame* lastShownFrame = nullptr;
  SwsContext* sws = nullptr;
  SwrContext* swr = nullptr;
  pa_simple* pulse = nullptr;
  bool audioUsable = false;
  double videoStart = 0.0;
  double audioStart = 0.0;
  double duration = 0.0;
  int sourceW = 0;
  int sourceH = 0;
  std::deque<QueuedFrame> videoQueue;
  struct PlaybackState {
    const AVStream* videoStream = nullptr;
    const AVStream* audioStream = nullptr;
    bool hasVideo = false;
    bool hasAudio = false;
    bool eofDecoded = false;
    bool audioDrained = false;
    bool endedState = false;
    bool previewPending = false;
    bool hasShownFrame = false;
    bool audioDiscardSet = false;
    double audioDiscardUntil = 0.0;
    double videoDiscardUntil = 0.0;
    double seekOrigin = 0.0;
    double audioEnd = 0.0;
    double nextAudioPts = 0.0;
    double wallBasePos = 0.0;
    gint64 wallBaseUs = 0;
    double frozenPos = 0.0;
    double lastVideoPts = 0.0;
    bool wasPaused = false;
    int appliedSide = 0;
  };
  PlaybackState playback;
  bool playbackFailed = false;

  std::function<void()> changedCallback;
  std::function<void()> frameCallback;

  guint tickId = 0;
  bool inTick = false;

  ~Impl() { close(); }

  void wake() {
    {
      std::scoped_lock lock(wakeMutex);
    }
    wakeCv.notify_all();
  }

  void waitBriefly(int milliseconds) {
    std::unique_lock lock(wakeMutex);
    wakeCv.wait_for(lock, std::chrono::milliseconds(milliseconds));
  }

  void requestSeek(double seconds) {
    {
      std::scoped_lock lock(seekMutex);
      seekTarget = seconds;
      seekPending = true;
    }
    wake();
  }

  bool takeSeek(double& target) {
    std::scoped_lock lock(seekMutex);
    if (!seekPending) {
      return false;
    }
    seekPending = false;
    target = seekTarget;
    return true;
  }

  void setErrorText(std::string message) {
    std::scoped_lock lock(stateMutex);
    errorText = std::move(message);
    loadedFlag = false;
    playingFlag = false;
    endedFlag = false;
  }

  void updatePlaybackState(double position, bool playing, bool ended) {
    std::scoped_lock lock(stateMutex);
    sharedPosition = position;
    playingFlag = playing;
    endedFlag = ended;
  }

  void clearVideoQueue() {
    for (auto& item : videoQueue) {
      if (item.frame != nullptr) {
        av_frame_free(&item.frame);
      }
    }
    videoQueue.clear();
  }

  void releaseMedia() {
    clearVideoQueue();
    if (lastShownFrame != nullptr) {
      av_frame_free(&lastShownFrame);
    }
    if (decoded != nullptr) {
      av_frame_free(&decoded);
    }
    if (packet != nullptr) {
      av_packet_free(&packet);
    }
    if (swr != nullptr) {
      swr_free(&swr);
    }
    if (sws != nullptr) {
      sws_freeContext(sws);
      sws = nullptr;
    }
    if (videoCodec != nullptr) {
      avcodec_free_context(&videoCodec);
    }
    if (audioCodec != nullptr) {
      avcodec_free_context(&audioCodec);
    }
    if (format != nullptr) {
      avformat_close_input(&format);
    }
    if (pulse != nullptr) {
      pa_simple_free(pulse);
      pulse = nullptr;
    }
    audioUsable = false;
    videoIndex = -1;
    audioIndex = -1;
    sourceW = 0;
    sourceH = 0;
    duration = 0.0;
  }

  bool initSwr() {
    if (audioCodec == nullptr) {
      return false;
    }
    if (swr != nullptr) {
      swr_free(&swr);
    }
    AVChannelLayout outLayout = AV_CHANNEL_LAYOUT_STEREO;
    const int allocated = swr_alloc_set_opts2(
        &swr, &outLayout, AV_SAMPLE_FMT_S16, kAudioRate, &audioCodec->ch_layout, audioCodec->sample_fmt,
        audioCodec->sample_rate, 0, nullptr
    );
    if (allocated < 0 || swr == nullptr) {
      return false;
    }
    if (swr_init(swr) < 0) {
      swr_free(&swr);
      return false;
    }
    return true;
  }

  bool openCodec(int index, AVCodecContext*& codec) {
    const auto& parameters = format->streams[index]->codecpar;
    const AVCodec* decoder = avcodec_find_decoder(parameters->codec_id);
    if (decoder == nullptr) {
      return false;
    }
    codec = avcodec_alloc_context3(decoder);
    if (codec == nullptr) {
      return false;
    }
    if (avcodec_parameters_to_context(codec, parameters) < 0 || avcodec_open2(codec, decoder, nullptr) < 0) {
      avcodec_free_context(&codec);
      return false;
    }
    return true;
  }

  bool openMedia(const std::string& path, bool videoMode) {
    videoWanted = videoMode;
    if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0) {
      setErrorText(i18n::tr("preview.status.media-failed"));
      return false;
    }
    if (avformat_find_stream_info(format, nullptr) < 0) {
      setErrorText(i18n::tr("preview.status.media-failed"));
      return false;
    }
    if (format->duration != AV_NOPTS_VALUE && format->duration > 0) {
      duration = static_cast<double>(format->duration) / AV_TIME_BASE;
    }
    if (videoMode) {
      videoIndex = av_find_best_stream(format, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    }
    audioIndex = av_find_best_stream(format, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (videoIndex >= 0) {
      if (!openCodec(videoIndex, videoCodec)) {
        videoIndex = -1;
      } else {
        videoStart = streamStartSeconds(format->streams[videoIndex]);
        sourceW = videoCodec->width;
        sourceH = videoCodec->height;
      }
    }
    if (audioIndex >= 0) {
      if (!openCodec(audioIndex, audioCodec)) {
        audioIndex = -1;
      } else {
        audioStart = streamStartSeconds(format->streams[audioIndex]);
      }
    }
    if (videoIndex < 0 && audioIndex < 0) {
      setErrorText(i18n::tr("preview.status.media-failed"));
      return false;
    }
    if (audioIndex >= 0) {
      pa_sample_spec spec{};
      spec.format = PA_SAMPLE_S16LE;
      spec.rate = kAudioRate;
      spec.channels = kAudioChannels;
      pa_buffer_attr attributes{};
      attributes.maxlength = static_cast<std::uint32_t>(-1);
      attributes.tlength = static_cast<std::uint32_t>(pa_usec_to_bytes(60000, &spec));
      attributes.prebuf = static_cast<std::uint32_t>(-1);
      attributes.minreq = static_cast<std::uint32_t>(-1);
      int error = 0;
      pulse =
          pa_simple_new(nullptr, "Luciole", PA_STREAM_PLAYBACK, nullptr, "media", &spec, nullptr, &attributes, &error);
      if (pulse == nullptr) {
        kLog.warn("PulseAudio output unavailable: {}", pa_strerror(error));
        if (videoIndex < 0) {
          setErrorText(i18n::tr("preview.status.media-failed"));
          return false;
        }
        // Video can still play silently: drop the audio decoder and skip audio packets.
        if (audioCodec != nullptr) {
          avcodec_free_context(&audioCodec);
        }
        audioIndex = -1;
      } else {
        audioUsable = true;
        if (!initSwr()) {
          pa_simple_free(pulse);
          pulse = nullptr;
          audioUsable = false;
          if (videoIndex < 0) {
            setErrorText(i18n::tr("preview.status.media-failed"));
            return false;
          }
          if (audioCodec != nullptr) {
            avcodec_free_context(&audioCodec);
          }
          audioIndex = -1;
        }
      }
    }
    packet = av_packet_alloc();
    decoded = av_frame_alloc();
    if (packet == nullptr || decoded == nullptr) {
      setErrorText(i18n::tr("preview.status.media-failed"));
      return false;
    }
    {
      std::scoped_lock lock(stateMutex);
      errorText.clear();
      loadedFlag = true;
      playingFlag = !paused.load();
      endedFlag = false;
      sharedPosition = 0.0;
      sharedDuration = duration;
      sharedWidth = sourceW;
      sharedHeight = sourceH;
    }
    return true;
  }

  void targetDimensions(int& width, int& height) const {
    const int srcW = sourceW > 0 ? sourceW : (lastShownFrame != nullptr ? lastShownFrame->width : 0);
    const int srcH = sourceH > 0 ? sourceH : (lastShownFrame != nullptr ? lastShownFrame->height : 0);
    const auto [outW, outH] = fitTarget(srcW, srcH, side.load());
    width = outW;
    height = outH;
  }

  void publishCurrentFrame() {
    if (lastShownFrame == nullptr || closed.load()) {
      return;
    }
    int outWidth = 0;
    int outHeight = 0;
    targetDimensions(outWidth, outHeight);
    if (outWidth < 2 || outHeight < 2 || lastShownFrame->width <= 0 || lastShownFrame->height <= 0) {
      return;
    }
    sws = sws_getCachedContext(
        sws, lastShownFrame->width, lastShownFrame->height, static_cast<AVPixelFormat>(lastShownFrame->format),
        outWidth, outHeight, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr
    );
    if (sws == nullptr) {
      return;
    }
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(outWidth) * static_cast<std::size_t>(outHeight) * 4U);
    std::uint8_t* destination[4] = {rgba.data(), nullptr, nullptr, nullptr};
    int destinationLines[4] = {outWidth * 4, 0, 0, 0};
    sws_scale(
        sws, lastShownFrame->data, lastShownFrame->linesize, 0, lastShownFrame->height, destination, destinationLines
    );
    auto frame = std::make_shared<MediaFrame>();
    frame->width = outWidth;
    frame->height = outHeight;
    frame->rgba = std::move(rgba);
    frame->serial = ++serialCounter;
    {
      std::scoped_lock lock(frameMutex);
      latestFrame = frame;
    }
    postFrame();
  }

  void displayFrame(AVFrame* frame) {
    if (lastShownFrame != nullptr) {
      av_frame_free(&lastShownFrame);
    }
    lastShownFrame = frame;
    publishCurrentFrame();
  }

  void failPlayback() {
    setErrorText(i18n::tr("preview.status.media-failed"));
    playbackFailed = true;
  }

  double clockPosition() {
    if (playback.hasAudio && audioUsable && pulse != nullptr) {
      int error = 0;
      const pa_usec_t latency = pa_simple_get_latency(pulse, &error);
      const double latencySeconds = error < 0 ? 0.0 : static_cast<double>(latency) / 1e6;
      const double position = playback.audioEnd - latencySeconds;
      const double upper = std::max(playback.audioEnd, playback.seekOrigin);
      return std::clamp(position, playback.seekOrigin, upper);
    }
    double position = playback.wallBasePos + static_cast<double>(g_get_monotonic_time() - playback.wallBaseUs) / 1e6;
    if (duration > 0.0) {
      position = std::min(position, duration);
    }
    return std::max(0.0, position);
  }

  bool processAudioFrame(AVFrame* frame, bool allowWrite) {
    if (audioCodec == nullptr || swr == nullptr) {
      return true;
    }
    double start = frameSeconds(frame, playback.audioStream, audioStart);
    if (start < 0.0) {
      start = playback.nextAudioPts;
    }
    const int64_t delay = swr_get_delay(swr, audioCodec->sample_rate);
    const int capacity =
        static_cast<int>(av_rescale_rnd(delay + frame->nb_samples, kAudioRate, audioCodec->sample_rate, AV_ROUND_UP));
    if (capacity <= 0) {
      return true;
    }
    std::vector<std::int16_t> pcm(static_cast<std::size_t>(capacity) * kAudioChannels);
    std::uint8_t* output[1] = {reinterpret_cast<std::uint8_t*>(pcm.data())};
    const int converted =
        swr_convert(swr, output, capacity, const_cast<const std::uint8_t**>(frame->extended_data), frame->nb_samples);
    if (converted <= 0) {
      return true;
    }
    const double frameSecondsValue = static_cast<double>(converted) / kAudioRate;
    int skip = 0;
    if (playback.audioDiscardSet && start < playback.audioDiscardUntil) {
      skip = static_cast<int>(std::lround((playback.audioDiscardUntil - start) * kAudioRate));
      skip = std::clamp(skip, 0, converted);
      if (skip < converted) {
        playback.audioDiscardSet = false;
      }
    } else if (playback.audioDiscardSet) {
      playback.audioDiscardSet = false;
    }
    if (skip < converted && allowWrite && audioUsable && pulse != nullptr) {
      const std::int16_t* samples = pcm.data() + static_cast<std::size_t>(skip) * kAudioChannels;
      const std::size_t bytes = static_cast<std::size_t>(converted - skip) * kAudioChannels * sizeof(std::int16_t);
      int error = 0;
      if (pa_simple_write(pulse, samples, bytes, &error) < 0) {
        kLog.warn("PulseAudio write failed: {}", pa_strerror(error));
        pa_simple_free(pulse);
        pulse = nullptr;
        audioUsable = false;
        playback.wallBasePos = playback.audioEnd;
        playback.wallBaseUs = g_get_monotonic_time();
        if (!playback.hasVideo) {
          failPlayback();
          return false;
        }
        return true;
      }
      playback.audioEnd = start + frameSecondsValue;
    }
    playback.nextAudioPts = start + frameSecondsValue;
    return true;
  }

  void drainVideo() {
    while (videoCodec != nullptr && decoded != nullptr) {
      const int received = avcodec_receive_frame(videoCodec, decoded);
      if (received < 0) {
        break;
      }
      double pts = frameSeconds(decoded, playback.videoStream, videoStart);
      if (pts < 0.0) {
        pts = playback.lastVideoPts + 0.04;
      }
      playback.lastVideoPts = pts;
      AVFrame* held = av_frame_alloc();
      if (held != nullptr) {
        av_frame_move_ref(held, decoded);
        videoQueue.push_back({.frame = held, .pts = pts});
        while (videoQueue.size() > kMaxQueuedVideoFrames) {
          auto& front = videoQueue.front();
          if (front.frame != nullptr) {
            av_frame_free(&front.frame);
          }
          videoQueue.pop_front();
        }
      }
      av_frame_unref(decoded);
    }
  }

  bool drainAudio() {
    while (audioCodec != nullptr && decoded != nullptr) {
      const int received = avcodec_receive_frame(audioCodec, decoded);
      if (received < 0) {
        break;
      }
      const bool allowWrite = !paused.load();
      if (!processAudioFrame(decoded, allowWrite)) {
        av_frame_unref(decoded);
        return false;
      }
      av_frame_unref(decoded);
    }
    return true;
  }

  bool decodeNextPacket() {
    const int read = av_read_frame(format, packet);
    if (read < 0) {
      if (read == AVERROR_EOF) {
        if (playback.hasVideo) {
          avcodec_send_packet(videoCodec, nullptr);
          drainVideo();
        }
        if (playback.hasAudio) {
          avcodec_send_packet(audioCodec, nullptr);
          if (!drainAudio()) {
            return false;
          }
        }
        playback.eofDecoded = true;
        return true;
      }
      failPlayback();
      return false;
    }
    bool ok = true;
    if (playback.hasVideo && packet->stream_index == videoIndex) {
      if (avcodec_send_packet(videoCodec, packet) >= 0) {
        drainVideo();
      }
    } else if (
        playback.hasAudio && packet->stream_index == audioIndex && avcodec_send_packet(audioCodec, packet) >= 0
    ) {
      ok = drainAudio();
    }
    av_packet_unref(packet);
    return ok;
  }

  void doSeek(double requested) {
    const double target = std::clamp(requested, 0.0, duration > 0.0 ? duration : requested);
    auto timestamp = static_cast<std::int64_t>(target * AV_TIME_BASE);
    if (format->start_time != AV_NOPTS_VALUE) {
      timestamp += format->start_time;
    }
    if (av_seek_frame(format, -1, timestamp, AVSEEK_FLAG_BACKWARD) < 0) {
      (void)av_seek_frame(format, -1, timestamp, 0);
    }
    if (videoCodec != nullptr) {
      avcodec_flush_buffers(videoCodec);
    }
    if (audioCodec != nullptr) {
      avcodec_flush_buffers(audioCodec);
    }
    if (swr != nullptr) {
      swr_close(swr);
      if (swr_init(swr) < 0) {
        swr_free(&swr);
        audioUsable = false;
      }
    }
    if (pulse != nullptr) {
      int error = 0;
      pa_simple_flush(pulse, &error);
    }
    clearVideoQueue();
    playback.seekOrigin = target;
    playback.audioEnd = target;
    playback.nextAudioPts = target;
    playback.audioDiscardSet = true;
    playback.audioDiscardUntil = target;
    playback.videoDiscardUntil = target;
    playback.wallBasePos = target;
    playback.wallBaseUs = g_get_monotonic_time();
    playback.frozenPos = target;
    playback.lastVideoPts = target;
    playback.eofDecoded = false;
    playback.audioDrained = false;
    playback.endedState = false;
    updatePlaybackState(target, !paused.load(), false);
  }

  void applySideChange() {
    const int currentSide = side.load();
    if (currentSide != playback.appliedSide) {
      playback.appliedSide = currentSide;
      if (playback.hasVideo && lastShownFrame != nullptr) {
        publishCurrentFrame();
      }
    }
  }

  void displayDueFrames(double position) {
    if (!playback.hasVideo) {
      return;
    }
    AVFrame* chosen = nullptr;
    while (!videoQueue.empty() && videoQueue.front().pts <= position + kFrameLeadSeconds) {
      auto item = videoQueue.front();
      videoQueue.pop_front();
      if (item.pts < playback.videoDiscardUntil - kSeekEpsilon) {
        if (item.frame != nullptr) {
          av_frame_free(&item.frame);
        }
        continue;
      }
      if (chosen != nullptr) {
        av_frame_free(&chosen);
      }
      chosen = item.frame;
    }
    if (chosen != nullptr) {
      playback.videoDiscardUntil = 0.0;
      playback.hasShownFrame = true;
      displayFrame(chosen);
    }
  }

  bool previewFrameWhilePaused() {
    if (!playback.hasVideo) {
      return true;
    }
    AVFrame* candidate = nullptr;
    while (!stop.load()) {
      while (!videoQueue.empty()) {
        auto item = videoQueue.front();
        if (item.pts >= playback.videoDiscardUntil - kSeekEpsilon) {
          videoQueue.pop_front();
          if (candidate != nullptr) {
            av_frame_free(&candidate);
          }
          playback.videoDiscardUntil = 0.0;
          playback.hasShownFrame = true;
          displayFrame(item.frame);
          return true;
        }
        videoQueue.pop_front();
        if (candidate != nullptr) {
          av_frame_free(&candidate);
        }
        candidate = item.frame;
      }
      if (playback.eofDecoded) {
        break;
      }
      if (!decodeNextPacket()) {
        if (candidate != nullptr) {
          av_frame_free(&candidate);
        }
        return false;
      }
    }
    if (candidate != nullptr) {
      playback.videoDiscardUntil = 0.0;
      playback.hasShownFrame = true;
      displayFrame(candidate);
    }
    return true;
  }

  void pausedStep() {
    if (!playback.wasPaused) {
      playback.frozenPos = clockPosition();
      updatePlaybackState(playback.frozenPos, false, playback.endedState);
      playback.wasPaused = true;
      if (playback.hasVideo && !playback.hasShownFrame) {
        playback.previewPending = true;
      }
    }
    double target = 0.0;
    if (takeSeek(target)) {
      doSeek(target);
      playback.frozenPos = target;
      playback.previewPending = playback.hasVideo;
      updatePlaybackState(target, false, false);
    }
    if (playback.previewPending) {
      if (!previewFrameWhilePaused()) {
        failPlayback();
        return;
      }
      playback.previewPending = false;
    }
    const double pausedPosition =
        playback.hasAudio && audioUsable && pulse != nullptr ? clockPosition() : playback.frozenPos;
    updatePlaybackState(pausedPosition, false, playback.endedState);
    applySideChange();
    waitBriefly(20);
  }

  void playingStep() {
    if (playback.wasPaused) {
      double resumePosition = playback.frozenPos;
      if (playback.hasAudio && audioUsable && pulse != nullptr) {
        resumePosition = playback.audioEnd;
      }
      playback.wallBasePos = resumePosition;
      playback.wallBaseUs = g_get_monotonic_time();
      playback.wasPaused = false;
      playback.previewPending = false;
    }
    double target = 0.0;
    if (takeSeek(target)) {
      doSeek(target);
      playback.wallBasePos = target;
      playback.wallBaseUs = g_get_monotonic_time();
    } else if (playback.endedState) {
      // Play pressed after the end: restart from the beginning.
      doSeek(0.0);
      playback.wallBasePos = 0.0;
      playback.wallBaseUs = g_get_monotonic_time();
    }
    if (playback.eofDecoded && videoQueue.empty()) {
      if (playback.hasAudio && audioUsable && pulse != nullptr && !playback.audioDrained) {
        int error = 0;
        pa_simple_drain(pulse, &error);
        playback.audioDrained = true;
      }
      playback.endedState = true;
      paused.store(true);
      playback.wasPaused = true;
      const double endPosition = duration > 0.0 ? duration : clockPosition();
      playback.frozenPos = endPosition;
      updatePlaybackState(endPosition, false, true);
      waitBriefly(20);
      return;
    }
    const double position = clockPosition();
    displayDueFrames(position);
    applySideChange();
    updatePlaybackState(position, true, false);
    if (!playback.eofDecoded && videoQueue.size() < kMaxQueuedVideoFrames) {
      if (!decodeNextPacket()) {
        playbackFailed = true;
      }
    } else {
      waitBriefly(5);
    }
  }

  void workerLoop() {
    while (!stop.load() && !playbackFailed) {
      if (paused.load()) {
        pausedStep();
      } else {
        playingStep();
      }
    }
  }

  void run(const std::string& path, bool videoMode) {
    if (!openMedia(path, videoMode)) {
      releaseMedia();
      return;
    }
    playback = {};
    playbackFailed = false;
    playback.videoStream = videoIndex >= 0 ? format->streams[videoIndex] : nullptr;
    playback.audioStream = audioIndex >= 0 ? format->streams[audioIndex] : nullptr;
    playback.hasVideo = videoIndex >= 0 && videoCodec != nullptr;
    playback.hasAudio = audioIndex >= 0 && audioCodec != nullptr;
    playback.previewPending = playback.hasVideo && paused.load();
    playback.wasPaused = paused.load();
    playback.appliedSide = side.load();
    playback.wallBaseUs = g_get_monotonic_time();
    workerLoop();
    releaseMedia();
  }

  static void destroyHolder(gpointer data) { delete static_cast<std::shared_ptr<Impl>*>(data); }

  void postFrame() {
    if (closed.load() || framePostPending.exchange(true)) {
      return;
    }
    auto self = shared_from_this();
    g_main_context_invoke_full(
        g_main_context_default(), G_PRIORITY_HIGH,
        [](gpointer data) -> gboolean {
          auto self = *static_cast<std::shared_ptr<Impl>*>(data);
          self->deliverFrame();
          return G_SOURCE_REMOVE;
        },
        new std::shared_ptr<Impl>(std::move(self)), &Impl::destroyHolder
    );
  }

  void deliverFrame() {
    framePostPending.store(false);
    if (closed.load()) {
      return;
    }
    bool first = false;
    {
      std::scoped_lock lock(stateMutex);
      first = !state.frameReady;
      state.frameReady = true;
    }
    if (frameCallback) {
      frameCallback();
    }
    if (first && changedCallback) {
      changedCallback();
    }
  }

  void publishState(MediaState next, bool notify) {
    bool changed = false;
    {
      std::scoped_lock lock(stateMutex);
      changed = !sameState(state, next);
      state = std::move(next);
    }
    if (changed && notify && changedCallback) {
      changedCallback();
    }
  }

  void poll() {
    if (closed.load()) {
      return;
    }
    MediaState next;
    next.active = true;
    next.video = videoWanted;
    bool hasError = false;
    {
      std::scoped_lock lock(stateMutex);
      next.frameReady = state.frameReady;
      if (!errorText.empty()) {
        hasError = true;
        next.error = errorText;
        next.loaded = false;
        next.playing = false;
      } else {
        next.loaded = loadedFlag;
        next.playing = playingFlag;
        next.ended = endedFlag;
        next.position = sharedPosition;
        next.duration = sharedDuration;
        next.width = sharedWidth;
        next.height = sharedHeight;
      }
    }
    if (hasError) {
      publishState(std::move(next), true);
      return;
    }
    publishState(std::move(next), true);
  }

  static gboolean onTick(gpointer data) {
    auto* holder = static_cast<std::shared_ptr<Impl>*>(data);
    auto self = *holder;
    if (self->closed.load()) {
      self->tickId = 0;
      return G_SOURCE_REMOVE;
    }
    self->inTick = true;
    self->poll();
    self->inTick = false;
    if (self->closed.load()) {
      self->tickId = 0;
      return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
  }

  void startTimer() {
    if (tickId != 0) {
      return;
    }
    auto self = shared_from_this();
    tickId = g_timeout_add_full(
        G_PRIORITY_DEFAULT, kTickMs, &Impl::onTick, new std::shared_ptr<Impl>(std::move(self)), &Impl::destroyHolder
    );
  }

  void close() {
    if (!worker.joinable() && tickId == 0) {
      closed.store(true);
      framePostPending.store(false);
      {
        std::scoped_lock lock(frameMutex);
        latestFrame.reset();
      }
      {
        std::scoped_lock lock(stateMutex);
        state = {};
      }
      return;
    }
    closed.store(true);
    framePostPending.store(false);
    if (tickId != 0) {
      const guint id = tickId;
      tickId = 0;
      if (!inTick) {
        g_source_remove(id);
      }
    }
    changedCallback = nullptr;
    frameCallback = nullptr;
    stop.store(true);
    paused.store(true);
    wake();
    if (worker.joinable()) {
      worker.join();
    }
    {
      std::scoped_lock lock(frameMutex);
      latestFrame.reset();
    }
    {
      std::scoped_lock lock(stateMutex);
      state = {};
    }
  }
};

luciole::MediaPlayer::MediaPlayer() : m_impl(std::make_shared<Impl>()) {}

luciole::MediaPlayer::~MediaPlayer() {
  if (m_impl) {
    m_impl->close();
  }
}

void luciole::MediaPlayer::setChangedCallback(std::function<void()> changed) {
  m_impl->changedCallback = std::move(changed);
}

void luciole::MediaPlayer::setFrameCallback(std::function<void()> frame) { m_impl->frameCallback = std::move(frame); }

void luciole::MediaPlayer::open(const std::string& path, bool video, bool autoplay, int sideBound) {
  auto& self = *m_impl;
  if (self.worker.joinable()) {
    self.close();
    self.closed.store(false);
  }
  self.closed.store(false);
  self.stop.store(false);
  self.videoWanted = video;
  self.side.store(std::clamp(sideBound > 0 ? sideBound : 720, kMinSide, kMaxSide));
  self.paused.store(!autoplay);
  self.framePostPending.store(false);
  {
    std::scoped_lock lock(self.seekMutex);
    self.seekPending = false;
  }
  {
    std::scoped_lock lock(self.frameMutex);
    self.latestFrame.reset();
  }
  {
    std::scoped_lock lock(self.stateMutex);
    self.state = {};
    self.state.active = true;
    self.state.video = video;
    self.loadedFlag = false;
    self.playingFlag = false;
    self.endedFlag = false;
    self.sharedPosition = 0.0;
    self.sharedDuration = 0.0;
    self.sharedWidth = 0;
    self.sharedHeight = 0;
    self.errorText.clear();
  }
  self.worker = std::thread([impl = m_impl, path, video] { impl->run(path, video); });
  self.startTimer();
}

void luciole::MediaPlayer::close() {
  if (m_impl) {
    m_impl->close();
  }
}

void luciole::MediaPlayer::setPaused(bool paused) {
  auto& self = *m_impl;
  if (!self.worker.joinable() || self.closed.load()) {
    return;
  }
  if (!paused) {
    bool ended = false;
    {
      std::scoped_lock lock(self.stateMutex);
      ended = self.endedFlag;
    }
    if (ended) {
      self.requestSeek(0.0);
    }
  }
  self.paused.store(paused);
  self.wake();
}

void luciole::MediaPlayer::togglePause() {
  bool playing = false;
  {
    std::scoped_lock lock(m_impl->stateMutex);
    playing = m_impl->playingFlag;
  }
  setPaused(playing);
}

void luciole::MediaPlayer::seek(double seconds) {
  auto& self = *m_impl;
  if (!self.worker.joinable() || self.closed.load()) {
    return;
  }
  double durationValue = 0.0;
  {
    std::scoped_lock lock(self.stateMutex);
    durationValue = self.sharedDuration;
  }
  const double target = std::clamp(seconds, 0.0, durationValue > 0.0 ? durationValue : seconds);
  self.requestSeek(target);
}

void luciole::MediaPlayer::setSide(int sideBound) {
  auto& self = *m_impl;
  self.side.store(std::clamp(sideBound > 0 ? sideBound : 720, kMinSide, kMaxSide));
  self.wake();
}

luciole::MediaState luciole::MediaPlayer::state() const {
  std::scoped_lock lock(m_impl->stateMutex);
  return m_impl->state;
}

std::shared_ptr<const luciole::MediaFrame> luciole::MediaPlayer::frame() const {
  std::scoped_lock lock(m_impl->frameMutex);
  return m_impl->latestFrame;
}
