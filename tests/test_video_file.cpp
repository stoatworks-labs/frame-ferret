#include "sources/video_file.h"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

#include "check.h"

using namespace ferret;

namespace {

constexpr int kW = 16, kH = 4;
constexpr int kFrames = 10;
const Rate kRate{60000, 1001};
constexpr const char* kFakeVariable = "FERRET_TEST_FAKE_FFMPEG";
std::string g_self;

/// Stands in for ffmpeg, so looping is tested on machines without one. Frame n
/// is filled with the byte n+1, and its sound with (n+1)/100, which makes a
/// slip between the two visible in any frame. The file's name says how long
/// its sound is.
int fakeFfmpeg(int argc, char** argv) {
#if defined(_WIN32)
  _setmode(_fileno(stdout), _O_BINARY);
#endif
  std::string input, format;
  for (int i = 1; i + 1 < argc; ++i) {
    if (!std::strcmp(argv[i], "-i")) input = argv[i + 1];
    if (!std::strcmp(argv[i], "-f")) format = argv[i + 1];
  }
  auto named = [&input](const char* w) {
    return input.find(w) != std::string::npos;
  };
  if (format.empty()) {
    if (named("broken")) {
      std::fprintf(stderr, "Invalid data found when processing input\n");
      return 1;
    }
    std::fprintf(stderr, "  Stream #0:0: Video: h264, yuv420p(tv, bt709), "
                         "16x4, 25 fps\n");
    if (!named("mute") && !named("still")) {
      std::fprintf(stderr, "  Stream #0:1: Audio: aac, 48000 Hz, stereo\n");
    }
    return 1;
  }
  const int frames = named("still") ? 1 : kFrames;
  if (format == "rawvideo") {
    for (int n = 0; n < frames; ++n) {
      const std::vector<uint8_t> pixels(kW * 2 * kH, uint8_t(n + 1));
      std::fwrite(pixels.data(), 1, pixels.size(), stdout);
    }
    return 0;
  }
  const int last = named("short") ? 7 : named("long") ? 400 : kFrames;
  for (int n = 0; n < last; ++n) {
    const std::vector<float> s(samplesForFrame(kRate, 48000, n) * 2,
                               float(n + 1) / 100);
    std::fwrite(s.data(), sizeof(float), s.size(), stdout);
  }
  return 0;
}

std::string touch(const std::string& name) {
  const auto p = std::filesystem::temp_directory_path() / ("ferret-" + name);
  std::ofstream(p) << "x";
  return p.string();
}

NodeConfig node(const std::string& file) {
  NodeConfig c;
  c.id = "clip";
  c.kind = NodeKind::videoFile;
  c.target = file;
  c.width = kW;
  c.height = kH;
  c.rate = kRate;
  c.ffmpegPath = g_self;
  return c;
}

struct Played {
  std::vector<int> picture;
  std::vector<float> sound;  ///< -1 for none, -2 if a frame's sound is mixed
  std::vector<int> samples;
  bool audioWithoutPicture = false;
};

Played play(Source& s, size_t frames) {
  Played out;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(20);
  while (out.picture.size() < frames &&
         std::chrono::steady_clock::now() < deadline) {
    int value = 0;
    const bool got = s.poll(1, [&value](const VideoFrame& f) {
      value = f.data[0];
      for (int i = 0; i < f.strideBytes * f.height; ++i) {
        if (f.data[i] != value) value = -1;
      }
    });
    auto audio = s.takeAudio();
    if (!got) {
      if (audio) out.audioWithoutPicture = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    out.picture.push_back(value);
    float level = -1;
    if (audio && !audio->data.empty()) {
      level = audio->data[0];
      for (float v : audio->data) {
        if (v != level) level = -2;
      }
    }
    out.sound.push_back(level);
    out.samples.push_back(audio ? audio->samplesPerChannel : 0);
  }
  return out;
}

/// Every loop is whole and in order, and its sound starts with its picture
/// however long the sound in the file is.
void loopsStayTogether(const std::string& name, int soundFrames) {
  std::string e;
  auto s = makeVideoFileSource(node(touch(name)), e);
  CHECK(s != nullptr);
  if (!s) return;
  const Played p = play(*s, kFrames * 5);
  CHECK_EQ(p.picture.size(), size_t{kFrames * 5});
  CHECK(!p.audioWithoutPicture);
  int wrongPicture = 0, wrongSound = 0;
  for (size_t i = 0; i < p.picture.size(); ++i) {
    const int n = int(i % kFrames);
    if (p.picture[i] != n + 1) ++wrongPicture;
    const float want = n < soundFrames ? float(n + 1) / 100 : 0.0f;
    if (std::fabs(p.sound[i] - want) > 1e-6f) ++wrongSound;
  }
  CHECK_EQ(wrongPicture, 0);
  CHECK_EQ(wrongSound, 0);
  CHECK(s->connected());
}

void silentFilesAndStills() {
  std::string e;
  auto s = makeVideoFileSource(node(touch("mute")), e);
  const Played p = play(*s, 25);
  CHECK_EQ(p.picture.size(), size_t{25});
  CHECK_EQ(p.sound[0], -1.0f);

  auto still = makeVideoFileSource(node(touch("still")), e);
  const Played one = play(*still, 1);
  CHECK_EQ(one.picture.size(), size_t{1});
  // Long past the point where a video that stopped would be called dead.
  std::this_thread::sleep_for(std::chrono::milliseconds(1300));
  CHECK(!still->poll(1, nullptr));
  CHECK(still->connected());
}

void badFilesSayWhy() {
  std::string e;
  CHECK(!makeVideoFileSource(node(""), e));
  CHECK(!e.empty());
  CHECK(!makeVideoFileSource(node("/no/such/clip.mp4"), e));
  CHECK(e.find("clip.mp4") != std::string::npos);
  CHECK(!makeVideoFileSource(node(touch("broken")), e));
  CHECK(e.find("Invalid data") != std::string::npos);
}

void samplesAddUp() {
  int64_t sum = 0;
  for (int64_t n = 0; n < 60000; ++n) sum += samplesForFrame(kRate, 48000, n);
  CHECK_EQ(sum, int64_t{48000} * 1001);
  CHECK_EQ(samplesForFrame({50, 1}, 48000, 7), 960);
}

/// Lines captured from ffmpeg 8.1.2.
void ffmpegsDescriptionIsRead() {
  auto i = parseMediaInfo(
      "  Stream #0:0[0x1](und): Video: h264 (High) (avc1 / 0x31637661), "
      "yuv420p(progressive), 1280x720 [SAR 1:1 DAR 16:9], 12 kb/s, 25 fps\n"
      "  Stream #0:1[0x2](und): Audio: aac (LC), 48000 Hz, mono, fltp\n");
  CHECK(i.hasVideo && i.hasAudio && !i.matrixTagged && !i.interlaced);
  CHECK_EQ(i.height, 720);

  i = parseMediaInfo(
      "  Stream #0:0[0x1e0]: Video: mpeg2video (Main), yuv420p(tv, "
      "bt470bg/unknown/unknown, top first), 720x576 [SAR 64:45 DAR 16:9]\n");
  CHECK(i.matrixTagged && i.interlaced && !i.hasAudio);
  CHECK_EQ(i.height, 576);

  auto line = [](const std::string& format) {
    return parseMediaInfo("Stream #0:0: Video: hevc (Main) (hvc1 / 0x3163), " +
                          format + ", 1920x1080, 25 fps\n");
  };
  CHECK(line("yuv420p(tv, bt709, progressive)").matrixTagged);
  CHECK(line("yuv420p(tv, bt709)").matrixTagged);
  CHECK(!line("yuv420p(tv, unknown/bt709/bt709)").matrixTagged);
  CHECK(line("yuv420p10le(tv, bt2020nc/bt2020/smpte2084)").hdr);
  CHECK(line("rgb24(pc, gbr/unknown/unknown)").rgb);

  // Cover art is not a picture to play.
  i = parseMediaInfo(
      "Stream #0:0: Audio: mp3, 44100 Hz\n"
      "Stream #0:1: Video: mjpeg, yuvj420p(pc), 600x600 (attached pic)\n");
  CHECK(!i.hasVideo && i.hasAudio);
}

void untaggedHdIsNotTakenForSd() {
  NodeConfig c = node("x");
  c.width = 1920;
  c.height = 1080;
  MediaInfo i;
  i.height = 1080;
  auto filter = [&] { return videoPassArguments("x", c, i)[9]; };
  CHECK(filter().find("in_color_matrix=bt709") != std::string::npos);
  i.height = 576;
  CHECK(filter().find("in_color_matrix=bt601") != std::string::npos);
  i.matrixTagged = true;
  CHECK(filter().find("in_color_matrix") == std::string::npos);
  CHECK(filter().find("bwdif") == std::string::npos);
  i.interlaced = true;
  CHECK(filter().find("bwdif") == 0);
}

void run() {
  samplesAddUp();
  ffmpegsDescriptionIsRead();
  untaggedHdIsNotTakenForSd();
  badFilesSayWhy();
  loopsStayTogether("same", kFrames);
  loopsStayTogether("short", 7);
  loopsStayTogether("long", kFrames);
  silentFilesAndStills();
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stderr, nullptr, _IONBF, 0);
  if (const char* fake = std::getenv(kFakeVariable); fake && *fake) {
    return fakeFfmpeg(argc, argv);
  }
  g_self = argc > 1 ? argv[1] : argv[0];
#if defined(_WIN32)
  _putenv_s(kFakeVariable, "1");
#else
  ::setenv(kFakeVariable, "1", 1);
#endif
  std::printf("video_file\n");
  run();
  std::printf("video_file: %d checks, %d failed\n", ferret_test::g_checks,
              ferret_test::g_failures);
  return ferret_test::g_failures == 0 ? 0 : 1;
}
