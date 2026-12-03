// SPDX-License-Identifier: BSD-2-Clause-Patent
// Qualify the installed decoder with the four pinned, 60-picture MP4 fixtures.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <dlfcn.h>
#include <mutex>
#include <signal.h>
#include <unistd.h>
#include <string_view>
#include <vector>

namespace {

constexpr size_t kFrames = 60;
enum class Mode { Software, PreferHardware, RequirePianoVideo };

struct Clip {
    const char *path;
    unsigned width, height, depth;
    CMVideoCodecType codec;

    OSType pixelFormat() const
    {
        return depth == 10 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange :
                            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    }
};

constexpr Clip clips[] = {
    {"v8/high1080.mp4", 1920, 1080, 8, kCMVideoCodecType_H264},
    {"v6/ibp.mp4", 320, 240, 8, kCMVideoCodecType_H264},
    {"v9/main8-1080.mp4", 1920, 1080, 8, kCMVideoCodecType_HEVC},
    {"v9/main10-1080.mp4", 1920, 1080, 10, kCMVideoCodecType_HEVC},
};

struct Picture {
    CMTime pts = kCMTimeInvalid;
    std::vector<uint8_t> pixels;
    unsigned calls = 0;
};

bool activePixels(CVPixelBufferRef image, const Clip &clip, std::vector<uint8_t> &pixels)
{
    if (!image || CVPixelBufferGetPixelFormatType(image) != clip.pixelFormat() ||
        CVPixelBufferGetWidth(image) != clip.width || CVPixelBufferGetHeight(image) != clip.height ||
        CVPixelBufferGetPlaneCount(image) != 2 ||
        CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly)) return false;
    const size_t rowBytes = clip.width * (clip.depth == 10 ? 2 : 1);
    bool ok = true;
    pixels.reserve(rowBytes * (clip.height + clip.height / 2));
    for (unsigned plane = 0; plane < 2; ++plane) {
        const auto *row = static_cast<const uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(image, plane));
        const size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        const size_t rows = clip.height >> plane;
        if (!row || stride < rowBytes || CVPixelBufferGetWidthOfPlane(image, plane) != (clip.width >> plane) ||
            CVPixelBufferGetHeightOfPlane(image, plane) != rows) {
            ok = false;
            break;
        }
        for (size_t y = 0; y < rows; ++y, row += stride)
            pixels.insert(pixels.end(), row, row + rowBytes);
    }
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    if (ok && clip.depth == 10) {
        // x420 stores each 10-bit code in the high bits of its little-endian word.
        // Mask six padding bits so the hash covers only real samples.
        for (size_t i = 0; i < pixels.size(); i += 2) pixels[i] &= 0xc0;
    }
    return ok;
}

void sha(const std::vector<uint8_t> &bytes, char hex[65])
{
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest);
    for (unsigned i = 0; i < sizeof digest; ++i) std::snprintf(hex + 2 * i, 3, "%02x", digest[i]);
}

bool compare(const Clip &clip, size_t index, const Picture &ref, const Picture &picture)
{
    if (ref.pixels.size() != picture.pixels.size() || ref.pixels.empty() ||
        CMTimeCompare(picture.pts, ref.pts)) return false;
    const size_t wordBytes = clip.depth == 10 ? 2 : 1;
    uint64_t squared = 0, differing = 0;
    unsigned maxError = 0;
    auto code = [wordBytes](const std::vector<uint8_t> &data, size_t i) {
        return wordBytes == 1 ? int(data[i]) : (int(data[i]) | (int(data[i + 1]) << 8)) >> 6;
    };
    for (size_t i = 0; i < picture.pixels.size(); i += wordBytes) {
        const int error = std::abs(code(picture.pixels, i) - code(ref.pixels, i));
        differing += error != 0;
        squared += uint64_t(error * error);
        maxError = std::max(maxError, unsigned(error));
    }
    const double mse = double(squared) / double(picture.pixels.size() / wordBytes);
    const double peak = (1u << clip.depth) - 1;
    const double psnr = mse ? 10 * std::log10(peak * peak / mse) : INFINITY;
    char refHash[65], hash[65];
    sha(ref.pixels, refHash);
    sha(picture.pixels, hash);
    std::printf("%s sample=%zu pts=%lld/%d software=%s decoded=%s differing=%llu max=%u psnr=%.3f\n",
                clip.path, index, static_cast<long long>(picture.pts.value), picture.pts.timescale, refHash, hash,
                static_cast<unsigned long long>(differing), maxError, psnr);
    return differing == 0;
}

