"""Download the Poly Haven models that tests/clustermesh.earth uses.

Usage: python fetch.py

Poly Haven (https://polyhaven.com) publishes its models under CC0 and serves them without an
account. This script asks the Poly Haven API for the files of each model in MODELS and writes
the glTF with 2K textures to a folder named after the model, next to this script. It makes two
changes to each glTF so that the Prestige ClusterMeshLayer can use it:

- A file that holds several variants of a model sets them out in a row. The script removes the
  offset of each variant, so the variant stands on the point where the layer places it.
- A plant material uses a color texture without an alpha channel and keeps its cutout shape in
  a separate alpha map. The script writes the alpha map into a PNG copy of the color texture
  and sets the material to MASK, the only alpha mode that ClusterMesh draws.

A model whose glTF exists is skipped, so after a failure you can run the script again.
Requires Pillow.
"""
import io
import json
import os
import posixpath
import sys
import urllib.error
import urllib.request

from PIL import Image

API = "https://api.polyhaven.com"

# The Poly Haven API terms ask every client to send a user agent that names the software.
USER_AGENT = "osgEarth-clustermesh-fetch/1.0"

RESOLUTION = "2k"

# Poly Haven asset ids. Each model is written to <id>/<id>_2k.gltf.
MODELS = [
    "coast_rocks_05",
    "sand_rocks_small_01",
    "namaqualand_boulder_02",
    "rock_moss_set_01",
    "fern_02",
    "grass_medium_01",
]


def get(url):
    """Return the body of an HTTP GET request. Raises urllib.error.URLError on failure."""
    request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    with urllib.request.urlopen(request, timeout=120) as response:
        return response.read()


def get_file(entry):
    """Download a file that the API lists as {"url", "size"} and check its size."""
    data = get(entry["url"])
    if len(data) != entry["size"]:
        raise RuntimeError("%s: got %d bytes, expected %d" % (entry["url"], len(data), entry["size"]))
    return data


def save(path, data):
    """Write data to path through a temporary file, so that a stopped run leaves no partial file."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    temp = path + ".part"
    with open(temp, "wb") as f:
        f.write(data)
    os.replace(temp, path)


def inside(folder, relative):
    """Join a relative path from the API to folder. Rejects a path that would leave folder."""
    parts = relative.split("/")
    if relative.startswith("/") or ".." in parts or ":" in relative:
        raise RuntimeError("unexpected file path from the API: %s" % relative)
    return os.path.join(folder, *parts)


def center_variants(gltf):
    """Remove the offsets of the top-level nodes in a scene with more than one, so each variant sits at its origin."""
    for scene in gltf.get("scenes", []):
        if len(scene["nodes"]) > 1:
            for index in scene["nodes"]:
                gltf["nodes"][index].pop("translation", None)


def bake_alpha(gltf, folder, alpha_entry):
    """Copy the alpha map into the color texture of every material that uses alpha, and set those materials to MASK.

    The new texture is a PNG beside the color texture, with the same name. Raises RuntimeError if a material
    uses alpha and the API lists no alpha map.
    """
    materials = [m for m in gltf.get("materials", []) if m.get("alphaMode", "OPAQUE") != "OPAQUE"]
    if not materials:
        return
    if not alpha_entry:
        raise RuntimeError("a material uses alpha, but Poly Haven lists no alpha map")
    alpha = Image.open(io.BytesIO(get_file(alpha_entry))).convert("L")

    baked = set()
    for material in materials:
        texture = material["pbrMetallicRoughness"]["baseColorTexture"]["index"]
        source = gltf["textures"][texture]["source"]
        image = gltf["images"][source]
        if source not in baked:
            baked.add(source)
            color = Image.open(inside(folder, image["uri"])).convert("RGB")
            if alpha.size != color.size:
                alpha = alpha.resize(color.size, Image.LANCZOS)
            color.putalpha(alpha)
            out = io.BytesIO()
            color.save(out, "PNG")
            image["uri"] = posixpath.splitext(image["uri"])[0] + ".png"
            image.pop("mimeType", None)
            save(inside(folder, image["uri"]), out.getvalue())
        material["alphaMode"] = "MASK"
        material.setdefault("alphaCutoff", 0.5)


def fetch(model, folder):
    """Download one model into folder and adapt its glTF. Does nothing if the glTF exists."""
    target = os.path.join(folder, "%s_%s.gltf" % (model, RESOLUTION))
    if os.path.exists(target):
        print("%s: already downloaded" % model)
        return
    print("%s: downloading from Poly Haven (CC0)" % model)
    files = json.loads(get("%s/files/%s" % (API, model)))
    entry = files["gltf"][RESOLUTION]["gltf"]

    for relative, include in entry.get("include", {}).items():
        path = inside(folder, relative)
        if not (os.path.exists(path) and os.path.getsize(path) == include["size"]):
            save(path, get_file(include))

    gltf = json.loads(get_file(entry))
    center_variants(gltf)
    bake_alpha(gltf, folder, files.get("Alpha", {}).get(RESOLUTION, {}).get("png"))

    # The glTF is written last: its presence marks a finished model.
    save(target, json.dumps(gltf, indent=1).encode("utf-8"))


def main():
    """Fetch every model in MODELS next to this script. Returns the number of models that failed."""
    here = os.path.dirname(os.path.abspath(__file__))
    failed = 0
    for model in MODELS:
        try:
            fetch(model, os.path.join(here, model))
        except (OSError, RuntimeError, KeyError, ValueError, urllib.error.URLError) as error:
            print("%s: failed: %s" % (model, error))
            failed += 1
    return failed


if __name__ == "__main__":
    sys.exit(1 if main() else 0)
