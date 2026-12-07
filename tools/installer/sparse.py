# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Android sparse RAW/FILL images. FILL zeros replace stale filesystem bytes."""
import hashlib
import struct
from pathlib import Path

BLOCK = 4096
MAGIC = 0xED26FF3A


def logical_size(path):
    with Path(path).open('rb') as stream:
        header = stream.read(28)
    if len(header) == 28 and struct.unpack_from('<I', header)[0] == MAGIC:
        magic, major, minor, fh, ch, block, total, chunks, crc = struct.unpack('<IHHHHIIII', header)
        if major != 1 or fh != 28 or ch != 12 or block != BLOCK:
            raise ValueError('Unsupported sparse image format')
        return block * total
    return Path(path).stat().st_size


def encode(source, destination, first_lba=None, *, return_sparse_sha256=False):
    """Stream conversion; patch FAT32 hidden-sector fields when installing ESP."""
    size = Path(source).stat().st_size
    if size % BLOCK:
        raise ValueError('Image must have a 4 KiB logical length')
    chunk_size = 4 * 1024 * 1024
    expected_chunks = (size + chunk_size - 1) // chunk_size
    header = struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BLOCK, size // BLOCK, expected_chunks, 0)
    content_hash = hashlib.sha256()
    sparse_hash = hashlib.sha256(header) if return_sparse_sha256 else None
    zero = bytes(chunk_size)
    with Path(source).open('rb') as src, Path(destination).open('wb') as dst:
        dst.write(header)
        chunks = 0
        while data := src.read(chunk_size):
            offset = src.tell() - len(data)
            if first_lba is not None:
                if offset == 0:
                    if data[82:90] != b'FAT32   ' or struct.unpack_from('<H', data, 11)[0] != BLOCK:
                        raise ValueError('Expected a 4 KiB-sector FAT32 ESP')
                    backup = struct.unpack_from('<H', data, 50)[0] * BLOCK
                patch = bytearray(data)
                for at in (28, backup + 28):
                    if offset <= at < offset + len(patch):
                        struct.pack_into('<I', patch, at - offset, first_lba)
                data = bytes(patch)
            content_hash.update(data)
            count = len(data) // BLOCK
            # All-zero extents are explicit FILL, never DONT_CARE on reused space.
            if (len(data) == chunk_size and data == zero) or (len(data) != chunk_size and data == bytes(len(data))):
                record = struct.pack('<HHIII', 0xCAC2, 0, count, 16, 0)
                dst.write(record)
                if sparse_hash is not None:
                    sparse_hash.update(record)
            else:
                record = struct.pack('<HHII', 0xCAC1, 0, count, 12 + len(data))
                dst.write(record)
                dst.write(data)
                if sparse_hash is not None:
                    sparse_hash.update(record)
                    sparse_hash.update(data)
            chunks += 1
        if chunks != expected_chunks:
            raise ValueError(f'Source length changed while encoding {source}')
    if return_sparse_sha256:
        return content_hash.hexdigest(), sparse_hash.hexdigest()
    return content_hash.hexdigest()


def empty_overlay(path, partition_bytes, data_bytes):
    # A blank store for the driver to expand the packed seed into. The driver's window (header block, presence bitmap,
    # one block per Data page) starts at the partition's first block, so clearing block 0 voids any previous store; a
    # reinstall otherwise found it intact. The image spans the whole partition (one zero block, DONT_CARE after it):
    # given a shorter image, this bootloader writes zeros over the rest of the partition, five minutes and 185 GB.
    blocks = partition_bytes // BLOCK
    if blocks < 1 or partition_bytes % BLOCK:
        raise ValueError('Data partition is not a whole number of blocks')
    pages = -(-data_bytes // BLOCK)
    window = 1 + -(-pages // 32768) + pages
    if window > blocks:
        raise ValueError('Data does not fit its partition')
    chunks = [(0xCAC2, 1)] + ([(0xCAC3, blocks - 1)] if blocks > 1 else [])
    data = struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BLOCK, blocks, len(chunks), 0)
    for kind, count in chunks:
        data += struct.pack('<HHII', kind, 0, count, 16 if kind == 0xCAC2 else 12) + (struct.pack('<I', 0) if kind == 0xCAC2 else b'')
    Path(path).write_bytes(data)


def zero_image(path, partition_bytes):
    """Android sparse FILL-zero image spanning an entire partition so reused blocks read back zero."""
    blocks = partition_bytes // BLOCK
    if blocks < 1 or partition_bytes % BLOCK:
        raise ValueError('Partition size is not a whole number of blocks')
    data = struct.pack('<IHHHHIIII', MAGIC, 1, 0, 28, 12, BLOCK, blocks, 1, 0)
    data += struct.pack('<HHIII', 0xCAC2, 0, blocks, 16, 0)
    Path(path).write_bytes(data)
