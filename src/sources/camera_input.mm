#include "sources/camera_input.h"

#import <AVFoundation/AVFoundation.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "app/main_loop.h"
#include "core/frame.h"

namespace ferret {
namespace {
class CameraSource;
}
}  // namespace ferret

@interface FerretCameraDelegate
    : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, assign) void* owner;
@end

namespace ferret {
namespace {

using Clock = std::chrono::steady_clock;

/// A frame older than this is a device that has stopped, not a slow one. The
/// slowest useful rate is 15 fps, so this is several missed frames.
constexpr auto kStale = std::chrono::milliseconds(500);

NSArray<AVCaptureDevice*>* captureDevices() {
  NSMutableArray* types =
      [NSMutableArray arrayWithObject:AVCaptureDeviceTypeBuiltInWideAngleCamera];
  if (@available(macOS 14.0, *)) {
    [types addObject:AVCaptureDeviceTypeExternal];
  } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [types addObject:AVCaptureDeviceTypeExternalUnknown];
#pragma clang diagnostic pop
  }
  return [AVCaptureDeviceDiscoverySession
             discoverySessionWithDeviceTypes:types
                                   mediaType:AVMediaTypeVideo
                                    position:
                                        AVCaptureDevicePositionUnspecified]
      .devices;
}

/// One Mode per format and rate range; `formats` gets the format each came
/// from, at the same index.
std::vector<CameraInput::Mode> modesOf(
    AVCaptureDevice* device, std::vector<AVCaptureDeviceFormat*>* formats,
    std::vector<AVFrameRateRange*>* ranges) {
  std::vector<CameraInput::Mode> out;
  for (AVCaptureDeviceFormat* f in device.formats) {
    const CMVideoDimensions d =
        CMVideoFormatDescriptionGetDimensions(f.formatDescription);
    for (AVFrameRateRange* r in f.videoSupportedFrameRateRanges) {
      out.push_back({d.width, d.height, r.minFrameRate, r.maxFrameRate});
      if (formats) formats->push_back(f);
      if (ranges) ranges->push_back(r);
    }
  }
  return out;
}

class CameraSource final : public Source {
 public:
  explicit CameraSource(NodeConfig config) : config_(std::move(config)) {
    queue_ = dispatch_queue_create("frame-ferret.camera", DISPATCH_QUEUE_SERIAL);
    delegate_ = [[FerretCameraDelegate alloc] init];
    delegate_.owner = this;
    // Opening a device blocks for a second or more, and it has to happen again
    // whenever the lead comes back, so it gets a thread of its own.
    worker_ = std::thread([this] { supervise(); });
  }

  ~CameraSource() override {
    {
      std::lock_guard<std::mutex> lock(wakeMutex_);
      stop_ = true;
    }
    wake_.notify_all();
    worker_.join();
  }

  const std::string& id() const override { return config_.id; }

  bool connected() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return fresh();
  }

