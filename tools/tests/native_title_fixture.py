import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "core/relinker/relinker/tests"))

from guest_import_fixtures import dynamic
from nid_names import compute_nid
from test_guest_intel_trampolines import main_fixture

MODULES = (("libSceVideoOut.prx", "libSceVideoOut"), ("libkernel.prx", "libkernel"))
IMPORTS = (("sceVideoOutOpen", 1), ("sceVideoOutSetBufferAttribute2", 1), ("sceVideoOutRegisterBuffers2", 1),
           ("sceVideoOutSubmitFlip", 1), ("sceVideoOutWaitVblank", 1),
           ("sceKernelAllocateMainDirectMemory", 2), ("sceKernelMapDirectMemory", 2))
MODULE_DIGITS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-"
CODE_ADDRESS = 0x4000
CODE_LIMIT = 0x4600
DYNAMIC_ADDRESS = 0x4600
STRINGS_ADDRESS = 0x4700
HASH_ADDRESS = 0x4800
SYMBOLS_ADDRESS = 0x4880
RELOCATIONS_ADDRESS = 0x4980
SLOTS_ADDRESS = 0x4b00
SEGMENT_END = 0x5000
FRAME = 0xa8
HANDLE = 0x10
COUNTER = 0x14
PHYSICAL = 0x18
ADDRESS = 0x20
BUFFERS = 0x28
ATTRIBUTE = 0x48
WIDTH = 256
HEIGHT = 256
DISPLAY_BYTES = WIDTH * HEIGHT * 4
DISPLAY_ALIGNMENT = 0x10000
PROTECTION_CPU_GPU_READ_WRITE = 0x33
PIXEL_FORMAT_B8G8R8A8 = 0x8000000000000000
TILING_RENDER_TARGET = 0
FILL_COLOUR = 0xff2060c0
USER_SYSTEM = 255
BUS_MAIN = 0
FLIP_MODE_VSYNC = 1


def slot(name):
    return SLOTS_ADDRESS + 8 * [entry for entry, _ in IMPORTS].index(name)


class Code:
    def __init__(self, base):
        self.base = base
        self.data = bytearray()
        self.labels = {}
        self.branches = []

    def emit(self, data):
        self.data += data

    def label(self, name):
        self.labels[name] = len(self.data)

    def call(self, name):
        self.emit(b"\xff\x15" + struct.pack("<i", slot(name) - (self.base + len(self.data) + 6)))

    def branch(self, opcode, name):
        self.emit(opcode)
        self.branches.append((len(self.data), name))
        self.emit(bytes(4))

    def stop_unless_zero(self):
        self.emit(b"\x85\xc0")
        self.branch(b"\x0f\x85", "finish")

    def assemble(self):
        for offset, name in self.branches:
            struct.pack_into("<i", self.data, offset, self.labels[name] - offset - 4)
        return bytes(self.data)


