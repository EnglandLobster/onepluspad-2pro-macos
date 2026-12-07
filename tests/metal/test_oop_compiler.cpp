// SPDX-License-Identifier: MIT
#include "OopCompilerHelpers.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>

static void testStripModulesCachePath(void)
{
    const std::string unquoted =
        "--driver-mode=metal -x metal -std=metal3.1 -fmodules-cache-path=/tmp/m2v-msl -DFOO=1";
    assert(nbStripModulesCachePath(unquoted) ==
           "--driver-mode=metal -x metal -std=metal3.1 -DFOO=1");

    const std::string quoted =
        "--driver-mode=metal \"-fmodules-cache-path=/tmp/my dir/m2v-msl\" -Os";
    assert(nbStripModulesCachePath(quoted) == "--driver-mode=metal -Os");

    const std::string onlyFlag = "-fmodules-cache-path=/var/folders/x/m2v-msl";
    assert(nbStripModulesCachePath(onlyFlag).empty());

    const std::string unchanged = "--driver-mode=metal -x metal -ffast-math";
    assert(nbStripModulesCachePath(unchanged) == unchanged);
}

static void testCompilerConnectionIdBounds(void)
{
    for (pid_t pid = 0; pid <= 1000; pid += 17) {
        for (uint64_t gen = 1; gen <= 130; ++gen) {
            const uint64_t id = nbCompilerConnectionId(pid, gen);
            assert(id < 64u);
        }
    }
    assert(nbCompilerConnectionId(64, 1) == 0u);
    assert(nbCompilerConnectionId(64, 65) == 0u);
    assert(nbCompilerConnectionId(63, 1) == 63u);
    assert(nbCompilerConnectionId(63, 2) == 0u);
}

static void testExtractCompilerVersion(void)
{
    const char table[] =
        "unrelated\0"
        "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/invalid/MTLCompiler\0"
        "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32023/Other\0"
        "/System/Library/PrivateFrameworks/MTLCompiler.framework/Versions/32024/MTLCompiler\0";
    assert(nbExtractCompilerVersionFromCString(table, sizeof(table)) == 32024ul);

    const char missing[] = "foo\0bar\0";
    assert(nbExtractCompilerVersionFromCString(missing, sizeof(missing)) == 0ul);
    assert(nbExtractCompilerVersionFromCString(nullptr, 0) == 0ul);
}

static void testParseCompilerReply(void)
{
    uint32_t header = 0, warning = 0;
    uint8_t small[15] = {};
    assert(!nbParseCompilerReply(small, sizeof(small), &header, &warning));
    assert(!nbParseCompilerReply(nullptr, 32, &header, &warning));

    // Valid: 16-byte header + 5-byte warning + 4-byte metallib = 25 bytes.
    std::vector<uint8_t> valid(25, 0);
    const uint32_t h = 16, w = 5;
    memcpy(valid.data() + 8, &h, 4);
    memcpy(valid.data() + 12, &w, 4);
    assert(nbParseCompilerReply(valid.data(), valid.size(), &header, &warning));
    assert(header == 16 && warning == 5);

    // Overflow: header + warning > length, including u32 wraparound.
    std::vector<uint8_t> overflow(32, 0);
    const uint32_t bigH = 0xfffffff0u, bigW = 32u;
    memcpy(overflow.data() + 8, &bigH, 4);
    memcpy(overflow.data() + 12, &bigW, 4);
    assert(!nbParseCompilerReply(overflow.data(), overflow.size(), &header, &warning));
}

int main(void)
{
    testStripModulesCachePath();
    testCompilerConnectionIdBounds();
    testExtractCompilerVersion();
    testParseCompilerReply();
    return 0;
}
