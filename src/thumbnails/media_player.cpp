#include "thumbnails/media_player.h"

#include "core/log.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <format>
#include <glib.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mutex>
#include <thread>
#include <utility>

namespace {
  constexpr Logger kLog("media");
  constexpr int kTickMs = 100;
  constexpr int kMinSide = 160;
  constexpr int kMaxSide = 1920;
  constexpr double kLoadGraceSeconds = 0.35;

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
} // namespace

struct luciole::MediaPlayer::Impl : std::enable_shared_from_this<MediaPlayer::Impl> {
  mpv_handle* mpv = nullptr;
  mpv_render_context* render = nullptr;
  std::thread renderThread;

  std::mutex wakeMutex;
  std::condition_variable wakeCv;
  bool wake = false;
  std::atomic<bool> stop{false};
  std::atomic<bool> closed{false};

  std::atomic<int> side{720};
  std::atomic<int> targetW{320};
  std::atomic<int> targetH{180};
  std::atomic<bool> targetDirty{false};

  std::atomic<std::uint64_t> serialCounter{0};
  std::atomic<bool> framePostPending{false};
  mutable std::mutex frameMutex;
  std::shared_ptr<const MediaFrame> latestFrame;

  mutable std::mutex stateMutex;
  MediaState state;

  // Main-thread playback bookkeeping.
  bool videoWanted = false;
  bool loadedFlag = false;
  bool dimsKnown = false;
  int sourceW = 0;
  int sourceH = 0;
  std::string errorText;
  gint64 startUs = 0;
  guint tickId = 0;
  bool inTick = false;

  // Main-thread callbacks.
  std::function<void()> changedCallback;
  std::function<void()> frameCallback;

  // Render-thread scratch surface (aligned for mpv's SIMD paths).
  std::uint8_t* scratch = nullptr;
  std::size_t scratchSize = 0;

  ~Impl() { close(); }

  void setOption(const char* name, const std::string& value) {
    if (mpv == nullptr) {
      return;
    }
    const int result = mpv_set_option_string(mpv, name, value.c_str());
    if (result < 0) {
      kLog.warn("mpv option {} rejected: {}", name, mpv_error_string(result));
    }
  }

  void wakeRenderThread() {
    {
      std::scoped_lock lock(wakeMutex);
      wake = true;
    }
    wakeCv.notify_one();
  }

  static void onRenderUpdate(void* data) { static_cast<Impl*>(data)->wakeRenderThread(); }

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

