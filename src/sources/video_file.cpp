#include "sources/video_file.h"

#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>

#include "core/pixel_format.h"
#include "core/subprocess.h"
#include "transports/ffmpeg.h"

namespace ferret {
namespace {

using Clock = std::chrono::steady_clock;

constexpr int kSampleRate = 48000;
constexpr int kChannels = 2;
/// Frames decoded ahead. Covers a slow moment in the decoder, and the change
/// from one pass to the next.
constexpr size_t kAhead = 8;
/// Out of frames for this long is a player that has stopped, not a hiccup.
constexpr auto kStalled = std::chrono::seconds(1);

/// The first video or audio stream line's own text, or empty.
std::string streamLine(const std::string& text, const std::string& type) {
  std::istringstream in(text);
  std::string line;
  while (std::getline(in, line)) {
    if (line.find("Stream #") == std::string::npos) continue;
    if (line.find(": " + type + ": ") == std::string::npos) continue;
    // Cover art is listed as a video stream.
    if (line.find("(attached pic)") != std::string::npos) continue;
    return line;
  }
  return {};
}

class VideoFileSource final : public Source {
 public:
  VideoFileSource(NodeConfig config, std::string ffmpeg, std::string path,
                  MediaInfo info)
      : config_(std::move(config)),
        ffmpeg_(std::move(ffmpeg)),
        path_(std::move(path)),
        info_(info),
        hasAudio_(info.hasAudio) {
    stride_ = tightStrideBytes(PixelFormat::uyvy8, config_.width);
    for (auto& slot : ring_) {
      slot.pixels.resize(static_cast<size_t>(stride_) * config_.height);
    }
    worker_ = std::thread([this] { run(); });
  }

  ~VideoFileSource() override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stop_ = true;
    }
    space_.notify_all();
    worker_.join();
  }

  const std::string& id() const override { return config_.id; }

