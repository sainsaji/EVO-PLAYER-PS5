#!/usr/bin/env python3
"""Build an EVO LSFG shader pack from the user's own Lossless.dll (#376).

EVO ships no Lossless Scaling code, shaders or weights. This tool runs on the
user's PC, inside EVO's amdllpc toolchain image, against the Lossless.dll of
their own copy of Lossless Scaling, and writes a pack of PS5 compute pipelines
they copy to the console themselves:

    docker compose -f docker-compose.yml -f docker-compose.amdllpc.yml run --rm \
        ps5-dev python3 tools/lsfg_pack.py /path/inside/container/Lossless.dll

    -> output/lsfg-pack/   (gitignored; never commit it, never redistribute it)
         manifest.json          one entry per pass: registers, bindings, layout
         <name>.isa             gfx1013 machine code, one per pass

LSFG 3.1's passes are the DXBC resources 255-302 of the dll (the numbering
lsfg-vk uses). Lossless Scaling 3.2.x also carries them as SPIR-V, compiled by
DXC: half precision at id + 49, full precision at id + 98 (bloodframe's
finding). This first version reads those SPIR-V sets; a 3.3+ dll has only the
DXBC and needs a DXBC -> SPIR-V translation step that is not here yet.

Per pass: reflect the SPIR-V (descriptor bindings, local size), write a .pipe
whose [ResourceMapping] puts every binding in one descriptor table (node 0) in
binding order, compile with amdllpc -gfxip=10.1.3, and derive the COMPUTE_*
registers with the same code build_agc_pipes.py uses for EVO's own shaders.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import build_agc_pipes as bap  # noqa: E402  (shares the PAL -> register code)

ROOT = bap.ROOT

# lsfg-vk's table (src/extract/extract.cpp): LSFG 3.1 pass -> DXBC resource id.
# Quality model first, then the performance ("p_") model.
LSFG31_PASSES = {
    "mipmaps": 255, "generate": 256,
    "alpha[0]": 267, "alpha[1]": 268, "alpha[2]": 269, "alpha[3]": 270,
    "beta[0]": 275, "beta[1]": 276, "beta[2]": 277, "beta[3]": 278, "beta[4]": 279,
    "gamma[0]": 257, "gamma[1]": 259, "gamma[2]": 260, "gamma[3]": 261, "gamma[4]": 262,
    "delta[0]": 257, "delta[1]": 263, "delta[2]": 264, "delta[3]": 265, "delta[4]": 266,
    "delta[5]": 258, "delta[6]": 271, "delta[7]": 272, "delta[8]": 273, "delta[9]": 274,
    "p_mipmaps": 255, "p_generate": 256,
    "p_alpha[0]": 290, "p_alpha[1]": 291, "p_alpha[2]": 292, "p_alpha[3]": 293,
    "p_beta[0]": 298, "p_beta[1]": 299, "p_beta[2]": 300, "p_beta[3]": 301, "p_beta[4]": 302,
    "p_gamma[0]": 280, "p_gamma[1]": 282, "p_gamma[2]": 283, "p_gamma[3]": 284, "p_gamma[4]": 285,
    "p_delta[0]": 280, "p_delta[1]": 286, "p_delta[2]": 287, "p_delta[3]": 288, "p_delta[4]": 289,
    "p_delta[5]": 281, "p_delta[6]": 294, "p_delta[7]": 295, "p_delta[8]": 296, "p_delta[9]": 297,
}
SPIRV_OFFSET = {"fp16": 49, "fp32": 98}
SPIRV_MAGIC = 0x07230203
RT_RCDATA = 10

# Descriptor kinds, their size in a descriptor table and the LLPC node type.
KIND_DWORDS = {"cbuffer": 4, "sampler": 4, "texture": 8, "storage_image": 8,
               "storage_buffer": 4}
KIND_LLPC = {"cbuffer": "DescriptorConstBuffer", "sampler": "DescriptorSampler",
             "texture": "DescriptorResource", "storage_image": "DescriptorResource",
             "storage_buffer": "DescriptorBuffer"}


# --------------------------------------------------------------------------
# PE resources
# --------------------------------------------------------------------------

def pe_resources(data: bytes) -> tuple[dict[int, bytes], str]:
    """RT_RCDATA resources by integer id, plus the file version string."""
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0":
        raise SystemExit("not a PE file")
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    optsz = struct.unpack_from("<H", data, pe + 20)[0]
    opt = pe + 24
    magic = struct.unpack_from("<H", data, opt)[0]
    dd = opt + (112 if magic == 0x20B else 96)
    res_rva = struct.unpack_from("<I", data, dd + 2 * 8)[0]
    sections = []
    so = opt + optsz
    for _ in range(nsec):
        vs, va, rs, ra = struct.unpack_from("<IIII", data, so + 8)
        sections.append((va, max(vs, rs), ra))
        so += 40

    def off(rva: int) -> int:
        for va, size, ra in sections:
            if va <= rva < va + size:
                return rva - va + ra
        raise SystemExit(f"RVA {rva:#x} outside every section")

    base = off(res_rva)
    found: list[tuple[list[int], bytes]] = []

    def walk(o: int, path: list[int]) -> None:
        named, ids = struct.unpack_from("<HH", data, base + o + 12)
        for i in range(named + ids):
            name, target = struct.unpack_from("<II", data, base + o + 16 + 8 * i)
            key = -1 if name & 0x80000000 else name
            if target & 0x80000000:
                walk(target & 0x7FFFFFFF, path + [key])
            else:
                rva, size = struct.unpack_from("<II", data, base + target)
                found.append((path + [key], data[off(rva):off(rva) + size]))

    walk(0, [])
    rcdata = {p[1]: blob for p, blob in found if p[0] == RT_RCDATA and p[1] >= 0}
    version = "?"
    for p, blob in found:
        if p[0] == 16:  # RT_VERSION
            at = blob.find(struct.pack("<I", 0xFEEF04BD))
            if at >= 0:
                ms, ls = struct.unpack_from("<II", blob, at + 8)
                version = f"{ms >> 16}.{ms & 0xFFFF}.{ls >> 16}.{ls & 0xFFFF}"
    return rcdata, version


# --------------------------------------------------------------------------
# SPIR-V reflection (just what a compute pass's descriptor layout needs)
# --------------------------------------------------------------------------

def reflect(module: bytes) -> dict:
    if len(module) < 20 or len(module) % 4:
        raise ValueError("truncated SPIR-V")
    w = struct.unpack_from(f"<{len(module) // 4}I", module)
    if w[0] != SPIRV_MAGIC:
        raise ValueError("not SPIR-V")
    types: dict[int, tuple] = {}
    consts: dict[int, int] = {}
    decor: dict[int, dict[int, int]] = {}
    buffer_block: set[int] = set()
    variables: list[tuple[int, int, int]] = []  # (id, pointer type, storage class)
    local = None
    caps = []
    i = 5
    while i < len(w):
        op, n = w[i] & 0xFFFF, w[i] >> 16
        if n == 0:
            raise ValueError("malformed SPIR-V")
        a = w[i + 1:i + n]
        if op == 17:
            caps.append(a[0])
        elif op == 16 and a[1] == 17:           # OpExecutionMode LocalSize
            local = list(a[2:5])
        elif op == 71:                          # OpDecorate
            if a[1] in (33, 34):                # Binding, DescriptorSet
                decor.setdefault(a[0], {})[a[1]] = a[2]
            elif a[1] == 3:                     # BufferBlock (pre-1.3 SSBO)
                buffer_block.add(a[0])
        elif op == 25:                          # OpTypeImage
            types[a[0]] = ("image", a[2], a[6], a[7])   # dim, sampled, format
        elif op == 26:
            types[a[0]] = ("sampler",)
        elif op == 27:
            types[a[0]] = ("sampled_image", a[1])
        elif op == 28:                          # OpTypeArray
            types[a[0]] = ("array", a[1], a[2])
        elif op == 29:                          # OpTypeRuntimeArray
            types[a[0]] = ("rtarray", a[1])
        elif op == 30:
            types[a[0]] = ("struct",)
        elif op == 32:                          # OpTypePointer
            types[a[0]] = ("ptr", a[1], a[2])
        elif op == 43:                          # OpConstant (32-bit)
            consts[a[1]] = a[2]
        elif op == 59:                          # OpVariable
            variables.append((a[1], a[0], a[2]))
        i += n

    bindings = []
    for var, ptr, storage in variables:
        if storage not in (0, 2, 12):           # UniformConstant, Uniform, StorageBuffer
            continue
        d = decor.get(var, {})
        if 33 not in d:
            continue
        t = types[ptr][2]
        count = 1
        if types.get(t, ("",))[0] == "array":
            count = consts[types[t][2]]
            t = types[t][1]
        kind = types.get(t, ("?",))
        if kind[0] == "image":
            k = "storage_image" if kind[2] == 2 else "texture"
        elif kind[0] == "sampler":
            k = "sampler"
        elif kind[0] == "sampled_image":
            raise ValueError("combined image-samplers are not handled")
        elif kind[0] == "struct":
            k = "storage_buffer" if storage == 12 or t in buffer_block else "cbuffer"
        else:
            raise ValueError(f"binding {d[33]} has an unknown type {kind}")
        bindings.append({"set": d.get(34, 0), "binding": d[33], "kind": k,
                         "count": count})
    if local is None:
        raise ValueError("no LocalSize execution mode")
    if any(b["set"] != 0 for b in bindings):
        raise ValueError("descriptor set other than 0")
    bindings.sort(key=lambda b: b["binding"])
    return {"bindings": bindings, "local_size": local, "capabilities": sorted(set(caps))}


def layout(bindings: list[dict]) -> list[dict]:
    """Descriptor table layout: bindings in order, each at its dword offset."""
    at = 0
    out = []
    for b in bindings:
        size = KIND_DWORDS[b["kind"]] * b["count"]
        out.append({**b, "offset_dw": at, "size_dw": size})
        at += size
    return out


def pipe_text(spv_path: Path, table: list[dict]) -> str:
    rows = ["[Version]", "version = 65", "",
            "[CsSpvFile]", f"fileName = {spv_path.name}", "",
            "[CsInfo]", "entryPoint = main", "",
            "[ResourceMapping]",
            "userDataNode[0].visibility = 0xffffffff",
            "userDataNode[0].type = DescriptorTableVaPtr",
            "userDataNode[0].offsetInDwords = 0",
            "userDataNode[0].sizeInDwords = 1"]
    for j, b in enumerate(table):
        p = f"userDataNode[0].next[{j}]"
        rows += [f"{p}.type = {KIND_LLPC[b['kind']]}",
                 f"{p}.offsetInDwords = {b['offset_dw']}",
                 f"{p}.sizeInDwords = {b['size_dw']}",
                 f"{p}.set = 0",
                 f"{p}.binding = {b['binding']}"]
    rows += ["", "[ComputePipelineState]", "deviceIndex = 0", ""]
    return "\n".join(rows)


# --------------------------------------------------------------------------
# lsfg31.bin - what EVO reads (media/src/evo_lsfg.c, keep the two in step):
#   header  "EVOLSFG1", u32 version (1), u32 n_passes, u32 precision (0 fp32,
#           1 fp16), u32 isa_bytes_total, char dll_version[24]      = 48 bytes
#   n_passes records of PACK_RECORD bytes (below), then every ISA blob, each
#   at a 256-byte aligned offset from the start of the blob area.
# --------------------------------------------------------------------------

PACK_MAGIC = b"EVOLSFG1"
PACK_MAX_BINDINGS = 24
KIND_CODE = {"cbuffer": 1, "sampler": 2, "texture": 3, "storage_image": 4,
             "storage_buffer": 5}
# name[16], 14 x u32/i32, then bindings[24] x (u8 kind, u8 count, u16 offset_dw)
PACK_RECORD = struct.Struct("<16s IIII III I ii I I II" + "BBH" * PACK_MAX_BINDINGS)


def write_binary_pack(path: Path, entries: list[dict], out: Path, version: str,
                      precision: str) -> None:
    records, blobs, at = [], [], 0
    for e in entries:
        isa = (out / e["file"]).read_bytes()
        at = (at + 255) & ~255
        binds = []
        for b in e["table"]:
            binds += [KIND_CODE[b["kind"]], b["count"], b["offset_dw"]]
        if len(e["table"]) > PACK_MAX_BINDINGS:
            raise SystemExit(f"{e['name']}: more than {PACK_MAX_BINDINGS} bindings")
        binds += [0, 0, 0] * (PACK_MAX_BINDINGS - len(e["table"]))
        x, y, z = e["num_thread"]
        records.append(PACK_RECORD.pack(
            e["name"].encode()[:15], e["rsrc1"], e["rsrc2"], e["rsrc3"], e["user_sgprs"],
            x, y, z, e["wave32"], e["node_dword"][0], e["global_dword"], e["lds_bytes"],
            e["table_dwords"], at, len(isa), *binds))
        blobs.append((at, isa))
        at += len(isa)
    blob_area = bytearray(at)
    for offset, isa in blobs:
        blob_area[offset:offset + len(isa)] = isa
    header = PACK_MAGIC + struct.pack("<IIII24s", 1, len(entries),
                                      1 if precision == "fp16" else 0, at,
                                      version.encode()[:23])
    path.write_bytes(header + b"".join(records) + bytes(blob_area))
    print(f"  pack: {path.name} {len(header) + len(records) * PACK_RECORD.size + at} bytes "
          f"(record {PACK_RECORD.size} B)")


def compile_pass(name: str, module: bytes, work: Path, args) -> dict:
    info = reflect(module)
    table = layout(info["bindings"])
    stem = "".join(c if c.isalnum() else "_" for c in name).strip("_")
    spv = work / f"{stem}.spv"
    spv.write_bytes(module)
    pipe = work / f"{stem}.pipe"
    pipe.write_text(pipe_text(spv, table))
    elf = work / f"{stem}.pal.elf"
    text_path = work / f"{stem}.text.bin"
    bap.run([args.amdllpc, f"-gfxip={bap.GFXIP}", f"-o={elf}", str(pipe)])
    bap.run([args.objcopy, f"--dump-section=.text={text_path}", str(elf)])
    symbols = bap.run([args.readelf, "--symbols", "--elf-output-style=GNU", str(elf)])
    notes = bap.run([args.readelf, "--notes", "--elf-output-style=LLVM", str(elf)])
    text = text_path.read_bytes()
    offset, size = bap.symbol_extent(symbols, "_amdgpu_cs_main")
    isa = text[offset:offset + size]
    meta = bap.decode_compute_metadata(notes, allow_scratch=True)
    regs = bap.derive_compute(meta)
    scratch = meta["cs"].get(".scratch_memory_size", 0)
    (args.out / f"{stem}.isa").write_bytes(isa)
    return {
        "name": name, "file": f"{stem}.isa", "isa_bytes": len(isa),
        "isa_sha256": hashlib.sha256(isa).hexdigest(),
        "local_size": info["local_size"], "capabilities": info["capabilities"],
        "table": table, "table_dwords": sum(b["size_dw"] for b in table),
        "rsrc1": regs["rsrc1"], "rsrc2": regs["rsrc2"], "rsrc3": regs["rsrc3"],
        "num_thread": regs["num_thread"], "wave32": regs["wave32"],
        "user_sgprs": regs["user_sgprs"], "node_dword": regs["node_dword"],
        "global_dword": regs["global_dword"], "lds_bytes": regs["lds_bytes"],
        "vgprs": regs["vgpr_count"], "sgprs": regs["sgpr_count"],
        "scratch_bytes": scratch,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("dll", type=Path, help="your own Lossless.dll")
    ap.add_argument("--precision", choices=("fp32", "fp16"), default="fp32")
    ap.add_argument("--out", type=Path, default=ROOT / "output/lsfg-pack")
    ap.add_argument("--only", help="comma-separated pass names (debugging)")
    ap.add_argument("--amdllpc", default="amdllpc")
    ap.add_argument("--readelf", default="llvm-readelf-18")
    ap.add_argument("--objcopy", default="llvm-objcopy-18")
    args = ap.parse_args()

    data = args.dll.read_bytes()
    rcdata, version = pe_resources(data)
    offset = SPIRV_OFFSET[args.precision]
    passes = LSFG31_PASSES
    if args.only:
        passes = {k: v for k, v in passes.items() if k in args.only.split(",")}
    missing = [n for n, i in passes.items()
               if rcdata.get(i + offset, b"")[:4] != struct.pack("<I", SPIRV_MAGIC)]
    if missing:
        raise SystemExit(
            f"Lossless.dll {version} has no {args.precision} SPIR-V for "
            f"{len(missing)} LSFG 3.1 pass(es) ({missing[0]} ...). Lossless Scaling "
            f"3.3+ ships DXBC only, which this tool cannot translate yet.")

    args.out.mkdir(parents=True, exist_ok=True)
    entries, failed = [], []
    with tempfile.TemporaryDirectory() as tmp:
        for name, rid in passes.items():
            try:
                e = compile_pass(name, rcdata[rid + offset], Path(tmp), args)
            except (SystemExit, ValueError) as error:
                failed.append((name, str(error).splitlines()[0][:200]))
                print(f"  FAIL {name}: {failed[-1][1]}")
                continue
            e["resource_id"] = rid + offset
            entries.append(e)
            kinds = ",".join(f"{b['kind']}x{b['count']}" if b["count"] > 1 else b["kind"]
                             for b in e["table"])
            print(f"  {name:12s} res={rid + offset} isa={e['isa_bytes']:6d}B "
                  f"wave{32 if e['wave32'] else 64} local={e['local_size']} "
                  f"vgpr={e['vgprs']} lds={e['lds_bytes']} scratch={e['scratch_bytes']} "
                  f"[{kinds}]")
    manifest = {
        "format": "evo-lsfg-pack/1", "model": "lsfg-3.1", "precision": args.precision,
        "dll_version": version, "dll_sha256": hashlib.sha256(data).hexdigest(),
        "gfxip": bap.GFXIP, "passes": entries,
    }
    (args.out / "manifest.json").write_text(json.dumps(manifest, indent=1) + "\n")
    write_binary_pack(args.out / "lsfg31.bin", entries, args.out, version, args.precision)
    need_scratch = [e["name"] for e in entries if e["scratch_bytes"]]
    print(f"{len(entries)} pass(es) -> {args.out}; {len(failed)} failed; "
          f"{len(need_scratch)} need scratch{': ' + ', '.join(need_scratch) if need_scratch else ''}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
