// Lip sync and looping, measured from the far end. Receives one NDI source that
// is playing a clip which flashes white and beeps together once a second, and
// prints each flash with its beep's offset from it and the time since the last
// flash. A loop point that drops or repeats frames shows up as a spacing that
// is not the clip's own; sound that drifts shows up as a growing offset.
//
// Times are the sender's NDI timestamps, so the network and this program's own
// scheduling are not in the numbers. Build as ndi_route_probe.c says.
//   ndi_av_probe "Source" 60
//
// A clip for it, whose sound is deliberately longer than its picture:
//   ffmpeg -f lavfi -i "color=c=0x202020:s=1280x720:r=25:d=4,\
//     drawbox=c=white:t=fill:enable='lt(mod(t,1),0.079)'" \
//     -f lavfi -i "aevalsrc='0.5*sin(2*PI*1000*t)*lt(mod(t,1),0.08)':s=48000:d=4.1" \
//     -pix_fmt yuv420p clip.mp4

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "Processing.NDI.Lib.h"

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char** argv) {
  if (argc < 3 || !NDIlib_initialize()) return 2;
  setvbuf(stdout, NULL, _IOLBF, 0);
  NDIlib_find_create_t fc = {true, NULL, NULL};
  NDIlib_find_instance_t finder = NDIlib_find_create_v2(&fc);
  const NDIlib_source_t* hit = NULL;
  for (double end = now() + 10; !hit && now() < end;) {
    uint32_t n = 0;
    NDIlib_find_wait_for_sources(finder, 250);
    const NDIlib_source_t* all = NDIlib_find_get_current_sources(finder, &n);
    for (uint32_t i = 0; i < n; ++i)
      if (strstr(all[i].p_ndi_name, argv[1])) hit = &all[i];
  }
  if (!hit) return printf("not found\n"), 1;

  NDIlib_recv_create_v3_t rc = {0};
  rc.source_to_connect_to = *hit;
  rc.color_format = NDIlib_recv_color_format_UYVY_BGRA;
  rc.bandwidth = NDIlib_recv_bandwidth_highest;
  rc.p_ndi_recv_name = "ndi_av_probe";
  NDIlib_recv_instance_t recv = NDIlib_recv_create_v3(&rc);

  double flash = 0, lastFlash = 0, beep = 0, lastLoud = 0, lastVideo = 0;
  double worstGap = 0, minOff = 1e9, maxOff = -1e9, minGap = 1e9, maxGap = 0;
  int white = 1, frames = 0, flashes = 0, pending = 0;
  const double end = now() + atof(argv[2]);
  while (now() < end) {
    NDIlib_video_frame_v2_t v;
    NDIlib_audio_frame_v2_t a;
    const int type = NDIlib_recv_capture_v2(recv, &v, &a, NULL, 100);
    if (type == NDIlib_frame_type_video) {
      const double t = v.timestamp / 1e7;
      const int w = v.p_data[(v.yres / 2) * v.line_stride_in_bytes + v.xres + 1] > 150;
      if (lastVideo && t - lastVideo > worstGap) worstGap = t - lastVideo;
      if (w && !white) {
        lastFlash = flash;
        flash = t;
        pending = 1;
      }
      white = w, lastVideo = t, ++frames;
      NDIlib_recv_free_video_v2(recv, &v);
    } else if (type == NDIlib_frame_type_audio) {
      for (int i = 0; i < a.no_samples; ++i) {
        if (fabsf(a.p_data[i]) < 0.05f) continue;
        const double t = a.timestamp / 1e7 + (double)i / a.sample_rate;
        if (t - lastLoud > 0.2) beep = t;
        lastLoud = t;
      }
      NDIlib_recv_free_audio_v2(recv, &a);
    }
    if (pending && fabs(beep - flash) < 0.4 && lastVideo - flash > 0.1) {
      pending = 0;
      const double off = (beep - flash) * 1000, gap = (flash - lastFlash) * 1000;
      if (lastFlash) {
        ++flashes;
        if (off < minOff) minOff = off;
        if (off > maxOff) maxOff = off;
        if (gap < minGap) minGap = gap;
        if (gap > maxGap) maxGap = gap;
      }
      if (argc > 3) printf("beep %+6.1f ms after flash, %7.1f ms since last\n", off, lastFlash ? gap : 0);
    }
  }
  printf("%d frames, %d flashes. beep after flash %.1f to %.1f ms. between "
         "flashes %.1f to %.1f ms. longest frame gap %.1f ms\n",
         frames, flashes, minOff, maxOff, minGap, maxGap, worstGap * 1000);
  return 0;
}
