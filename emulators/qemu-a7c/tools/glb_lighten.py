"""Make a lighter copy of a single-mesh GLB (vertex clustering + smaller textures).

    python3 tools/glb_lighten.py in.glb assets/a7c_camera.glb [cell=0.010] [tex=2048] [uvgrid=64]

Needs numpy, scipy and Pillow. A 2.3 M-triangle Meshy model (83 MB) becomes
~0.22 M triangles (8 MB) with the defaults used for the panel.

Vertices are merged per (position cell, UV cell), so texture seams stay intact;
degenerate and duplicate triangles are dropped. Textures are re-encoded as JPEG.
"""
import io
import json
import struct
import sys

import numpy as np
from PIL import Image

src, dst = sys.argv[1], sys.argv[2]
cell = float(sys.argv[3]) if len(sys.argv) > 3 else 0.010
texsz = int(sys.argv[4]) if len(sys.argv) > 4 else 2048

b = open(src, "rb").read()
jl = struct.unpack("<I", b[12:16])[0]
j = json.loads(b[20:20 + jl])
off = 20 + jl + 8
CT = {5126: np.float32, 5125: np.uint32, 5123: np.uint16}
N = {"SCALAR": 1, "VEC2": 2, "VEC3": 3}


def acc(i):
    a = j["accessors"][i]
    bv = j["bufferViews"][a["bufferView"]]
    s = off + bv.get("byteOffset", 0) + a.get("byteOffset", 0)
    n = N[a["type"]]
    return np.frombuffer(b, CT[a["componentType"]], a["count"] * n, s).reshape(-1, n) if n > 1 else \
        np.frombuffer(b, CT[a["componentType"]], a["count"], s)


prim = j["meshes"][0]["primitives"][0]
P = acc(prim["attributes"]["POSITION"]).astype(np.float64)
NR = acc(prim["attributes"]["NORMAL"]).astype(np.float64)
UV = acc(prim["attributes"]["TEXCOORD_0"]).astype(np.float64)
I = acc(prim["indices"]).astype(np.int64).reshape(-1, 3)

# UV islands = connected components of the index graph (seam vertices are duplicated),
# so vertices of different islands are never merged and no triangle samples across a seam.
from scipy.sparse import coo_matrix
from scipy.sparse.csgraph import connected_components
e = np.r_[I[:, [0, 1]], I[:, [1, 2]]]
g = coo_matrix((np.ones(len(e)), (e[:, 0], e[:, 1])), shape=(len(P), len(P)))
_, island = connected_components(g, directed=False)
qp = np.floor(P / cell).astype(np.int64)
UVG = float(sys.argv[5]) if len(sys.argv) > 5 else 64.0
qu = np.floor(UV * UVG).astype(np.int64)                    # UV grid cells
key = np.c_[qp, qu, island]
_, inv, cnt = np.unique(key, axis=0, return_inverse=True, return_counts=True)
inv = inv.ravel()
m = cnt.size
def avg(a):
    out = np.zeros((m, a.shape[1]))
    np.add.at(out, inv, a)
    return out / cnt[:, None]
# Positions are averaged per position cell only, so seam vertices of neighbouring
# islands (same cell) land on the same point and no cracks open between islands.
_, pinv, pcnt = np.unique(qp, axis=0, return_inverse=True, return_counts=True)
pinv = pinv.ravel()
Pc = np.zeros((pcnt.size, 3)); np.add.at(Pc, pinv, P); Pc /= pcnt[:, None]
P2 = np.zeros((m, 3)); P2[inv] = Pc[pinv]
UV2, N2 = avg(UV), avg(NR)
N2 /= np.maximum(np.linalg.norm(N2, axis=1, keepdims=True), 1e-9)
T = inv[I]
ok = (T[:, 0] != T[:, 1]) & (T[:, 1] != T[:, 2]) & (T[:, 0] != T[:, 2])
T = T[ok]
idx = np.unique(np.sort(T, axis=1), axis=0, return_index=True)[1]
T = T[np.sort(idx)]
print(f"vertices {len(P)} -> {m}, triangles {len(I)} -> {len(T)}")

bins, views, accs = bytearray(), [], []


def add(data, target=None):
    while len(bins) % 4:
        bins.append(0)
    v = {"buffer": 0, "byteOffset": len(bins), "byteLength": len(data)}
    if target:
        v["target"] = target
    bins.extend(data)
    views.append(v)
    return len(views) - 1


def addacc(arr, ctype, typ, target, minmax=False):
    a = {"bufferView": add(arr.tobytes(), target), "componentType": ctype,
         "count": int(arr.shape[0]), "type": typ}
    if minmax:
        a["min"] = arr.min(0).tolist()
        a["max"] = arr.max(0).tolist()
    accs.append(a)
    return len(accs) - 1


ip = addacc(P2.astype(np.float32), 5126, "VEC3", 34962, True)
inr = addacc(N2.astype(np.float32), 5126, "VEC3", 34962)
iuv = addacc(UV2.astype(np.float32), 5126, "VEC2", 34962)
ii = addacc(T.astype(np.uint32).ravel(), 5125, "SCALAR", 34963)

images = []
for im in j["images"]:
    bv = j["bufferViews"][im["bufferView"]]
    s = off + bv.get("byteOffset", 0)
    pic = Image.open(io.BytesIO(b[s:s + bv["byteLength"]])).convert("RGB")
    if pic.width > texsz:
        pic = pic.resize((texsz, texsz), Image.LANCZOS)
    out = io.BytesIO()
    pic.save(out, "JPEG", quality=88)
    images.append({"mimeType": "image/jpeg", "bufferView": add(out.getvalue())})

nj = {"asset": {"version": "2.0", "generator": "a7c lighten.py"},
      "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
      "meshes": [{"primitives": [{"attributes": {"POSITION": ip, "NORMAL": inr, "TEXCOORD_0": iuv},
                                  "indices": ii, "mode": 4, "material": 0}]}],
      "materials": j["materials"], "textures": j["textures"], "samplers": j["samplers"],
      "images": images, "accessors": accs, "bufferViews": views,
      "buffers": [{"byteLength": len(bins)}]}
js = json.dumps(nj, separators=(",", ":")).encode()
js += b" " * (-len(js) % 4)
while len(bins) % 4:
    bins.append(0)
total = 12 + 8 + len(js) + 8 + len(bins)
with open(dst, "wb") as f:
    f.write(struct.pack("<4sII", b"glTF", 2, total))
    f.write(struct.pack("<I4s", len(js), b"JSON") + js)
    f.write(struct.pack("<I4s", len(bins), b"BIN\0") + bytes(bins))
print(f"wrote {dst}: {total / 1e6:.1f} MB")
