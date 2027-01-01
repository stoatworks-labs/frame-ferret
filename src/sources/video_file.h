#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "app/node.h"

namespace ferret {

/// What ffmpeg says about a file, as far as playing it needs.
struct MediaInfo {
  bool hasVideo = false;
  bool hasAudio = false;
  bool interlaced = false;
  bool hdr = false;
  /// The YCbCr matrix is written in the file. Many exports leave it out, and
  /// ffmpeg then assumes BT.601 even at 1080p, which skews every colour.
  bool matrixTagged = false;
  bool rgb = false;
  int height = 0;
};

/// Reads the stream lines `ffmpeg -i <file>` prints. Pure.
MediaInfo parseMediaInfo(const std::string& ffmpegText);

/// Samples that belong to frame `n`, counted from the start of the file. They
/// add up exactly: 59.94 gives 800 and 801 in turn, never a rounded 800.8.
int samplesForFrame(const Rate& rate, int sampleRate, int64_t n);

/// ffmpeg's arguments for one pass through the file, without the executable.
/// The picture is fitted inside the node's size with black bars, never
/// stretched.
std::vector<std::string> videoPassArguments(const std::string& path,
                                            const NodeConfig& config,
                                            const MediaInfo& info);
std::vector<std::string> audioPassArguments(const std::string& path);

/// A video file, looping for ever, with its sound. A still picture works too
/// and is simply held.
///
/// `config.target` is the path. `config.rate` must be the engine's own rate:
/// every poll() hands over the next frame and the sound that belongs to it, so
/// poll() is the clock. Playing off a second clock is how players end up
/// repeating one frame and skipping another every few seconds.
///
/// ffmpeg decodes, in one process for picture and one for sound. Each loop is
/// a new pair, started while the last one is still playing. Sound is taken by
/// the frame, padded with silence or cut to the picture's length, so the two
/// start every loop together: in most files they differ by a few ms, which
/// would otherwise add up loop after loop.
std::unique_ptr<Source> makeVideoFileSource(const NodeConfig& config,
                                            std::string& error);

}  // namespace ferret