struct Decoder {
    const Clip &clip;
    const Picture *reference;
    Picture pictures[kFrames];
    VTDecompressionSessionRef session = nullptr;
    std::mutex lock;
    std::condition_variable changed;
    size_t pending = 0;
    bool failed = false;

    Decoder(const Clip &clip, const Picture *reference = nullptr) : clip(clip), reference(reference) {}
    ~Decoder()
    {
        if (session) {
            VTDecompressionSessionInvalidate(session);
            CFRelease(session);
        }
    }

    static void output(void *context, void *source, OSStatus status, VTDecodeInfoFlags flags, CVImageBufferRef image,
                       CMTime pts, CMTime)
    {
        auto &decoder = *static_cast<Decoder *>(context);
        if (!source) return;
        auto &slot = *static_cast<Picture *>(source);
        std::vector<uint8_t> pixels;
        const bool readable = !status && !(flags & kVTDecodeInfo_FrameDropped) && CMTIME_IS_NUMERIC(pts) &&
                              activePixels(image, decoder.clip, pixels);
        std::lock_guard guard(decoder.lock);
        if (++slot.calls == 1) {
            --decoder.pending;
            const size_t index = &slot - decoder.pictures;
            if (!readable || CMTimeCompare(pts, slot.pts)) {
                std::fprintf(stderr, "%s sample=%zu callback status=%d flags=%u invalid output or PTS\n",
                             decoder.clip.path, index, int(status), unsigned(flags));
                decoder.failed = true;
            } else if (decoder.reference) {
                Picture decoded{pts, std::move(pixels), 1};
                if (!compare(decoder.clip, index, decoder.reference[index], decoded)) decoder.failed = true;
            } else {
                slot.pixels = std::move(pixels);
            }
        } else {
            std::fprintf(stderr, "%s duplicate callback\n", decoder.clip.path);
            decoder.failed = true;
        }
        decoder.changed.notify_one();
    }

    OSStatus open(CMVideoFormatDescriptionRef format, Mode mode)
    {
        const auto require = static_cast<const CFStringRef *>(dlsym(RTLD_DEFAULT,
            "kVTVideoDecoderSpecification_RequireParavirtualizedDecoder"));
        const auto allow = static_cast<const CFStringRef *>(dlsym(RTLD_DEFAULT,
            "kVTVideoDecoderSpecification_AllowParavirtualizedDecoder"));
        const bool software = mode == Mode::Software;
        const bool required = mode == Mode::RequirePianoVideo;
        if (required && (!require || !allow)) {
            std::fprintf(stderr, "VideoToolbox lacks the required paravirtual decoder keys\n");
            return kVTCouldNotFindVideoDecoderErr;
        }
        NSMutableDictionary *spec = [NSMutableDictionary dictionary];
        spec[(__bridge NSString *)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder] = @(!software);
        if (allow) spec[(__bridge NSString *)*allow] = @(!software);
        if (required) {
            spec[(__bridge NSString *)*require] = @YES;
            spec[(__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder] = @YES;
        }
        NSDictionary *attrs = @{
            (__bridge NSString *)kCVPixelBufferPixelFormatTypeKey: @(clip.pixelFormat()),
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{},
        };
        VTDecompressionOutputCallbackRecord cb{output, this};
        return VTDecompressionSessionCreate(kCFAllocatorDefault, format, (__bridge CFDictionaryRef)spec,
                                            (__bridge CFDictionaryRef)attrs, &cb, &session);
    }

    bool rejectsUnsupportedFormat(bool software)
    {
        CMVideoFormatDescriptionRef unsupported = nullptr;
        // One synthetic x264 High 5.1 black frame, parameter sets only.
        // A software decoder can accept 4K AVC, so its negative uses an unknown codec.
        static const uint8_t sps[] = {0x67,0x64,0,0x33,0xac,0xd9,0x40,0x3c,0,0x43,0xec,4,0x40,
                                      0,0,3,0,0x40,0,0,3,0,0x83,0xc6,0x0c,0x65,0x80};
        static const uint8_t pps[] = {0x68,0xeb,0xe3,0xcb,0x22,0xc0};
        const uint8_t *sets[] = {sps, pps};
        const size_t sizes[] = {sizeof(sps), sizeof(pps)};
        const OSStatus rc = software ?
            CMVideoFormatDescriptionCreate(kCFAllocatorDefault, 'zzzz', 3840, 2160, nullptr, &unsupported) :
            CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, 2, sets, sizes, 4, &unsupported);
        if (rc || !unsupported) return false;
        const auto dimensions = CMVideoFormatDescriptionGetDimensions(unsupported);
        const bool accepted = VTDecompressionSessionCanAcceptFormatDescription(session, unsupported);
        CFRelease(unsupported);
        std::printf("%s negative-format codec=%s size=%dx%d accepted=%u\n", clip.path,
                    software ? "zzzz" : "avc1", dimensions.width, dimensions.height, unsigned(accepted));
        return !accepted && dimensions.width == 3840 && dimensions.height == 2160;
    }