  void renderOnce() {
    if (render == nullptr) {
      return;
    }
    const uint64_t flags = mpv_render_context_update(render);
    const bool dirty = targetDirty.exchange(false);
    if (!(flags & MPV_RENDER_UPDATE_FRAME) && !dirty) {
      return;
    }
    const int width = targetW.load();
    const int height = targetH.load();
    if (width < 2 || height < 2) {
      return;
    }
    const std::size_t stride = ((static_cast<std::size_t>(width) * 4U + 63U) / 64U) * 64U;
    const std::size_t needed = stride * static_cast<std::size_t>(height);
    if (needed > scratchSize) {
      std::free(scratch);
      scratch = nullptr;
      scratchSize = 0;
      if (posix_memalign(reinterpret_cast<void**>(&scratch), 64, needed) != 0) {
        scratch = nullptr;
        return;
      }
      scratchSize = needed;
    }
    int size[2] = {width, height};
    std::size_t strideArg = stride;
    char format[] = "rgb0";
    void* pointer = scratch;
    mpv_render_param params[] = {
        {MPV_RENDER_PARAM_SW_SIZE, &size[0]},     {MPV_RENDER_PARAM_SW_FORMAT, &format[0]},
        {MPV_RENDER_PARAM_SW_STRIDE, &strideArg}, {MPV_RENDER_PARAM_SW_POINTER, pointer},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    const int result = mpv_render_context_render(render, params);
    if (result < 0) {
      return;
    }
    auto frame = std::make_shared<MediaFrame>();
    frame->width = width;
    frame->height = height;
    frame->rgba.resize(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4U);
    for (int y = 0; y < height; ++y) {
      const std::uint8_t* source = scratch + stride * static_cast<std::size_t>(y);
      std::uint8_t* target = frame->rgba.data() + static_cast<std::size_t>(width) * 4U * static_cast<std::size_t>(y);
      for (int x = 0; x < width; ++x) {
        target[x * 4 + 0] = source[x * 4 + 0];
        target[x * 4 + 1] = source[x * 4 + 1];
        target[x * 4 + 2] = source[x * 4 + 2];
        target[x * 4 + 3] = 255;
      }
    }
    frame->serial = ++serialCounter;
    {
      std::scoped_lock lock(frameMutex);
      latestFrame = frame;
    }
    postFrame();
  }

  void renderLoop() {
    std::unique_lock lock(wakeMutex);
    while (true) {
      wakeCv.wait(lock, [this] { return stop.load() || wake; });
      if (stop.load()) {
        break;
      }
      wake = false;
      lock.unlock();
      renderOnce();
      lock.lock();
    }
  }

  void drainEvents() {
    if (mpv == nullptr) {
      return;
    }
    while (true) {
      mpv_event* event = mpv_wait_event(mpv, 0);
      if (event == nullptr || event->event_id == MPV_EVENT_NONE) {
        break;
      }
      if (event->event_id == MPV_EVENT_FILE_LOADED) {
        loadedFlag = true;
      } else if (event->event_id == MPV_EVENT_END_FILE) {
        const auto* end = static_cast<mpv_event_end_file*>(event->data);
        if (end->reason == MPV_END_FILE_REASON_ERROR) {
          errorText = i18n::tr("preview.status.media-failed");
        }
      }
    }
  }

  void poll() {
    if (closed.load()) {
      return;
    }
    drainEvents();
    MediaState next;
    next.active = true;
    next.video = videoWanted;
    if (!errorText.empty()) {
      next.error = errorText;
      next.loaded = false;
      next.playing = false;
      next.frameReady = false;
      {
        std::scoped_lock lock(stateMutex);
        next.frameReady = state.frameReady;
      }
      publishState(std::move(next), true);
      return;
    }
    if (mpv == nullptr) {
      next.error = errorText.empty() ? i18n::tr("preview.status.media-failed") : errorText;
      publishState(std::move(next), true);
      return;
    }
    double position = 0.0;
    double duration = 0.0;
    const bool havePosition = mpv_get_property(mpv, "time-pos", MPV_FORMAT_DOUBLE, &position) == 0;
    const bool haveDuration = mpv_get_property(mpv, "duration", MPV_FORMAT_DOUBLE, &duration) == 0;
    int pause = 1;
    int eof = 0;
    int idle = 0;
    mpv_get_property(mpv, "pause", MPV_FORMAT_FLAG, &pause);
    mpv_get_property(mpv, "eof-reached", MPV_FORMAT_FLAG, &eof);
    mpv_get_property(mpv, "idle-active", MPV_FORMAT_FLAG, &idle);
    if (!loadedFlag
        && idle != 0
        && startUs > 0
        && static_cast<double>(g_get_monotonic_time() - startUs) / G_USEC_PER_SEC > kLoadGraceSeconds) {
      errorText = i18n::tr("preview.status.media-failed");
      next.error = errorText;
      publishState(std::move(next), true);
      return;
    }
    int width = 0;
    int height = 0;
    if (videoWanted) {
      std::int64_t displayW = 0;
      std::int64_t displayH = 0;
      if (mpv_get_property(mpv, "dwidth", MPV_FORMAT_INT64, &displayW) == 0
          && mpv_get_property(mpv, "dheight", MPV_FORMAT_INT64, &displayH) == 0
          && displayW > 0
          && displayH > 0) {
        width = static_cast<int>(displayW);
        height = static_cast<int>(displayH);
      } else {
        std::int64_t codedW = 0;
        std::int64_t codedH = 0;
        if (mpv_get_property(mpv, "width", MPV_FORMAT_INT64, &codedW) == 0
            && mpv_get_property(mpv, "height", MPV_FORMAT_INT64, &codedH) == 0
            && codedW > 0
            && codedH > 0) {
          width = static_cast<int>(codedW);
          height = static_cast<int>(codedH);
        }
      }
      if (width > 0 && height > 0 && (!dimsKnown || width != sourceW || height != sourceH)) {
        sourceW = width;
        sourceH = height;
        dimsKnown = true;
        const auto [outWidth, outHeight] = fitTarget(width, height, side.load());
        if (outWidth != targetW.load() || outHeight != targetH.load()) {
          targetW.store(outWidth);
          targetH.store(outHeight);
          targetDirty.store(true);
          wakeRenderThread();
        }
      }
    }
    next.loaded = loadedFlag;
    next.ended = loadedFlag && eof != 0;
    next.playing = loadedFlag && pause == 0 && eof == 0 && idle == 0;
    next.position = havePosition && position > 0.0 ? position : 0.0;
    next.duration = haveDuration && duration > 0.0 ? duration : 0.0;
    next.width = width;
    next.height = height;
    {
      std::scoped_lock lock(stateMutex);
      next.frameReady = state.frameReady;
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
    if (!mpv && !render && !renderThread.joinable() && tickId == 0) {
      closed.store(true);
      return;
    }
    closed.store(true);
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
    wakeCv.notify_all();
    if (renderThread.joinable()) {
      renderThread.join();
    }
    if (render != nullptr) {
      mpv_render_context_set_update_callback(render, nullptr, nullptr);
      mpv_render_context_free(render);
      render = nullptr;
    }
    if (mpv != nullptr) {
      mpv_terminate_destroy(mpv);
      mpv = nullptr;
    }
    if (scratch != nullptr) {
      std::free(scratch);
      scratch = nullptr;
      scratchSize = 0;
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
  if (self.mpv != nullptr || self.render != nullptr) {
    self.close();
    self.closed.store(false);
  }
  self.videoWanted = video;
  self.side.store(std::clamp(sideBound > 0 ? sideBound : 720, kMinSide, kMaxSide));
  self.loadedFlag = false;
  self.dimsKnown = false;
  self.sourceW = 0;
  self.sourceH = 0;
  self.errorText.clear();
  self.startUs = g_get_monotonic_time();
  {
    std::scoped_lock lock(self.stateMutex);
    self.state = {};
    self.state.active = true;
    self.state.video = video;
  }
  self.mpv = mpv_create();
  if (self.mpv == nullptr) {
    self.errorText = i18n::tr("preview.status.media-failed");
    MediaState failed;
    failed.active = true;
    failed.video = video;
    failed.error = self.errorText;
    {
      std::scoped_lock lock(self.stateMutex);
      self.state = std::move(failed);
    }
    if (self.changedCallback) {
      self.changedCallback();
    }
    return;
  }
  self.setOption("config", "no");
  self.setOption("vo", "libmpv");
  self.setOption("hwdec", "no");
  self.setOption("audio-display", "no");
  if (!video) {
    self.setOption("vid", "no");
  }
  self.setOption("osc", "no");
  self.setOption("osd-level", "0");
  self.setOption("terminal", "no");
  self.setOption("input-default-bindings", "no");
  self.setOption("input-vo-keyboard", "no");
  self.setOption("idle", "yes");
  self.setOption("keep-open", "yes");
  self.setOption("hr-seek", "yes");
  self.setOption("msg-level", "all=error");
  self.setOption("audio-client-name", "Luciole");
  self.setOption("pause", "yes");
  if (mpv_initialize(self.mpv) < 0) {
    self.errorText = i18n::tr("preview.status.media-failed");
    mpv_terminate_destroy(self.mpv);
    self.mpv = nullptr;
    MediaState failed;
    failed.active = true;
    failed.video = video;
    failed.error = self.errorText;
    {
      std::scoped_lock lock(self.stateMutex);
      self.state = std::move(failed);
    }
    if (self.changedCallback) {
      self.changedCallback();
    }
    return;
  }
  mpv_render_param params[] = {
      {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_SW)},
      {MPV_RENDER_PARAM_INVALID, nullptr},
  };
  if (mpv_render_context_create(&self.render, self.mpv, params) < 0) {
    self.errorText = i18n::tr("preview.status.media-failed");
    mpv_terminate_destroy(self.mpv);
    self.mpv = nullptr;
    self.render = nullptr;
    MediaState failed;
    failed.active = true;
    failed.video = video;
    failed.error = self.errorText;
    {
      std::scoped_lock lock(self.stateMutex);
      self.state = std::move(failed);
    }
    if (self.changedCallback) {
      self.changedCallback();
    }
    return;
  }
  mpv_render_context_set_update_callback(self.render, &Impl::onRenderUpdate, &self);
  self.stop.store(false);
  self.renderThread = std::thread([impl = m_impl] { impl->renderLoop(); });
  self.startTimer();
  if (autoplay) {
    mpv_set_property_string(self.mpv, "pause", "no");
  }
  const char* command[] = {"loadfile", path.c_str(), "replace", nullptr};
  const int loaded = mpv_command(self.mpv, command);
  if (loaded < 0) {
    self.errorText = i18n::tr("preview.status.media-failed");
  }
  self.poll();
}

void luciole::MediaPlayer::close() {
  if (m_impl) {
    m_impl->close();
  }
}

void luciole::MediaPlayer::setPaused(bool paused) {
  auto& self = *m_impl;
  if (self.mpv == nullptr || self.closed.load()) {
    return;
  }
  if (!paused) {
    bool ended = false;
    {
      std::scoped_lock lock(self.stateMutex);
      ended = self.state.ended;
    }
    if (ended) {
      const char* command[] = {"seek", "0", "absolute", nullptr};
      mpv_command(self.mpv, command);
    }
    mpv_set_property_string(self.mpv, "pause", "no");
  } else {
    mpv_set_property_string(self.mpv, "pause", "yes");
  }
  self.poll();
}

void luciole::MediaPlayer::togglePause() {
  auto& self = *m_impl;
  if (self.mpv == nullptr || self.closed.load()) {
    return;
  }
  int paused = 1;
  mpv_get_property(self.mpv, "pause", MPV_FORMAT_FLAG, &paused);
  bool ended = false;
  {
    std::scoped_lock lock(self.stateMutex);
    ended = self.state.ended;
  }
  if (ended) {
    const char* command[] = {"seek", "0", "absolute", nullptr};
    mpv_command(self.mpv, command);
    mpv_set_property_string(self.mpv, "pause", "no");
  } else {
    mpv_set_property_string(self.mpv, "pause", paused != 0 ? "no" : "yes");
  }
  self.poll();
}

void luciole::MediaPlayer::seek(double seconds) {
  auto& self = *m_impl;
  if (self.mpv == nullptr || self.closed.load()) {
    return;
  }
  double duration = 0.0;
  {
    std::scoped_lock lock(self.stateMutex);
    duration = self.state.duration;
  }
  const double target = std::clamp(seconds, 0.0, duration > 0.0 ? duration : seconds);
  static const std::string absolute = "absolute";
  const std::string value = std::format("{:.3f}", target);
  const char* command[] = {"seek", value.c_str(), absolute.c_str(), nullptr};
  mpv_command(self.mpv, command);
  self.poll();
}

void luciole::MediaPlayer::setSide(int sideBound) {
  auto& self = *m_impl;
  const int next = std::clamp(sideBound > 0 ? sideBound : 720, kMinSide, kMaxSide);
  if (self.side.exchange(next) == next) {
    return;
  }
  if (self.dimsKnown && self.sourceW > 0 && self.sourceH > 0) {
    const auto [outWidth, outHeight] = fitTarget(self.sourceW, self.sourceH, next);
    if (outWidth != self.targetW.load() || outHeight != self.targetH.load()) {
      self.targetW.store(outWidth);
      self.targetH.store(outHeight);
      self.targetDirty.store(true);
      self.wakeRenderThread();
    }
  }
}

luciole::MediaState luciole::MediaPlayer::state() const {
  std::scoped_lock lock(m_impl->stateMutex);
  return m_impl->state;
}

std::shared_ptr<const luciole::MediaFrame> luciole::MediaPlayer::frame() const {
  std::scoped_lock lock(m_impl->frameMutex);
  return m_impl->latestFrame;
}