  bool connected() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return started_ && (still_ || Clock::now() - lastFrame_ < kStalled);
  }

  bool poll(unsigned,
            const std::function<void(const VideoFrame&)>& onVideo) override {
    pendingAudio_.reset();
    Slot* slot = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      // A few frames in hand before the first goes out, or the start stutters.
      if (!started_ && filled_ < kAhead / 2 && !still_) return false;
      if (filled_ == 0) {
        // Nothing is skipped to catch up: picture and sound both wait, so they
        // are still together afterwards.
        if (started_ && !still_) ++missed_;
        return false;
      }
      slot = &ring_[head_];
      started_ = true;
      lastFrame_ = Clock::now();
    }

    // No lock: the worker never touches a filled slot.
    VideoFrame f;
    f.width = config_.width;
    f.height = config_.height;
    f.strideBytes = stride_;
    f.data = slot->pixels.data();
    f.format = PixelFormat::uyvy8;
    f.colour = config_.height >= 720 ? ColourSpace::bt709 : ColourSpace::bt601;
    f.range = QuantRange::narrow;
    f.rate = config_.rate;
    if (onVideo) onVideo(f);
    pendingAudio_ = std::move(slot->audio);

    {
      std::lock_guard<std::mutex> lock(mutex_);
      head_ = (head_ + 1) % kAhead;
      --filled_;
    }
    space_.notify_one();
    return true;
  }

  std::unique_ptr<AudioFrame> takeAudio() override {
    return std::move(pendingAudio_);
  }

 private:
  struct Slot {
    std::vector<uint8_t> pixels;
    std::unique_ptr<AudioFrame> audio;
  };

  /// One pass through the file.
  struct Pass {
    std::unique_ptr<Subprocess> video;
    std::unique_ptr<Subprocess> audio;
  };

  bool stopping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stop_;
  }

  Pass startPass() {
    Pass pass;
    std::string error;
    pass.video = spawnSubprocess(
        ffmpeg_, videoPassArguments(path_, config_, info_), error);
    if (pass.video && hasAudio_) {
      pass.audio = spawnSubprocess(ffmpeg_, audioPassArguments(path_), error);
    }
    if (!error.empty()) report(error);
    return pass;
  }

  /// Fills `size` bytes. Returns how many arrived: short at the end of the
  /// stream, or when stopping.
  size_t fill(Subprocess& from, uint8_t* to, size_t size) {
    size_t got = 0;
    while (got < size) {
      const int n = from.read(to + got, size - got, 100);
      if (n < 0) break;
      if (n == 0) {
        // Keep stderr moving: a full pipe there blocks the decoder.
        noteErrors(from);
        if (stopping()) break;
        continue;
      }
      got += static_cast<size_t>(n);
    }
    return got;
  }

  void run() {
    Pass pass = startPass();
    while (!stopping()) {
      Pass next;
      const int64_t frames = play(pass, next);
      noteErrors(pass.video.get());
      noteErrors(pass.audio.get());
      retire(std::move(pass));
      if (stopping()) {
        retire(std::move(next));
        break;
      }
      if (frames == 1) {
        // A still. It stays up; decoding it again every frame would be silly.
        std::unique_lock<std::mutex> lock(mutex_);
        still_ = true;
        space_.wait(lock, [this] { return stop_; });
        break;
      }
      if (frames == 0) {
        report("no picture came out of " + path_);
        std::unique_lock<std::mutex> lock(mutex_);
        if (space_.wait_for(lock, std::chrono::seconds(1),
                            [this] { return stop_; })) {
          break;
        }
      }
      pass = next.video ? std::move(next) : startPass();
    }
    retire(std::move(pass));
    if (reaper_.joinable()) reaper_.join();
  }

  /// Decodes one pass into the ring and returns its length in frames. `next`
  /// is started on the way, and sits with its pipes full until it is needed.
  int64_t play(Pass& pass, Pass& next) {
    if (!pass.video) return 0;
    bool audioLeft = pass.audio != nullptr;
    for (int64_t n = 0;; ++n) {
      Slot* slot = nullptr;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        space_.wait(lock, [this] { return stop_ || filled_ < kAhead; });
        if (stop_) return n;
        slot = &ring_[(head_ + filled_) % kAhead];
      }
      if (fill(*pass.video, slot->pixels.data(), slot->pixels.size()) !=
          slot->pixels.size()) {
        return n;
      }
      slot->audio = hasAudio_ ? audioFor(pass, n, audioLeft) : nullptr;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        ++filled_;
      }
      reportMissed();
      if (n == 1) next = startPass();
    }
  }

  std::unique_ptr<AudioFrame> audioFor(Pass& pass, int64_t n, bool& left) {
    const int samples = samplesForFrame(config_.rate, kSampleRate, n);
    const size_t wanted = static_cast<size_t>(samples) * kChannels;
    interleaved_.assign(wanted, 0.0f);
    if (left) {
      const size_t bytes = wanted * sizeof(float);
      left = fill(*pass.audio, reinterpret_cast<uint8_t*>(interleaved_.data()),
                  bytes) == bytes;
    }
    auto audio = std::make_unique<AudioFrame>();
    audio->sampleRate = kSampleRate;
    audio->channels = kChannels;
    audio->samplesPerChannel = samples;
    audio->data.resize(wanted);
    for (int c = 0; c < kChannels; ++c) {
      for (int i = 0; i < samples; ++i) {
        audio->data[static_cast<size_t>(c) * samples + i] =
            interleaved_[static_cast<size_t>(i) * kChannels + c];
      }
    }
    return audio;
  }

  /// Ends a pass off this thread. Sound that outlasts the picture leaves its
  /// ffmpeg blocked on a full pipe, and killing that can take half a second:
  /// far longer than the frames in hand.
  void retire(Pass pass) {
    if (!pass.video && !pass.audio) return;
    if (reaper_.joinable()) reaper_.join();
    reaper_ = std::thread([p = std::move(pass)]() mutable {
      p.video.reset();
      p.audio.reset();
    });
  }

  void noteErrors(Subprocess* process) {
    if (process) noteErrors(*process);
  }
  void noteErrors(Subprocess& process) {
    const std::string said = Ffmpeg::summariseError(process.drainErrors());
    if (!said.empty()) report(said);
  }

  /// Once per message: a damaged file says the same thing every loop.
  void report(const std::string& message) {
    if (message == said_) return;
    said_ = message;
    std::fprintf(stderr, "file %s: %s\n", config_.id.c_str(), message.c_str());
  }

  void reportMissed() {
    uint64_t missed = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (missed_ == 0 || Clock::now() - missedReported_ <
                              std::chrono::seconds(10)) {
        return;
      }
      missed = missed_;
      missed_ = 0;
      missedReported_ = Clock::now();
    }
    std::fprintf(stderr,
                 "file %s: this machine is not decoding it fast enough, %llu "
                 "frames were held\n",
                 config_.id.c_str(), static_cast<unsigned long long>(missed));
  }

  const NodeConfig config_;
  const std::string ffmpeg_;
  const std::string path_;
  const MediaInfo info_;
  const bool hasAudio_;
  int stride_ = 0;

  std::array<Slot, kAhead> ring_;
  mutable std::mutex mutex_;
  std::condition_variable space_;
  size_t head_ = 0;
  size_t filled_ = 0;
  bool stop_ = false;
  bool started_ = false;
  bool still_ = false;
  uint64_t missed_ = 0;
  Clock::time_point lastFrame_;
  Clock::time_point missedReported_;

  std::unique_ptr<AudioFrame> pendingAudio_;  ///< frame thread only

  // Worker thread only.
  std::vector<float> interleaved_;
  std::string said_;
  std::thread reaper_;

  std::thread worker_;
};

}  // namespace

