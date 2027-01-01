// Receives one NDI source by name for N seconds, the way a hardware decoder
// does: connect once, never touch the connection again. Prints every change of
// raster and every gap over 60 ms, which is what a router switch looks like
// from the far end.
//
// Built on the real SDK headers and linked to libndi, so it shares no code
// with Frame Ferret:
//   cc -I"/Library/NDI SDK for Apple/include" tools/ndi_route_probe.c \
//      -L/usr/local/lib -lndi -Wl,-rpath,/usr/local/lib -o build/ndi_route_probe
//   build/ndi_route_probe "Room 1 Screens" 20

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
  if (argc < 3) return 2;
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (!NDIlib_initialize()) return 1;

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
  printf("found %s\n", hit->p_ndi_name);

  NDIlib_recv_create_v3_t rc = {0};
  rc.source_to_connect_to = *hit;
  rc.color_format = NDIlib_recv_color_format_UYVY_BGRA;
  rc.bandwidth = NDIlib_recv_bandwidth_highest;
  rc.p_ndi_recv_name = "ndi_route_probe";
  NDIlib_recv_instance_t recv = NDIlib_recv_create_v3(&rc);

  const double start = now(), end = start + atof(argv[2]);
  double last = 0;
  int w = 0, h = 0, frames = 0;
  while (now() < end) {
    NDIlib_video_frame_v2_t v;
    if (NDIlib_recv_capture_v3(recv, &v, NULL, NULL, 100) !=
        NDIlib_frame_type_video)
      continue;
    const double t = now();
    ++frames;
    const int changed = v.xres != w || v.yres != h;
    if (changed || (last && t - last > 0.06)) {
      // Mean luma, so black is visible as black.
      long sum = 0;
      for (int x = 0; x < v.xres; ++x)
        sum += v.p_data[(v.yres / 2) * v.line_stride_in_bytes + 2 * x + 1];
      printf("%8.3f s  %dx%d  gap %4.0f ms  luma %ld\n", t - start, v.xres,
             v.yres, last ? (t - last) * 1000 : 0, sum / v.xres);
    }
    w = v.xres, h = v.yres, last = t;
    NDIlib_recv_free_video_v2(recv, &v);
  }
  printf("%d frames\n", frames);
  NDIlib_recv_destroy(recv);
  return 0;
}
