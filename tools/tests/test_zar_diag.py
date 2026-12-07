import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import zar_diag


class Node:
    def __init__(self, name: str, is_file: bool = False, size: int = 0):
        self.name = name
        self.is_file = is_file
        self.size = size
        self.children: dict[str, Node] = {}


def insert(root: Node, path: str, size: int) -> None:
    node = root
    parts = path.split("/")
    for part in parts[:-1]:
        node = node.children.setdefault(part, Node(part))
    node.children[parts[-1]] = Node(parts[-1], True, size)


def encode_name(table: bytearray, name: str) -> int:
    data = name.encode("utf-8")
    if len(data) >= 0x80:
        raise ValueError("test names stay below the extended length form")
    offset = len(table)
    table.append(len(data))
    table.extend(data)
    return offset


def build_archive(files: list[tuple[str, int]]) -> bytes:
    root = Node("")
    for path, size in files:
        insert(root, path, size)

    # ZArchive writes the tree breadth first: a directory's children are one
    # contiguous range, and their children follow after the current level.
    order: list[Node] = [root]
    ranges: dict[int, tuple[int, int]] = {}
    index = 0
    while index < len(order):
        node = order[index]
        if not node.is_file:
            start = len(order)
            for key in sorted(node.children):
                order.append(node.children[key])
            ranges[id(node)] = (start, len(node.children))
        index += 1

    names = bytearray()
    tree = bytearray()
    for node in order:
        name_offset = 0x7FFFFFFF if node is root else encode_name(names, node.name)
        if node.is_file:
            tree.extend(struct.pack(
                ">IIII", name_offset | 0x80000000, 0,
                node.size & 0xFFFFFFFF, (node.size >> 16) & 0xFFFF0000))
        else:
            start, count = ranges[id(node)]
            tree.extend(struct.pack(">IIII", name_offset, start, count, 0))

    offset_records = b"\x00" * zar_diag.ZARCHIVE_OFFSET_RECORD_SIZE
    names_offset = 0
    tree_offset = names_offset + len(names)
    records_offset = tree_offset + len(tree)
    footer_offset = records_offset + len(offset_records)
    total = footer_offset + zar_diag.ZARCHIVE_FOOTER_SIZE
    data = bytearray(total)
    data[names_offset:names_offset + len(names)] = names
    data[tree_offset:tree_offset + len(tree)] = tree
    data[records_offset:records_offset + len(offset_records)] = offset_records
    compressed_size = max([size for _, size in files] or [0])
    sections = [
        (0, compressed_size),
        (records_offset, len(offset_records)),
        (names_offset, len(names)),
        (tree_offset, len(tree)),
        (0, 0),
        (0, 0),
    ]
    footer = struct.pack(">12Q", *[value for section in sections for value in section])
    footer += b"\x00" * 32
    footer += struct.pack(">QII", total, zar_diag.ZARCHIVE_VERSION1, zar_diag.ZARCHIVE_MAGIC)
    data[footer_offset:footer_offset + zar_diag.ZARCHIVE_FOOTER_SIZE] = footer
    return bytes(data)


class ZarDiagTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.root = Path(self.temp.name)

    def tearDown(self):
        self.temp.cleanup()

    def write_archive(self, files: list[tuple[str, int]]) -> Path:
        path = self.root / "app0.zar"
        path.write_bytes(build_archive(files))
        return path

    def test_reads_a_valid_archive(self):
        path = self.write_archive([("sce_sys/param.json", 10), ("sce_sys/icon0.png", 20)])
        info = zar_diag.inspect_archive(path)
        self.assertTrue(info.valid, info.problems)
        self.assertFalse(info.blocking, info.problems)
        self.assertEqual(info.file_count, 2)
        self.assertEqual(info.dir_count, 2)
        self.assertEqual(info.total_bytes, 30)
        self.assertIn("sce_sys/param.json", [entry.path for entry in info.entries])
        self.assertFalse(any("expected app0 file is missing" in problem
                             for problem in info.problems))

    def test_flags_an_app0_prefix_as_blocking(self):
        path = self.write_archive([("app0/sce_sys/param.json", 10),
                                   ("app0/sce_sys/icon0.png", 20)])
        info = zar_diag.inspect_archive(path)
        self.assertTrue(info.valid, info.problems)
        self.assertTrue(info.blocking)
        self.assertTrue(any("app0/" in problem for problem in info.problems))

    def test_missing_metadata_is_a_warning_not_blocking(self):
        path = self.write_archive([("data/file.bin", 1)])
        info = zar_diag.inspect_archive(path)
        self.assertTrue(info.valid, info.problems)
        self.assertFalse(info.blocking, info.problems)
        self.assertTrue(any("param.json" in problem for problem in info.problems))

    def test_rejects_a_non_zarchive(self):
        path = self.root / "fake.zar"
        path.write_bytes(b"PK\x03\x04" + b"\x00" * 300)
        info = zar_diag.inspect_archive(path)
        self.assertFalse(info.valid)
        self.assertTrue(info.blocking)
        self.assertIn("not a ZArchive", info.error)

    def test_report_includes_the_folder_and_archive(self):
        archive = self.write_archive([("sce_sys/param.json", 10),
                                      ("sce_sys/icon0.png", 20)])
        game = self.root / "game"
        (game / "app0" / "sce_sys").mkdir(parents=True)
        (game / "app0" / "sce_sys" / "param.json").write_text("{}", encoding="utf-8")
        (game / "eboot.bin").write_bytes(
            struct.pack("<I", zar_diag.SELF_MAGIC) + b"\x00" * 64)
        (game / "app0.zar").write_bytes(archive.read_bytes())

        report = zar_diag.build_report(game / "app0.zar", game)
        text = zar_diag.render(report)
        self.assertIn("magic: 0x169f52d6", text)
        self.assertIn("executable:", text)
        self.assertIn("SELF", text)
        self.assertNotIn("Traceback", text)

    def test_main_writes_the_log(self):
        archive = self.write_archive([("sce_sys/param.json", 10),
                                      ("sce_sys/icon0.png", 20)])
        output = self.root / "zar-diag.log"
        status = zar_diag.main(["--zar", str(archive), "--output", str(output)])
        self.assertEqual(status, 0)
        self.assertIn("AnyKyty zar-diag 1", output.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
