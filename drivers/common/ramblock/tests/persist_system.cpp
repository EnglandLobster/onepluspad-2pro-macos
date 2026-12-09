// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan tests of the system disk store (PersistOverlay.h kSystem): the store the installer writes (its header made by
// image/system_disk.py store_header, read from argv[1], with the empty seed's digest in argv[2]) is resumed with that empty seed,
// and nothing starts it over, replaces it or applies another seed to it: sheng-data-reset (discard), data-store-replace (replace)
// and a seed change leave every byte of the window as it was. An empty seed never makes a store of its own.
#include "../PersistOverlay.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct Device {
  std::vector<uint8_t> blocks;
  unsigned writes = 0, syncs = 0;
  explicit Device (uint64_t count) : blocks (count * persist::kBlock) {}
  bool read (uint64_t block, uint32_t count, void *dst)
  {
    if ((block + count) * persist::kBlock > blocks.size ()) return false;
    memcpy (dst, blocks.data () + block * persist::kBlock, count * persist::kBlock);
    return true;
  }
  bool write (uint64_t block, uint32_t count, const void *src)
  {
    ++writes;
    if ((block + count) * persist::kBlock > blocks.size ()) return false;
    memcpy (blocks.data () + block * persist::kBlock, src, count * persist::kBlock);
    return true;
  }
  bool sync () { ++syncs; return true; }
};

std::vector<uint8_t> readFile (const char *path)
{
  std::vector<uint8_t> data;
  FILE *f = fopen (path, "rb");
  assert (f);
  uint8_t buffer[4096];
  size_t n;
  while ((n = fread (buffer, 1, sizeof buffer, f)) > 0) data.insert (data.end (), buffer, buffer + n);
  fclose (f);
  return data;
}

bool hexDigest (const std::vector<uint8_t> &text, uint8_t out[32])
{
  if (text.size () < 64) return false;
  for (int i = 0; i < 32; ++i) {
    unsigned v = 0;
    if (sscanf (reinterpret_cast<const char *> (text.data ()) + 2 * i, "%2x", &v) != 1) return false;
    out[i] = uint8_t (v);
  }
  return true;
}

struct Case {
  uint64_t pages;
  std::vector<uint8_t> header;
  uint8_t empty[32];
};

// A system store as the installer writes it: the header, every page present (bitmap all ones), each page tagged with its index.
Device systemStore (const Case &c)
{
  Device d (persist::windowBlocks (c.pages));
  memcpy (d.blocks.data (), c.header.data (), persist::kBlock);
  for (uint64_t i = 0; i < c.pages; ++i) {
    d.blocks[persist::kBlock + i / 8] |= uint8_t (1u << (i & 7));
    memset (d.blocks.data () + persist::pageBlock (c.pages, i) * persist::kBlock, int (0x40 + i), persist::kBlock);
  }
  return d;
}

persist::Open openWith (Device &d, persist::Overlay &o, std::vector<uint8_t> &bits, uint64_t pages, const uint8_t seed[32],
                        bool discard, uint32_t replace, bool systemSeed, bool ro = false)
{
  bits.assign (persist::bitmapBlocks (pages) * persist::kBlock, 0);
  d.writes = d.syncs = 0;
  return o.open (d, pages, seed, ro, bits.data (), discard, replace, 0, systemSeed);
}

void testHeaderFromTheBuild (const Case &c)
{
  persist::HeaderInfo info;
  assert (persist::parseHeader (c.header.data (), &info) == 0);
  assert (info.pages == c.pages);
  assert (info.flags == (persist::kSelfContained | persist::kSystem));
  assert (!memcmp (info.seed, c.empty, 32));
  assert (info.flattened == c.pages);
  uint64_t generation = 0;
  assert (persist::checkHeader (c.header.data (), c.pages, c.empty, &generation) == 0 && generation == 1);
}

void testResumedWithItsEmptySeed (const Case &c)
{
  Device d = systemStore (c);
  const std::vector<uint8_t> before = d.blocks;
  persist::Overlay o;
  std::vector<uint8_t> bits;
  assert (openWith (d, o, bits, c.pages, c.empty, false, 0, true) == persist::Open::Resumed);
  assert (o.selfContained && o.system && o.sameSeed && !o.refused && o.present == c.pages);
  assert (d.writes == 0 && d.blocks == before);
}

