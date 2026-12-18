#!/usr/bin/env python3
"""Generate custom mid-poly meshes for WRLD Sentinel.

Outputs rootfs/WRLD/Arcade/sentinel-meshes.bin, loaded by the native game.
The file is a compact little-endian mesh set:
  "W3DM", u32 version=1, u32 mesh_count
  per mesh: name[20], u32 nv, u32 nt, u32 mat_count[9],
            nv vertices (8 floats + u32 colour), nt*3 u32 indices
Triangles are grouped by material so the renderer can batch draw calls.

Materials 0-5 index Sentinel's 3x2 photographic material atlas, 6 is the
runtime-tinted emissive channel, 7 is untextured lit trim, 8 is baked emissive
accents (cyan strip lights, indicators).
"""
import math
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'rootfs' / 'WRLD' / 'Arcade' / 'sentinel-meshes.bin'

NM = 9
TEX = 0xFFFFFFFF
ORANGE = 0xFFF09B51
STEEL = 0xFF586971
DARK = 0xFF1B242A
RUBBER = 0xFF101619
BRIGHT_STEEL = 0xFF8FA0A7
COPPER = 0xFFB8793F
CYAN = 0xFF62EEFA
AMBER = 0xFFFFB45C


def col(hexstr):
    return 0xFF000000 | int(hexstr, 16)


def vadd(a, b):
    return (a[0] + b[0], a[1] + b[1], a[2] + b[2])


def vsub(a, b):
    return (a[0] - b[0], a[1] - b[1], a[2] - b[2])


def vmul(a, s):
    return (a[0] * s, a[1] * s, a[2] * s)


def vdot(a, b):
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]


def vcross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0])


def vnorm(a):
    l = math.sqrt(vdot(a, a))
    return (a[0] / l, a[1] / l, a[2] / l) if l > 1e-9 else (0.0, 1.0, 0.0)


def mid():
    return [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]


