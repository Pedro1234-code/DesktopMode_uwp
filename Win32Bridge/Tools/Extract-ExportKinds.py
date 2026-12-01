"""Record export kinds from x64 PE images matched to the NT 6.1 reference."""

import argparse
from collections import Counter, defaultdict
import hashlib
import json
import os
from pathlib import Path
import stat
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
    export_rva, export_size = read("II", optional + 112)
    if not directory_count or not export_rva or not export_size:
        return {}
    function_starts = set()
    if directory_count > 3 and optional_size >= 144:
        exception_rva, exception_size = read("II", optional + 136)
        if exception_rva and exception_size and exception_size % 12 == 0:
            try:
                table = file_offset(exception_rva, exception_size)
            except ValueError:
                pass  # Export metadata is still usable without unwind evidence.
            else:
                for offset in range(table, table + exception_size, 12):
                    begin, end, unwind = read("III", offset)
                    if begin < end and unwind:
                        function_starts.add(begin)
    ordinal_base, address_count, name_count, addresses, names, ordinals = read(
        "6I", file_offset(export_rva + 16, 24))
    if address_count + ordinal_base > 65536:
        raise ValueError("Export ordinal is out of range")
    if not address_count:
        return {}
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


def scan_image(root):
    """Index every file in the image without following Windows reparse points."""
    binaries = defaultdict(list)
    for parent, directories, files in os.walk(root):
        parent = Path(parent)
        directories[:] = sorted(name for name in directories if not is_reparse(parent / name))
        for name in sorted(files):
            binaries[name.lower()].append(parent / name)
    return binaries


def is_reparse(path):
    try:
        info = path.lstat()
        return stat.S_ISLNK(info.st_mode) or bool(
            getattr(info, "st_file_attributes", 0) & stat.FILE_ATTRIBUTE_REPARSE_POINT)
    except OSError:
        return True


def image_priority(root, path):
    relative = path.relative_to(root)
    parts = tuple(part.casefold() for part in relative.parts)
    if parts[:2] == ("windows", "system32"):
        tier = 0 if len(parts) == 3 else 2
    elif parts[:2] == ("windows", "winsxs"):
        # Prefer the newest component revision within a component family.
        version = next((part for part in parts[2].split("_") if
                        part.count(".") == 3 and all(n.isdigit() for n in part.split("."))), "")
        revision = tuple(-int(n) for n in version.split(".")) if version else ()
        return 3, revision, parts
    else:
        tier = 1 if parts[0] == "windows" and len(parts) == 2 else 4
    return tier, (), parts


def read_image_export_bytes(path):
    with path.open("rb") as stream:
        header = stream.read(64)
        if len(header) < 64 or header[:2] != b"MZ":
            return None
        offset, = struct.unpack_from("<I", header, 0x3c)
        stream.seek(offset)
        if stream.read(6) != b"PE\0\0\x64\x86":
            return None
        stream.seek(0)
        return stream.read()


def supplement_from_image(root, binaries, baseline):
    modules = {}
    counts = Counter()
    for library, paths in sorted(binaries.items()):
        if library in baseline:
            continue
        for path in sorted(paths, key=lambda path: image_priority(root, path)):
            if is_reparse(path):
                continue
            try:
                image = read_image_export_bytes(path)
                exports = read_exports(image) if image is not None else {}
            except OSError:
                counts["unreadable candidates"] += 1
                continue
            except (ValueError, struct.error):
                counts["invalid export candidates"] += 1
                continue
            if not exports:
                continue
            rows = []
            for (ordinal, name), (kind, forwarder) in sorted(exports.items(), key=lambda row: (row[0][0], row[0][1] or "")):
                entry = {"ordinal": ordinal, "name": name, "kind": kind}
                if forwarder is not None:
                    entry["forwarder"] = forwarder
                rows.append(entry)
                counts[kind] += 1
            modules[library] = {
                "source": path.relative_to(root).as_posix(),
                "md5": hashlib.md5(image, usedforsecurity=False).hexdigest(),
                "exports": rows,
            }
            break
    return modules, counts


