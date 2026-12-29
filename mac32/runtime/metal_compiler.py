"""Private line-oriented shader compiler for the mac32 Metal backend."""
from concurrent.futures import ThreadPoolExecutor
from functools import lru_cache
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

cache = Path.home() / "Library/Caches/Recomp-Framework/metal-v1"
paths = os.environ.get("PATH", "") + ":/opt/homebrew/bin:/usr/local/bin"
glslang = shutil.which("glslangValidator", path=paths) or shutil.which("glslang", path=paths)
cross = shutil.which("spirv-cross", path=paths)


def run(directory, *args):
    result = subprocess.run(args, cwd=directory, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=60, check=False)
    if result.returncode:
        raise RuntimeError(result.stdout.decode(errors="replace")[:3000])
    return result.stdout


def prepare(source):
    source = source.replace("\x00", "").lstrip("\ufeff")
    source = re.sub(r"(?m)^\s*#\s*version[^\n]*", "", source)
    source = re.sub(r"(?m)^\s*#\s*extension\s+GL_ARB_shading_language_420pack[^\n]*", "", source)
    source = re.sub(r"\bgl_VertexID\b", "gl_VertexIndex", source)
    source = re.sub(r"\bgl_InstanceID\b", "gl_InstanceIndex", source)
    return "#version 450 core\n" + source


def assign_slots(path, outputs):
    # SPIR-V binding decorations refer to variables. Use separate dense tables
    # for buffers and combined image/samplers. Preserve stage varyings.
    raw = path.read_bytes()
    words = list(struct.unpack(f"<{len(raw)//4}I", raw))
    storage, names, bindings, locations = {}, {}, {}, {}
    cursor = 5
    while cursor < len(words):
        count, op = divmod(words[cursor], 65536)
        if not count or cursor + count > len(words):
            raise ValueError("Malformed SPIR-V")
        key = words[cursor+1] if count > 1 else None
        if op == 5:
            names[key] = raw[4*(cursor+2):4*(cursor+count)].split(b"\0")[0].decode()
        if op == 59:
            storage[words[cursor+2]] = words[cursor+3]
        if op == 71 and count == 4:
            if words[cursor+2] == 33:
                bindings[key] = cursor+3
            if words[cursor+2] == 30:
                locations[key] = cursor+3
        cursor += count
    slots = {0: 0, 2: 0}
    for key, index in bindings.items():
        kind = storage.get(key)
        if kind not in slots or slots[kind] >= (15 if kind == 2 else 16):
            raise ValueError("Unsupported Metal resource layout")
        words[index] = slots[kind]
        slots[kind] += 1
    for key, index in locations.items():
        if storage.get(key) == 3 and names.get(key) in outputs:
            words[index] = outputs[names[key]]
    path.write_bytes(struct.pack(f"<{len(words)}I", *words))


# Stage reuse is valid only after the pair has been linked and decorated.
# Varying locations and fragment output assignments are part of the bytes.
workers = ThreadPoolExecutor(max_workers=2) if sys.argv[1:] == ["parallel"] else None


def compile_stage(stage, binary, tool):
    cross_path, _ = tool
    with tempfile.TemporaryDirectory(dir=cache) as folder:
        root = Path(folder)
        path = root / (stage + ".spv")
        path.write_bytes(binary)
        info = json.loads(run(root, cross_path, path, "--reflect"))
        if any(info.get(k) for k in ("ssbos", "images", "separate_images", "separate_samplers")):
            raise ValueError("Unsupported shader resources")
        if any(item.get("array") for item in info.get("textures", []) + info.get("ubos", [])):
            raise ValueError("Descriptor arrays need consecutive Metal binding slots")
        opts = ["--fixup-clipspace", "--flip-vert-y"] if stage == "vert" else []
        info["msl"] = run(root, cross_path, path, "--msl", "--msl-version", "20100",
                          "--msl-decoration-binding", *opts, "--rename-entry-point",
                          "main", "scene_" + stage, stage).decode()
        return info


cached_stage = lru_cache(maxsize=256)(compile_stage)


def translate(request):
    if not glslang or not cross:
        raise RuntimeError("Missing shader tools. Install glslang and spirv-cross.")
    compiler = [(p, os.stat(p).st_mtime_ns) for p in (glslang, cross)]
    key = hashlib.sha256(json.dumps([request, compiler], sort_keys=True).encode()).hexdigest()
    cache.mkdir(parents=True, exist_ok=True)
    file = cache / (key + ".json")
    if file.exists():
        try:
            cached = json.loads(file.read_bytes())
            if all(isinstance(cached.get(stage, {}).get("msl"), str) for stage in ("vert", "frag")):
                cached["cache_hit"] = True
                return cached
        except (ValueError, AttributeError, OSError):
            pass
    with tempfile.TemporaryDirectory(dir=cache) as folder:
        root = Path(folder)
        for stage in ("vert", "frag"):
            (root / ("scene." + stage)).write_text(prepare(request[stage]))
        run(root, glslang, "-V", "-R", "-l", "--auto-map-bindings", "--auto-map-locations",
            "--set-default-uniform-block", "RT32Plain", "0", "0", "scene.vert", "scene.frag")
        stages = {}
        for stage in ("vert", "frag"):
            path = root / (stage + ".spv")
            assign_slots(path, request["outputs"] if stage == "frag" else {})
            stages[stage] = path.read_bytes()
        if workers:
            jobs = {stage: workers.submit(cached_stage, stage, binary, compiler[1])
                    for stage, binary in stages.items()}
            result = {stage: job.result() for stage, job in jobs.items()}
        else:
            result = {stage: compile_stage(stage, binary, compiler[1])
                      for stage, binary in stages.items()}
        tmp = root / "linked.json"
        tmp.write_text(json.dumps(result))
        tmp.replace(file)
        return result


for line in sys.stdin.buffer:
    try:
        answer = translate(json.loads(line))
    except Exception as error:
        answer = {"error": str(error)}
    print(json.dumps(answer, separators=(",", ":")), flush=True)
