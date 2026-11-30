"""Record export kinds from x64 PE images that match the NT 6.1 reference."""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import struct


ROOT = Path(__file__).resolve().parents[1]


def read_exports(image):
    def read(fmt, offset):
        return struct.unpack_from("<" + fmt, image, offset)

    pe, = read("I", 0x3c)
    machine, section_count = read("HH", pe + 4)
    optional_size, = read("H", pe + 20)
    optional = pe + 24
    if (image[:2] != b"MZ" or image[pe:pe + 4] != b"PE\0\0" or machine != 0x8664
            or optional_size < 120 or read("H", optional)[0] != 0x20b):
        raise ValueError("Expected AMD64 PE32+")

    sections = []
    for index in range(section_count):
        header = optional + optional_size + index * 40
        virtual_size, start, raw_size, raw_offset = read("4I", header + 8)
        flags, = read("I", header + 36)
        sections.append((start, max(virtual_size, raw_size), raw_offset, raw_size, flags))

    def section_at(rva):
        matches = [section for section in sections if section[0] <= rva < section[0] + section[1]]
        return matches[0] if len(matches) == 1 else None

    def file_offset(rva, size):
        section = section_at(rva)
        if section:
            start, _, raw_offset, raw_size, _ = section
            offset = raw_offset + rva - start
            if rva - start + size <= raw_size and offset + size <= len(image):
                return offset
        raise ValueError(f"Unbacked export RVA {rva:#x}")

    def string_at(rva):
        offset = file_offset(rva, 1)
        _, _, raw_offset, raw_size, _ = section_at(rva)
        end = image.find(b"\0", offset, min(raw_offset + raw_size, len(image)))
        if end < 0:
            raise ValueError(f"Unterminated export name at {rva:#x}")
        return image[offset:end].decode("ascii")

    directory_count, = read("I", optional + 108)
    function_starts = set()
    if directory_count > 3 and optional_size >= 144:
        exception_rva, exception_size = read("II", optional + 136)
        if exception_rva and exception_size:
            if exception_size % 12:
                raise ValueError("Invalid AMD64 exception directory size")
            table = file_offset(exception_rva, exception_size)
            for offset in range(table, table + exception_size, 12):
                begin, end, unwind = read("III", offset)
                if begin < end and unwind:
                    function_starts.add(begin)
    export_rva, export_size = read("II", optional + 112)
    if not directory_count or not export_rva or not export_size:
        return {}
    ordinal_base, address_count, name_count, addresses, names, ordinals = read(
        "6I", file_offset(export_rva + 16, 24))
    if address_count + ordinal_base > 65536:
        raise ValueError("Export ordinal is out of range")
    address_table = file_offset(addresses, address_count * 4)
    names_by_slot = {}
    if name_count:
        name_table = file_offset(names, name_count * 4)
        ordinal_table = file_offset(ordinals, name_count * 2)
        for index in range(name_count):
            slot, = read("H", ordinal_table + index * 2)
            if slot >= address_count:
                raise ValueError("Invalid name ordinal")
            name_rva, = read("I", name_table + index * 4)
            names_by_slot.setdefault(slot, []).append(string_at(name_rva))

    exports = {}
    for slot in range(address_count):
        rva, = read("I", address_table + slot * 4)
        if not rva:
            continue
        section = section_at(rva)
        kind, forwarder = "unknown", None
        if export_rva <= rva < export_rva + export_size:
            kind, forwarder = "forwarder", string_at(rva)
        elif section:
            start, _, raw_offset, raw_size, flags = section
            # AMD64 images can merge read-only data into executable sections.
            # Match function starts from the runtime-function table to avoid
            # calling a GUID or table embedded in executable bytes.
            execute, code, write = 0x20000000, 0x20, 0x80000000
            if not flags & execute and not flags & code:
                kind = "data"
            elif (rva in function_starts and flags & execute and flags & code and not flags & write
                  and rva - start < raw_size and raw_offset + rva - start < len(image)):
                kind = "function"
        for name in names_by_slot.get(slot, [None]):
            exports[ordinal_base + slot, name] = kind, forwarder
    return exports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--system32", type=Path, default=ROOT / "GuestApps/W7PE/Windows/System32")
    parser.add_argument("--additional-directory", type=Path, action="append", default=[],
                        help="Search another directory recursively for exact binary matches")
    parser.add_argument("--reference", type=Path, default=ROOT / "exports_ref/exports/nt61_x64")
    parser.add_argument("--output", type=Path, default=ROOT / "Tools/nt61-pe-export-kinds.json")
    args = parser.parse_args()
    binaries = defaultdict(list)
    for path in sorted(args.system32.iterdir()):
        if path.is_file():
            binaries[path.name.lower()].append(path)
    for directory in [args.system32.parent / "winsxs", *args.additional_directory]:
        for path in sorted(directory.rglob("*")):
            if path.is_file():
                binaries[path.name.lower()].append(path)
    results = {}
    counts = Counter()
    for path in sorted(args.reference.glob("*.json")):
        library = path.stem.lower()
        reference = json.loads(path.read_text(encoding="utf-8-sig"))
        candidates = binaries.get(library)
        if not candidates:
            counts["missing"] += 1
            continue
        digest = str(reference.get("md5")).lower()
        for binary in candidates:
            image = binary.read_bytes()
            if hashlib.md5(image, usedforsecurity=False).hexdigest() == digest:
                break
        else:
            counts["different hash"] += 1
            continue
        exports = read_exports(image)
        expected = {(item["ordinal"], item["name"]): item.get("forwarder") for item in reference["exports"]}
        if any(key not in exports or exports[key][1] != forwarder for key, forwarder in expected.items()):
            raise ValueError(f"{library}: export table disagrees with matching reference")
        kinds = {}
        for key in expected:
            kind, _ = exports[key]
            if kind in {"function", "data"}:
                kinds.setdefault(kind, set()).add(key[0])
        results[library] = {"md5": digest, **{kind: sorted(slots) for kind, slots in kinds.items()}}
        counts["matched"] += 1
        counts.update(kind for kind, _ in exports.values())
    if not results:
        parser.error("No binary matched the supplied reference")
    body = ",\n".join(f"  {json.dumps(library)}: {json.dumps(result, sort_keys=True, separators=(',', ':'))}"
                      for library, result in sorted(results.items()))
    args.output.write_text("{\n" + body + "\n}\n", encoding="utf-8")
    print(dict(counts))


if __name__ == "__main__":
    main()