def write_catalog(path, results):
    body = ",\n".join(f"  {json.dumps(library)}: {json.dumps(result, sort_keys=True, separators=(',', ':'))}"
                      for library, result in sorted(results.items()))
    path.write_text("{\n" + body + "\n}\n", encoding="utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--system32", type=Path, default=ROOT / "GuestApps/W7PE/Windows/System32")
    parser.add_argument("--additional-directory", type=Path, action="append", default=[],
                        help="Search another directory recursively for reference modules")
    parser.add_argument("--match-export-tables", action="store_true",
                        help="Accept evidence from another NT 6.1 build with an identical export table")
    parser.add_argument("--preserve-exact", type=Path,
                        help="Keep previously extracted evidence for matching reference hashes")
    parser.add_argument("--reference", type=Path, default=ROOT / "exports_ref/exports/nt61_x64")
    parser.add_argument("--output", type=Path, default=ROOT / "Tools/nt61-pe-export-kinds.json")
    parser.add_argument("--full-image", type=Path, help="Inventory additional AMD64 modules in this Windows 7 image")
    parser.add_argument("--supplement-output", type=Path, default=ROOT / "Tools/nt61-w7pe-exports.json")
    args = parser.parse_args()
    binaries = defaultdict(list)
    for path in sorted(args.system32.iterdir()):
        if path.is_file():
            binaries[path.name.lower()].append(path)
    for directory in [args.system32.parent / "winsxs", *args.additional_directory]:
        for path in sorted(directory.rglob("*")):
            if path.is_file():
                binaries[path.name.lower()].append(path)
    previous = (json.loads(args.preserve_exact.read_text(encoding="utf-8"))
                if args.preserve_exact else {})
    results = {}
    counts = Counter()
    for path in sorted(args.reference.glob("*.json")):
        library = path.stem.lower()
        reference = json.loads(path.read_text(encoding="utf-8-sig"))
        digest = str(reference.get("md5")).lower()
        expected = {(item["ordinal"], item["name"]): item.get("forwarder") for item in reference["exports"]}
        exact = defaultdict(set)
        saved = previous.get(library)
        if saved and saved.get("md5") == digest:
            for kind in ("function", "data"):
                exact[kind].update(saved.get(kind, ()))
        compatible = defaultdict(set)
        compatible_hashes = set()
        seen_hashes = set()
        matched_hash = False
        candidates = binaries.get(library, ())
        for binary in candidates:
            image = binary.read_bytes()
            image_digest = hashlib.md5(image, usedforsecurity=False).hexdigest()
            if image_digest in seen_hashes:
                continue
            seen_hashes.add(image_digest)
            is_exact = image_digest == digest
            if not is_exact and not args.match_export_tables:
                continue
            try:
                exports = read_exports(image)
            except (ValueError, struct.error):
                if is_exact:
                    raise
                continue
            actual = {key: forwarder for key, (_, forwarder) in exports.items()}
            if is_exact:
                if any(key not in actual or actual[key] != forwarder for key, forwarder in expected.items()):
                    raise ValueError(f"{library}: export table disagrees with matching reference")
                matched_hash = True
                counts.update(kind for kind, _ in exports.values())
                target = exact
            elif actual == expected:
                compatible_hashes.add(image_digest)
                target = compatible
            else:
                continue
            for key in expected:
                kind, _ = exports[key]
                if kind in {"function", "data"}:
                    target[kind].add(key[0])
        if matched_hash:
            counts["matched"] += 1
        elif any(exact.values()):
            counts["preserved"] += 1
        if compatible_hashes:
            counts["same export table"] += 1
        if not matched_hash and not any(exact.values()) and not compatible_hashes:
            counts["different export table or hash" if candidates else "missing"] += 1
            continue
        result = {"md5": digest, **{kind: sorted(slots) for kind, slots in exact.items() if slots}}
        if compatible_hashes:
            # A conflicting observation is not evidence for generating a stub.
            classified = exact["function"] | exact["data"]
            for kind, other in (("function", "data"), ("data", "function")):
                slots = compatible[kind] - compatible[other] - classified
                if slots:
                    result["compatible_" + kind] = sorted(slots)
                    counts["compatible " + kind] += len(slots)
            if "compatible_function" in result or "compatible_data" in result:
                result["compatible_md5"] = sorted(compatible_hashes)
        results[library] = result
    if not results:
        parser.error("No binary matched the supplied reference")
    if args.full_image:
        if not args.full_image.is_dir():
            parser.error("Windows 7 image directory does not exist")
        baseline = {path.stem.lower() for path in args.reference.glob("*.json")}
        supplement, supplemental_counts = supplement_from_image(args.full_image, scan_image(args.full_image), baseline)
        if not supplement:
            parser.error("No additional AMD64 modules with exports were found")
        write_catalog(args.supplement_output, supplement)
        print(f"{len(supplement)} supplemental modules: {dict(supplemental_counts)}")
    write_catalog(args.output, results)
    print(dict(counts))


if __name__ == "__main__":
    main()
