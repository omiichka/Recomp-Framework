"""Translate captured mac32 program pairs into Metal source and binding metadata, offline."""

import argparse
import concurrent.futures
import json
from pathlib import Path
import re
import shutil
import subprocess
import struct
import tempfile

STAGES = {0x8B31: "vert", 0x8B30: "frag"}


def shader_source(source):
    # glslang's desktop OpenGL SPIR-V path requires at least GLSL 330.
    # Preserve the unmodified source in the capture. Never rewrite shader expressions.
    version = re.compile(r"(?m)^[ \t]*#[ \t]*version[ \t]+(\d+)(?:[ \t]+(?:core|compatibility))?")
    match = version.search(source)
    if not match:
        raise ValueError("No desktop GLSL version declaration")
    if int(match[1]) < 330:
        return version.sub("#version 330 core", source, count=1)
    return source


def run(args, folder):
    result = subprocess.run(args, cwd=folder, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, errors="replace", timeout=60)
    if result.returncode:
        raise ValueError(f"{Path(args[0]).name}: {result.stdout.strip()}")
    return result.stdout


def compact_bindings(binary):
    """Assign dense slots before generating both MSL and its reflection.

    GL combined samplers and uniform blocks map to distinct Metal tables.
    Only touch single resources in the default descriptor set. Arrays and
    unfamiliar layouts keep the compiler's original decorations.
    """
    raw = binary.read_bytes()
    if len(raw) < 20 or len(raw) % 4:
        raise ValueError("Malformed SPIR-V module")
    words = list(struct.unpack(f"<{len(raw) // 4}I", raw))
    if words[0] != 0x07230203:
        raise ValueError("Unexpected SPIR-V encoding")
    storage = {}
    bindings = {}
    cursor = 5
    while cursor < len(words):
        count = words[cursor] >> 16
        opcode = words[cursor] & 0xFFFF
        if not count or cursor + count > len(words):
            raise ValueError("Truncated SPIR-V instruction")
        if opcode == 59 and count >= 4:  # OpVariable
            storage[words[cursor + 2]] = words[cursor + 3]
        elif opcode == 71 and count == 4:  # OpDecorate
            target, decoration, value = words[cursor + 1:cursor + 4]
            if decoration == 34 and value != 0:  # DescriptorSet
                return False
            if decoration == 33:  # Binding
                bindings[target] = cursor + 3
        cursor += count
    slots = {0: 0, 2: 0}  # UniformConstant, Uniform
    for target, position in sorted(bindings.items()):
        table = storage.get(target)
        if table not in slots or slots[table] >= 16:
            return False
        words[position] = slots[table]
        slots[table] += 1
    binary.write_bytes(struct.pack(f"<{len(words)}I", *words))
    return True


def translate(path, output, glslang, cross, compact=False):
    destination = output / path.stem
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
        if record["version"] != 1:
            raise ValueError("Unknown capture format")
        stages = record.pop("stages")
        if sorted(stage["type"] for stage in stages) != sorted(STAGES):
            raise ValueError("Expected one vertex and one fragment shader")
        with tempfile.TemporaryDirectory(dir=output) as temp:
            folder = Path(temp)
            # Match linked programs by their original pair. GL object handles change across launches.
            for stage in stages:
                suffix = STAGES[stage["type"]]
                (folder / f"linked.{suffix}").write_bytes(stage["source"].encode("utf-8"))
                (folder / f"scene.{suffix}").write_text(shader_source(stage["source"]), encoding="utf-8")
            # Link both stages together so automatic varying locations are assigned as a pair.
            run([glslang, "-G", "-l", "--auto-map-bindings", "--auto-map-locations",
                 "scene.vert", "scene.frag"], folder)
            record["metal_binding_model"] = "decoration"
            for suffix in ("vert", "frag"):
                binary = f"{suffix}.spv"
                if compact:
                    info = json.loads(run([cross, binary, "--reflect"], folder))
                    resources = info.get("textures", []) + info.get("ubos", [])
                    unsupported = ("ssbos", "images", "separate_images", "separate_samplers", "push_constants")
                    if not any(info.get(k) for k in unsupported) and not any("array" in r for r in resources):
                        if compact_bindings(folder / binary):
                            record.setdefault("compact_stages", []).append(suffix)
                options = ["--fixup-clipspace"] if suffix == "vert" else []
                run([cross, binary, "--msl", "--msl-version", "20100", "--msl-decoration-binding", *options,
                     "--rename-entry-point", "main", f"scene_{suffix}", suffix,
                     "--output", f"scene.{suffix}.metal"], folder)
                reflection = json.loads(run([cross, binary, "--reflect"], folder))
                record[suffix] = reflection
            (folder / "bindings.json").write_text(json.dumps(record, indent=2), encoding="utf-8")
            folder.rename(destination)
        return {"capture": path.name, "translated": True}
    except (OSError, ValueError, KeyError, TypeError, subprocess.TimeoutExpired) as exc:
        return {"capture": path.name, "translated": False, "error": str(exc)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session", type=Path, help="One session directory under RT32_METAL_EXPORT")
    parser.add_argument("output", type=Path, help="New directory for generated files")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--draw-only", action="store_true", help="Translate the program used by geometry.rt32")
    parser.add_argument("--compact", action="store_true", help="Pack Metal buffer and sampler slots separately")
    args = parser.parse_args()
    glslang = shutil.which("glslangValidator") or shutil.which("glslang")
    cross = shutil.which("spirv-cross")
    if not glslang or not cross:
        parser.error("Install glslang and spirv-cross for offline translation")
    captures = sorted(args.session.glob("*.json"))
    if args.draw_only:
        try:
            draw = json.loads((args.session / "geometry.rt32").read_text(encoding="utf-8"))
            link = draw["link"]
        except (OSError, ValueError, KeyError, TypeError) as error:
            parser.error(f"Cannot read geometry.rt32: {error}")
        captures = [path for path in captures if path.stem == link]
    if not captures or args.jobs < 1:
        parser.error("Choose a session with JSON captures and a positive worker count")
    args.output.mkdir(parents=True, exist_ok=False)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as executor:
        results = list(executor.map(lambda path: translate(path, args.output, glslang, cross, args.compact), captures))
    (args.output / "report.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
    translated = sum(entry["translated"] for entry in results)
    print(f"{translated}/{len(results)} programs translated to Metal source")
    if args.draw_only and translated:
        print("RT32_METAL_LIVE directory:", (args.output / captures[0].stem).resolve())
    return int(translated != len(results))


if __name__ == "__main__":
    raise SystemExit(main())