MediaInfo parseMediaInfo(const std::string& text) {
  MediaInfo info;
  info.hasAudio = !streamLine(text, "Audio").empty();
  const std::string video = streamLine(text, "Video");
  if (video.empty()) return info;
  info.hasVideo = true;

  // "Video: h264 (High), yuv420p(tv, bt709, top first), 1920x1080 [SAR ...".
  // The colour words are only looked for before the size, so that nothing in
  // a later field can match.
  size_t sizeAt = std::string::npos;
  for (size_t x = video.find('x'); x != std::string::npos;
       x = video.find('x', x + 1)) {
    size_t from = x, to = x + 1;
    while (from > 0 && std::isdigit((unsigned char)video[from - 1])) --from;
    while (to < video.size() && std::isdigit((unsigned char)video[to])) ++to;
    // Two digits each side, which "0x31637661" does not have.
    if (x - from >= 2 && to - x > 2 && from >= 2 &&
        video.compare(from - 2, 2, ", ") == 0) {
      sizeAt = from;
      info.height = std::atoi(video.c_str() + x + 1);
      break;
    }
  }
  const std::string format = video.substr(0, sizeAt);
  auto has = [&format](const char* word) {
    return format.find(word) != std::string::npos;
  };
  info.interlaced = has("top first") || has("bottom first") ||
                    has("top coded first") || has("bottom coded first");
  info.hdr = has("smpte2084") || has("arib-std-b67");
  info.rgb = has("rgb") || has("bgr") || has("gbr") || has("pal8");
  // The matrix is the first of "matrix/primaries/transfer", or stands alone
  // when all three agree. Primaries without a matrix follow a slash.
  for (const std::string m : {"bt709", "bt470bg", "smpte170m", "smpte240m",
                              "fcc", "bt2020nc", "bt2020c"}) {
    for (size_t at = format.find(m); at != std::string::npos;
         at = format.find(m, at + 1)) {
      const char before = at > 0 ? format[at - 1] : ' ';
      const size_t end = at + m.size();
      const char after = end < format.size() ? format[end] : ')';
      if ((before == '(' || before == ' ') &&
          (after == '/' || after == ',' || after == ')')) {
        info.matrixTagged = true;
      }
    }
  }
  return info;
}

int samplesForFrame(const Rate& rate, int sampleRate, int64_t n) {
  const auto upTo = [&](int64_t frame) {
    return frame * sampleRate * rate.den / rate.num;
  };
  return static_cast<int>(upTo(n + 1) - upTo(n));
}