  bool poll(unsigned,
            const std::function<void(const VideoFrame&)>& onVideo) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!fresh()) return false;
    if (onVideo) onVideo(latest_.frame());
    return true;
  }

  /// On queue_.
  void onSample(CMSampleBufferRef sample) {
    CVImageBufferRef image = CMSampleBufferGetImageBuffer(sample);
    if (!image) return;
    CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);

    VideoFrame f;
    f.width = static_cast<int>(CVPixelBufferGetWidth(image));
    f.height = static_cast<int>(CVPixelBufferGetHeight(image));
    f.strideBytes = static_cast<int>(CVPixelBufferGetBytesPerRow(image));
    f.data = static_cast<const uint8_t*>(CVPixelBufferGetBaseAddress(image));
    f.format = PixelFormat::uyvy8;
    f.range = QuantRange::narrow;  // what kCVPixelFormatType_422YpCbCr8 is
    f.rate = config_.rate;
    // Believe the device's tag: plenty of USB capture is 601 at HD sizes, and
    // assuming 709 skews every saturated colour while grey stays perfect.
    f.colour = f.height >= 720 ? ColourSpace::bt709 : ColourSpace::bt601;
    if (CFTypeRef matrix = CVBufferCopyAttachment(
            image, kCVImageBufferYCbCrMatrixKey, nullptr)) {
      if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) {
        f.colour = ColourSpace::bt709;
      } else if (CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) {
        f.colour = ColourSpace::bt601;
      }
      CFRelease(matrix);
    }

    if (f.data && f.width > 0 && f.height > 0) {
      std::lock_guard<std::mutex> lock(mutex_);
      latest_.assign(f);
      arrived_ = Clock::now();
      hasFrame_ = true;
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
  }

 private:
  bool fresh() const { return hasFrame_ && Clock::now() - arrived_ < kStale; }

  void supervise() {
    AVCaptureSession* session = nil;
    AVCaptureDevice* device = nil;
    std::string said;
    for (;;) {
      @autoreleasepool {
        if (session && (!device.connected || !session.running)) {
          std::fprintf(stderr, "camera %s: %s has gone; waiting for it to come back\n",
                     config_.id.c_str(), device.localizedName.UTF8String);
          close(session);
          session = nil;
          device = nil;
        }
        if (!session) {
          std::string why;
          session = open(&device, why);
          // Once per reason: this comes round every second.
          if (!session && why != said) {
            std::fprintf(stderr, "camera %s: %s\n", config_.id.c_str(), why.c_str());
          }
          said = why;
        }
      }
      std::unique_lock<std::mutex> lock(wakeMutex_);
      if (wake_.wait_for(lock, std::chrono::seconds(1),
                         [this] { return stop_; })) {
        break;
      }
    }
    if (session) close(session);
  }

  void close(AVCaptureSession* session) {
    for (AVCaptureVideoDataOutput* out in session.outputs) {
      [out setSampleBufferDelegate:nil queue:nil];
    }
    [session stopRunning];
    // Drain: a sample already on the queue still holds `this`.
    dispatch_sync(queue_, ^{
    });
  }

  AVCaptureSession* open(AVCaptureDevice* __strong* chosen, std::string& why) {
    NSArray<AVCaptureDevice*>* found = captureDevices();
    std::vector<CameraInput::Device> devices;
    for (AVCaptureDevice* d in found) {
      devices.push_back({d.uniqueID.UTF8String, d.localizedName.UTF8String, {}});
    }
    const int at = matchCamera(config_.target, devices, why);
    if (at < 0) return nil;
    AVCaptureDevice* device = found[static_cast<NSUInteger>(at)];

    NSError* err = nil;
    AVCaptureDeviceInput* input =
        [AVCaptureDeviceInput deviceInputWithDevice:device error:&err];
    if (!input) {
      why = device.localizedName.UTF8String + std::string(" will not open: ") +
            (err ? err.localizedDescription.UTF8String : "no reason given");
      return nil;
    }

    AVCaptureSession* session = [[AVCaptureSession alloc] init];
    AVCaptureVideoDataOutput* output = [[AVCaptureVideoDataOutput alloc] init];
    output.videoSettings = @{
      (__bridge NSString*)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_422YpCbCr8)
    };
    // A frame nobody has taken yet is worth less than the next one.
    output.alwaysDiscardsLateVideoFrames = YES;
    [output setSampleBufferDelegate:delegate_ queue:queue_];

    [session beginConfiguration];
    if (![session canAddInput:input] || ![session canAddOutput:output]) {
      [session commitConfiguration];
      why = device.localizedName.UTF8String +
            std::string(" cannot be used for capture");
      return nil;
    }
    [session addInput:input];
    [session addOutput:output];
    [session commitConfiguration];

    std::vector<AVCaptureDeviceFormat*> formats;
    std::vector<AVFrameRateRange*> ranges;
    const auto modes = modesOf(device, &formats, &ranges);
    const int mode = chooseCameraMode(modes, config_.width, config_.height,
                                      config_.rate.approx());
    // The lock is held across startRunning: releasing it first lets the
    // session's preset put its own format back.
    const bool locked = mode >= 0 && [device lockForConfiguration:&err];
    if (locked) {
      const auto& m = modes[static_cast<size_t>(mode)];
      AVFrameRateRange* range = ranges[static_cast<size_t>(mode)];
      device.activeFormat = formats[static_cast<size_t>(mode)];
      // A duration outside the range throws, so a fixed-rate device is given
      // its own duration back rather than our idea of the same number.
      const double fps = config_.rate.approx();
      CMTime duration = CMTimeMake(config_.rate.den,
                                   static_cast<int32_t>(config_.rate.num));
      if (CMTimeCompare(duration, range.minFrameDuration) < 0) {
        duration = range.minFrameDuration;
      } else if (CMTimeCompare(duration, range.maxFrameDuration) > 0) {
        duration = range.maxFrameDuration;
      }
      device.activeVideoMinFrameDuration = duration;
      device.activeVideoMaxFrameDuration = duration;
      const double got = 1.0 / CMTimeGetSeconds(duration);
      std::fprintf(stderr, "camera %s: %s at %dx%d, %.2f fps\n", config_.id.c_str(),
                 device.localizedName.UTF8String, m.width, m.height, got);
      if (m.width != config_.width || m.height != config_.height ||
          std::abs(got - fps) > 0.02) {
        std::fprintf(stderr, "camera %s: %s has no %dx%d at %.2f fps, so it is running "
                   "at %dx%d, %.2f fps\n",
                   config_.id.c_str(), device.localizedName.UTF8String,
                   config_.width, config_.height, fps, m.width, m.height, got);
      }
    }
    [session startRunning];
    if (locked) [device unlockForConfiguration];

    if (!session.running) {
      close(session);
      why = device.localizedName.UTF8String + std::string(" did not start");
      return nil;
    }
    *chosen = device;
    return session;
  }

  NodeConfig config_;
  dispatch_queue_t queue_;
  FerretCameraDelegate* delegate_ = nil;
  std::thread worker_;
  std::mutex wakeMutex_;
  std::condition_variable wake_;
  bool stop_ = false;

  mutable std::mutex mutex_;
  FrameBuffer latest_;
  Clock::time_point arrived_;
  bool hasFrame_ = false;
};

}  // namespace
}  // namespace ferret