void testResetAndReplaceRefused (const Case &c)
{
  const uint32_t requests[][2] = { { 1, 0 }, { 0, 1 }, { 1, 1 }, { 0, persist::seedTag (c.empty) } };
  for (const auto &r : requests) {
    Device d = systemStore (c);
    const std::vector<uint8_t> before = d.blocks;
    persist::Overlay o;
    std::vector<uint8_t> bits;
    // With its own seed the store is resumed as it is; the request is refused, not carried out.
    assert (openWith (d, o, bits, c.pages, c.empty, r[0], r[1], true) == persist::Open::Resumed);
    assert (o.refused == (r[0] != 0) && !o.replaced && o.generation == 1);
    assert (d.writes == 0 && d.syncs == 0 && d.blocks == before);
  }
}

void testSeedChangeKeepsIt (const Case &c)
{
  uint8_t other[32];
  memcpy (other, c.empty, 32);
  other[31] ^= 1;
  const uint32_t replaces[] = { 0, 1, persist::seedTag (c.empty) };
  for (uint32_t replace : replaces)
    for (int discard = 0; discard < 2; ++discard)
      for (int systemSeed = 0; systemSeed < 2; ++systemSeed) {
        // Another seed of the same size, a data seed or another empty one: kept untouched, whatever is asked.
        Device d = systemStore (c);
        const std::vector<uint8_t> before = d.blocks;
        persist::Overlay o;
        std::vector<uint8_t> bits;
        assert (openWith (d, o, bits, c.pages, other, discard, replace, systemSeed) == persist::Open::Kept);
        assert (o.system && !o.active && o.present == c.pages);
        assert (o.refused == (discard || replace));
        assert (d.writes == 0 && d.syncs == 0 && d.blocks == before);
      }
  // A seed of another size (an empty seed of another partition size, or a data seed): kept as well.
  Device d = systemStore (c);
  const std::vector<uint8_t> before = d.blocks;
  persist::Overlay o;
  std::vector<uint8_t> bits;
  assert (openWith (d, o, bits, c.pages - 1, c.empty, true, 1, true) == persist::Open::Kept);
  assert (d.writes == 0 && d.blocks == before);
  assert (openWith (d, o, bits, c.pages - 1, c.empty, true, 1, false) == persist::Open::Kept);
  assert (d.writes == 0 && d.blocks == before);
}

void testEmptySeedMakesNoStore (const Case &c)
{
  // Blank, damaged, and a valid store that is not a system disk: the empty seed writes nothing, even when asked to start over.
  for (int kind = 0; kind < 4; ++kind) {
    Device d (persist::windowBlocks (c.pages));
    if (kind == 1) memcpy (d.blocks.data (), "SHNGDATA", 8);
    if (kind == 2) persist::encodeHeader (d.blocks.data (), c.pages, c.empty, 7);
    if (kind == 3) persist::encodeHeader (d.blocks.data (), c.pages, c.empty, 7, persist::kSystem, c.pages);   // not self-contained
    const std::vector<uint8_t> before = d.blocks;
    persist::Overlay o;
    std::vector<uint8_t> bits;
    const persist::Open result = openWith (d, o, bits, c.pages, c.empty, true, 1, true);
    assert (result == (kind < 2 ? persist::Open::Missing : persist::Open::Kept));
    assert (!o.active && o.refused == (kind >= 2));
    assert (d.writes == 0 && d.syncs == 0 && d.blocks == before);
  }
}

void testOrdinaryStoresUnchanged (const Case &c)
{
  // Without kSystem and without an empty seed, a blank window still gets a new store and a reset still starts one over.
  uint8_t seed[32];
  memset (seed, 0x5a, 32);
  Device d (persist::windowBlocks (c.pages));
  persist::Overlay o;
  std::vector<uint8_t> bits;
  assert (openWith (d, o, bits, c.pages, seed, false, 0, false) == persist::Open::Fresh && o.generation == 1 && !o.system);
  assert (openWith (d, o, bits, c.pages, seed, true, 0, false) == persist::Open::Fresh && o.replaced && o.generation == 2);
}

}  // namespace

int main (int argc, char **argv)
{
  if (argc != 3) {
    fprintf (stderr, "usage: %s <store header> <empty seed digest>\n", argv[0]);
    return 2;
  }
  Case c;
  c.header = readFile (argv[1]);
  assert (c.header.size () == persist::kBlock);
  assert (hexDigest (readFile (argv[2]), c.empty));
  persist::HeaderInfo info;
  assert (persist::parseHeader (c.header.data (), &info) == 0);
  c.pages = info.pages;
  testHeaderFromTheBuild (c);
  testResumedWithItsEmptySeed (c);
  testResetAndReplaceRefused (c);
  testSeedChangeKeepsIt (c);
  testEmptySeedMakesNoStore (c);
  testOrdinaryStoresUnchanged (c);
  puts ("persist_system: ok");
  return 0;
}