    bool usesHardware(bool expected)
    {
        CFTypeRef value = nullptr;
        const OSStatus rc = VTSessionCopyProperty(session, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                                  kCFAllocatorDefault, &value);
        // The stock software decoder can omit this hardware-only property.
        // PianoVideo implements it and must return true in a required PV run.
        const bool ok = (!rc && value && CFEqual(value, expected ? kCFBooleanTrue : kCFBooleanFalse)) ||
                        (!expected && rc == kVTPropertyNotSupportedErr && !value);
        if (value) CFRelease(value);
        std::printf("%s expected-hardware=%u property-status=%d verified=%u\n",
                    clip.path, unsigned(expected), int(rc), unsigned(ok));
        return ok;
    }

    bool decode(const std::vector<CMSampleBufferRef> &samples)
    {
        for (size_t i = 0; i < samples.size(); ++i) {
            auto &slot = pictures[i];
            {
                std::unique_lock guard(lock);
                // The clips have at most two reordered pictures. Stay under
                // the driver's eight credits while callbacks retire inputs.
                if (!changed.wait_for(guard, std::chrono::seconds(15), [&] { return pending < 6; })) {
                    std::fprintf(stderr, "%s sample=%zu callback deadline expired\n", clip.path, i);
                    return false;
                }
                slot.pts = CMSampleBufferGetOutputPresentationTimeStamp(samples[i]);
                ++pending;
            }
            VTDecodeInfoFlags flags = 0;
            const OSStatus rc = VTDecompressionSessionDecodeFrame(session, samples[i],
                kVTDecodeFrame_EnableAsynchronousDecompression, &slot, &flags);
            if (rc) {
                std::fprintf(stderr, "%s sample=%zu submit status=%d\n", clip.path, i, int(rc));
                return false;
            }
        }
        const OSStatus finish = VTDecompressionSessionFinishDelayedFrames(session);
        const OSStatus wait = VTDecompressionSessionWaitForAsynchronousFrames(session);
        std::lock_guard guard(lock);
        if (finish || wait || pending || failed)
            std::fprintf(stderr, "%s finish=%d wait=%d pending=%zu frame-errors=%u\n",
                         clip.path, int(finish), int(wait), pending, unsigned(failed));
        return !finish && !wait && !pending && !failed;
    }
};

struct Input {
    std::vector<CMSampleBufferRef> samples;
    ~Input() { for (const auto sample : samples) CFRelease(sample); }

    bool read(NSString *root, const Clip &clip)
    {
        NSURL *url = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@(clip.path)]];
        AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:@{AVURLAssetPreferPreciseDurationAndTimingKey: @YES}];
        auto *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
        if (tracks.count != 1) return false;
        NSError *error = nil;
        auto *reader = [[AVAssetReader alloc] initWithAsset:asset error:&error];
        auto *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:tracks[0] outputSettings:nil];
        if (!reader || ![reader canAddOutput:output]) return false;
        [reader addOutput:output];
        if (![reader startReading]) return false;
        while (CMSampleBufferRef sample = [output copyNextSampleBuffer]) {
            auto format = CMSampleBufferGetFormatDescription(sample);
            if (!format && !CMSampleBufferGetNumSamples(sample)) {
                CFRelease(sample);
                continue;
            }
            samples.push_back(sample);
            if (!format || !CMSampleBufferGetDataBuffer(sample) || CMSampleBufferGetNumSamples(sample) != 1 ||
                samples.size() > kFrames || CMFormatDescriptionGetMediaSubType(format) != clip.codec ||
                !CFEqual(format, CMSampleBufferGetFormatDescription(samples.front()))) return false;
            const auto size = CMVideoFormatDescriptionGetDimensions(format);
            if (size.width != int(clip.width) || size.height != int(clip.height)) return false;
        }
        return reader.status == AVAssetReaderStatusCompleted && samples.size() == kFrames;
    }
};

