#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
f2o.py — FBX → OBJ(文本) 转换器 (FBX to OBJ)

把 FBX 二进制模型转换为 Wavefront OBJ 文本格式 + MTL 材质库,
贴图一律导出为**带透明通道的 PNG (RGBA)**。

支持:
  * FBX 7.4 (2014/2015, u32 节点头) 与 7.5+/7.7 (2016+, u64 节点头) 双格式
  * 多边形网格(保留原始多边形, 不强拆三角形)、UV、法线、顶点色忽略
  * 多材质槽 → OBJ 分组(g) + usemtl; Material/Texture/Video 属性映射 MTL
  * 贴图: FBX 内嵌(Video/Content)或外部引用 → PIL → RGBA PNG
  * 骨骼/蒙皮/动画: OBJ 为静态几何格式, 不适用(报告中说明)

用法:
  python f2o.py input.fbx [more.fbx ...] [-o outdir]
  python f2o.py modeldir -o outdir        # 目录内全部 .fbx

依赖: Pillow (贴图 RGBA 转换)
"""
from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
import time
import zlib
from collections import defaultdict


# ---------------------------------------------------------------------------
# FBX 二进制读取器
# ---------------------------------------------------------------------------
FBX_MAGIC = b'Kaydara FBX Binary'

# 属性类型码
_T_BOOL = 0x42   # 'B' 1字节
_T_CHAR = 0x43   # 'C' 1字节
_T_INT8 = 0x5A   # 'Z'
_T_INT16 = 0x59  # 'Y'
_T_INT32 = 0x49  # 'I'
_T_INT64 = 0x4C  # 'L'
_T_FLOAT32 = 0x46  # 'F'
_T_FLOAT64 = 0x44  # 'D'
_T_BYTES = 0x52  # 'R'
_T_STRING = 0x53  # 'S'
_T_ARR_I32 = 0x69  # 'i'
_T_ARR_I64 = 0x6C  # 'l'
_T_ARR_F32 = 0x66  # 'f'
_T_ARR_F64 = 0x64  # 'd'
_T_ARR_BOOL = 0x62  # 'b'
_T_ARR_BYTE = 0x63  # 'c'

_SCALARS = {_T_BOOL: 1, _T_CHAR: 1, _T_INT8: 1, _T_INT16: 2,
            _T_INT32: 4, _T_INT64: 8, _T_FLOAT32: 4, _T_FLOAT64: 8}
_ARR_FMT = {_T_ARR_I32: '<i', _T_ARR_I64: '<q', _T_ARR_F32: '<f',
            _T_ARR_F64: '<d', _T_ARR_BOOL: '<?', _T_ARR_BYTE: '<B'}


class FbxNode:
    __slots__ = ('name', 'props', 'children')

    def __init__(self, name: bytes):
        self.name = name
        self.props = []       # [(tcode, value)]
        self.children = []

    # ---- 查询 ----
    def first(self, name: bytes):
        for c in self.children:
            if c.name == name:
                return c
        return None

    def all(self, name: bytes):
        return [c for c in self.children if c.name == name]

    def prop(self, i=0, default=None):
        if i < len(self.props):
            return self.props[i][1]
        return default

    def prop_str(self, i=0, default=''):
        v = self.prop(i)
        if isinstance(v, (bytes, bytearray)):
            return bytes(v).decode('utf-8', 'replace')
        return default

    def prop_int(self, i=0, default=0):
        v = self.prop(i)
        return int(v) if isinstance(v, int) else default

    def prop_float(self, i=0, default=0.0):
        v = self.prop(i)
        return float(v) if isinstance(v, (int, float)) else default


def _read_prop(data: bytes, p: int):
    """读单个属性 → (tcode, value, new_pos)。数组自动解压。"""
    tc = data[p]
    p += 1
    if tc in _SCALARS:
        n = _SCALARS[tc]
        raw = data[p:p + n]
        p += n
        if tc == _T_BOOL:
            return tc, bool(raw[0]), p
        if tc == _T_CHAR:
            return tc, bytes(raw), p
        if tc == _T_INT8:
            return tc, struct.unpack('<b', raw)[0], p
        if tc == _T_INT16:
            return tc, struct.unpack('<h', raw)[0], p
        if tc == _T_INT32:
            return tc, struct.unpack('<i', raw)[0], p
        if tc == _T_INT64:
            return tc, struct.unpack('<q', raw)[0], p
        if tc == _T_FLOAT32:
            return tc, struct.unpack('<f', raw)[0], p
        return tc, struct.unpack('<d', raw)[0], p
    if tc in (_T_BYTES, _T_STRING):
        ln = struct.unpack_from('<I', data, p)[0]
        p += 4
        v = data[p:p + ln]
        p += ln
        return tc, bytes(v), p
    if tc in _ARR_FMT:
        ln, enc, clen = struct.unpack_from('<3I', data, p)
        p += 12
        raw = data[p:p + clen]
        p += clen
        if enc == 1:
            raw = zlib.decompress(raw)
        fmt = _ARR_FMT[tc]
        values = list(struct.unpack('<%d%s' % (ln, fmt[1:]), raw[:ln * struct.calcsize(fmt)]))
        return tc, values, p
    raise ValueError('未知 FBX 属性类型 0x%02x @%d' % (tc, p - 1))


def fbx_parse(path: str):
    """解析 FBX 二进制 → (FbxNode根, version)。根的 children 为顶层节点。"""
    data = open(path, 'rb').read()
    if not data.startswith(FBX_MAGIC):
        raise ValueError('非 FBX 二进制文件(不支持 ASCII FBX): %s' % path)
    version = struct.unpack_from('<I', data, 23)[0]
    big = version >= 7500
    hdr = 24 if big else 12
    sentinel_len = hdr + 1

    def parse_node(pos, end):
        out = []
        while pos + hdr + 1 <= end:
            if big:
                end_offset, num_props, props_len = struct.unpack_from('<3Q', data, pos)
            else:
                end_offset, num_props, props_len = struct.unpack_from('<3I', data, pos)
            if end_offset == 0:      # NULL 记录 (sentinel)
                break
            if end_offset > len(data):
                raise ValueError('FBX 节点 end_offset 越界 (文件损坏?)')
            name_len = data[pos + hdr]
            name = data[pos + hdr + 1:pos + hdr + 1 + name_len]
            p = pos + hdr + 1 + name_len
            props_end = p + props_len
            if props_end > end_offset:
                raise ValueError('FBX 属性区越界: %r' % name)
            node = FbxNode(name)
            for _ in range(num_props):
                tc, v, p = _read_prop(data, p)
                node.props.append((tc, v))
            if p != props_end:
                p = props_end       # 容错: 对齐
            node.children = parse_node(p, end_offset)
            out.append(node)
            pos = end_offset
        return out

    # 顶层节点在 header(27) 之后; footer 由 sentinel 终止
    root = FbxNode(b'')
    root.children = parse_node(27, len(data))
    return root, version


# ---------------------------------------------------------------------------
# FBX 场景数据提取
# ---------------------------------------------------------------------------
def _split_nc(s: str):
    """'name\\x00\\x01Class' → (name, Class); 无分隔符则 (s, '')。"""
    if '\x00\x01' in s:
        name, cls = s.split('\x00\x01', 1)
        return name, cls
    return s, ''


class FbxScene:
    """从 FBX 节点树提取 Objects/Connections 的轻量场景。"""

    def __init__(self, root: FbxNode, version: int):
        self.version = version
        self.objects = {}       # id → dict(name, cls, subtype, node)
        self.conn_src = defaultdict(list)   # src_id → [(dst_id, prop, seq)]
        self.conn_dst = defaultdict(list)   # dst_id → [(src_id, prop, seq)]
        objs_node = root.first(b'Objects')
        if objs_node:
            for o in objs_node.children:
                oid = o.prop_int(0)
                raw_name = o.prop_str(1, '')
                name, cls = _split_nc(raw_name)
                subtype = o.prop_str(2, '')
                self.objects[oid] = {'name': name, 'cls': cls,
                                     'subtype': subtype, 'node': o}
        conn_node = root.first(b'Connections')
        seq = 0
        if conn_node:
            for c in conn_node.children:
                if c.name != b'C' or len(c.props) < 3:
                    continue
                src = c.props[1][1]
                dst = c.props[2][1]
                prop = c.props[3][1] if len(c.props) > 3 else None
                if isinstance(prop, (bytes, bytearray)):
                    prop = bytes(prop).decode('utf-8', 'replace')
                self.conn_src[src].append((dst, prop, seq))
                self.conn_dst[dst].append((src, prop, seq))
                seq += 1

    def by_cls(self, cls: str, subtype: str = None):
        out = []
        for oid, o in self.objects.items():
            if o['cls'] != cls:
                continue
            if subtype is not None and o['subtype'] != subtype:
                continue
            out.append((oid, o))
        return out

    def _filter(self, pairs, cls, subtype, prop):
        out = []
        for other, p, seq in pairs:
            o = self.objects.get(other)
            if o is None:
                continue
            if cls is not None and o['cls'] != cls:
                continue
            if subtype is not None and o['subtype'] != subtype:
                continue
            if prop is not None and p != prop:
                continue
            out.append((other, o, p))
            out.sort(key=lambda x: 0)     # 保持顺序 (稳定)
        return out

    def dsts(self, src_id, cls=None, subtype=None, prop=None):
        """src_id 发出的连接 (src → dst)。"""
        return self._filter(self.conn_src.get(src_id, ()), cls, subtype, prop)

    def srcs(self, dst_id, cls=None, subtype=None, prop=None):
        """连到 dst_id 的对象 (src → dst 反向查询, 按连接出现顺序)。"""
        pairs = sorted(self.conn_dst.get(dst_id, ()), key=lambda x: x[2])
        return self._filter(pairs, cls, subtype, prop)


def props70_get(props70: FbxNode, name: str):
    """Properties70 的 P 属性 → 值列表(跳过 name/type/label/flag)。"""
    if props70 is None:
        return None
    for p in props70.children:
        if p.name != b'P' or not p.props:
            continue
        if p.prop_str(0) == name:
            return [v for _tc, v in p.props[4:]]
    return None


# ---------------------------------------------------------------------------
# 网格数据提取
# ---------------------------------------------------------------------------
class MeshData:
    """单个 Geometry 的展开数据。"""

    def __init__(self):
        self.name = 'mesh'
        self.verts = []           # [(x,y,z)]
        self.faces = []           # [[vi,...]] (FBX 多边形, 顶点索引)
        self.uv = None            # [(u,v)] 或 None
        self.uv_corner = None     # [uvIdx per corner] 或 None (IndexToDirect)
        self.uv_by_vertex = False # UV 映射为 per-vertex
        self.normals = None       # [(x,y,z)] 或 None
        self.normal_corner = None
        self.normal_by_vertex = False
        self.mat_faces = None     # [matIdx per polygon] 或 None


def _polygons_from_index_buffer(pvi):
    """PolygonVertexIndex(末索引取反) → [[vi,...]]。"""
    faces = []
    cur = []
    for idx in pvi:
        if idx < 0:
            cur.append(~idx)
            faces.append(cur)
            cur = []
        else:
            cur.append(idx)
    return faces


def parse_geometry(geom_node: FbxNode) -> MeshData:
    md = MeshData()
    verts_raw = None
    for c in geom_node.children:
        if c.name == b'Vertices':
            verts_raw = c.prop(0)
        elif c.name == b'PolygonVertexIndex':
            pvi = c.prop(0)
            md.faces = _polygons_from_index_buffer(pvi)
    if verts_raw:
        md.verts = [(verts_raw[i], verts_raw[i + 1], verts_raw[i + 2])
                    for i in range(0, len(verts_raw), 3)]
    corners = sum(len(f) for f in md.faces)

    for c in geom_node.children:
        if c.name == b'LayerElementUV':
            if md.uv is not None:
                continue          # 只取 UV0
            mapping = c.first(b'MappingInformationType')
            reference = c.first(b'ReferenceInformationType')
            uv_arr = c.first(b'UV')
            uv_idx = c.first(b'UVIndex')
            m = mapping.prop_str(0) if mapping else 'ByPolygonVertex'
            r = reference.prop_str(0) if reference else 'IndexToDirect'
            uvs = uv_arr.prop(0) if uv_arr else []
            md.uv = [(uvs[i], uvs[i + 1]) for i in range(0, len(uvs), 2)]
            if m == 'ByPolygonVertex':
                if r == 'IndexToDirect' and uv_idx is not None:
                    md.uv_corner = list(uv_idx.prop(0))
                else:             # Direct: corner 序 == UV 序
                    md.uv_corner = list(range(len(md.uv)))
                if len(md.uv_corner) < corners:
                    md.uv_corner += list(range(len(md.uv_corner), corners))
            else:                 # ByVertice / AllSame
                md.uv_by_vertex = True
                if r == 'IndexToDirect' and uv_idx is not None:
                    md.uv_corner = list(uv_idx.prop(0))
                else:
                    md.uv_corner = list(range(len(md.uv)))
        elif c.name == b'LayerElementNormal':
            if md.normals is not None:
                continue
            mapping = c.first(b'MappingInformationType')
            reference = c.first(b'ReferenceInformationType')
            n_arr = c.first(b'Normals')
            n_idx = c.first(b'NormalsIndex')
            m = mapping.prop_str(0) if mapping else 'ByPolygonVertex'
            r = reference.prop_str(0) if reference else 'Direct'
            ns = n_arr.prop(0) if n_arr else []
            md.normals = [(ns[i], ns[i + 1], ns[i + 2]) for i in range(0, len(ns), 3)]
            if m in ('ByVertice', 'ByVertex'):
                md.normal_by_vertex = True
            if r == 'IndexToDirect' and n_idx is not None:
                md.normal_corner = list(n_idx.prop(0))
            elif not md.normal_by_vertex:
                md.normal_corner = list(range(len(md.normals)))
            if md.normal_by_vertex and r == 'IndexToDirect' and n_idx is not None:
                md.normal_corner = list(n_idx.prop(0))
        elif c.name == b'LayerElementMaterial':
            mapping = c.first(b'MappingInformationType')
            mats = c.first(b'Materials')
            m = mapping.prop_str(0) if mapping else 'AllSame'
            arr = mats.prop(0) if mats else []
            if m == 'ByPolygon':
                md.mat_faces = list(arr)
            elif arr:
                md.mat_faces = [arr[0]] * len(md.faces)
    return md


# ---------------------------------------------------------------------------
# OBJ / MTL 写出
# ---------------------------------------------------------------------------
def fmt_f(v: float) -> str:
    s = '%.6f' % v
    s = s.rstrip('0').rstrip('.')
    return s if s not in ('-0', '') else '0'


def write_obj(obj_path: str, name: str, meshes, materials, tex_names):
    """meshes: [(MeshData, mat_ids)]; materials: [mat dict]; tex_names: set。
    返回统计。"""
    lines = []
    lines.append('# 由 f2o.py 从 FBX 转换 (Unity u2f 工具链)')
    lines.append('o %s' % sanitize_obj_name(name))
    v_off = vt_off = vn_off = 1          # OBJ 索引 1-based, 全局累计
    groups = 0
    total_faces = 0
    for md, mat_ids in meshes:
        lines.append('g %s' % sanitize_obj_name(md.name))
        groups += 1
        for v in md.verts:
            lines.append('v %s %s %s' % (fmt_f(v[0]), fmt_f(v[1]), fmt_f(v[2])))
        if md.uv:
            for uv in md.uv:
                # OBJ 的 v 轴与 FBX UV 常规一致; 保持原值
                lines.append('vt %s %s' % (fmt_f(uv[0]), fmt_f(uv[1])))
        if md.normals:
            for n in md.normals:
                lines.append('vn %s %s %s' % (fmt_f(n[0]), fmt_f(n[1]), fmt_f(n[2])))
        # 面按材质分组
        by_mat = defaultdict(list)
        for fi, face in enumerate(md.faces):
            mi = md.mat_faces[fi] if md.mat_faces and fi < len(md.mat_faces) else 0
            by_mat[mi if mat_ids and mi < len(mat_ids) else None].append(fi)
        corner_i = 0
        # corner 偏移表 (每 polygon 的起始 corner)
        face_corner_start = []
        cc = 0
        for face in md.faces:
            face_corner_start.append(cc)
            cc += len(face)
        for mi, fis in sorted(by_mat.items(), key=lambda kv: (kv[0] is None, kv[0])):
            mat = None
            if mi is not None and materials and mi < len(materials):
                mat = materials[mi]
            if mat:
                lines.append('usemtl %s' % sanitize_obj_name(mat['name']))
            for fi in fis:
                face = md.faces[fi]
                toks = []
                start = face_corner_start[fi]
                for k, vi in enumerate(face):
                    vt = None
                    if md.uv and md.uv_corner is not None:
                        idx = md.uv_corner[start + k] if not md.uv_by_vertex else \
                            (md.uv_corner[vi] if vi < len(md.uv_corner) else vi)
                        if 0 <= idx < len(md.uv):
                            vt = vt_off + idx
                    vn = None
                    if md.normals and md.normal_corner is not None:
                        if md.normal_by_vertex:
                            idx = vi if vi < len(md.normals) else 0
                        else:
                            idx = md.normal_corner[start + k] if start + k < len(md.normal_corner) else 0
                        if 0 <= idx < len(md.normals):
                            vn = vn_off + idx
                    if vt is not None and vn is not None:
                        toks.append('%d/%d/%d' % (v_off + vi, vt, vn))
                    elif vt is not None:
                        toks.append('%d/%d' % (v_off + vi, vt))
                    elif vn is not None:
                        toks.append('%d//%d' % (v_off + vi, vn))
                    else:
                        toks.append(str(v_off + vi))
                lines.append('f ' + ' '.join(toks))
                total_faces += 1
        v_off += len(md.verts)
        if md.uv:
            vt_off += len(md.uv)
        if md.normals:
            vn_off += len(md.normals)
    with open(obj_path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    return {'groups': groups, 'faces': total_faces}


def write_mtl(mtl_path: str, materials, tex_names):
    lines = ['# 由 f2o.py 从 FBX 转换']
    for m in materials:
        lines.append('newmtl %s' % sanitize_obj_name(m['name']))
        kd = m.get('kd') or (0.8, 0.8, 0.8)
        lines.append('Kd %s %s %s' % (fmt_f(kd[0]), fmt_f(kd[1]), fmt_f(kd[2])))
        lines.append('Ka 0.0 0.0 0.0')
        ks = m.get('ks', 0.2)
        lines.append('Ks %s %s %s' % (fmt_f(ks), fmt_f(ks), fmt_f(ks)))
        lines.append('Ns %s' % fmt_f(m.get('shininess', 20.0)))
        alpha = m.get('alpha', 1.0)
        lines.append('d %s' % fmt_f(alpha))
        lines.append('illum 2')
        if m.get('tex'):
            lines.append('map_Kd %s' % m['tex'])
            if alpha < 1.0 or m.get('tex_has_alpha'):
                lines.append('map_d %s' % m['tex'])
        lines.append('')
    with open(mtl_path, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')


def sanitize_obj_name(name: str) -> str:
    name = re.sub(r'[\s\\/:*?"<>|#]+', '_', (name or 'unnamed').strip())
    return name or 'unnamed'


# ---------------------------------------------------------------------------
# 贴图导出 (RGBA PNG)
# ---------------------------------------------------------------------------
def export_texture_rgba(content: bytes, dst_noext: str) -> str:
    """任意格式贴图数据 → RGBA PNG。返回保存路径。"""
    from PIL import Image
    import io
    img = Image.open(io.BytesIO(content))
    has_alpha = (img.mode in ('RGBA', 'LA', 'PA') or
                 'transparency' in (img.info or {}))
    img = img.convert('RGBA')
    dst = dst_noext + '.png'
    last_err = None
    for _ in range(5):
        try:
            img.save(dst)
            last_err = None
            break
        except PermissionError as e:
            last_err = e
            time.sleep(0.3)
    if last_err is not None:
        raise last_err
    return dst, has_alpha


def load_texture_rgba(src_path: str, dst_noext: str) -> str:
    """外部贴图文件 → RGBA PNG。"""
    with open(src_path, 'rb') as f:
        return export_texture_rgba(f.read(), dst_noext)


# ---------------------------------------------------------------------------
# FBX → OBJ 转换主流程
# ---------------------------------------------------------------------------
def convert_fbx_to_obj(fbx_path: str, out_dir: str, verbose=False) -> dict:
    """单 FBX → <name>.obj + <name>.mtl + 贴图 RGBA PNG。返回报告 dict。"""
    rep = {'file': os.path.basename(fbx_path), 'ok': False,
           'meshes': 0, 'faces': 0, 'verts': 0, 'materials': 0,
           'textures': 0, 'notes': [], 'error': None}
    try:
        root, version = fbx_parse(fbx_path)
    except Exception as e:
        rep['error'] = repr(e)
        return rep
    rep['fbx_version'] = version
    scene = FbxScene(root, version)
    os.makedirs(out_dir, exist_ok=True)
    base = sanitize_obj_name(os.path.splitext(os.path.basename(fbx_path))[0])
    obj_path = os.path.join(out_dir, base + '.obj')
    mtl_path = os.path.join(out_dir, base + '.mtl')

    # 收集 Model(Mesh) ← Geometry
    meshes = []          # (MeshData, [mat_id])
    material_defs = []   # [{name, kd, alpha, tex, tex_has_alpha, shininess}]
    mat_seen = {}        # material fbx-id → index in material_defs
    tex_saved = {}       # (内容哈希或源路径) → 文件名
    tex_count = [0]      # list 包装以便嵌套函数修改

    def material_index(mat_fbx_id):
        if mat_fbx_id in mat_seen:
            return mat_seen[mat_fbx_id]
        o = scene.objects[mat_fbx_id]
        node = o['node']
        p70 = node.first(b'Properties70')
        kd = props70_get(p70, 'DiffuseColor')
        kd = tuple(kd[:3]) if kd and len(kd) >= 3 else (0.8, 0.8, 0.8)
        alpha = None
        op = props70_get(p70, 'Opacity')
        if op and isinstance(op[0], (int, float)):
            alpha = max(0.0, min(1.0, float(op[0])))   # Opacity 即不透明度
        else:
            tf = props70_get(p70, 'TransparencyFactor')
            if tf and isinstance(tf[0], (int, float)):
                alpha = max(0.0, min(1.0, 1.0 - float(tf[0])))
        if alpha is None:
            alpha = 1.0
        shininess = 20.0
        sh = props70_get(p70, 'Shininess')
        if sh and isinstance(sh[0], (int, float)):
            shininess = float(sh[0])
        mdef = {'name': o['name'] or 'material', 'kd': kd, 'alpha': alpha,
                'shininess': shininess, 'tex': None, 'tex_has_alpha': False}
        # 贴图: Texture → Material (OP DiffuseColor 等) → Video 内容或外部文件
        for _tid, tex_obj, _p in scene.srcs(mat_fbx_id, cls='Texture'):
            tnode = tex_obj['node']
            content = None
            for _vid, vid_obj, _vp in scene.srcs(_tid, cls='Video'):
                vnode = vid_obj['node']
                cnode = vnode.first(b'Content')
                if cnode is not None and isinstance(cnode.prop(0), (bytes, bytearray)) \
                        and len(cnode.prop(0)) > 8:
                    content = bytes(cnode.prop(0))
            src_file = None
            if content is None:
                fn = tnode.first(b'RelativeFilename') or tnode.first(b'FileName')
                if fn is not None:
                    src_file = fn.prop_str(0)
            key = hash((content, src_file))
            if key in tex_saved:
                mdef['tex'], mdef['tex_has_alpha'] = tex_saved[key]
                break
            tname = tex_obj['name'] or 'texture'
            try:
                import hashlib
                if content is not None:
                    dst_noext = os.path.join(out_dir, sanitize_obj_name(tname))
                    dst, has_alpha = export_texture_rgba(content, dst_noext)
                elif src_file:
                    cands = [src_file,
                             os.path.join(os.path.dirname(fbx_path), src_file),
                             os.path.join(os.path.dirname(fbx_path),
                                          os.path.basename(src_file))]
                    found = next((c for c in cands if c and os.path.exists(c)), None)
                    if found is None:
                        rep['notes'].append('贴图文件未找到: %s' % src_file)
                        break
                    dst_noext = os.path.join(out_dir, sanitize_obj_name(tname))
                    dst, has_alpha = load_texture_rgba(found, dst_noext)
                else:
                    break
                rel = os.path.basename(dst)
                tex_saved[key] = (rel, has_alpha)
                mdef['tex'] = rel
                mdef['tex_has_alpha'] = has_alpha
                tex_count[0] += 1
            except Exception as e:
                rep['notes'].append('贴图 %s: %r' % (tname, e))
            break
        mat_seen[mat_fbx_id] = len(material_defs)
        material_defs.append(mdef)
        return len(material_defs) - 1

    model_meshes = scene.by_cls('Model', 'Mesh')
    for mid, mo in model_meshes:
        for gid, go, _p in scene.srcs(mid, cls='Geometry', subtype='Mesh'):
            md = parse_geometry(go['node'])
            if not md.verts or not md.faces:
                continue
            md.name = go['name'] or mo['name'] or 'mesh'
            mat_ids = []
            for _tid, _mo2, _pp in scene.srcs(mid, cls='Material'):
                mat_ids.append(material_index(_tid))
            if not mat_ids:
                mat_ids = [None]
            meshes.append((md, mat_ids))
            rep['verts'] += len(md.verts)
            rep['meshes'] += 1
    if not meshes:
        # 无 Model 包装: 直接导出所有 Geometry
        for gid, go in scene.by_cls('Geometry', 'Mesh'):
            md = parse_geometry(go['node'])
            if md.verts and md.faces:
                md.name = go['name'] or 'mesh'
                meshes.append((md, [None]))
                rep['verts'] += len(md.verts)
                rep['meshes'] += 1
    if not meshes:
        rep['error'] = 'FBX 中未找到网格数据'
        return rep

    # 骨骼/动画提示
    if scene.by_cls('Model', 'LimbNode'):
        rep['notes'].append('含骨骼(%d): OBJ 为静态几何格式, 骨骼/蒙皮/动画不导出'
                            % len(scene.by_cls('Model', 'LimbNode')))

    flat_mats = [m for mm, ids in meshes for m in ids if m is not None]
    used = []
    for m in flat_mats:
        if m not in used:
            used.append(m)
    materials = [material_defs[i] for i in sorted(set(range(len(material_defs))))
                 if material_defs[i] is not None]
    # 全部材质写出(含未引用)
    stats = write_obj(obj_path, base, meshes, material_defs, tex_saved)
    rep['faces'] = stats['faces']
    write_mtl(mtl_path, material_defs, tex_saved)
    # OBJ 头部补 mtl 引用
    with open(obj_path, 'r', encoding='utf-8') as f:
        content = f.read()
    content = content.replace('o %s' % base,
                              'mtllib %s.mtl\no %s' % (base, base), 1)
    with open(obj_path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(content)
    rep['materials'] = len(material_defs)
    rep['textures'] = tex_count[0]
    rep['obj'] = os.path.basename(obj_path)
    rep['ok'] = True
    return rep


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='f2o.py', description='FBX → OBJ(文本)/MTL 转换器, 贴图导出为 RGBA PNG')
    ap.add_argument('inputs', nargs='+', help='.fbx 文件或目录')
    ap.add_argument('-o', '--output', default='f2o_out', help='输出目录')
    ap.add_argument('--report', default=None, help='报告 JSON 路径')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args(argv)

    files = []
    for p in args.inputs:
        if os.path.isdir(p):
            for root, _d, names in os.walk(p):
                for n in sorted(names):
                    if n.lower().endswith('.fbx'):
                        files.append(os.path.join(root, n))
        elif os.path.isfile(p):
            files.append(p)
        else:
            print('警告: 输入不存在 %s' % p)
    os.makedirs(args.output, exist_ok=True)

    reports = []
    ok = 0
    for fp in files:
        print('>> %s' % fp, flush=True)
        rep = convert_fbx_to_obj(fp, args.output, args.verbose)
        reports.append(rep)
        if rep['ok']:
            ok += 1
            print('   meshes=%d verts=%d faces=%d materials=%d textures=%d'
                  % (rep['meshes'], rep['verts'], rep['faces'],
                     rep['materials'], rep['textures']), flush=True)
        else:
            print('   失败: %s' % rep.get('error'), flush=True)
        for n in rep.get('notes', [])[:5]:
            print('   [note] %s' % n, flush=True)

    total = {'inputs': len(files), 'ok': ok,
             'objs': sum(1 for r in reports if r['ok']),
             'faces': sum(r.get('faces', 0) for r in reports),
             'textures': sum(r.get('textures', 0) for r in reports),
             'reports': reports}
    rep_path = args.report or os.path.join(args.output, 'f2o_report.json')
    with open(rep_path, 'w', encoding='utf-8') as f:
        json.dump(total, f, ensure_ascii=False, indent=2, default=str)
    print('\n完成: %d/%d 转换成功, 贴图 %d 张, 报告 %s'
          % (ok, len(files), total['textures'], rep_path))
    return 0 if ok or not files else 1


if __name__ == '__main__':
    sys.exit(main())