def presenting_code(first_flip_vblanks):
    code = Code(CODE_ADDRESS)
    code.emit(b"\x48\x81\xec" + struct.pack("<I", FRAME))
    code.emit(b"\xbf" + struct.pack("<I", DISPLAY_BYTES))
    code.emit(b"\xbe" + struct.pack("<I", DISPLAY_ALIGNMENT))
    code.emit(b"\x31\xd2")
    code.emit(b"\x48\x8d\x4c\x24" + bytes([PHYSICAL]))
    code.call("sceKernelAllocateMainDirectMemory")
    code.stop_unless_zero()
    code.emit(b"\x31\xc0\x48\x89\x44\x24" + bytes([ADDRESS]))
    code.emit(b"\x48\x8d\x7c\x24" + bytes([ADDRESS]))
    code.emit(b"\xbe" + struct.pack("<I", DISPLAY_BYTES))
    code.emit(b"\xba" + struct.pack("<I", PROTECTION_CPU_GPU_READ_WRITE))
    code.emit(b"\x31\xc9")
    code.emit(b"\x4c\x8b\x44\x24" + bytes([PHYSICAL]))
    code.emit(b"\x41\xb9" + struct.pack("<I", DISPLAY_ALIGNMENT))
    code.call("sceKernelMapDirectMemory")
    code.stop_unless_zero()
    code.emit(b"\x48\x8b\x7c\x24" + bytes([ADDRESS]))
    code.emit(b"\xb9" + struct.pack("<I", DISPLAY_BYTES // 4))
    code.emit(b"\xb8" + struct.pack("<I", FILL_COLOUR))
    code.emit(b"\xf3\xab")
    code.emit(b"\xbf" + struct.pack("<I", USER_SYSTEM))
    code.emit(b"\xbe" + struct.pack("<I", BUS_MAIN))
    code.emit(b"\x31\xd2\x31\xc9")
    code.call("sceVideoOutOpen")
    code.emit(b"\x85\xc0")
    code.branch(b"\x0f\x88", "finish")
    code.emit(b"\x89\x44\x24" + bytes([HANDLE]))
    code.emit(b"\x31\xc0\x48\x89\x04\x24\x48\x89\x44\x24\x08")
    code.emit(b"\x48\x8d\x7c\x24" + bytes([ATTRIBUTE]))
    code.emit(b"\x48\xbe" + struct.pack("<Q", PIXEL_FORMAT_B8G8R8A8))
    code.emit(b"\xba" + struct.pack("<I", TILING_RENDER_TARGET))
    code.emit(b"\xb9" + struct.pack("<I", WIDTH))
    code.emit(b"\x41\xb8" + struct.pack("<I", HEIGHT))
    code.emit(b"\x45\x31\xc9")
    code.call("sceVideoOutSetBufferAttribute2")
    code.emit(b"\x48\x8b\x44\x24" + bytes([ADDRESS]))
    code.emit(b"\x48\x89\x44\x24" + bytes([BUFFERS]))
    code.emit(b"\x31\xc0")
    for offset in (BUFFERS + 8, BUFFERS + 16, BUFFERS + 24):
        code.emit(b"\x48\x89\x44\x24" + bytes([offset]))
    code.emit(b"\x48\x89\x04\x24\x48\x89\x44\x24\x08")
    code.emit(b"\x8b\x7c\x24" + bytes([HANDLE]))
    code.emit(b"\x31\xf6\x31\xd2")
    code.emit(b"\x48\x8d\x4c\x24" + bytes([BUFFERS]))
    code.emit(b"\x41\xb8\x01\x00\x00\x00")
    code.emit(b"\x4c\x8d\x4c\x24" + bytes([ATTRIBUTE]))
    code.call("sceVideoOutRegisterBuffers2")
    code.stop_unless_zero()
    code.emit(b"\xc7\x44\x24" + bytes([COUNTER]) + struct.pack("<I", first_flip_vblanks))
    code.label("delay")
    code.emit(b"\x83\x7c\x24" + bytes([COUNTER]) + b"\x00")
    code.branch(b"\x0f\x84", "flip")
    code.emit(b"\x8b\x7c\x24" + bytes([HANDLE]))
    code.call("sceVideoOutWaitVblank")
    code.emit(b"\xff\x4c\x24" + bytes([COUNTER]))
    code.branch(b"\xe9", "delay")
    code.label("flip")
    code.emit(b"\x8b\x7c\x24" + bytes([HANDLE]))
    code.emit(b"\x31\xf6")
    code.emit(b"\xba" + struct.pack("<I", FLIP_MODE_VSYNC))
    code.emit(b"\x31\xc9")
    code.call("sceVideoOutSubmitFlip")
    code.stop_unless_zero()
    code.emit(b"\x8b\x7c\x24" + bytes([HANDLE]))
    code.call("sceVideoOutWaitVblank")
    code.branch(b"\xe9", "flip")
    code.label("finish")
    code.emit(b"\x48\x81\xc4" + struct.pack("<I", FRAME) + b"\xc3")
    return code.assemble()


def importing_image():
    image = main_fixture()
    struct.pack_into("<I", image, 68, 7)
    strings = b"\0"
    symbol_offsets = []
    for name, module in IMPORTS:
        symbol_offsets.append(len(strings))
        strings += f"{compute_nid(name)}#A#{MODULE_DIGITS[module]}".encode() + b"\0"
    tags = [(5, STRINGS_ADDRESS), (6, SYMBOLS_ADDRESS), (11, 24), (4, HASH_ADDRESS),
            (7, RELOCATIONS_ADDRESS), (8, 24 * len(IMPORTS)), (9, 24)]
    for number, (library, module) in enumerate(MODULES, 1):
        tags.append((1, len(strings)))
        strings += library.encode() + b"\0"
        tags.append((0x61000045, (number << 48) | len(strings)))
        strings += module.encode() + b"\0"
    tags.insert(1, (10, len(strings)))
    if (STRINGS_ADDRESS + len(strings) > HASH_ADDRESS or SYMBOLS_ADDRESS + 24 * (len(IMPORTS) + 1) > RELOCATIONS_ADDRESS
            or RELOCATIONS_ADDRESS + 24 * len(IMPORTS) > SLOTS_ADDRESS or SLOTS_ADDRESS + 8 * len(IMPORTS) > SEGMENT_END):
        raise ValueError("fixture import tables overlap")
    image[STRINGS_ADDRESS:STRINGS_ADDRESS + len(strings)] = strings
    dynamic(image, DYNAMIC_ADDRESS, 120, tags)
    chains = [0] + [index + 1 for index in range(1, len(IMPORTS))] + [0]
    struct.pack_into("<" + "I" * (len(chains) + 3), image, HASH_ADDRESS, 1, len(IMPORTS) + 1, 1, *chains)
    for index, offset in enumerate(symbol_offsets):
        struct.pack_into("<IBBHQQ", image, SYMBOLS_ADDRESS + 24 * (index + 1), offset, 0x12, 0, 0, 0, 0)
        struct.pack_into("<QQq", image, RELOCATIONS_ADDRESS + 24 * index, SLOTS_ADDRESS + 8 * index, ((index + 1) << 32) | 6, 0)
    return image


def eboot(first_flip_vblanks=0):
    image = importing_image()
    code = presenting_code(first_flip_vblanks)
    if CODE_ADDRESS + len(code) > CODE_LIMIT:
        raise ValueError("fixture code overlaps the dynamic table")
    image[CODE_ADDRESS:CODE_ADDRESS + len(code)] = code
    return image


def write_package(package, title_id, first_flip_vblanks=0):
    (package / "sce_sys").mkdir(parents=True, exist_ok=True)
    (package / "eboot.bin").write_bytes(eboot(first_flip_vblanks))
    parameters = {"titleId": title_id, "contentVersion": "01.000.000",
                  "localizedParameters": {"defaultLanguage": "en-US", "en-US": {"titleName": "AnyPS5 native launch fixture"}}}
    (package / "sce_sys/param.json").write_text(json.dumps(parameters, indent=2) + "\n", encoding="utf-8")
