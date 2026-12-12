"""Firmware-independent regression for optional QNX6 writer metadata."""
import contextlib
import copy
import io
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch

import qnx6_image as writer
from qnx6_read import Qnx6


class MetadataProfileTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.tree = self.root / 'tree'
        self.tree.mkdir()
        (self.tree / 'file').write_bytes(b'hello world')
        (self.tree / 'link').symlink_to('file')
        self.meta = {
            '/': dict(mode=0o40700, uid=2, gid=3, times=[1, 2, 3, 4], status=1),
            '/file': dict(mode=0o100440, uid=4, gid=5, times=[9, 8, 7, 6], status=1),
            '/link': dict(mode=0o120777, uid=0, gid=0, times=[0, 0, 0, 0], status=3),
        }
        self.out = self.root / 'volume.raw'

    def build(self, **kw):
        # Avoid environment-specific block size and inode reservation choices.
        with patch.multiple(writer, BS=1024, PPB=256, BITS=10, SBLKS_OFF=12,
                            INODE_SLACK=0, FREE_INODES='', BITMAP_FREE_IS_SET=0), contextlib.redirect_stdout(io.StringIO()):
            return writer.build(str(self.tree), str(self.out), 64, **kw)

    def test_metadata_and_geometry(self):
        size = self.build(inode_metadata=self.meta, final_sb_area=4096)
        fs = Qnx6(str(self.out), 0)
        self.addCleanup(fs.f.close)
        names = {**{('/'+name): ino for name, ino in fs.listdir(1) if name not in ('.','..')}, '/': 1}
        self.assertEqual(set(names), set(self.meta))
        for path, ino in names.items():
            raw = fs.itable[(ino-1)*128:ino*128]
            self.assertEqual(struct.unpack_from('<H', raw, 32)[0], self.meta[path]['mode'])
            self.assertEqual(struct.unpack_from('<6I', raw, 8), (self.meta[path]['uid'], self.meta[path]['gid'], *self.meta[path]['times']))
            self.assertEqual(raw[101], self.meta[path]['status'])
        self.assertEqual(fs.read_file(names['/file']), b'hello world')
        self.assertEqual(fs.read_file(names['/link']), b'file')
        self.assertEqual(size - (fs.sblks_off + fs.num_blocks)*fs.bs, 4096)
        for offset in (0x2000, (fs.sblks_off+fs.num_blocks)*fs.bs):
            sb = fs._raw(offset, 512)
            self.assertEqual(writer.crc32_be(0, sb[8:]), struct.unpack_from('<I', sb, 4)[0])

    def test_legacy_defaults(self):
        size = self.build()
        fs = Qnx6(str(self.out), 0)
        self.addCleanup(fs.f.close)
        self.assertEqual(size - (fs.sblks_off + fs.num_blocks)*fs.bs, 1024)
        self.assertEqual(fs.inode(1)['mode'], 0o40755)
        self.assertEqual(fs.inode(dict(fs.listdir(1))['file'])['mode'], 0o100755)

    def test_reject_incomplete_manifest(self):
        bad = copy.deepcopy(self.meta)
        del bad['/link']
        with self.assertRaisesRegex(ValueError, 'exactly the source tree'):
            self.build(inode_metadata=bad)
        self.assertFalse(self.out.exists())

    def test_reject_type_mismatch(self):
        bad = copy.deepcopy(self.meta)
        bad['/file']['mode'] = 0o40755
        with self.assertRaisesRegex(ValueError, 'type mismatch'):
            self.build(inode_metadata=bad)
        self.assertFalse(self.out.exists())

    def test_reject_misaligned_area(self):
        with self.assertRaisesRegex(ValueError, 'whole number of blocks'):
            self.build(final_sb_area=4097)
        self.assertFalse(self.out.exists())

    def test_reject_bad_timestamp_count(self):
        bad = copy.deepcopy(self.meta)
        bad['/file']['times'] = [1]
        with self.assertRaisesRegex(ValueError, 'timestamp count'):
            self.build(inode_metadata=bad)
        self.assertFalse(self.out.exists())


if __name__ == '__main__':
    unittest.main()