std::vector<std::string> videoPassArguments(const std::string& path,
                                            const NodeConfig& config,
                                            const MediaInfo& info) {
  const std::string w = std::to_string(config.width);
  const std::string h = std::to_string(config.height);

  std::string filter;
  // Both fields become frames, so 50i plays as the 50 pictures it is.
  if (info.interlaced) filter += "bwdif=mode=send_field,";
  // start_time=0: a stream that begins late holds its first picture from the
  // file's own start, which is where the sound is counted from too.
  filter += "fps=" + std::to_string(config.rate.num) + "/" +
            std::to_string(config.rate.den) + ":start_time=0,";
  // Square pixels first, or widescreen SD comes out as 4:3.
  filter += "scale=w='trunc(iw*if(sar,sar,1)/2)*2':h=ih,setsar=1,";
  filter += "scale=" + w + ":" + h + ":force_original_aspect_ratio=decrease";
  if (!info.matrixTagged && !info.rgb) {
    filter += std::string(":in_color_matrix=") +
              (info.height >= 720 ? "bt709" : "bt601");
  }
  filter += std::string(":out_color_matrix=") +
            (config.height >= 720 ? "bt709" : "bt601") + ":out_range=tv,";
  filter += "pad=" + w + ":" + h + ":(ow-iw)/2:(oh-ih)/2";

  return {"-hide_banner", "-nostdin", "-loglevel", "error",
          "-i",           path,       "-map",      "0:V:0",
          "-vf",          filter,     "-f",        "rawvideo",
          "-pix_fmt",     "uyvy422",  "pipe:1"};
}

std::vector<std::string> audioPassArguments(const std::string& path) {
  // first_pts=0 and async: silence where the sound starts late or has a hole,
  // so that sample n is always n/48000 s into the file.
  return {"-hide_banner", "-nostdin",
          "-loglevel",    "error",
          "-i",           path,
          "-map",         "0:a:0",
          "-af",          "aresample=48000:async=1:first_pts=0",
          "-ac",          std::to_string(kChannels),
          "-f",           "f32le",
          "pipe:1"};
}

std::unique_ptr<Source> makeVideoFileSource(const NodeConfig& config,
                                            std::string& error) {
  if (config.target.empty()) {
    error = "a file node needs a \"target\": the path of the video to play";
    return nullptr;
  }
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path given(
      std::u8string(config.target.begin(), config.target.end()));
  const fs::path full = fs::absolute(given, ec);
  const std::u8string u8 = full.u8string();
  const std::string path(u8.begin(), u8.end());
  if (!fs::is_regular_file(full, ec)) {
    error = "there is no file at " + path +
            (given.is_absolute() ? "" : " (a full path is safest)");
    return nullptr;
  }

  const std::string ffmpeg = Ffmpeg::locate(config.ffmpegPath);
  if (ffmpeg.empty()) {
    error = Ffmpeg::searchReport(config.ffmpegPath);
    return nullptr;
  }

  // With nothing to write ffmpeg describes the file and exits with an error,
  // so only the text counts.
  std::string spawnError;
  auto probe =
      spawnSubprocess(ffmpeg, {"-hide_banner", "-nostdin", "-i", path},
                      spawnError);
  if (!probe) {
    error = spawnError;
    return nullptr;
  }
  probe->waitForExit(10000);
  const std::string text = probe->drainErrors();
  const MediaInfo info = parseMediaInfo(text);
  if (!info.hasVideo) {
    error = info.hasAudio ? path + " has sound but no picture"
                          : "ffmpeg cannot play " + path + ": " +
                                Ffmpeg::summariseError(text);
    return nullptr;
  }
  if (info.hdr) {
    std::fprintf(stderr,
                 "file %s: this is HDR video and is not converted, so it will "
                 "look flat and dull. Use an SDR copy\n",
                 config.id.c_str());
  }
  return std::make_unique<VideoFileSource>(config, ffmpeg, path, info);
}

}  // namespace ferret
