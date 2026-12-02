"""Convert the WebXR Input Profiles Meta Quest Touch Plus models (left.glb / right.glb, MIT
licence, https://github.com/immersive-web/webxr-input-profiles) into the layout the game's
VR controller loader reads (tools/mmcda/xrmodel.h): per hand a folder holding

    <name>.obj         triangles in grip space (metres), with uv and normals
    <name>_color.png   the base colour texture
    <name>.json        "openxr_grip" at the origin (WebXR models are authored in grip space)

    python convert_webxr.py <folder with left.glb, right.glb> <output folder>

Node transforms are applied at rest (buttons and triggers up).
"""
import json, math, os, struct, sys

NAMES = {"left": "oculus_quest_plus_controller_left", "right": "oculus_quest_plus_controller_right"}


def mat_mul(a, b):
    return [[sum(a[i][k] * b[k][j] for k in range(4)) for j in range(4)] for i in range(4)]


def node_matrix(n):
    if "matrix" in n:
        m = n["matrix"]
        return [[m[c * 4 + r] for c in range(4)] for r in range(4)]
    x, y, z, w = n.get("rotation", [0, 0, 0, 1])
    sx, sy, sz = n.get("scale", [1, 1, 1])
    tx, ty, tz = n.get("translation", [0, 0, 0])
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)],
         [2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)],
         [2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)]]
    return [[r[0][0] * sx, r[0][1] * sy, r[0][2] * sz, tx],
            [r[1][0] * sx, r[1][1] * sy, r[1][2] * sz, ty],
            [r[2][0] * sx, r[2][1] * sy, r[2][2] * sz, tz],
            [0, 0, 0, 1]]


def convert(glb_path, out_dir, name):
    d = open(glb_path, "rb").read()
    assert d[:4] == b"glTF"
    jl = struct.unpack_from("<I", d, 12)[0]
    g = json.loads(d[20:20 + jl])
    b0 = 20 + jl + 8
    binlen = struct.unpack_from("<I", d, 20 + jl)[0]
    bin_ = d[b0:b0 + binlen]

    def view(i):
        bv = g["bufferViews"][i]
        o = bv.get("byteOffset", 0)
        return bin_[o:o + bv["byteLength"]], bv.get("byteStride")

    def accessor(i):
        a = g["accessors"][i]
        raw, stride = view(a["bufferView"])
        o0 = a.get("byteOffset", 0)
        comps = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4}[a["type"]]
        fmt, size = {5126: ("f", 4), 5125: ("I", 4), 5123: ("H", 2), 5121: ("B", 1)}[a["componentType"]]
        stride = stride or size * comps
        return [struct.unpack_from("<%d%s" % (comps, fmt), raw, o0 + k * stride) for k in range(a["count"])]

    verts, uvs, norms, faces = [], [], [], []

    def walk(ni, parent):
        n = g["nodes"][ni]
        m = mat_mul(parent, node_matrix(n))
        if "mesh" in n:
            for p in g["meshes"][n["mesh"]]["primitives"]:
                assert p.get("mode", 4) == 4
                pos = accessor(p["attributes"]["POSITION"])
                nor = accessor(p["attributes"]["NORMAL"])
                tex = accessor(p["attributes"]["TEXCOORD_0"])
                idx = [i[0] for i in accessor(p["indices"])] if "indices" in p else list(range(len(pos)))
                base = len(verts)
                for (x, y, z), (nx, ny, nz), (u, v) in zip(pos, nor, tex):
                    verts.append([m[r][0] * x + m[r][1] * y + m[r][2] * z + m[r][3] for r in range(3)])
                    nn = [m[r][0] * nx + m[r][1] * ny + m[r][2] * nz for r in range(3)]   # uniform scale here
                    l = math.sqrt(sum(c * c for c in nn)) or 1
                    norms.append([c / l for c in nn])
                    uvs.append((u, 1 - v))   # OBJ: v up
                for k in range(0, len(idx), 3):
                    faces.append((base + idx[k], base + idx[k + 1], base + idx[k + 2]))
        for c in n.get("children", []):
            walk(c, m)

    ident = [[1 if r == c else 0 for c in range(4)] for r in range(4)]
    for ni in g["scenes"][g.get("scene", 0)]["nodes"]:
        walk(ni, ident)

    os.makedirs(out_dir, exist_ok=True)
    with open(os.path.join(out_dir, name + ".obj"), "w", newline="\n") as f:
        f.write("# converted from the WebXR Input Profiles meta-quest-touch-plus model (MIT licence)\n")
        for v in verts: f.write("v %.6f %.6f %.6f\n" % tuple(v))
        for t in uvs: f.write("vt %.6f %.6f\n" % t)
        for n in norms: f.write("vn %.5f %.5f %.5f\n" % tuple(n))
        for a, b, c in faces: f.write("f %d/%d/%d %d/%d/%d %d/%d/%d\n" % (a + 1, a + 1, a + 1, b + 1, b + 1, b + 1, c + 1, c + 1, c + 1))
    img = g["images"][g["textures"][g["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]["index"]]["source"]]
    open(os.path.join(out_dir, name + "_color.png"), "wb").write(view(img["bufferView"])[0])
    json.dump({"components": {"openxr_grip": {"component_local": {"origin": [0, 0, 0], "rotate_xyz": [0, 0, 0]}}}},
              open(os.path.join(out_dir, name + ".json"), "w"), indent=1)
    print("%s: %d vertices, %d triangles" % (name, len(verts), len(faces)))


if __name__ == "__main__":
    src, dst = sys.argv[1], sys.argv[2]
    for side, name in NAMES.items():
        convert(os.path.join(src, side + ".glb"), os.path.join(dst, name), name)
