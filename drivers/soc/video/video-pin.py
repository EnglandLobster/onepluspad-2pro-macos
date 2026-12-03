#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate the VPU reservation and firmware pin from the board description."""
from pathlib import Path
import json
import sys
import tomllib

board = tomllib.loads(Path(sys.argv[1]).read_text())["video"]
raw_digests = [board["firmware_sha256"], *board.get("firmware_sha256_extra", ())]
digests = []
for hex_digest in raw_digests:
    digest = bytes.fromhex(hex_digest)
    if len(digest) != 32:
        raise ValueError("Expected a SHA-256 digest")
    digests.append(", ".join(f"0x{byte:02x}" for byte in digest))

digest_rows = ",\n".join(f"  {{{row}}}" for row in digests)
pin_rows = ",\n".join(
    f"  {{PIANO_FW_PIN_MAGIC_INIT, ERHAI_VIDEO_PIN_PATH, kFirmwareBytes, 0, {{{row}}}}}"
    for row in digests
)

Path(sys.argv[2]).write_text(f"""// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#define ERHAI_VIDEO_DIGEST {digests[0]}
#define ERHAI_VIDEO_PIN_PATH {json.dumps(board["firmware_path"])}
#define ERHAI_VIDEO_PIN_LIST \\
{pin_rows.replace(chr(10), ' \\' + chr(10))}
namespace pianovideo {{
constexpr const char *kFirmwarePinPath = ERHAI_VIDEO_PIN_PATH;
constexpr const char *kFirmwareName = {json.dumps(board["firmware_name"])};
constexpr uint32_t kFirmwareBytes = {board["firmware_size"]};
constexpr uint8_t kFirmwareSha256[32] = {{ERHAI_VIDEO_DIGEST}};
constexpr unsigned kFirmwareDigestCount = {len(digests)};
constexpr uint8_t kFirmwareDigests[kFirmwareDigestCount][32] = {{
{digest_rows}
}};
inline bool matchFirmwareDigest(const uint8_t got[32])
{{
  for (unsigned i = 0; i < kFirmwareDigestCount; ++i) {{
    uint8_t d = 0;
    for (unsigned j = 0; j < 32; ++j) d |= uint8_t(got[j] ^ kFirmwareDigests[i][j]);
    if (!d) return true;
  }}
  return false;
}}
constexpr uint64_t kCarveout = {board["carveout_base"]:#x};
constexpr uint64_t kCarveoutBytes = {board["carveout_size"]:#x};
}}
""")