def mmul(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def mtrans(x, y, z):
    m = mid()
    m[0][3], m[1][3], m[2][3] = x, y, z
    return m


def mscale(x, y, z):
    m = mid()
    m[0][0], m[1][1], m[2][2] = x, y, z
    return m


def mrot_x(a):
    c, s = math.cos(a), math.sin(a)
    m = mid()
    m[1][1], m[1][2], m[2][1], m[2][2] = c, -s, s, c
    return m


def mrot_y(a):
    c, s = math.cos(a), math.sin(a)
    m = mid()
    m[0][0], m[0][2], m[2][0], m[2][2] = c, s, -s, c
    return m


def mrot_z(a):
    c, s = math.cos(a), math.sin(a)
    m = mid()
    m[0][0], m[0][1], m[1][0], m[1][1] = c, -s, s, c
    return m


def xf_pt(m, p):
    return (m[0][0] * p[0] + m[0][1] * p[1] + m[0][2] * p[2] + m[0][3],
            m[1][0] * p[0] + m[1][1] * p[1] + m[1][2] * p[2] + m[1][3],
            m[2][0] * p[0] + m[2][1] * p[1] + m[2][2] * p[2] + m[2][3])


def xf_dir(m, n):
    return vnorm((m[0][0] * n[0] + m[0][1] * n[1] + m[0][2] * n[2],
                  m[1][0] * n[0] + m[1][1] * n[1] + m[1][2] * n[2],
                  m[2][0] * n[0] + m[2][1] * n[1] + m[2][2] * n[2]))


class Mesh:
    def __init__(self, name):
        self.name = name
        self.v = []       # (x,y,z, nx,ny,nz, u,v, color)
        self.t = []       # (a,b,c,mat)

    def vert(self, p, n, uv, color):
        i = len(self.v)
        self.v.append((p[0], p[1], p[2], n[0], n[1], n[2], uv[0], uv[1], color))
        return i

    def tri_idx(self, a, b, c, mat):
        self.t.append((a, b, c, mat))

    def add_tri(self, pts, color, mat, normals=None, uvs=None, xf=None):
        if xf is not None:
            pts = [xf_pt(xf, p) for p in pts]
            if normals is not None:
                normals = [xf_dir(xf, n) for n in normals]
        if normals is None:
            n = vnorm(vcross(vsub(pts[1], pts[0]), vsub(pts[2], pts[0])))
            normals = [n, n, n]
        if uvs is None:
            uvs = [(0, 1), (1, 1), (0.5, 0)]
        ids = [self.vert(pts[k], normals[k], uvs[k], color) for k in range(3)]
        self.tri_idx(ids[0], ids[1], ids[2], mat)

    def add_quad(self, pts, color, mat, normals=None, uvs=None, xf=None, flip=False):
        if xf is not None:
            pts = [xf_pt(xf, p) for p in pts]
            if normals is not None:
                normals = [xf_dir(xf, n) for n in normals]
        if normals is None:
            n = vnorm(vcross(vsub(pts[1], pts[0]), vsub(pts[2], pts[0])))
            if flip:
                n = vmul(n, -1)
            normals = [n, n, n, n]
        if uvs is None:
            uvs = [(0, 1), (1, 1), (1, 0), (0, 0)]
        ids = [self.vert(pts[k], normals[k], uvs[k], color) for k in range(4)]
        self.tri_idx(ids[0], ids[1], ids[2], mat)
        self.tri_idx(ids[0], ids[2], ids[3], mat)


def bevel_box(mesh, center, size, bevel, color, mat, xf=None):
    cx, cy, cz = center
    hx, hy, hz = size[0] * 0.5, size[1] * 0.5, size[2] * 0.5
    b = max(0.0, min(bevel, hx * 0.45, hy * 0.45, hz * 0.45))
    h = (hx, hy, hz)
    c = (cx, cy, cz)
    if b <= 1e-6:
        b = 0.0
    # local helper to map local box coords into center + xf
    def P(x, y, z):
        p = (cx + x, cy + y, cz + z)
        return xf_pt(xf, p) if xf is not None else p
    def N(nx, ny, nz):
        n = (nx, ny, nz)
        return xf_dir(xf, n) if xf is not None else n
    def quad(points, normal):
        pts = [P(*p) for p in points]
        n = N(*normal)
        mesh.add_quad(pts, color, mat, normals=[n] * 4)
    axes = ((0, 1, 2), (1, 0, 2), (2, 0, 1))
    # six main faces
    for a, b1, b2 in axes:
        for s in (-1, 1):
            r = [0.0, 0.0, 0.0]
            r[a] = s * h[a]
            u1 = h[b1] - b
            u2 = h[b2] - b
            corners = []
            for s1, s2 in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
                q = [0.0, 0.0, 0.0]
                q[a] = r[a]; q[b1] = s1 * u1; q[b2] = s2 * u2
                corners.append(q)
            n = [0.0, 0.0, 0.0]; n[a] = s
            quad(corners, n)
            if b > 0:
                # twelve edge chamfers
                pass
    if b > 0:
        # 12 edge bevels
        for a in range(3):
            for e in range(a + 1, 3):
                c_ax = 3 - a - e
                for sa in (-1, 1):
                    for se in (-1, 1):
                        q = []
                        for sc in (-1, 1):
                            # edge point on face a
                            p = [0.0, 0.0, 0.0]
                            p[a] = sa * h[a]
                            p[e] = se * (h[e] - b)
                            p[c_ax] = sc * (h[c_ax] - b)
                            q.append(p)
                        for sc in (-1, 1):
                            # edge point on face e
                            p = [0.0, 0.0, 0.0]
                            p[a] = sa * (h[a] - b)
                            p[e] = se * h[e]
                            p[c_ax] = sc * (h[c_ax] - b)
                            q.append(p)
                        # order: a-face(-c), e-face(-c), e-face(+c), a-face(+c)
                        pts = [q[0], q[2], q[3], q[1]]
                        n = [0.0, 0.0, 0.0]
                        n[a] = sa; n[e] = se
                        n = vnorm(n)
                        pts = [P(*p) for p in pts]
                        mesh.add_quad(pts, color, mat, normals=[N(*n)] * 4)
        # 8 corner triangles
        for sx in (-1, 1):
            for sy in (-1, 1):
                for sz in (-1, 1):
                    s = (sx, sy, sz)
                    pts = []
                    for a in range(3):
                        p = [0.0, 0.0, 0.0]
                        for k in range(3):
                            p[k] = s[k] * (h[k] - (b if k != a else 0.0))
                        pts.append(P(*p))
                    n = N(*vnorm(s))
                    mesh.add_tri(pts, color, mat, normals=[n] * 3)


def plain_box(mesh, center, size, color, mat, xf=None):
    cx, cy, cz = center
    hx, hy, hz = size[0] * 0.5, size[1] * 0.5, size[2] * 0.5
    faces = [
        ([(cx - hx, cy - hy, cz + hz), (cx + hx, cy - hy, cz + hz), (cx + hx, cy + hy, cz + hz), (cx - hx, cy + hy, cz + hz)], (0, 0, 1)),
        ([(cx + hx, cy - hy, cz - hz), (cx - hx, cy - hy, cz - hz), (cx - hx, cy + hy, cz - hz), (cx + hx, cy + hy, cz - hz)], (0, 0, -1)),
        ([(cx + hx, cy - hy, cz + hz), (cx + hx, cy - hy, cz - hz), (cx + hx, cy + hy, cz - hz), (cx + hx, cy + hy, cz + hz)], (1, 0, 0)),
        ([(cx - hx, cy - hy, cz - hz), (cx - hx, cy - hy, cz + hz), (cx - hx, cy + hy, cz + hz), (cx - hx, cy + hy, cz - hz)], (-1, 0, 0)),
        ([(cx - hx, cy - hy, cz - hz), (cx + hx, cy - hy, cz - hz), (cx + hx, cy - hy, cz + hz), (cx - hx, cy - hy, cz + hz)], (0, -1, 0)),
        ([(cx - hx, cy + hy, cz + hz), (cx + hx, cy + hy, cz + hz), (cx + hx, cy + hy, cz - hz), (cx - hx, cy + hy, cz - hz)], (0, 1, 0)),
    ]
    for pts, n in faces:
        if xf is not None:
            pts = [xf_pt(xf, p) for p in pts]
            n = xf_dir(xf, n)
        mesh.add_quad(pts, color, mat, normals=[n] * 4)


def cylinder(mesh, p0, p1, r0, r1, sides, color, mat, xf=None, caps=True, cap_color=None):
    if xf is not None:
        p0 = xf_pt(xf, p0); p1 = xf_pt(xf, p1)
    w = vnorm(vsub(p1, p0))
    ref = (0, 0, 1) if abs(w[2]) < 0.85 else (1, 0, 0)
    u = vnorm(vcross(w, ref))
    v = vcross(w, u)
    L = math.sqrt(vdot(vsub(p1, p0), vsub(p1, p0)))
    ring = []
    for i in range(sides):
        a = i * 2 * math.pi / sides
        rad = vadd(vmul(u, math.cos(a)), vmul(v, math.sin(a)))
        n = vnorm(vadd(rad, vmul(w, (r0 - r1) / max(L, 1e-5))))
        ring.append((rad, n, (i / sides, 0.5)))
    for i in range(sides):
        j = (i + 1) % sides
        ra, na, _ = ring[i]
        rb, nb, _ = ring[j]
        pa0 = vadd(p0, vmul(ra, r0)); pb0 = vadd(p0, vmul(rb, r0))
        pb1 = vadd(p1, vmul(rb, r1)); pa1 = vadd(p1, vmul(ra, r1))
        pts = [pa0, pb0, pb1, pa1]
        if xf is not None:
            pts = [p for p in pts]
            # p0 already transformed, w/u/v in world/local of xf; normal is already in local
        nrm = [na, nb, nb, na]
        uv = [(i / sides, 0), ((i + 1) / sides, 0), ((i + 1) / sides, 1), (i / sides, 1)]
        mesh.add_quad(pts, color, mat, normals=nrm, uvs=uv)
    if caps:
        cc = cap_color if cap_color is not None else color
        for pc, nsign, rr in ((p0, -1, r0), (p1, 1, r1)):
            if rr <= 1e-5:
                continue
            n = vmul(w, nsign)
            midp = pc
            for i in range(sides):
                a0 = i * 2 * math.pi / sides
                a1 = (i + 1) * 2 * math.pi / sides
                r_a = vadd(vmul(u, math.cos(a0)), vmul(v, math.sin(a0)))
                r_b = vadd(vmul(u, math.cos(a1)), vmul(v, math.sin(a1)))
                pa = vadd(pc, vmul(r_a, rr)); pb = vadd(pc, vmul(r_b, rr))
                mesh.add_tri([midp, pa, pb], cc, mat, normals=[n, n, n],
                             uvs=[(0.5, 0.5), (0.5 + 0.5 * math.cos(a0), 0.5 + 0.5 * math.sin(a0)),
                                  (0.5 + 0.5 * math.cos(a1), 0.5 + 0.5 * math.sin(a1))])


def ellipsoid(mesh, center, radii, segs, rings, color, mat):
    cx, cy, cz = center
    rx, ry, rz = radii
    grid = []
    for lat_i in range(rings + 1):
        lat = math.pi * (lat_i / rings - 0.5)
        row = []
        for lon_i in range(segs + 1):
            lon = 2 * math.pi * lon_i / segs
            px = math.cos(lat) * math.cos(lon)
            py = math.sin(lat)
            pz = math.cos(lat) * math.sin(lon)
            p = (cx + px * rx, cy + py * ry, cz + pz * rz)
            n = vnorm((px / rx, py / ry, pz / rz))
            row.append((p, n, (lon_i / segs, 1.0 - lat_i / rings)))
        grid.append(row)
    for j in range(rings):
        for i in range(segs):
            a = grid[j][i]; b = grid[j][i + 1]; c = grid[j + 1][i + 1]; d = grid[j + 1][i]
            pts = [a[0], b[0], c[0], d[0]]
            nrm = [a[1], b[1], c[1], d[1]]
            uv = [a[2], b[2], c[2], d[2]]
            if j == 0:
                mesh.add_tri([a[0], c[0], d[0]], color, mat, normals=[a[1], c[1], d[1]], uvs=[a[2], c[2], d[2]])
            elif j == rings - 1:
                mesh.add_tri([a[0], b[0], d[0]], color, mat, normals=[a[1], b[1], d[1]], uvs=[a[2], b[2], d[2]])
            else:
                mesh.add_quad(pts, color, mat, normals=nrm, uvs=uv)


def ring(mesh, center, axis, R, r, major, minor, color, mat):
    c = center
    w = vnorm(axis)
    ref = (0, 0, 1) if abs(w[2]) < 0.85 else (0, 1, 0)
    u = vnorm(vcross(w, ref))
    v = vcross(w, u)
    grid = []
    for i in range(major + 1):
        a = 2 * math.pi * i / major
        rad = vadd(vmul(u, math.cos(a)), vmul(v, math.sin(a)))
        row = []
        for j in range(minor + 1):
            b = 2 * math.pi * j / minor
            radial = vadd(vmul(rad, math.cos(b)), vmul(w, math.sin(b)))
            p = vadd(c, vadd(vmul(rad, R), vmul(radial, r)))
            row.append((p, vnorm(radial), (i / major, j / minor)))
        grid.append(row)
    for i in range(major):
        for j in range(minor):
            a = grid[i][j]; b = grid[i + 1][j]; c2 = grid[i + 1][j + 1]; d = grid[i][j + 1]
            mesh.add_quad([a[0], b[0], c2[0], d[0]], color, mat,
                          normals=[a[1], b[1], c2[1], d[1]], uvs=[a[2], b[2], c2[2], d[2]])


# ---------------- drone meshes ----------------
def build_drone(name, warden=False):
    m = Mesh(name)
    hull_tex = 2 if warden else 1
    armor_tex = 1 if warden else 5
    trim_tex = 2
    # main fuselage and dorsal armour
    bevel_box(m, (0, 0, 0), (0.88, 0.42, 0.68), 0.09, TEX, hull_tex)
    bevel_box(m, (0, 0.225, -0.03), (0.54, 0.07, 0.46), 0.025, TEX, armor_tex)
    bevel_box(m, (0, -0.185, 0.02), (0.60, 0.18, 0.52), 0.055, TEX, trim_tex)
    bevel_box(m, (0, -0.215, 0.255), (0.34, 0.15, 0.22), 0.04, col('2c383f'), 7)
    # front sensor gimbal
    bevel_box(m, (0, -0.035, 0.365), (0.42, 0.36, 0.20), 0.055, TEX, trim_tex)
    bevel_box(m, (0, -0.035, 0.47), (0.32, 0.29, 0.035), 0.015, DARK, 7)
    ring(m, (0, -0.035, 0.49), (0, 0, 1), 0.132, 0.028, 14, 5, TEX, trim_tex)
    cylinder(m, (0, -0.035, 0.48), (0, -0.035, 0.535), 0.108, 0.112, 16, TEX, trim_tex)
    cylinder(m, (0, -0.035, 0.533), (0, -0.035, 0.552), 0.078, 0.072, 16, 0xFFFFFFFF, 6)
    ring(m, (0, -0.035, 0.545), (0, 0, 1), 0.083, 0.012, 14, 4, BRIGHT_STEEL, 7)
    # cheek armour plates
    for side in (-1, 1):
        bevel_box(m, (side * 0.335, -0.025, 0.15), (0.055, 0.27, 0.38), 0.02, TEX, armor_tex)
        bevel_box(m, (side * 0.40, 0.02, -0.06), (0.24, 0.14, 0.30), 0.035, TEX, trim_tex)
        # side nacelle
        sx = side * 0.635
        bevel_box(m, (sx, 0.01, 0.01), (0.29, 0.36, 0.62), 0.07, TEX, armor_tex if not warden else trim_tex)
        bevel_box(m, (sx, 0.197, 0.0), (0.21, 0.055, 0.43), 0.02, TEX, armor_tex)
        bevel_box(m, (sx, -0.195, 0.0), (0.20, 0.07, 0.45), 0.025, col('202b30'), 7)
        cylinder(m, (sx, 0.01, 0.30), (sx, 0.01, 0.355), 0.132, 0.115, 14, TEX, trim_tex)
        cylinder(m, (sx, 0.01, 0.353), (sx, 0.01, 0.365), 0.088, 0.082, 14, col('1a2328'), 7)
        cylinder(m, (sx, 0.01, 0.352), (sx, 0.01, 0.376), 0.034, 0.028, 10, TEX, trim_tex)
        # emissive intake strip / running light
        bevel_box(m, (sx, 0.05, 0.31), (0.12, 0.026, 0.022), 0.004, CYAN, 8)
        bevel_box(m, (side * 0.72, 0.01, -0.05), (0.012, 0.18, 0.027), 0.003, CYAN, 8)
        # downward thruster pods
        cylinder(m, (sx, -0.18, -0.02), (sx, -0.25, -0.02), 0.075, 0.058, 12, TEX, trim_tex)
        cylinder(m, (sx, -0.252, -0.02), (sx, -0.262, -0.02), 0.048, 0.044, 12, ORANGE, 6)
        # rear exhaust nacelle
        cylinder(m, (sx, 0.0, -0.30), (sx, 0.0, -0.40), 0.095, 0.078, 12, TEX, trim_tex)
        cylinder(m, (sx, 0.0, -0.402), (sx, 0.0, -0.408), 0.055, 0.052, 12, ORANGE, 6)
        # rotor hub
        cylinder(m, (sx, 0.21, 0.02), (sx, 0.27, 0.02), 0.060, 0.050, 10, TEX, trim_tex)
        cylinder(m, (sx, 0.27, 0.02), (sx, 0.292, 0.02), 0.030, 0.025, 8, BRIGHT_STEEL, 7)
        # strut brace
        bevel_box(m, (side * 0.455, -0.11, 0.03), (0.16, 0.07, 0.18), 0.02, TEX, trim_tex)
    # dorsal antenna / sensor mast
    cylinder(m, (0, 0.25, -0.16), (0, 0.42, -0.23), 0.021, 0.010, 7, TEX, trim_tex)
    cylinder(m, (0, 0.42, -0.23), (0, 0.435, -0.24), 0.022, 0.016, 8, CYAN, 8)
    bevel_box(m, (0, 0.275, 0.06), (0.10, 0.075, 0.13), 0.02, TEX, trim_tex)
    # tail fin and ventral camera
    bevel_box(m, (0, 0.14, -0.34), (0.09, 0.22, 0.08), 0.02, TEX, trim_tex)
    cylinder(m, (0, -0.25, 0.12), (0, -0.31, 0.12), 0.055, 0.04, 10, TEX, trim_tex)
    cylinder(m, (0, -0.31, 0.12), (0, -0.32, 0.12), 0.034, 0.032, 10, CYAN, 8)
    if warden:
        # heavy shoulder cannon pods and extra armour
        for side in (-1, 1):
            px = side * 0.27
            bevel_box(m, (px, 0.29, 0.04), (0.23, 0.17, 0.38), 0.045, TEX, trim_tex)
            bevel_box(m, (px, 0.36, 0.0), (0.16, 0.045, 0.25), 0.018, TEX, armor_tex)
            cylinder(m, (px, 0.29, 0.20), (px, 0.29, 0.50), 0.042, 0.036, 10, TEX, trim_tex)
            cylinder(m, (px, 0.29, 0.50), (px, 0.29, 0.525), 0.050, 0.044, 10, BRIGHT_STEEL, 7)
            cylinder(m, (px, 0.29, 0.525), (px, 0.29, 0.533), 0.030, 0.027, 10, ORANGE, 6)
            # extra outer armour slab
            bevel_box(m, (side * 0.795, 0.02, 0.0), (0.035, 0.24, 0.48), 0.015, TEX, armor_tex)
            # lower skid
            bevel_box(m, (side * 0.42, -0.245, 0.16), (0.24, 0.055, 0.30), 0.018, DARK, 7)
            bevel_box(m, (side * 0.39, 0.08, -0.25), (0.16, 0.16, 0.20), 0.03, TEX, armor_tex)
    return m


def build_rotor():
    m = Mesh('drone_rotor')
    # four crisp rotor blades around a central hub (kept low-poly: it spins fast)
    for k in range(4):
        a = k * math.pi / 2
        xf = mmul(mtrans(0, 0, 0), mrot_y(a))
        plain_box(m, (0.22, 0.0, 0.0), (0.36, 0.022, 0.072), col('566971'), 7, xf=xf)
        plain_box(m, (0.47, 0.0, 0.0), (0.24, 0.017, 0.054), col('1e292f'), 7, xf=xf)
        plain_box(m, (0.60, 0.0, 0.0), (0.06, 0.014, 0.034), col('e59a52'), 7, xf=xf)
    cylinder(m, (0, -0.035, 0), (0, 0.035, 0), 0.070, 0.060, 10, TEX, 2)
    cylinder(m, (0, 0.035, 0), (0, 0.050, 0), 0.036, 0.030, 8, BRIGHT_STEEL, 7)
    return m


# ---------------- viewmodel weapons ----------------
def build_sidearm():
    m = Mesh('wpn_sidearm')
    # slide / frame / grip / trigger guard / barrel / orange baseplate
    bevel_box(m, (0, 0.045, -0.13), (0.108, 0.135, 0.40), 0.022, TEX, 2)
    bevel_box(m, (0, 0.115, -0.12), (0.086, 0.034, 0.37), 0.014, col('8f9ea4'), 7)
    bevel_box(m, (0, -0.025, -0.09), (0.098, 0.06, 0.29), 0.016, col('28343a'), 7)
    bevel_box(m, (0, -0.085, 0.035), (0.096, 0.20, 0.105), 0.018, TEX, 4)
    bevel_box(m, (0, -0.195, 0.045), (0.105, 0.06, 0.125), 0.014, TEX, 1)
    # grip stipple panels
    bevel_box(m, (0, -0.075, 0.088), (0.075, 0.14, 0.018), 0.008, col('1a2226'), 7)
    # trigger guard
    plain_box(m, (0, -0.045, -0.05), (0.075, 0.016, 0.018), col('263238'), 7)
    plain_box(m, (0.032, -0.045, 0.03), (0.016, 0.07, 0.018), col('263238'), 7)
    plain_box(m, (-0.032, -0.045, 0.03), (0.016, 0.07, 0.018), col('263238'), 7)
    # barrel and compensator
    cylinder(m, (0, 0.055, -0.31), (0, 0.055, -0.445), 0.034, 0.032, 12, TEX, 2)
    cylinder(m, (0, 0.055, -0.445), (0, 0.055, -0.485), 0.042, 0.040, 12, col('39474e'), 7)
    cylinder(m, (0, 0.055, -0.445), (0, 0.055, -0.492), 0.021, 0.021, 10, DARK, 7)
    # sights: front blade and rear notch with cyan dot
    bevel_box(m, (0, 0.142, -0.30), (0.018, 0.036, 0.035), 0.006, col('1d272c'), 7)
    bevel_box(m, (0, 0.145, -0.30), (0.011, 0.014, 0.012), 0.003, CYAN, 8)
    bevel_box(m, (-0.036, 0.146, 0.03), (0.028, 0.036, 0.028), 0.006, col('1d272c'), 7)
    bevel_box(m, (0.036, 0.146, 0.03), (0.028, 0.036, 0.028), 0.006, col('1d272c'), 7)
    # slide serrations and ejection port
    for i in range(4):
        bevel_box(m, (0.055, 0.065, 0.015 + i * 0.022), (0.012, 0.075, 0.008), 0.002, DARK, 7)
    bevel_box(m, (0.059, 0.095, -0.07), (0.012, 0.032, 0.075), 0.005, col('0d1316'), 7)
    bevel_box(m, (0, -0.018, -0.22), (0.09, 0.025, 0.11), 0.008, col('202b31'), 7)
    return m


def build_carbine():
    m = Mesh('wpn_carbine')
    # receiver / handguard / suppressor / stock / mag / optic
    bevel_box(m, (0, 0.02, -0.10), (0.135, 0.175, 0.62), 0.03, TEX, 2)
    bevel_box(m, (0, 0.135, -0.22), (0.11, 0.045, 0.36), 0.014, TEX, 1)
    bevel_box(m, (0, 0.02, -0.47), (0.105, 0.13, 0.48), 0.026, col('27343a'), 7)
    for i in range(5):
        bevel_box(m, (0.058, 0.02, -0.31 - i * 0.075), (0.016, 0.06, 0.035), 0.006, DARK, 7)
        bevel_box(m, (-0.058, 0.02, -0.31 - i * 0.075), (0.016, 0.06, 0.035), 0.006, DARK, 7)
    cylinder(m, (0, 0.065, -0.69), (0, 0.065, -0.83), 0.036, 0.034, 12, TEX, 2)
    cylinder(m, (0, 0.065, -0.83), (0, 0.065, -0.875), 0.052, 0.046, 12, col('415058'), 7)
    cylinder(m, (0, 0.065, -0.875), (0, 0.065, -0.885), 0.030, 0.030, 10, DARK, 7)
    # stock
    bevel_box(m, (0, -0.02, 0.30), (0.10, 0.13, 0.28), 0.024, col('29363c'), 7)
    bevel_box(m, (0, -0.015, 0.45), (0.12, 0.22, 0.07), 0.022, col('1b252b'), 7)
    bevel_box(m, (0, 0.09, 0.30), (0.07, 0.045, 0.26), 0.012, TEX, 2)
    # pistol grip and trigger guard
    bevel_box(m, (0, -0.145, 0.07), (0.095, 0.20, 0.10), 0.02, TEX, 4)
    bevel_box(m, (0, -0.235, 0.085), (0.10, 0.055, 0.12), 0.012, TEX, 1)
    plain_box(m, (0, -0.07, -0.04), (0.075, 0.017, 0.02), col('222e33'), 7)
    plain_box(m, (0.033, -0.07, 0.03), (0.016, 0.075, 0.02), col('222e33'), 7)
    # magazine
    bevel_box(m, (0, -0.18, -0.15), (0.085, 0.30, 0.145), 0.02, TEX, 4)
    bevel_box(m, (0, -0.335, -0.15), (0.10, 0.045, 0.17), 0.012, TEX, 1)
    for i in range(3):
        bevel_box(m, (0, -0.08 - i * 0.075, -0.225), (0.06, 0.022, 0.008), 0.003, DARK, 7)
    # optic housing and lens
    bevel_box(m, (0, 0.205, -0.16), (0.12, 0.095, 0.28), 0.024, col('263238'), 7)
    bevel_box(m, (0, 0.205, -0.305), (0.095, 0.075, 0.035), 0.01, col('12191c'), 7)
    bevel_box(m, (0, 0.205, -0.326), (0.072, 0.055, 0.015), 0.006, CYAN, 8)
    bevel_box(m, (0, 0.205, -0.02), (0.08, 0.06, 0.04), 0.012, col('152024'), 7)
    bevel_box(m, (0.0, 0.26, -0.17), (0.04, 0.022, 0.12), 0.006, TEX, 2)
    # charging handle and sling loop
    bevel_box(m, (0.08, 0.075, -0.03), (0.07, 0.028, 0.04), 0.006, col('8d9ba1'), 7)
    bevel_box(m, (-0.07, 0.03, -0.60), (0.035, 0.05, 0.07), 0.008, col('3b4a52'), 7)
    bevel_box(m, (0, 0.145, -0.40), (0.06, 0.018, 0.10), 0.004, col('e59a52'), 7)
    return m


def build_breacher():
    m = Mesh('wpn_breacher')
    # twin barrels, receiver, pump, stock, sight rail, shell carrier
    bevel_box(m, (0, 0.025, -0.06), (0.19, 0.15, 0.36), 0.035, TEX, 1)
    bevel_box(m, (0, 0.02, 0.20), (0.13, 0.11, 0.24), 0.026, col('2a353b'), 7)
    bevel_box(m, (0, 0.0, 0.36), (0.15, 0.24, 0.075), 0.024, col('1b2429'), 7)
    for side in (-1, 1):
        cylinder(m, (side * 0.047, 0.065, -0.22), (side * 0.047, 0.065, -0.76), 0.041, 0.038, 12, TEX, 2)
        cylinder(m, (side * 0.047, 0.065, -0.76), (side * 0.047, 0.065, -0.795), 0.052, 0.048, 12, col('5b6a71'), 7)
        cylinder(m, (side * 0.047, 0.065, -0.795), (side * 0.047, 0.065, -0.803), 0.032, 0.032, 10, DARK, 7)
    # pump fore-end
    bevel_box(m, (0, -0.015, -0.385), (0.18, 0.12, 0.24), 0.028, TEX, 4)
    for i in range(4):
        bevel_box(m, (0, -0.015, -0.47 + i * 0.055), (0.188, 0.132, 0.018), 0.004, DARK, 7)
    # top rail / saddle with ghost ring and orange bead
    bevel_box(m, (0, 0.11, -0.16), (0.105, 0.03, 0.40), 0.01, col('202b30'), 7)
    bevel_box(m, (0, 0.137, 0.02), (0.085, 0.045, 0.06), 0.012, col('152025'), 7)
    ring(m, (0, 0.155, 0.015), (0, 0, 1), 0.032, 0.009, 12, 4, col('8d9aa0'), 7)
    bevel_box(m, (0, 0.142, -0.55), (0.02, 0.036, 0.045), 0.006, col('222e33'), 7)
    bevel_box(m, (0, 0.147, -0.55), (0.014, 0.015, 0.016), 0.004, CYAN, 8)
    # shell holder on receiver side
    for i in range(4):
        cylinder(m, (0.108, 0.035, -0.2 + i * 0.05), (0.108, 0.035, -0.175 + i * 0.05), 0.019, 0.019, 8, col('b4532d'), 7)
        cylinder(m, (0.108, 0.035, -0.21 + i * 0.05), (0.108, 0.035, -0.2 + i * 0.05), 0.019, 0.019, 8, col('d6b36a'), 7)
    # grip, trigger guard
    bevel_box(m, (0, -0.135, 0.075), (0.10, 0.20, 0.10), 0.02, TEX, 4)
    bevel_box(m, (0, -0.225, 0.09), (0.11, 0.05, 0.12), 0.012, TEX, 1)
    plain_box(m, (0, -0.055, -0.015), (0.075, 0.02, 0.018), col('222d32'), 7)
    plain_box(m, (0.032, -0.07, 0.04), (0.016, 0.085, 0.018), col('222d32'), 7)
    # stock comb
    bevel_box(m, (0, 0.095, 0.23), (0.07, 0.04, 0.22), 0.012, TEX, 2)
    return m


def build_arc():
    m = Mesh('wpn_arc')
    # angular body, twin rails with coils, capacitor cells, scope
    bevel_box(m, (0, 0.02, -0.08), (0.17, 0.17, 0.64), 0.035, TEX, 2)
    bevel_box(m, (0, 0.03, -0.35), (0.155, 0.12, 0.30), 0.03, TEX, 1)
    for side in (-1, 1):
        bevel_box(m, (side * 0.070, 0.03, -0.66), (0.026, 0.075, 0.55), 0.01, col('2a373d'), 7)
        bevel_box(m, (side * 0.070, 0.03, -0.91), (0.018, 0.05, 0.36), 0.007, CYAN, 8)
        cylinder(m, (side * 0.070, 0.03, -0.50), (side * 0.070, 0.03, -0.545), 0.036, 0.036, 10, BRIGHT_STEEL, 7)
        bevel_box(m, (side * 0.084, 0.03, -0.28), (0.028, 0.10, 0.18), 0.012, TEX, 2)
    # capacitor coils and cooling fins around the rails
    for j in range(4):
        z = -0.42 - j * 0.115
        bevel_box(m, (0, 0.03, z), (0.19, 0.15, 0.028), 0.012, col('4b5c64') if j & 1 else col('263238'), 7)
        cylinder(m, (0, 0.03, z + 0.014), (0, 0.03, z - 0.014), 0.085, 0.085, 12, col('27333a'), 7)
        for side in (-1, 1):
            bevel_box(m, (side * 0.098, 0.03, z), (0.024, 0.032, 0.026), 0.004, CYAN, 8)
    # central emitter gap and rail tips
    bevel_box(m, (0, 0.03, -0.945), (0.055, 0.055, 0.04), 0.01, BRIGHT_STEEL, 7)
    bevel_box(m, (0, 0.03, -0.965), (0.026, 0.026, 0.012), 0.006, CYAN, 8)
    # scope / capacitor readout
    cylinder(m, (0, 0.205, 0.02), (0, 0.205, -0.28), 0.056, 0.062, 12, col('202a2f'), 7)
    cylinder(m, (0, 0.205, -0.28), (0, 0.205, -0.315), 0.078, 0.070, 12, col('34434a'), 7)
    cylinder(m, (0, 0.205, -0.315), (0, 0.205, -0.322), 0.052, 0.050, 12, CYAN, 8)
    cylinder(m, (0, 0.205, 0.02), (0, 0.205, 0.055), 0.062, 0.052, 12, col('162025'), 7)
    bevel_box(m, (0, 0.145, -0.15), (0.07, 0.03, 0.16), 0.008, col('253238'), 7)
    # power cell under the body
    bevel_box(m, (0, -0.135, -0.08), (0.13, 0.19, 0.20), 0.03, TEX, 4)
    bevel_box(m, (0, -0.145, -0.08), (0.095, 0.085, 0.22), 0.02, col('172025'), 7)
    bevel_box(m, (0.0, -0.15, -0.19), (0.055, 0.03, 0.02), 0.006, CYAN, 8)
    # grip and stock
    bevel_box(m, (0, -0.155, 0.12), (0.10, 0.21, 0.11), 0.022, TEX, 4)
    bevel_box(m, (0, -0.25, 0.13), (0.11, 0.05, 0.13), 0.012, TEX, 1)
    plain_box(m, (0, -0.06, 0.01), (0.075, 0.02, 0.018), col('222e33'), 7)
    plain_box(m, (0.032, -0.08, 0.065), (0.016, 0.09, 0.018), col('222e33'), 7)
    bevel_box(m, (0, 0.01, 0.32), (0.11, 0.14, 0.22), 0.026, col('28353b'), 7)
    bevel_box(m, (0, 0.01, 0.445), (0.13, 0.23, 0.065), 0.022, col('1a2328'), 7)
    bevel_box(m, (0, 0.10, 0.28), (0.075, 0.04, 0.20), 0.012, TEX, 1)
    return m


def build_launcher():
    m = Mesh('wpn_launcher')
    # main tube, flared muzzle, drum, top sight, grip, stock pads
    cylinder(m, (0, 0.02, 0.11), (0, 0.02, -0.52), 0.115, 0.120, 16, TEX, 2)
    cylinder(m, (0, 0.02, -0.52), (0, 0.02, -0.66), 0.150, 0.158, 16, TEX, 1)
    cylinder(m, (0, 0.02, -0.66), (0, 0.02, -0.69), 0.112, 0.105, 16, col('0f171b'), 7)
    ring(m, (0, 0.02, -0.585), (0, 0, 1), 0.142, 0.018, 16, 5, BRIGHT_STEEL, 7)
    ring(m, (0, 0.02, -0.66), (0, 0, 1), 0.158, 0.020, 16, 5, TEX, 2)
    # rear vent ring
    cylinder(m, (0, 0.02, 0.11), (0, 0.02, 0.16), 0.085, 0.078, 14, col('414f56'), 7)
    cylinder(m, (0, 0.02, 0.16), (0, 0.02, 0.168), 0.05, 0.048, 12, DARK, 7)
    # rocket drum / breech
    bevel_box(m, (0, -0.03, -0.10), (0.24, 0.24, 0.22), 0.04, TEX, 4)
    cylinder(m, (0, -0.03, 0.01), (0, -0.03, -0.21), 0.13, 0.13, 14, col('2c393f'), 7)
    cylinder(m, (0, -0.03, -0.21), (0, -0.03, -0.225), 0.06, 0.06, 12, ORANGE, 6)
    # top rail / optics
    bevel_box(m, (0, 0.145, -0.06), (0.08, 0.055, 0.34), 0.015, col('1c272c'), 7)
    bevel_box(m, (0, 0.182, -0.16), (0.11, 0.075, 0.19), 0.02, col('28363c'), 7)
    bevel_box(m, (0, 0.218, -0.245), (0.085, 0.05, 0.02), 0.008, CYAN, 8)
    bevel_box(m, (0, 0.182, 0.035), (0.07, 0.05, 0.05), 0.01, col('152024'), 7)
    # carry handle loop
    plain_box(m, (0.0, 0.215, 0.0), (0.03, 0.02, 0.18), col('67777d'), 7)
    plain_box(m, (0.0, 0.17, -0.085), (0.03, 0.09, 0.02), col('67777d'), 7)
    plain_box(m, (0.0, 0.17, 0.085), (0.03, 0.09, 0.02), col('67777d'), 7)
    # grip and trigger guard
    bevel_box(m, (0, -0.155, 0.04), (0.10, 0.22, 0.11), 0.02, TEX, 4)
    bevel_box(m, (0, -0.255, 0.055), (0.11, 0.05, 0.13), 0.012, TEX, 1)
    plain_box(m, (0, -0.065, -0.035), (0.075, 0.018, 0.018), col('222e33'), 7)
    plain_box(m, (0.032, -0.085, 0.02), (0.016, 0.09, 0.018), col('222e33'), 7)
    # shoulder rest
    bevel_box(m, (0, -0.02, 0.245), (0.13, 0.16, 0.10), 0.024, col('1c272c'), 7)
    bevel_box(m, (0, 0.02, 0.30), (0.16, 0.24, 0.055), 0.02, col('11191d'), 7)
    # side rails
    for side in (-1, 1):
        bevel_box(m, (side * 0.128, 0.02, -0.24), (0.025, 0.05, 0.30), 0.01, TEX, 2)
        bevel_box(m, (side * 0.132, 0.02, -0.40), (0.016, 0.028, 0.08), 0.006, ORANGE, 6)
    return m


# ---------------- pickup meshes ----------------
def build_pickups():
    # medkit
    med = Mesh('pick_medkit')
    bevel_box(med, (0, 0, 0), (0.41, 0.34, 0.31), 0.045, TEX, 5)
    bevel_box(med, (0, 0.0, 0.165), (0.085, 0.24, 0.018), 0.008, 0xFFE85C45, 6)
    bevel_box(med, (0, 0.0, 0.165), (0.24, 0.085, 0.018), 0.008, 0xFFE85C45, 6)
    bevel_box(med, (0, 0.185, -0.02), (0.12, 0.035, 0.06), 0.01, col('4a5860'), 7)
    for side in (-1, 1):
        bevel_box(med, (side * 0.205, 0, 0), (0.022, 0.22, 0.24), 0.01, col('263238'), 7)
        bevel_box(med, (side * 0.10, 0.17, 0.10), (0.035, 0.03, 0.035), 0.006, col('7c8b91'), 7)
    # shield cell
    sh = Mesh('pick_shield')
    bevel_box(sh, (0, 0, 0), (0.36, 0.4, 0.32), 0.052, TEX, 2)
    for side in (-1, 1):
        cylinder(sh, (side * 0.128, -0.21, 0.0), (side * 0.128, 0.21, 0.0), 0.085, 0.085, 12, TEX, 4)
        bevel_box(sh, (side * 0.128, 0, 0.14), (0.055, 0.24, 0.025), 0.01, CYAN, 8)
        bevel_box(sh, (side * 0.128, 0.21, 0.0), (0.035, 0.045, 0.22), 0.01, col('3d4c53'), 7)
        bevel_box(sh, (side * 0.128, -0.21, 0.0), (0.035, 0.045, 0.22), 0.01, col('3d4c53'), 7)
    bevel_box(sh, (0, 0.0, 0.17), (0.11, 0.19, 0.02), 0.008, 0xFFDFB2, 8)
    # ammo crate
    am = Mesh('pick_ammo')
    bevel_box(am, (0, -0.03, 0), (0.50, 0.32, 0.36), 0.035, TEX, 1)
    bevel_box(am, (0, 0.145, 0), (0.52, 0.055, 0.38), 0.018, col('263137'), 7)
    bevel_box(am, (0, -0.03, 0.185), (0.22, 0.085, 0.018), 0.008, AMBER, 8)
    for x in (-0.16, 0.16):
        bevel_box(am, (x, -0.03, 0), (0.045, 0.34, 0.385), 0.012, col('2b383e'), 7)
    bevel_box(am, (0, 0.125, 0), (0.11, 0.04, 0.08), 0.012, col('7e8d92'), 7)
    # data core: rotating lattice sphere with rings
    core = Mesh('pick_core')
    ellipsoid(core, (0, 0, 0), (0.19, 0.25, 0.19), 12, 7, 0xFFFFFFFF, 6)
    ring(core, (0, 0, 0), (0, 1, 0), 0.235, 0.022, 16, 5, 0xFFE3A23C, 7)
    ring(core, (0, 0, 0), (1, 0, 0), 0.225, 0.020, 16, 5, 0xFFB87C2F, 7)
    ring(core, (0, 0, 0), (0, 0, 1), 0.21, 0.018, 16, 5, 0xFFFFD87A, 7)
    for sy in (-1, 1):
        bevel_box(core, (0, sy * 0.30, 0), (0.095, 0.055, 0.095), 0.014, col('36434a'), 7)
        bevel_box(core, (0, sy * 0.33, 0), (0.045, 0.018, 0.045), 0.006, 0xFFFFE7A4, 8)
    return [med, sh, am, core]


def write_meshes(meshes, path):
    path.parent.mkdir(parents=True, exist_ok=True)
    out = bytearray()
    out += b'W3DM' + struct.pack('<II', 1, len(meshes))
    for m in meshes:
        mats = [0] * NM
        for _, _, _, mat in m.t:
            if mat >= NM:
                raise ValueError(f'bad material {mat} in {m.name}')
            mats[mat] += 1
        ordered = []
        for mat in range(NM):
            ordered.extend([t for t in m.t if t[3] == mat])
        name = m.name.encode('ascii')
        if len(name) >= 20:
            raise ValueError('mesh name too long: ' + m.name)
        out += name.ljust(20, b'\0')
        out += struct.pack('<II', len(m.v), len(m.t))
        out += struct.pack('<' + 'I' * NM, *mats)
        for v in m.v:
            out += struct.pack('<8fI', *v)
        for a, b, c, mat in ordered:
            out += struct.pack('<III', a, b, c)
    path.write_bytes(out)
    print(f'{path.relative_to(ROOT)}: {len(meshes)} meshes, {len(out)} bytes')
    for m in meshes:
        print(f'  {m.name:16s} {len(m.v):5d} verts {len(m.t):5d} tris')


def main():
    meshes = [
        build_drone('drone_scout', False),
        build_drone('drone_warden', True),
        build_rotor(),
        build_sidearm(),
        build_carbine(),
        build_breacher(),
        build_arc(),
        build_launcher(),
    ] + build_pickups()
    write_meshes(meshes, OUT)


if __name__ == '__main__':
    main()