bool qualify(NSString *root, const Clip &clip, bool softwareOnly)
{
    Input input;
    if (!input.read(root, clip)) {
        std::fprintf(stderr, "%s expected a pinned 60-picture fixture\n", clip.path);
        return false;
    }
    const auto format = CMSampleBufferGetFormatDescription(input.samples.front());
    Decoder reference(clip);
    if (reference.open(format, Mode::Software) || !reference.decode(input.samples) || !reference.usesHardware(false))
        return false;
    bool ok = true;
    for (unsigned cycle = 0; cycle < 3; ++cycle) {
        Decoder candidate(clip, reference.pictures);
        const auto mode = softwareOnly ? Mode::Software : Mode::RequirePianoVideo;
        const OSStatus opened = candidate.open(format, mode);
        std::printf("%s cycle=%u open=%d\n", clip.path, cycle + 1, int(opened));
        if (opened || !candidate.usesHardware(!softwareOnly)) return false;
        CFTypeRef implementation = nullptr;
        const OSStatus implStatus = VTSessionCopyProperty(candidate.session, CFSTR("PianoVideoImplementationID"),
                                                         kCFAllocatorDefault, &implementation);
        NSString *name = implementation ? [(__bridge id)implementation description] : @"unreported";
        std::printf("%s primary mode=%s implementation=%s implementation-property-status=%d\n", clip.path,
                    softwareOnly ? "software" : "required-PV-hardware", name.UTF8String, int(implStatus));
        NSString *expected = clip.codec == kCMVideoCodecType_HEVC ?
            @"com.unixnu.pianovideo.decoder.hevc" : @"com.unixnu.pianovideo.decoder.avc";
        const bool identified = !implStatus && [name isEqualToString:expected];
        if (implementation) CFRelease(implementation);
        if (!softwareOnly && !identified) return false;
        if (!candidate.rejectsUnsupportedFormat(softwareOnly)) return false;
        if (!softwareOnly && cycle == 0) {
            Decoder exclusive(clip);
            const OSStatus busy = exclusive.open(format, Mode::RequirePianoVideo);
            if (busy != kVTVideoDecoderNotAvailableNowErr || exclusive.session) {
                std::fprintf(stderr, "%s unexpected secondary required-PV session or status\n", clip.path);
                ok = false;
            }
            Decoder fallback(clip, reference.pictures);
            const OSStatus prefer = fallback.open(format, Mode::PreferHardware);
            const bool passed = !prefer && fallback.decode(input.samples) && fallback.usesHardware(false);
            std::printf("%s secondary-required-PV=%d expected=-12913 prefer-hardware=%d software-selected/fallback-decoded=%s\n",
                        clip.path, int(busy), int(prefer), passed ? "PASS" : "FAIL");
            ok = busy == kVTVideoDecoderNotAvailableNowErr && passed && ok;
        }
        // The first lease must still decode after a rejected competing client.
        ok = candidate.decode(input.samples) && candidate.usesHardware(!softwareOnly) && ok;
    }
    return ok;
}

} // namespace

int main(int argc, char **argv)
{
    const bool softwareOnly = argc == 3 && std::string_view(argv[1]) == "--software-only";
    if (argc != 2 && !softwareOnly) {
        std::fprintf(stderr, "Usage: %s [--software-only] PINNED_FIXTURES_DIRECTORY\n", argv[0]);
        return 2;
    }
    // A clip includes input reading, all VT calls and invalidation. Do not acquire
    // locks or write to a potentially blocked log stream in the signal handler.
    struct sigaction action = {};
    action.sa_handler = [](int) { _exit(124); };
    sigemptyset(&action.sa_mask);
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGALRM);
    if (sigaction(SIGALRM, &action, nullptr) || sigprocmask(SIG_UNBLOCK, &signals, nullptr)) return 2;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    @autoreleasepool {
        NSString *root = [NSString stringWithUTF8String:argv[softwareOnly ? 2 : 1]];
        bool ok = true;
        for (const auto &clip : clips) {
            std::printf("%s starting clip deadline=120s including reference and three reopen cycles\n", clip.path);
            alarm(120);
            const bool passed = qualify(root, clip, softwareOnly);
            alarm(0);
            std::printf("%s %s %s\n", clip.path, softwareOnly ? "software-self-test" : "PianoVideo", passed ? "PASS" : "FAIL");
            ok = passed && ok;
        }
        return ok ? 0 : 1;
    }
}