@implementation FerretCameraDelegate
- (void)captureOutput:(AVCaptureOutput*)output
    didOutputSampleBuffer:(CMSampleBufferRef)sample
           fromConnection:(AVCaptureConnection*)connection {
  auto* owner = static_cast<ferret::CameraSource*>(self.owner);
  if (owner) owner->onSample(sample);
}
@end

namespace ferret {

bool CameraInput::supported() { return true; }
std::string CameraInput::unsupportedReason() { return {}; }

std::string CameraInput::requestPermission() {
  AVAuthorizationStatus status =
      [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
  if (status == AVAuthorizationStatusNotDetermined) {
    auto answered = std::make_shared<std::atomic<bool>>(false);
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo
                             completionHandler:^(BOOL) {
                               answered->store(true);
                             }];
    // Bounded, because the prompt may be on a screen nobody is looking at and
    // everything else in the show is waiting behind this.
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    while (!answered->load() && Clock::now() < deadline) {
      waitServicingMainLoop(0.1);
    }
    status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo];
    // Answered, yet still undecided: macOS turned it down by itself. That is
    // what it does when the app that started this one is not signed or
    // described as a camera user, and it shows nobody anything.
    if (answered->load() && status == AVAuthorizationStatusNotDetermined) {
      return "macOS refused the camera without asking, because the app that "
             "started Frame Ferret is not set up to use one. Start it from "
             "Terminal or from the Frame Ferret app";
    }
  }
  switch (status) {
    case AVAuthorizationStatusAuthorized:
      return {};
    case AVAuthorizationStatusRestricted:
      return "this Mac's management settings do not allow camera access";
    case AVAuthorizationStatusNotDetermined:
      return "macOS asked for Camera permission and nobody answered. Allow it, "
             "then start Frame Ferret again";
    default:
      return "Camera permission is off. Turn it on in System Settings > "
             "Privacy & Security > Camera for the app that started Frame "
             "Ferret, then start it again";
  }
}

std::vector<CameraInput::Device> CameraInput::list() {
  std::vector<Device> out;
  @autoreleasepool {
    for (AVCaptureDevice* d in captureDevices()) {
      out.push_back({d.uniqueID.UTF8String, d.localizedName.UTF8String,
                     modesOf(d, nullptr, nullptr)});
    }
  }
  return out;
}

std::unique_ptr<Source> makeCameraSource(const NodeConfig& config,
                                         std::string& error) {
  error = CameraInput::requestPermission();
  if (!error.empty()) return nullptr;
  return std::make_unique<CameraSource>(config);
}

}  // namespace ferret
