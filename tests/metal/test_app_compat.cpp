// SPDX-License-Identifier: MIT
#include "AppCompatHelpers.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <vector>

static void putBe32(std::vector<uint8_t> &buf, size_t off, uint32_t v)
{
    buf[off + 0] = static_cast<uint8_t>((v >> 24) & 0xff);
    buf[off + 1] = static_cast<uint8_t>((v >> 16) & 0xff);
    buf[off + 2] = static_cast<uint8_t>((v >> 8) & 0xff);
    buf[off + 3] = static_cast<uint8_t>(v & 0xff);
}

static void putLe32(std::vector<uint8_t> &buf, size_t off, uint32_t v)
{
    buf[off + 0] = static_cast<uint8_t>(v & 0xff);
    buf[off + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
    buf[off + 2] = static_cast<uint8_t>((v >> 16) & 0xff);
    buf[off + 3] = static_cast<uint8_t>((v >> 24) & 0xff);
}

static void putLe64(std::vector<uint8_t> &buf, size_t off, uint64_t v)
{
    putLe32(buf, off, static_cast<uint32_t>(v & 0xffffffffu));
    putLe32(buf, off + 4, static_cast<uint32_t>(v >> 32));
}

static void testAppImagePath(void)
{
    assert(nbIsAppImagePath("/Applications/Blender.app/Contents/MacOS/Blender"));
    assert(nbIsAppImagePath("/usr/local/bin/gfxbench"));
    assert(nbIsAppImagePath("/opt/homebrew/lib/libfoo.dylib"));
    assert(!nbIsAppImagePath("/System/Library/Frameworks/Metal.framework/Metal"));
    assert(!nbIsAppImagePath("/usr/lib/libSystem.B.dylib"));
    assert(!nbIsAppImagePath("/bin/sh"));
    assert(!nbIsAppImagePath("/sbin/launchd"));
    assert(!nbIsAppImagePath("/Library/Apple/System/Library/PrivateFrameworks/Foo.framework/Foo"));
    assert(!nbIsAppImagePath("/private/var/ngpu/NativeAdrenoMetal.bundle/Contents/MacOS/NativeAdrenoMetal"));
    assert(!nbIsAppImagePath("/var/ngpu/foo"));
    assert(!nbIsAppImagePath("relative/path.dylib"));
    assert(!nbIsAppImagePath(nullptr));
}

static void testNonFatAndRawAirSlice(void)
{
    const uint8_t mtlb[8] = {'M', 'T', 'L', 'B', 1, 0, 0, 0};
    const uint8_t *out = nullptr;
    size_t outLen = 0;
    assert(nbFindAirSlice(mtlb, sizeof(mtlb), &out, &outLen) == NbFatStatus::NotFat);
    assert(out == mtlb && outLen == sizeof(mtlb));

    // Fat container: slice 0 = GPU ISA (0x01000013), slice 1 = raw AIR (0x01000017).
    const size_t headerSize = 8 + 2 * 20;
    std::vector<uint8_t> fat(headerSize + 12 + 8, 0);
    putBe32(fat, 0, 0xcafebabeu);
    putBe32(fat, 4, 2u);
    putBe32(fat, 8 + 0, 0x01000013u);
    putBe32(fat, 8 + 4, 0x163u);
    putBe32(fat, 8 + 8, static_cast<uint32_t>(headerSize));
    putBe32(fat, 8 + 12, 12u);
    putBe32(fat, 28 + 0, 0x01000017u);
    putBe32(fat, 28 + 8, static_cast<uint32_t>(headerSize + 12));
    putBe32(fat, 28 + 12, 8u);
    memcpy(fat.data() + headerSize + 12, mtlb, 8);

    assert(nbFindAirSlice(fat.data(), fat.size(), &out, &outLen) == NbFatStatus::FoundAir);
    assert(out == fat.data() + headerSize + 12 && outLen == 8);
}

static void testMachOAirSliceUnwrap(void)
{
    // Build a Mach-O 64 slice (32B header + 72B LC_SEGMENT_64 + 80B section_64 + 6B payload).
    const size_t sliceLen = 32 + 72 + 80 + 6;
    const size_t fatOff = 8 + 20;
    std::vector<uint8_t> fat(fatOff + sliceLen, 0);
    putBe32(fat, 0, 0xcafebabeu);
    putBe32(fat, 4, 1u);
    putBe32(fat, 8, 0x01000017u);
    putBe32(fat, 16, static_cast<uint32_t>(fatOff));
    putBe32(fat, 20, static_cast<uint32_t>(sliceLen));

    putLe32(fat, fatOff + 0, 0xfeedfacfu);
    putLe32(fat, fatOff + 16, 1u);   // ncmds
    putLe32(fat, fatOff + 32, 0x19u);   // LC_SEGMENT_64
    putLe32(fat, fatOff + 36, 72u + 80u);   // cmdsize
    putLe32(fat, fatOff + 32 + 64, 1u);   // nsects
    const size_t secOff = fatOff + 32 + 72;
    memcpy(fat.data() + secOff + 0, "__metallib", 10);
    memcpy(fat.data() + secOff + 16, "__TEXT", 6);
    putLe64(fat, secOff + 40, 6u);
    putLe32(fat, secOff + 48, 32u + 72u + 80u);
    memcpy(fat.data() + fatOff + 32 + 72 + 80, "MTLBOX", 6);

    const uint8_t *out = nullptr;
    size_t outLen = 0;
    assert(nbFindAirSlice(fat.data(), fat.size(), &out, &outLen) == NbFatStatus::FoundAir);
    assert(outLen == 6 && memcmp(out, "MTLBOX", 6) == 0);

    // Corrupt section offset beyond slice -> refused cleanly.
    putLe32(fat, secOff + 48, static_cast<uint32_t>(sliceLen));
    assert(nbFindAirSlice(fat.data(), fat.size(), &out, &outLen) == NbFatStatus::NoAirSlice);

    // Rename section so __metallib is missing -> refused cleanly.
    memcpy(fat.data() + secOff + 0, "__other\0\0\0", 10);
    assert(nbFindAirSlice(fat.data(), fat.size(), &out, &outLen) == NbFatStatus::NoAirSlice);
}

static void testFatFailures(void)
{
    const uint8_t *out = nullptr;
    size_t outLen = 0;

    // GPU-ISA-only fat -> NoAirSlice.
    std::vector<uint8_t> gpuOnly(8 + 20 + 4, 0);
    putBe32(gpuOnly, 0, 0xcafebabeu);
    putBe32(gpuOnly, 4, 1u);
    putBe32(gpuOnly, 8, 0x01000013u);
    putBe32(gpuOnly, 16, 28u);
    putBe32(gpuOnly, 20, 4u);
    assert(nbFindAirSlice(gpuOnly.data(), gpuOnly.size(), &out, &outLen) == NbFatStatus::NoAirSlice);

    // Forged slice count exceeding file length -> NoAirSlice.
    putBe32(gpuOnly, 4, 99u);
    assert(nbFindAirSlice(gpuOnly.data(), gpuOnly.size(), &out, &outLen) == NbFatStatus::NoAirSlice);

    // AIR slice pointing past EOF -> NoAirSlice.
    putBe32(gpuOnly, 4, 1u);
    putBe32(gpuOnly, 8, 0x01000017u);
    putBe32(gpuOnly, 16, 28u);
    putBe32(gpuOnly, 20, 4096u);
    assert(nbFindAirSlice(gpuOnly.data(), gpuOnly.size(), &out, &outLen) == NbFatStatus::NoAirSlice);
}

int main(void)
{
    testAppImagePath();
    testNonFatAndRawAirSlice();
    testMachOAirSliceUnwrap();
    testFatFailures();
    return 0;
}
