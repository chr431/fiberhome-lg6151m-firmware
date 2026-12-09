import io
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "build"))

import stage_inputs  # noqa: E402


class StageInputsTests(unittest.TestCase):
    def test_a_missing_lock_row_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            (repo / "sources.lock").write_text("name\turl\tref\tsha256\tlicense\tnotes\n",
                                               encoding="utf-8")
            with self.assertRaises(stage_inputs.StageError):
                stage_inputs.lock_row(repo, "not-a-row")

    def test_a_staged_file_with_the_wrong_hash_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            dest = Path(td)
            (dest / "blob").write_bytes(b"wrong")
            with self.assertRaises(stage_inputs.StageError):
                stage_inputs.verify(dest, {"blob": "0" * 64})

    def test_an_archive_with_two_roots_is_refused(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            tar_path = root / "two.tar"
            with tarfile.open(tar_path, "w") as tar:
                for name in ("one/file", "two/file"):
                    data = b"x"
                    info = tarfile.TarInfo(name)
                    info.size = len(data)
                    tar.addfile(info, io.BytesIO(data))
            with self.assertRaises(stage_inputs.StageError):
                stage_inputs.extract(tar_path, root / "dest")


if __name__ == "__main__":
    unittest.main()
