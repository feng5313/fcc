#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
u2f.py — Unity3D 资产 → FBX 转换器 (Unity to FBX)

把 Unity3D 格式的 模型/贴图/动画 转换为 FBX 格式(二进制 FBX 7.4 / 2014-2015)。

支持输入:
  * .unitypackage          Unity 资源包 (tar.gz), 还原 Assets 树; 其中原始 FBX/PNG
                           直接校验输出, Unity 序列化资产转换为 FBX
  * .unity3d/.ab/.bundle   Unity AssetBundle (UnityFS/UnityRaw/UnityWeb)
  * .assets/.resource      Unity 序列化文件(可整目录加载, 自动解析跨文件 PPtr 引用)
  * 目录                   递归处理目录内以上格式

输出:
  * 模型+骨骼+蒙皮+动画 → <name>.fbx  (Geometry/Model(LimbNode)/Deformer(Skin,Cluster)/
                           Pose(BindPose)/Material/Texture/Video(嵌入贴图)/Animation*)
  * 贴图                   → <name>.png
  * conversion_report.json 转换报告

坐标转换 (Unity 左手 Y-up → FBX 右手 Y-up):
  位置/顶点: (x,y,z)→(-x,y,z)   四元数: (x,y,z,w)→(x,-y,-z,w)
  三角形绕序反转                  蒙皮矩阵: M→X·M·X (X=diag(-1,1,1))

依赖: UnityPy>=1.25 (pip install UnityPy), 可选 Blender 用于 --verify

用法:
  python u2f.py input.unitypackage -o outdir
  python u2f.py game.unity3d -o outdir --types model,texture,animation
  python u2f.py VaM_Data_dir -o outdir --verify
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import struct
import subprocess
import sys
import tarfile
import time
import zlib
from collections import Counter, defaultdict

import UnityPy

# UnityPy ObjectReader 定义了 __eq__ 导致不可哈希, 打补丁使其可作 dict 键
_OR = UnityPy.files.ObjectReader
if getattr(_OR, '__hash__', None) is None:
    _OR.__hash__ = lambda self: hash((id(getattr(self, 'assets_file', None)),
                                      self.path_id))

# ---------------------------------------------------------------------------
# 常量
# ---------------------------------------------------------------------------
FBX_VERSION = 7400                 # FBX 2014/2015 二进制格式
FBX_KTIME = 46186158000            # 1 秒对应的 FBX KTime 单位
FBX_HEADER_MAGIC = b'Kaydara FBX Binary\x20\x20\x00\x1a\x00'
FBX_FILE_ID = b'\x28\xb3\x2a\xeb\xb6\x24\xcc\xc2\xbf\xc8\xb0\x2a\xa9\x2b\xfc\xf1'
FBX_FOOT_ID = b'\xfa\xbc\xab\x09\xd0\xc8\xd4\x66\xb1\x76\xfb\x83\x1c\xf7\x26\x7e'
FBX_FOOT_MAGIC2 = b'\xf8\x5a\x8c\x6a\xde\xf5\xd9\x7e\xec\xe9\x0c\xe3\x75\x8f\x29\x0b'

# 顶点/关键帧数组超过128字节时 zlib 压缩
FBX_ARRAY_COMPRESS_THRESHOLD = 128

UNITY_TRANSFORM_CLASSID = 4        # Transform
UNITY_SMR_CLASSID = 137           # SkinnedMeshRenderer
UNITY_ANIMATOR_CLASSID = 95

# GenericBinding.attribute 枚举 (Transform)
ATTR_POSITION, ATTR_ROTATION, ATTR_SCALE, ATTR_EULER = 1, 2, 3, 4

# ---------------------------------------------------------------------------
# 数学工具
# ---------------------------------------------------------------------------
def quat_to_euler_xyz(x: float, y: float, z: float, w: float):
    """四元数 → 欧拉角(弧度, XYZ顺序)。与 FBX Lcl Rotation 的 XYZ 欧拉一致。
    自动归一化; 非法四元数返回零。"""
    n = math.sqrt(x * x + y * y + z * z + w * w)
    if n < 1e-12:
        return 0.0, 0.0, 0.0
    x, y, z, w = x / n, y / n, z / n, w / n
    rx = math.atan2(2.0 * (w * x + y * z), 1.0 - 2.0 * (x * x + y * y))
    sin_y = math.sqrt(max(0.0, 1.0 + 2.0 * (w * y - z * x)))
    cos_y = math.sqrt(max(0.0, 1.0 - 2.0 * (w * y - z * x)))
    ry = 2.0 * math.atan2(sin_y, cos_y) - math.pi / 2
    rz = math.atan2(2.0 * (w * z + x * y), 1.0 - 2.0 * (y * y + z * z))
    return rx, ry, rz


def unity_quat_mirror(x: float, y: float, z: float, w: float):
    """Unity 四元数 → FBX 空间四元数 (x 轴镜像共轭)。"""
    return x, -y, -z, w


def trs_to_matrix(t, q, s):
    """Unity TRS(列主序习惯) → 4x4 行主序矩阵 (list16, 平移在 m03/m13/m23)。"""
    x, y, z, w = q
    xx, yy, zz = x * x, y * y, z * z
    xy, xz, yz = x * y, x * z, y * z
    wx, wy, wz = w * x, w * y, w * z
    sx, sy, sz = s
    return [
        (1 - 2 * (yy + zz)) * sx, (2 * (xy + wz)) * sx, (2 * (xz - wy)) * sx, 0.0,
        (2 * (xy - wz)) * sy, (1 - 2 * (xx + zz)) * sy, (2 * (yz + wx)) * sy, 0.0,
        (2 * (xz + wy)) * sz, (2 * (yz - wx)) * sz, (1 - 2 * (xx + yy)) * sz, 0.0,
        t[0], t[1], t[2], 1.0,
    ]


def mirror_matrix(m):
    """M → X·M·X, X=diag(-1,1,1) (行主序16)。x 轴镜像的矩阵共轭。"""
    out = list(m)
    # 行主序: m[i*4+j]; X·M·X = 翻转第0行/列符号
    for i in range(4):
        for j in range(4):
            sign = -1.0 if (i == 0) ^ (j == 0) else 1.0
            out[i * 4 + j] = m[i * 4 + j] * sign
    return out


def mat_inverse(m):
    """4x4 行主序矩阵求逆 (通用高斯消元)。"""
    a = [list(m[i * 4:i * 4 + 4]) + [1.0 if i == j else 0.0 for j in range(4)] for i in range(4)]
    for col in range(4):
        piv = max(range(col, 4), key=lambda r: abs(a[r][col]))
        if abs(a[piv][col]) < 1e-12:
            return None
        a[col], a[piv] = a[piv], a[col]
        pv = a[col][col]
        a[col] = [v / pv for v in a[col]]
        for r in range(4):
            if r != col and a[r][col] != 0.0:
                fac = a[r][col]
                a[r] = [v - fac * c for v, c in zip(a[r], a[col])]
    return [a[i][4 + j] for i in range(4) for j in range(4)]


def path_crc32(path: str) -> int:
    """Unity 路径哈希: 标准 CRC-32 (与 SevenZip.CRC / zlib.crc32 一致)。"""
    return zlib.crc32(path.encode('utf-8')) & 0xFFFFFFFF


_WIN_RESERVED = {'CON', 'PRN', 'AUX', 'NUL'} | \
    {'COM%d' % i for i in range(1, 10)} | {'LPT%d' % i for i in range(1, 10)}


def sanitize_name(name: str, fallback: str = 'unnamed') -> str:
    name = (name or '').strip()
    name = re.sub(r'[\\/:*?"<>|\x00-\x1f]', '_', name).rstrip('. ')
    if name.upper() in _WIN_RESERVED:
        name = '_' + name
    return name or fallback


# ---------------------------------------------------------------------------
# FBX 二进制元素 (参考 Blender io_scene_fbx/encode_bin.py 的格式规格)
# ---------------------------------------------------------------------------
class FbxElem:
    """FBX 二进制节点。支持 FBX 7.4 (offsets 为 uint32)。"""
    __slots__ = ('id', 'props', 'props_type', 'elems', '_end_offset', '_props_len')

    # 无子节点且无 props 且非最后一个兄弟节点时需要 sentinel;
    # AnimationStack/AnimationLayer 即使有子节点也总是需要 sentinel
    ALWAYS_SENTINEL = {b'AnimationStack', b'AnimationLayer'}

    def __init__(self, node_id: bytes):
        assert len(node_id) < 256
        self.id = node_id
        self.props = []
        self.props_type = bytearray()
        self.elems = []

    # ---- 属性添加 ----
    def _add(self, tcode: int, data: bytes):
        self.props_type.append(tcode)
        self.props.append(data)
        return self

    def add_i32(self, v: int): return self._add(0x49, struct.pack('<i', v))
    def add_i64(self, v: int): return self._add(0x4C, struct.pack('<q', v))
    def add_f32(self, v: float): return self._add(0x46, struct.pack('<f', v))
    def add_f64(self, v: float): return self._add(0x44, struct.pack('<d', v))
    def add_bool(self, v): return self._add(0x42, struct.pack('?', v))
    def add_char(self, v: bytes): return self._add(0x43, struct.pack('<c', v))

    def add_str(self, v):
        if isinstance(v, str):
            v = v.encode('utf-8')
        return self._add(0x53, struct.pack('<I', len(v)) + v)

    def add_bytes(self, v: bytes):
        return self._add(0x52, struct.pack('<I', len(v)) + v)

    def _add_array(self, fmt: str, values, tcode: int):
        raw = struct.pack('<%d%s' % (len(values), fmt), *values) if values else b''
        enc = 0 if len(raw) <= FBX_ARRAY_COMPRESS_THRESHOLD else 1
        if enc == 1:
            raw = zlib.compress(raw, 1)
        return self._add(tcode, struct.pack('<3I', len(values), enc, len(raw)) + raw)

    def add_i32_array(self, values): return self._add_array('i', values, 0x69)
    def add_i64_array(self, values): return self._add_array('q', values, 0x6C)
    def add_f32_array(self, values): return self._add_array('f', values, 0x66)
    def add_f64_array(self, values): return self._add_array('d', values, 0x64)

    # ---- 子节点 ----
    def sub(self, node_id: bytes):
        e = FbxElem(node_id)
        self.elems.append(e)
        return e

    # ---- 序列化 ----
    def _calc_offsets(self, offset: int, is_last: bool) -> int:
        """递归计算所有 end_offset/props_len 并缓存到成员。"""
        offset += 13  # 3*u32 头 + 1 字节名长
        offset += len(self.id)
        props_len = 0
        for data in self.props:
            props_len += 1 + len(data)
        self._props_len = props_len
        offset += props_len
        # 子节点
        if self.elems:
            elem_last = self.elems[-1]
            for e in self.elems:
                offset = e._calc_offsets(offset, e is elem_last)
            offset += 13  # sentinel
        elif (not self.props and not is_last) or self.id in self.ALWAYS_SENTINEL:
            offset += 13
        self._end_offset = offset
        return offset

    def _write(self, f, is_last: bool):
        end_offset = self._end_offset
        f.write(struct.pack('<3I', end_offset, len(self.props), self._props_len))
        f.write(bytes((len(self.id),)))
        f.write(self.id)
        for i, data in enumerate(self.props):
            f.write(bytes((self.props_type[i],)))
            f.write(data)
        if self.elems:
            elem_last = self.elems[-1]
            for e in self.elems:
                e._write(f, e is elem_last)
            f.write(b'\0' * 13)
        elif (not self.props and not is_last) or self.id in self.ALWAYS_SENTINEL:
            f.write(b'\0' * 13)
        if f.tell() != end_offset:
            raise IOError('FBX 节点长度校验失败: %s' % self.id.decode('utf-8', 'replace'))

    def write_fbx(self, path: str):
        """作为根元素(自身不写头)写入完整 FBX 文件。"""
        with open(path, 'wb') as f:
            f.write(FBX_HEADER_MAGIC)
            f.write(struct.pack('<I', FBX_VERSION))
            if self.elems:
                offset = f.tell()
                elem_last = self.elems[-1]
                for e in self.elems:
                    offset = e._calc_offsets(offset, e is elem_last)
                for e in self.elems:
                    e._write(f, e is elem_last)
            f.write(b'\0' * 13)  # 顶层 sentinel
            # ---- footer ----
            f.write(FBX_FOOT_ID)
            f.write(b'\x00' * 4)
            ofs = f.tell()
            pad = ((ofs + 15) & ~15) - ofs
            if pad == 0:
                pad = 16
            f.write(b'\0' * pad)
            f.write(struct.pack('<I', FBX_VERSION))
            f.write(b'\0' * 120)
            f.write(FBX_FOOT_MAGIC2)


# ---------------------------------------------------------------------------
# FBX 文档组装器: 管理 ID/对象/连接, 输出完整 FBX 7.4 二进制
# ---------------------------------------------------------------------------
def fbx_nc(name: str, cls: str) -> str:
    """FBX 命名约定(二进制): 'name\\x00\\x01Class' (ASCII 文件中显示为 Model::name)。"""
    return '%s\x00\x01%s' % (name, cls)


class FbxDoc:
    """对象 + 连接集合; 各导出器向其添加 FBX 对象。"""

    def __init__(self, name: str):
        self.name = name
        self._next_id = 100000
        self.objects = []            # [(FbxElem, type_str)] 保持添加顺序
        self.connections = []        # [(ctype, src_id, dst_id, prop)]
        self.obj_counts = Counter()  # Definitions Count

    # ---- 基础 ----
    def new_id(self) -> int:
        self._next_id += 1
        return self._next_id

    def connect(self, src: int, dst: int, prop: str = None):
        self.connections.append((b'OO' if prop is None else b'OP', src, dst, prop))

    def _reg(self, elem: FbxElem, type_str: str, oid: int) -> FbxElem:
        self.objects.append(elem)
        self.obj_counts[type_str] += 1
        return elem

    # ---- Properties70 工具 ----
    @staticmethod
    def _p(props: FbxElem, name: str, type_code: bytes, label: bytes, flag: bytes, values, vt):
        p = props.sub(b'P')
        p.add_str(name)
        p.add_str(type_code)
        p.add_str(label)
        p.add_str(flag)
        if values is not None:
            for v in values:
                getattr(p, vt)(v)

    def p_number(self, props, name, *vals, flag=b'A'):
        self._p(props, name, b'Number', b'', flag, vals, 'add_f64')

    def p_lcl_translation(self, props, name, vals, flag=b'A'):
        self._p(props, name, b'Lcl Translation', b'', flag, vals, 'add_f64')

    def p_lcl_rotation(self, props, name, vals, flag=b'A'):
        self._p(props, name, b'Lcl Rotation', b'', flag, vals, 'add_f64')

    def p_lcl_scaling(self, props, name, vals, flag=b'A'):
        self._p(props, name, b'Lcl Scaling', b'', flag, vals, 'add_f64')

    def p_double(self, props, name, *vals, flag=b''):
        self._p(props, name, b'double', b'Number', flag, vals, 'add_f64')

    def p_integer(self, props, name, v, flag=b''):
        self._p(props, name, b'int', b'Integer', flag, [v], 'add_i32')

    def p_enum(self, props, name, v, flag=b''):
        self._p(props, name, b'enum', b'', flag, [v], 'add_i32')

    def p_string(self, props, name, v, flag=b''):
        self._p(props, name, b'KString', b'', flag, [v], 'add_str')

    def p_timestamp(self, props, name, v, flag=b''):
        self._p(props, name, b'KTime', b'Time', flag, [v], 'add_i64')

    def p_color(self, props, name, rgb, flag=b''):
        self._p(props, name, b'ColorRGB', b'Color', flag, rgb, 'add_f64')

    def p_visibility(self, props, name, v, flag=b''):
        self._p(props, name, b'Visibility', b'', flag, [v], 'add_f64')

    def p_bool(self, props, name, v, flag=b''):
        self._p(props, name, b'bool', b'', flag, [v], 'add_bool')

    # ---- 对象工厂 ----
    def add_geometry_mesh(self, oid: int, name: str):
        e = FbxElem(b'Geometry')
        e.add_i64(oid).add_str(fbx_nc(name, 'Geometry')).add_str('Mesh')
        self._reg(e, 'Geometry', oid)
        return e

    def add_model(self, oid: int, name: str, subtype: str):
        """subtype: 'Mesh' | 'LimbNode' | 'Null'"""
        e = FbxElem(b'Model')
        e.add_i64(oid).add_str(fbx_nc(name, 'Model')).add_str(subtype)
        self._reg(e, 'Model', oid)
        return e

    def add_node_attribute_limb(self, oid: int, name: str):
        e = FbxElem(b'NodeAttribute')
        e.add_i64(oid).add_str(fbx_nc(name, 'NodeAttribute')).add_str('LimbNode')
        self._reg(e, 'NodeAttribute', oid)
        return e

    def add_material(self, oid: int, name: str):
        e = FbxElem(b'Material')
        e.add_i64(oid).add_str(fbx_nc(name, 'Material')).add_str('')
        self._reg(e, 'Material', oid)
        return e

    def add_texture(self, oid: int, name: str):
        e = FbxElem(b'Texture')
        e.add_i64(oid).add_str(fbx_nc(name, 'Texture')).add_str('')
        self._reg(e, 'Texture', oid)
        return e

    def add_video(self, oid: int, name: str):
        e = FbxElem(b'Video')
        e.add_i64(oid).add_str(fbx_nc(name, 'Video')).add_str('Clip')
        self._reg(e, 'Video', oid)
        return e

    def add_deformer(self, oid: int, name: str, subtype: str):
        """subtype: 'Skin' | 'Cluster'"""
        cls = 'Deformer' if subtype == 'Skin' else 'SubDeformer'
        e = FbxElem(b'Deformer')
        e.add_i64(oid).add_str(fbx_nc(name, cls)).add_str(subtype)
        self._reg(e, 'Deformer', oid)
        return e

    def add_pose(self, oid: int, name: str):
        e = FbxElem(b'Pose')
        e.add_i64(oid).add_str(fbx_nc(name, 'Pose')).add_str('BindPose')
        self._reg(e, 'Pose', oid)
        return e

    def add_anim_stack(self, oid: int, name: str):
        e = FbxElem(b'AnimationStack')
        e.add_i64(oid).add_str(fbx_nc(name, 'AnimStack')).add_str('')
        self._reg(e, 'AnimationStack', oid)
        return e

    def add_anim_layer(self, oid: int, name: str):
        e = FbxElem(b'AnimationLayer')
        e.add_i64(oid).add_str(fbx_nc(name, 'AnimLayer')).add_str('')
        self._reg(e, 'AnimationLayer', oid)
        return e

    def add_anim_curve_node(self, oid: int, name: str):
        e = FbxElem(b'AnimationCurveNode')
        e.add_i64(oid).add_str(fbx_nc(name, 'AnimCurveNode')).add_str('')
        self._reg(e, 'AnimationCurveNode', oid)
        return e

    def add_anim_curve(self, oid: int):
        e = FbxElem(b'AnimationCurve')
        e.add_i64(oid).add_str(fbx_nc('', 'AnimCurve')).add_str('')
        self._reg(e, 'AnimationCurve', oid)
        return e

    # ---- 文档输出 ----
    def _header_root(self, root: FbxElem):
        hdr = root.sub(b'FBXHeaderExtension')
        hdr.sub(b'FBXHeaderVersion').add_i32(1003)
        hdr.sub(b'FBXVersion').add_i32(FBX_VERSION)
        hdr.sub(b'EncryptionType').add_i32(0)
        ts = hdr.sub(b'CreationTimeStamp')
        ts.sub(b'Version').add_i32(1000)
        for k, v in (('Year', 1970), ('Month', 1), ('Day', 1), ('Hour', 10),
                     ('Minute', 0), ('Second', 0), ('Millisecond', 0)):
            ts.sub(k.encode()).add_i32(v)
        hdr.sub(b'Creator').add_str('u2f.py Unity->FBX converter')
        si = FbxElem(b'SceneInfo')
        si.add_str(fbx_nc('GlobalInfo', 'SceneInfo')).add_str('UserData')
        si.sub(b'Type').add_str('UserData')
        si.sub(b'Version').add_i32(1000)
        md = si.sub(b'MetaData')
        md.sub(b'Version').add_i32(1000)
        md.sub(b'Title').add_str('')
        md.sub(b'Subject').add_str('')
        md.sub(b'Author').add_str('')
        md.sub(b'Keywords').add_str('')
        md.sub(b'Revision').add_str('')
        md.sub(b'Comment').add_str('')
        p70 = si.sub(b'Properties70')
        self.p_string(p70, 'DocumentUrl', '/foobar.fbx')
        self.p_string(p70, 'SrcDocumentUrl', '/foobar.fbx')
        orig = p70.sub(b'P')
        orig.add_str('Original').add_str(b'Compound').add_str(b'').add_str(b'')
        self.p_string(p70, 'Original|ApplicationVendor', 'u2f')
        self.p_string(p70, 'Original|ApplicationName', 'u2f.py')
        self.p_string(p70, 'Original|ApplicationVersion', '1.0')
        self.p_string(p70, 'Original|DateTime_GMT', '01/01/1970 00:00:00.000')
        self.p_string(p70, 'Original|FileName', '/foobar.fbx')
        hdr.elems.append(si)
        root.sub(b'FileId').add_bytes(FBX_FILE_ID)
        root.sub(b'CreationTime').add_str('1970-01-01 10:00:00:000')
        root.sub(b'Creator').add_str('u2f.py Unity->FBX converter')

        gs = root.sub(b'GlobalSettings')
        gs.sub(b'Version').add_i32(1000)
        p70 = gs.sub(b'Properties70')
        self.p_integer(p70, 'UpAxis', 1)
        self.p_integer(p70, 'UpAxisSign', 1)
        self.p_integer(p70, 'FrontAxis', 2)
        self.p_integer(p70, 'FrontAxisSign', 1)
        self.p_integer(p70, 'CoordAxis', 0)
        self.p_integer(p70, 'CoordAxisSign', 1)
        self.p_integer(p70, 'OriginalUpAxis', -1)
        self.p_integer(p70, 'OriginalUpAxisSign', 1)
        self.p_double(p70, 'UnitScaleFactor', 1.0)
        self.p_double(p70, 'OriginalUnitScaleFactor', 1.0)
        self.p_color(p70, 'AmbientColor', (0.0, 0.0, 0.0))
        self.p_string(p70, 'DefaultCamera', 'Producer Perspective')
        self.p_enum(p70, 'TimeMode', 11)
        self.p_timestamp(p70, 'TimeSpanStart', 0)
        self.p_timestamp(p70, 'TimeSpanStop', FBX_KTIME)
        self.p_double(p70, 'CustomFrameRate', 30.0)

        docs = root.sub(b'Documents')
        docs.sub(b'Count').add_i32(1)
        doc = FbxElem(b'Document')
        doc.add_i64(100001).add_str(self.name).add_str(self.name)
        dp = doc.sub(b'Properties70')
        self._p(dp, 'SourceObject', b'object', b'', b'', None, None)
        self.p_string(dp, 'ActiveAnimStackName', '')
        doc.sub(b'RootNode').add_i64(0)
        docs.elems.append(doc)
        root.sub(b'References')

    def _definitions_root(self, root: FbxElem):
        df = root.sub(b'Definitions')
        df.sub(b'Version').add_i32(100)
        total = 1 + sum(self.obj_counts.values())
        df.sub(b'Count').add_i32(total)
        g = df.sub(b'ObjectType')
        g.add_str('GlobalSettings')
        g.sub(b'Count').add_i32(1)
        for type_str in ('Model', 'Geometry', 'NodeAttribute', 'Material', 'Texture',
                         'Video', 'Deformer', 'Pose', 'AnimationStack', 'AnimationLayer',
                         'AnimationCurveNode', 'AnimationCurve'):
            n = self.obj_counts.get(type_str, 0)
            if n <= 0:
                continue
            o = df.sub(b'ObjectType')
            o.add_str(type_str)
            o.sub(b'Count').add_i32(n)

    def _objects_root(self, root: FbxElem):
        objs = root.sub(b'Objects')
        for elem in self.objects:
            objs.elems.append(elem)

    def _connections_root(self, root: FbxElem):
        cs = root.sub(b'Connections')
        for ctype, src, dst, prop in self.connections:
            c = cs.sub(b'C')
            c.add_str(ctype).add_i64(src).add_i64(dst)
            if prop is not None:
                c.add_str(prop)

    def write(self, path: str):
        root = FbxElem(b'')
        self._header_root(root)
        self._definitions_root(root)
        self._objects_root(root)
        self._connections_root(root)
        root.write_fbx(path)


# ---------------------------------------------------------------------------
# Unity → FBX 转换核心
# ---------------------------------------------------------------------------
class UnityFBXExporter:
    """把一个 UnityPy Environment 中的 模型/贴图/动画 导出到 FBX+PNG。

    策略:
      1. 建立对象索引(obj -> reader), Transform 层级树
      2. 模型单元 = 每个含 Renderer 的 GameObject 回溯到根 Transform 的子树;
         同根合并为一个 FBX
      3. AnimationClip 通过 binding 路径哈希匹配模型单元骨骼, 匹配则并入,
         否则单独导出
      4. Texture2D 全部导出 PNG; Material 引用的贴图嵌入 FBX Video
    """

    def __init__(self, name: str, objects, out_dir: str, opts):
        self.name = sanitize_name(name)
        self.out_dir = out_dir
        self.opts = opts                      # dict: types/verbose/...
        self.report = {'name': name, 'fbx': [], 'textures': 0, 'animations': 0,
                       'meshes': 0, 'bones': 0, 'errors': []}

        # 索引
        self.objs = list(objects)
        self.by_type = defaultdict(list)
        for o in self.objs:
            self.by_type[o.type.name].append(o)
        self.by_pathid = {(o.assets_file.name if getattr(o, 'assets_file', None) else '', o.path_id): o
                          for o in self.objs}

        # 延迟缓存 read() 结果
        self._read_cache = {}
        self._texture_files = {}   # Texture2D obj -> 相对png路径

    # ---- 基础访问 ----
    def read(self, obj):
        if obj not in self._read_cache:
            try:
                self._read_cache[obj] = obj.read()
            except Exception as e:
                self._read_cache[obj] = e
        r = self._read_cache[obj]
        if isinstance(r, Exception):
            raise r
        return r

    def pptr_get(self, pptr):
        """解析 PPtr → (owner_obj_or_None)。"""
        try:
            obj = pptr.deref()
            if obj is not None:
                return obj
        except Exception:
            pass
        try:
            target = pptr.read()
            # 反查 reader: 通过目标对象的 m_Name 无法唯一定位; 尝试 deref 失败则返回 data
            return target
        except Exception:
            return None

    @staticmethod
    def _name_of(data):
        return getattr(data, 'm_Name', None) or getattr(data, 'name', None) or ''

    # ---- Transform 层级 ----
    def build_transform_info(self):
        """返回 {transform_obj: {go, father, children, path}}。"""
        info = {}
        for o in self.by_type.get('Transform', []) + self.by_type.get('RectTransform', []):
            try:
                t = self.read(o)
            except Exception:
                continue
            info[o] = {'data': t, 'go': None, 'father': None, 'children': [], 'path': None}
        for o, rec in info.items():
            t = rec['data']
            try:
                go_obj = self.pptr_get(t.m_GameObject)
                if go_obj is not None and hasattr(go_obj, 'type') and go_obj.type.name == 'GameObject':
                    rec['go'] = go_obj
                    go = self.read(go_obj)
                    rec['go_data'] = go
            except Exception:
                pass
            f = getattr(t, 'm_Father', None)
            if f is not None:
                try:
                    father = f.deref()
                    if father is not None and father in info:
                        rec['father'] = father
                except Exception:
                    pass
        for o, rec in info.items():
            if rec['father'] is not None:
                info[rec['father']]['children'].append(o)
        # 路径
        def calc_path(o):
            rec = info[o]
            if rec['path'] is not None:
                return rec['path']
            go_data = rec.get('go_data')
            my = self._name_of(go_data) if go_data is not None else '?'
            if rec['father'] is None:
                rec['path'] = my
            else:
                rec['path'] = calc_path(rec['father']) + '/' + my
            return rec['path']

        for o in info:
            calc_path(o)
        return info

    # ---- 模型单元划分 ----
    def find_model_units(self, tinfo):
        """返回 [root_transform_obj], 每个含 Renderer 的子树一个根。"""
        roots = {}
        # SkinnedMeshRenderer / MeshRenderer+MeshFilter
        def renderer_mesh(ro):
            try:
                rd = self.read(ro)
            except Exception:
                return None, None
            if ro.type.name == 'SkinnedMeshRenderer':
                return rd.m_Mesh, rd
            if ro.type.name == 'MeshRenderer':
                try:
                    go = self.read(self.pptr_get(rd.m_GameObject))
                    mf_objs = self._components_of(go, ro)
                    for c in mf_objs:
                        if c.type.name == 'MeshFilter':
                            mfd = self.read(c)
                            return mfd.m_Mesh, rd
                except Exception:
                    pass
            return None, rd

        def root_of(transform_obj):
            seen = set()
            cur = transform_obj
            while cur is not None and cur not in seen:
                seen.add(cur)
                f = tinfo[cur]['father']
                if f is None:
                    return cur
                cur = f
            return cur

        # 收集 renderer → 其 mesh PPtr
        renderers = list(self.by_type.get('SkinnedMeshRenderer', [])) + \
            list(self.by_type.get('MeshRenderer', []))
        for ro in renderers:
            mesh_pptr, rd = renderer_mesh(ro)
            if mesh_pptr is None:
                continue
            try:
                go = self.pptr_get(rd.m_GameObject)
            except Exception:
                go = None
            if go is None:
                continue
            try:
                go_data = self.read(go)
                t = self.pptr_get(go_data.m_Transform)
            except Exception:
                continue
            if t not in tinfo:
                continue
            roots[root_of(t)] = True
        return list(roots.keys())

    def _components_of(self, go_data, exclude):
        """GameObject 的组件对象列表。"""
        out = []
        for c in getattr(go_data, 'm_Components', []) or []:
            p = getattr(c, 'component', c)
            try:
                o = p.deref()
                if o is not None and o is not exclude:
                    out.append(o)
            except Exception:
                pass
        return out

    # ---- 贴图导出 ----
    def export_texture(self, tex_obj) -> str:
        """Texture2D → PNG, 返回相对路径(已导出则复用)。"""
        if tex_obj in self._texture_files:
            return self._texture_files[tex_obj]
        try:
            td = self.read(tex_obj)
            if not getattr(td, 'm_Width', 0) or not getattr(td, 'm_Height', 0):
                return None    # 零尺寸纹理(运行时占位)跳过
            img = td.image
            if img is None:
                raise ValueError('无法解码贴图')
            base = sanitize_name(self._name_of(td) or ('texture_%d' % tex_obj.path_id))
            fname = base
            i = 1
            while os.path.exists(os.path.join(self.out_dir, fname + '.png')):
                fname = '%s_%d' % (base, i)
                i += 1
            rel = fname + '.png'
            dst = os.path.join(self.out_dir, rel)
            last_err = None
            for attempt in range(5):     # 抗杀毒/索引服务的间歇性文件锁
                try:
                    img.save(dst)
                    last_err = None
                    break
                except PermissionError as e:
                    last_err = e
                    time.sleep(0.3)
            if last_err is not None:
                import io
                buf = io.BytesIO()
                img.save(buf, format='PNG')
                with open(dst, 'wb') as f:
                    f.write(buf.getvalue())
            self._texture_files[tex_obj] = rel
            self.report['textures'] += 1
            return rel
        except Exception as e:
            self.report['errors'].append('贴图 %s: %r' % (getattr(tex_obj, 'path_id', '?'), e))
            return None

    # ---- 材质导出 ----
    def export_material(self, doc: FbxDoc, mat_obj, mat_cache):
        """Material → FBX Material (+Texture/Video), 返回 material id 或 None。"""
        if mat_obj is None:
            return None
        if mat_obj in mat_cache:
            return mat_cache[mat_obj]
        try:
            md = self.read(mat_obj)
        except Exception as e:
            self.report['errors'].append('材质读取: %r' % e)
            return None
        mname = sanitize_name(self._name_of(md) or 'material')
        mid = doc.new_id()
        mat = doc.add_material(mid, mname)
        mat.sub(b'Version').add_i32(102)
        mat.sub(b'ShadingModel').add_str('Phong')
        mat.sub(b'MultiLayer').add_i32(0)
        p70 = mat.sub(b'Properties70')
        diffuse = (0.8, 0.8, 0.8)
        opacity = 1.0
        shininess = 20.0
        try:
            for key, val in (md.m_SavedProperties.m_Colors or []):
                if key == '_Color':
                    diffuse = (val[0], val[1], val[2])
                    opacity = val[3] if len(val) > 3 else 1.0
            for key, val in (md.m_SavedProperties.m_Floats or []):
                if key in ('_Shininess', '_Glossiness'):
                    shininess = val
        except Exception:
            pass
        doc.p_string(p70, 'ShadingModel', 'Phong')
        doc.p_color(p70, 'DiffuseColor', diffuse)
        doc.p_number(p70, 'DiffuseFactor', 1.0)
        doc.p_color(p70, 'EmissiveColor', (0.0, 0.0, 0.0))
        doc.p_number(p70, 'EmissiveFactor', 0.0)
        doc.p_color(p70, 'AmbientColor', (0.2, 0.2, 0.2))
        doc.p_number(p70, 'AmbientFactor', 0.0)
        doc.p_color(p70, 'TransparentColor', (1.0 - opacity,) * 3)
        doc.p_number(p70, 'TransparencyFactor', 1.0 - opacity)
        doc.p_color(p70, 'SpecularColor', (0.2, 0.2, 0.2))
        doc.p_number(p70, 'SpecularFactor', 0.5)
        doc.p_number(p70, 'Shininess', shininess)
        doc.p_number(p70, 'ShininessExponent', shininess)
        doc.p_color(p70, 'ReflectionColor', (0.0, 0.0, 0.0))
        doc.p_number(p70, 'ReflectionFactor', 0.0)

        # 贴图: _MainTex → DiffuseColor
        try:
            for key, env in (md.m_SavedProperties.m_TexEnvs or []):
                if key not in ('_MainTex', '_BumpMap', '_SpecularMap', '_EmissionMap', '_DetailTex'):
                    continue
                if key != '_MainTex':
                    continue  # 仅主贴图 (其他类型多数 DCC 支持不佳)
                tex_obj = None
                try:
                    tex_obj = env.m_Texture.deref()
                except Exception:
                    pass
                if tex_obj is None or tex_obj.type.name not in ('Texture2D',):
                    continue
                rel = self.export_texture(tex_obj)
                if not rel:
                    continue
                tname = sanitize_name(self._name_of(self.read(tex_obj)) or 'tex')
                tid = doc.new_id()
                tex = doc.add_texture(tid, tname)
                tex.sub(b'Type').add_str('TextureVideoClip')
                tex.sub(b'Version').add_i32(202)
                tex.sub(b'TextureName').add_str(fbx_nc(tname, 'Texture'))
                tex.sub(b'Media').add_str(fbx_nc(tname, 'Video'))
                tex.sub(b'FileName').add_str(rel)
                tex.sub(b'RelativeFilename').add_str(rel)
                tp = tex.sub(b'Properties70')
                doc.p_enum(tp, 'AlphaSource', 2)
                doc.p_enum(tp, 'CurrentMappingType', 0)
                doc.p_enum(tp, 'WrapModeU', 0)
                doc.p_enum(tp, 'WrapModeV', 0)
                doc.p_bool(tp, 'UseMaterial', True)
                doc.p_bool(tp, 'UseMipMap', False)
                # Video (嵌入 PNG)
                vid = doc.new_id()
                video = doc.add_video(vid, tname)
                video.sub(b'Type').add_str('Clip')
                vp = video.sub(b'Properties70')
                doc.p_string(vp, 'Path', rel)
                video.sub(b'UseMipMap').add_i32(0)
                video.sub(b'Filename').add_str(rel)
                video.sub(b'RelativeFilename').add_str(rel)
                try:
                    with open(os.path.join(self.out_dir, rel), 'rb') as f:
                        video.sub(b'Content').add_bytes(f.read())
                except Exception:
                    pass
                doc.connect(tid, mid, 'DiffuseColor')
                doc.connect(vid, tid)
                break
        except Exception as e:
            self.report['errors'].append('材质贴图 %s: %r' % (mname, e))
        mat_cache[mat_obj] = mid
        return mid

    # ---- 骨骼树 Model 节点 ----
    def export_bone_tree(self, doc: FbxDoc, tinfo, root_t, bone_models, bone_only_paths=None):
        """导出 root Transform 子树的全部 Model 节点。
        bone_models: {transform_obj: model_id}; bone_only_paths: None=全部导出,
        否则只导出路径集合内的(骨骼)。返回根 model_id。"""
        def emit(t_obj, parent_id):
            rec = tinfo[t_obj]
            go_data = rec.get('go_data')
            nname = sanitize_name(self._name_of(go_data) if go_data is not None else 'node',
                                  'node_%d' % t_obj.path_id)
            is_bone = bone_only_paths is None or rec['path'] in bone_only_paths
            # 判断该节点是否骨骼: SMR bones 引用 或 全树模式
            t = rec['data']
            px, py, pz = t.m_LocalPosition.x, t.m_LocalPosition.y, t.m_LocalPosition.z
            q = t.m_LocalRotation
            sx, sy, sz = t.m_LocalScale.x, t.m_LocalScale.y, t.m_LocalScale.z
            rx, ry, rz = quat_to_euler_xyz(*unity_quat_mirror(q.x, q.y, q.z, q.w))
            deg = (math.degrees(rx), math.degrees(ry), math.degrees(rz))
            is_limb = t_obj in getattr(self, '_bone_set', set())
            mid = doc.new_id()
            model = doc.add_model(mid, nname, 'LimbNode' if is_limb else 'Null')
            model.sub(b'Version').add_i32(232)
            p70 = model.sub(b'Properties70')
            doc.p_lcl_translation(p70, 'Lcl Translation', (-px, py, pz))
            doc.p_lcl_rotation(p70, 'Lcl Rotation', deg)
            doc.p_lcl_scaling(p70, 'Lcl Scaling', (sx, sy, sz))
            doc.p_visibility(p70, 'Visibility', 1.0)
            doc.p_integer(p70, 'DefaultAttributeIndex', 0)
            doc.p_enum(p70, 'InheritType', 1)
            model.sub(b'MultiLayer').add_i32(0)
            model.sub(b'MultiTake').add_i32(0)
            model.sub(b'Shading').add_char(b'\x01')
            model.sub(b'Culling').add_str('CullingOff')
            if is_limb:
                na = doc.new_id()
                na_elem = doc.add_node_attribute_limb(na, nname)
                na_elem.sub(b'TypeFlags').add_str('Skeleton')
                doc.connect(na, mid)
            doc.connect(mid, parent_id)
            bone_models[t_obj] = mid
            if is_bone or bone_only_paths is None:
                for c in rec['children']:
                    emit(c, mid)
            return mid

        return emit(root_t, 0)

    # ---- Mesh → Geometry + Skin ----
    def export_mesh(self, doc: FbxDoc, renderer_obj, tinfo, bone_models, mat_cache,
                     bind_pose_id_holder):
        """导出 Renderer(SkinnedMeshRenderer/MeshRenderer) 的 Mesh 几何+蒙皮。
        返回 (mesh_obj_or_None, mesh名)。"""
        from UnityPy.helpers.MeshHelper import MeshHandler
        try:
            rd = self.read(renderer_obj)
        except Exception as e:
            self.report['errors'].append('Renderer 读取 %r' % e)
            return None, None
        # mesh PPtr
        mesh_obj = None
        try:
            if renderer_obj.type.name == 'SkinnedMeshRenderer':
                mp = rd.m_Mesh
            else:
                go = self.read(self.pptr_get(rd.m_GameObject))
                mp = None
                for c in self._components_of(go, renderer_obj):
                    if c.type.name == 'MeshFilter':
                        mp = self.read(c).m_Mesh
                        break
            if mp is not None:
                mesh_obj = mp.deref()
        except Exception as e:
            self.report['errors'].append('Mesh PPtr %r' % e)
            return None, None
        if mesh_obj is None or mesh_obj.type.name != 'Mesh':
            return None, None
        # 挂载节点 Model id
        try:
            go = self.read(self.pptr_get(rd.m_GameObject))
            t_obj = self.pptr_get(go.m_Transform)
        except Exception:
            t_obj = None
        if t_obj not in bone_models:
            return None, None
        mesh_model_id = bone_models[t_obj]
        # 材质
        materials_ids = []
        for mpp in (rd.m_Materials or []):
            try:
                mo = mpp.deref()
            except Exception:
                mo = None
            mid = self.export_material(doc, mo, mat_cache) if mo is not None else None
            if mid is not None:
                doc.connect(mid, mesh_model_id)
                materials_ids.append(mid)
        try:
            md = self.read(mesh_obj)
        except Exception as e:
            self.report['errors'].append('Mesh 读取 %r' % e)
            return None, None
        try:
            handler = MeshHandler(md)
            handler.process()
        except Exception as e:
            self.report['errors'].append('Mesh 解码 %r' % e)
            return None, None
        vcount = handler.m_VertexCount
        if not vcount or not handler.m_Vertices:
            return None, None
        verts = handler.m_Vertices
        normals = handler.m_Normals or []
        uvs = handler.m_UV0 or []
        try:
            submeshes = handler.get_triangles()
        except Exception as e:
            self.report['errors'].append('三角形解码 %r' % e)
            return None, None
        if not any(sm for sm in submeshes):
            return None, None

        mname = sanitize_name(self._name_of(md) or 'mesh_%d' % mesh_obj.path_id)
        gid = doc.new_id()
        geom = doc.add_geometry_mesh(gid, mname)
        geom.sub(b'GeometryVersion').add_i32(124)
        # 顶点 (x 取反)
        va = []
        for v in verts:
            va.extend((-v[0], v[1], v[2]))
        geom.sub(b'Vertices').add_f64_array(va)
        # 三角形索引 (Unity 顺时针 → FBX 逆时针: 反转绕序; 多边形最后索引取反)
        poly_idx = []
        face_mats = []
        for si, sm in enumerate(submeshes):
            if not sm:
                continue
            mat_id = materials_ids[si] if si < len(materials_ids) else None
            for face in sm:
                if len(face) == 3:
                    a, b, c = face
                    poly_idx.extend((a, c, ~b))
                    face_mats.append(si)
                else:
                    fl = list(face)
                    fl.reverse()
                    for k, idx in enumerate(fl):
                        poly_idx.append(~idx if k == len(fl) - 1 else idx)
                    face_mats.append(si)
        geom.sub(b'PolygonVertexIndex').add_i32_array(poly_idx)
        geom.sub(b'Edges').add_i32_array([])
        # 法线 (per-vertex, ByVertice/Direct; x 取反)
        if normals and len(normals) == vcount:
            na = []
            for n in normals:
                na.extend((-n[0], n[1], n[2]))
            lay = geom.sub(b'LayerElementNormal')
            lay.add_i32(0)
            lay.sub(b'Version').add_i32(101)
            lay.sub(b'Name').add_str('')
            lay.sub(b'MappingInformationType').add_str('ByVertice')
            lay.sub(b'ReferenceInformationType').add_str('Direct')
            lay.sub(b'Normals').add_f64_array(na)
        # UV (per-vertex; ByPolygonVertex + IndexToDirect)
        if uvs and len(uvs) == vcount:
            ua = []
            for uv in uvs:
                ua.extend((uv[0], uv[1]))
            uv_idx = []
            for si, sm in enumerate(submeshes):
                if not sm:
                    continue
                for face in sm:
                    if len(face) == 3:
                        a, b, c = face
                        uv_idx.extend((a, c, b))
                    else:
                        fl = list(face)
                        fl.reverse()
                        uv_idx.extend(fl)
            lay = geom.sub(b'LayerElementUV')
            lay.add_i32(0)
            lay.sub(b'Version').add_i32(101)
            lay.sub(b'Name').add_str('UVMap')
            lay.sub(b'MappingInformationType').add_str('ByPolygonVertex')
            lay.sub(b'ReferenceInformationType').add_str('IndexToDirect')
            lay.sub(b'UV').add_f64_array(ua)
            lay.sub(b'UVIndex').add_i32_array(uv_idx)
        # 材质槽
        if len(submeshes) > 1:
            lay = geom.sub(b'LayerElementMaterial')
            lay.add_i32(0)
            lay.sub(b'Version').add_i32(101)
            lay.sub(b'Name').add_str('')
            lay.sub(b'MappingInformationType').add_str('ByPolygon')
            lay.sub(b'ReferenceInformationType').add_str('IndexToDirect')
            lay.sub(b'Materials').add_i32_array(face_mats)
        # Layer 目录
        layer = geom.sub(b'Layer')
        layer.add_i32(0)
        layer.sub(b'Version').add_i32(100)
        if normals and len(normals) == vcount:
            le = layer.sub(b'LayerElement')
            le.sub(b'Type').add_str('LayerElementNormal')
            le.sub(b'TypedIndex').add_i32(0)
        if uvs and len(uvs) == vcount:
            le = layer.sub(b'LayerElement')
            le.sub(b'Type').add_str('LayerElementUV')
            le.sub(b'TypedIndex').add_i32(0)
        if len(submeshes) > 1:
            le = layer.sub(b'LayerElement')
            le.sub(b'Type').add_str('LayerElementMaterial')
            le.sub(b'TypedIndex').add_i32(0)

        doc.connect(gid, mesh_model_id)
        self.report['meshes'] += 1

        # ---- 蒙皮 (仅 SkinnedMeshRenderer) ----
        if renderer_obj.type.name == 'SkinnedMeshRenderer':
            self._export_skin(doc, renderer_obj, rd, mesh_obj, handler, tinfo, gid,
                              bone_models, bind_pose_id_holder, mesh_model_id)
        return mesh_obj, mname

    @staticmethod
    def _mat16_to_row(bp_raw):
        if isinstance(bp_raw, (list, tuple)):
            return [float(x) for x in bp_raw]
        return [float(bp_raw.e00), float(bp_raw.e01), float(bp_raw.e02), float(bp_raw.e03),
                float(bp_raw.e10), float(bp_raw.e11), float(bp_raw.e12), float(bp_raw.e13),
                float(bp_raw.e20), float(bp_raw.e21), float(bp_raw.e22), float(bp_raw.e23),
                float(bp_raw.e30), float(bp_raw.e31), float(bp_raw.e32), float(bp_raw.e33)]

    def _export_skin(self, doc, renderer_obj, rd, mesh_obj, handler, tinfo, gid,
                     bone_models, bind_pose_id_holder, mesh_model_id):
        md = self.read(mesh_obj)
        bind_poses = getattr(handler, 'm_BindPose', None) or getattr(md, 'm_BindPose', None) or []
        bone_indices = handler.m_BoneIndices or []
        bone_weights = handler.m_BoneWeights or []
        bones = []
        for bp in (rd.m_Bones or []):
            try:
                bt = bp.deref()
            except Exception:
                bt = None
            bones.append(bt if bt in tinfo else None)
        if not bind_poses or not bone_indices or not any(b is not None for b in bones):
            return
        identity = [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1]

        skin_id = doc.new_id()
        skin = doc.add_deformer(skin_id, self._name_of(md) or 'skin', 'Skin')
        skin.sub(b'Version').add_i32(101)
        skin.sub(b'Link_DeformAcuracy').add_f64(50.0)
        doc.connect(skin_id, gid)

        # 按骨骼聚合 (vertex_index, weight)
        per_bone = defaultdict(list)
        for vi, (idx4, w4) in enumerate(zip(bone_indices, bone_weights)):
            for bi, w in zip(idx4, w4):
                if w > 0.0 and 0 <= bi < len(bones):
                    per_bone[bi].append((vi, w))
        # BindPose (Pose)
        pose_id = doc.new_id()
        pose = doc.add_pose(pose_id, self._name_of(md) or 'bindpose')
        pose.sub(b'Type').add_str('BindPose')
        pose.sub(b'Version').add_i32(100)
        pose.sub(b'NbPoseNodes').add_i32(1 + len([b for b in bones if b is not None]))
        pn = pose.sub(b'PoseNode')
        pn.sub(b'Node').add_i64(mesh_model_id)
        pn.sub(b'Matrix').add_f64_array(identity)
        doc.connect(pose_id, 0)
        bind_pose_id_holder.append(pose_id)
        # 每骨骼 Cluster
        for bi, bt in enumerate(bones):
            if bt is None or bi >= len(bind_poses) or bt not in bone_models:
                continue
            bone_model_id = bone_models[bt]
            rec = tinfo[bt]
            bone_name = sanitize_name(self._name_of(rec.get('go_data')) or 'bone')
            cidx = [vi for vi, _ in per_bone.get(bi, [])]
            cwt = [w for _, w in per_bone.get(bi, [])]
            cl_id = doc.new_id()
            cl = doc.add_deformer(cl_id, bone_name, 'Cluster')
            cl.sub(b'Version').add_i32(100)
            ud = cl.sub(b'UserData')
            ud.add_str('').add_str('')
            if cidx:
                cl.sub(b'Indexes').add_i32_array(cidx)
                cl.sub(b'Weights').add_f64_array(cwt)
            # Unity bindPose(行主序, mesh→bone空间) → FBX: TransformLink = X·M·X
            # (TransformLink 即骨骼世界矩阵的逆=蒙皮矩阵), Transform = inv(TransformLink)·meshWorld(I)
            m = mirror_matrix(self._mat16_to_row(bind_poses[bi]))
            m_inv = mat_inverse(m) or identity
            cl.sub(b'Transform').add_f64_array(m_inv)
            cl.sub(b'TransformLink').add_f64_array(m)
            doc.connect(cl_id, skin_id)
            doc.connect(bone_model_id, cl_id)   # FBX 标准: Bone Model(src) -> Cluster(dst)
            # PoseNode
            pn = pose.sub(b'PoseNode')
            pn.sub(b'Node').add_i64(bone_model_id)
            pn.sub(b'Matrix').add_f64_array(m)

    # ------------------------------------------------------------------
    # 动画导出
    # ------------------------------------------------------------------
    @staticmethod
    def binding_curve_count(binding):
        """GenericBinding 占用的曲线数 (AssetStudio FindBinding 规格)。"""
        type_id = binding.typeID if binding.typeID is not None else binding.classID
        if type_id == UNITY_TRANSFORM_CLASSID:
            if binding.attribute in (ATTR_POSITION, ATTR_SCALE, ATTR_EULER):
                return 3
            if binding.attribute == ATTR_ROTATION:
                return 4
            return 1
        return 1

    @classmethod
    def find_binding(cls, bindings, index):
        curves = 0
        for b in bindings:
            curves += cls.binding_curve_count(b)
            if curves > index:
                return b
        return None

    @staticmethod
    def read_streamed_frames(data_u32):
        """StreamedClip.data (u32 数组) → [ {time, keys:[(index,value)]} ]。
        布局: 每帧 [time_u32bits, numKeys, (index_i32, coeff0..3_f32)*numKeys]。"""
        frames = []
        buf = struct.pack('<%dI' % len(data_u32), *data_u32)
        off = 0
        n = len(buf)
        while off + 8 <= n:
            time, = struct.unpack_from('<f', buf, off)
            off += 4
            num_keys, = struct.unpack_from('<i', buf, off)
            off += 4
            if num_keys < 0 or off + num_keys * 20 > n:
                break
            keys = []
            for _ in range(num_keys):
                idx, c0, c1, c2, c3 = struct.unpack_from('<i4f', buf, off)
                off += 20
                keys.append((idx, c3))  # value = coeff[3]
            frames.append((time, keys))
        return frames

    def _bone_set_for_unit(self, tinfo, unit_root):
        """该模型单元的骨骼 Transform 集合 (SMR bones 引用的) + 全部树节点路径哈希。"""
        bones = set()

        def walk(t):
            bones.add(t)
            for c in tinfo[t]['children']:
                walk(c)

        if unit_root is not None:
            walk(unit_root)
        return bones

    def _paths_hash_for_unit(self, tinfo, unit_root):
        """根子树内所有 Transform 路径(含后缀变体)的 CRC32 哈希集。"""
        paths = []
        rec = tinfo.get(unit_root)
        if rec is None:
            return set()
        stack = [unit_root]
        while stack:
            t = stack.pop()
            paths.append(tinfo[t]['path'])
            stack.extend(tinfo[t]['children'])
        hashes = set()
        for p in paths:
            hashes.add(path_crc32(p))
            # 后缀变体 (相对子根的动画路径)
            sub = p
            while '/' in sub:
                sub = sub.split('/', 1)[1]
                hashes.add(path_crc32(sub))
        return hashes

    def clip_matches_unit(self, clip_data, unit_hashes):
        """clip 的 binding 路径哈希是否与模型单元路径哈希有交集。
        path=0(空路径, humanoid 根运动) 视为匹配含骨骼的单元(返回 'root' 标记)。"""
        found = False
        try:
            cbc = clip_data.m_ClipBindingConstant
            for b in (cbc.genericBindings or []):
                type_id = b.typeID if b.typeID is not None else b.classID
                if type_id != UNITY_TRANSFORM_CLASSID:
                    continue
                if b.path == 0:
                    found = True       # 根运动曲线
                elif b.path in unit_hashes:
                    return True
        except Exception:
            pass
        if found:
            return 'root'
        # legacy: path 字符串匹配
        for curves in (getattr(clip_data, 'm_PositionCurves', None) or [],
                       getattr(clip_data, 'm_RotationCurves', None) or [],
                       getattr(clip_data, 'm_ScaleCurves', None) or []):
            for c in curves:
                p = getattr(c, 'path', None)
                if p and (path_crc32(p) in unit_hashes or p in unit_hashes):
                    return True
        return False

    def export_animation(self, doc: FbxDoc, clip_obj, tinfo, bone_models, path_to_model,
                         root_path=None):
        """AnimationClip → AnimationStack/Layer/CurveNode/Curve。返回 True 若有曲线。"""
        try:
            cd = self.read(clip_obj)
        except Exception as e:
            self.report['errors'].append('AnimationClip 读取 %r' % e)
            return False
        cname = sanitize_name(self._name_of(cd) or 'clip_%d' % clip_obj.path_id)
        # path → (model_id, T曲线keys, R曲线keys, S曲线keys)
        tracks = {}

        def track_of(path):
            mid = path_to_model.get(path)
            if mid is None:
                return None
            if path not in tracks:
                tracks[path] = {'id': mid, 'T': [], 'R': [], 'S': []}
            return tracks[path]

        def add_key(path, kind, time, value3):
            tr = track_of(path)
            if tr is not None:
                tr[kind].append((time, value3))

        def push_quat(path, t, q):
            rx, ry, rz = quat_to_euler_xyz(*unity_quat_mirror(*q))
            add_key(path, 'R', t, (math.degrees(rx), math.degrees(ry), math.degrees(rz)))

        legacy = getattr(cd, 'm_Legacy', 0)
        if legacy:
            # ---- legacy 曲线 ----
            for pc in (cd.m_PositionCurves or []):
                for k in (pc.curve.m_Curve or []):
                    v = k.value
                    add_key(pc.path, 'T', k.time, (-v.x, v.y, v.z))
            for rc in (cd.m_RotationCurves or []):
                for k in (rc.curve.m_Curve or []):
                    q = k.value
                    push_quat(rc.path, k.time, (q.x, q.y, q.z, q.w))
            for sc in (cd.m_ScaleCurves or []):
                for k in (sc.curve.m_Curve or []):
                    v = k.value
                    add_key(sc.path, 'S', k.time, (v.x, v.y, v.z))
            for ec in (getattr(cd, 'm_EulerCurves', None) or []):
                for k in (ec.curve.m_Curve or []):
                    v = k.value
                    add_key(ec.path, 'R', k.time, (v.x, -v.y, -v.z))
            start, stop = 0.0, 0.0
            for kind in ('T', 'R', 'S'):
                for tr in tracks.values():
                    if tr[kind]:
                        stop = max(stop, max(t for t, _ in tr[kind]))
        else:
            # ---- Mechanim: streamed + dense + constant ----
            mc = getattr(cd, 'm_MuscleClip', None)
            cbc = getattr(cd, 'm_ClipBindingConstant', None)
            if mc is None or cbc is None:
                return False
            bindings = cbc.genericBindings or []
            clip = mc.m_Clip.data if hasattr(mc.m_Clip, 'data') else mc.m_Clip
            start, stop = float(mc.m_StartTime or 0.0), float(mc.m_StopTime or 0.0)

            def emit_curve_data(global_index, time, values, offset):
                """ReadCurveData 规格: 按 binding 展开曲线值。返回消耗的曲线数。"""
                b = self.find_binding(bindings, global_index)
                if b is None:
                    return 1
                type_id = b.typeID if b.typeID is not None else b.classID
                path = self._hash_to_path.get(b.path, None)
                if path is None and b.path == 0 and root_path:
                    path = root_path    # 根运动: 空路径 = 动画所在根
                if type_id == UNITY_TRANSFORM_CLASSID:
                    if path is None:
                        return self.binding_curve_count(b)
                    if b.attribute == ATTR_POSITION:
                        x, y, z = values[offset], values[offset + 1], values[offset + 2]
                        add_key(path, 'T', time, (-x, y, z))
                        return 3
                    if b.attribute == ATTR_ROTATION:
                        qx, qy, qz, qw = values[offset:offset + 4]
                        push_quat(path, time, (qx, qy, qz, qw))
                        return 4
                    if b.attribute == ATTR_SCALE:
                        x, y, z = values[offset], values[offset + 1], values[offset + 2]
                        add_key(path, 'S', time, (x, y, z))
                        return 3
                    if b.attribute == ATTR_EULER:
                        x, y, z = values[offset], values[offset + 1], values[offset + 2]
                        add_key(path, 'R', time, (x, -y, -z))
                        return 3
                    return 1
                # 其他 (Animator 参数 / blendshape / material) 不导出到 FBX 骨骼
                return 1

            # 1) streamed: 每帧 keys 按全局曲线索引排列; 同 binding 的分量连续,
            #    从帧值数组顺序读取 (AssetStudio 规格跳过首末帧)
            stream_count = 0
            try:
                stream_count = int(clip.m_StreamedClip.curveCount or 0)
                frames = self.read_streamed_frames(clip.m_StreamedClip.data or [])
                if len(frames) > 2:
                    for time, keys in frames[1:-1]:
                        vals = [v for _, v in keys]
                        ki = 0
                        while ki < len(keys):
                            consumed = emit_curve_data(keys[ki][0], time, vals, ki)
                            ki += max(1, consumed)
            except Exception as e:
                self.report['errors'].append('streamed 动画 %s: %r' % (cname, e))
            # 2) dense
            try:
                dc = clip.m_DenseClip
                dense_count = int(dc.m_CurveCount or 0)
                for fi in range(int(dc.m_FrameCount or 0)):
                    time = float(dc.m_BeginTime or 0.0) + fi / float(dc.m_SampleRate or 30.0)
                    base = fi * dense_count
                    ci = 0
                    while ci < dense_count:
                        consumed = emit_curve_data(stream_count + ci, time,
                                                   dc.m_SampleArray, base + ci)
                        ci += max(1, consumed)
            except Exception as e:
                self.report['errors'].append('dense 动画 %s: %r' % (cname, e))
            # 3) constant (两个时间点: 0 与 stop)
            try:
                cc = getattr(clip, 'm_ConstantClip', None)
                if cc is not None and cc.data:
                    for t in (0.0, stop):
                        ci = 0
                        cdata = cc.data
                        while ci < len(cdata):
                            consumed = emit_curve_data(stream_count + dense_count + ci,
                                                       t, cdata, ci)
                            ci += max(1, consumed)
            except Exception as e:
                self.report['errors'].append('constant 动画 %s: %r' % (cname, e))

        # 有曲线才写 Stack
        has_any = any(tr[k] for tr in tracks.values() for k in ('T', 'R', 'S'))
        if not has_any:
            return False
        stack_id = doc.new_id()
        stack = doc.add_anim_stack(stack_id, cname)
        start_k = int(start * FBX_KTIME)
        stop_k = int(stop * FBX_KTIME) if stop > start else int((stop + 0.001) * FBX_KTIME)
        sp = stack.sub(b'Properties70')
        doc.p_timestamp(sp, 'LocalStart', start_k, flag=b'A')
        doc.p_timestamp(sp, 'LocalStop', stop_k, flag=b'A')
        doc.p_timestamp(sp, 'ReferenceStart', start_k, flag=b'A')
        doc.p_timestamp(sp, 'ReferenceStop', stop_k, flag=b'A')

        layer_id = doc.new_id()
        doc.add_anim_layer(layer_id, cname)
        doc.connect(layer_id, stack_id)

        for path, tr in tracks.items():
            for kind, prop_name, axis_names in (('T', 'Lcl Translation', ('d|X', 'd|Y', 'd|Z')),
                                                ('R', 'Lcl Rotation', ('d|X', 'd|Y', 'd|Z')),
                                                ('S', 'Lcl Scaling', ('d|X', 'd|Y', 'd|Z'))):
                keys = tr[kind]
                if not keys:
                    continue
                keys.sort(key=lambda kv: kv[0])
                cn_id = doc.new_id()
                cn = doc.add_anim_curve_node(cn_id, '%s %s' % (path.split('/')[-1], kind))
                cnp = cn.sub(b'Properties70')
                for ai, an in enumerate(axis_names):
                    doc.p_number(cnp, an, keys[0][1][ai], flag=b'A')
                doc.connect(cn_id, layer_id)
                doc.connect(cn_id, tr['id'], prop_name)
                for ai, an in enumerate(axis_names):
                    ktimes = [int(t * FBX_KTIME) for t, _ in keys]
                    kvals = [v[ai] for _, v in keys]
                    if all(abs(v) < 1e38 for v in kvals):
                        cv_id = doc.new_id()
                        cv = doc.add_anim_curve(cv_id)
                        cv.sub(b'Default').add_f64(kvals[0])
                        cv.sub(b'KeyVer').add_i32(4008)
                        cv.sub(b'KeyTime').add_i64_array(ktimes)
                        cv.sub(b'KeyValueFloat').add_f32_array(kvals)
                        cv.sub(b'KeyAttrFlags').add_i32_array([2])       # linear
                        cv.sub(b'KeyAttrDataFloat').add_f32_array(
                            [0.0, 0.0, 9.419963346924634e-30, 0.0])
                        cv.sub(b'KeyAttrRefCount').add_i32_array([len(ktimes)])
                        doc.connect(cv_id, cn_id, an)
        self.report['animations'] += 1
        return True

    # ------------------------------------------------------------------
    # 主流程
    # ------------------------------------------------------------------
    def process(self):
        want = self.opts.get('types', ('model', 'texture', 'animation'))
        # 全局路径哈希表
        tinfo = self.build_transform_info()
        self._hash_to_path = {}
        for rec in tinfo.values():
            p = rec['path']
            self._hash_to_path[path_crc32(p)] = p
            sub = p
            while '/' in sub:
                sub = sub.split('/', 1)[1]
                self._hash_to_path[path_crc32(sub)] = sub

        # 贴图
        if 'texture' in want:
            for o in self.by_type.get('Texture2D', []):
                self.export_texture(o)

        if 'model' not in want:
            return self.report

        # 模型单元
        unit_roots = self.find_model_units(tinfo)
        used_clips = set()
        used_meshes = set()
        unit_names = {}
        self._used_fbx_files = set()   # 小写集合: Windows 大小写不敏感防覆盖

        def unique_fname(base):
            fname = base
            i = 1
            while (fname + '.fbx').lower() in self._used_fbx_files:
                fname = '%s_%d' % (base, i)
                i += 1
            self._used_fbx_files.add((fname + '.fbx').lower())
            return fname
        for unit_root in unit_roots:
            rec = tinfo.get(unit_root)
            if rec is None:
                continue
            base = sanitize_name(rec['path'].split('/')[-1] or 'model', 'model')
            fname = unique_fname(base)
            unit_names[unit_root] = fname
            doc = FbxDoc(fname)
            bone_models = {}
            # LimbNode 集合 = SMR bones
            bone_set = set()
            renderers = self._unit_renderers(tinfo, unit_root)
            for ro in renderers:
                if ro.type.name == 'SkinnedMeshRenderer':
                    try:
                        rd = self.read(ro)
                        for bp in (rd.m_Bones or []):
                            try:
                                bt = bp.deref()
                                if bt in tinfo:
                                    bone_set.add(bt)
                            except Exception:
                                pass
                    except Exception:
                        pass
            self._bone_set = bone_set
            # 骨骼树 (全部树节点都导出, 保证父子链完整)
            self.export_bone_tree(doc, tinfo, unit_root, bone_models, bone_only_paths=None)
            path_to_model = {tinfo[t]['path']: mid for t, mid in bone_models.items()}
            # mesh
            mat_cache = {}
            bph = []
            for ro in renderers:
                mobj, _ = self.export_mesh(doc, ro, tinfo, bone_models, mat_cache, bph)
                if mobj is not None:
                    used_meshes.add(mobj)
            # 动画匹配
            if 'animation' in want:
                unit_hashes = self._paths_hash_for_unit(tinfo, unit_root)
                for co in self.by_type.get('AnimationClip', []):
                    if co in used_clips:
                        continue
                    try:
                        cd = self.read(co)
                    except Exception:
                        continue
                    if self.clip_matches_unit(cd, unit_hashes):
                        if self.export_animation(doc, co, tinfo, bone_models, path_to_model,
                                                  root_path=tinfo[unit_root]['path']):
                            used_clips.add(co)
            # 写文件
            has_content = doc.obj_counts.get('Geometry', 0) > 0 or \
                doc.obj_counts.get('AnimationStack', 0) > 0
            if has_content:
                fbx_path = os.path.join(self.out_dir, fname + '.fbx')
                doc.write(fbx_path)
                self.report['fbx'].append({'file': fname + '.fbx',
                                           'meshes': doc.obj_counts.get('Geometry', 0),
                                           'bones': len(bone_set),
                                           'animations': doc.obj_counts.get('AnimationStack', 0)})
        # 孤儿 Mesh (无 Renderer 引用, 如 Sprite 附属网格): 导出静态 FBX
        for mo in self.by_type.get('Mesh', []):
            if mo in used_meshes:
                continue
            rep = self._export_orphan_mesh(mo)
            if rep:
                self.report['fbx'].append(rep)
        # 未匹配动画提示
        for co in self.by_type.get('AnimationClip', []):
            if co not in used_clips:
                try:
                    cd = self.read(co)
                    has_tr = False
                    cbc = getattr(cd, 'm_ClipBindingConstant', None)
                    for b in (cbc.genericBindings or []) if cbc else []:
                        if (b.typeID if b.typeID is not None else b.classID) == UNITY_TRANSFORM_CLASSID:
                            has_tr = True
                            break
                    if not has_tr:
                        self.report['errors'].append(
                            '动画 %s: Humanoid muscle clip (曲线作用于 Avatar 肌肉, 无骨骼路径绑定), 跳过'
                            % self._name_of(cd))
                    else:
                        self.report['errors'].append(
                            '动画 %s: 路径哈希与模型单元无交集, 跳过' % self._name_of(cd))
                except Exception:
                    pass
        return self.report

    def _unit_renderers(self, tinfo, unit_root):
        """unit 子树中的 Renderer 对象列表。"""
        out = []
        stack = [unit_root]
        while stack:
            t = stack.pop()
            rec = tinfo[t]
            go = rec.get('go_data')
            if go is not None:
                try:
                    for c in self._components_of(go, None):
                        if c.type.name in ('SkinnedMeshRenderer', 'MeshRenderer'):
                            out.append(c)
                except Exception:
                    pass
            stack.extend(rec['children'])
        return out

    def _export_orphan_mesh(self, mesh_obj):
        """无 Renderer 引用的 Mesh → 单几何静态 FBX。"""
        from UnityPy.helpers.MeshHelper import MeshHandler
        try:
            md = self.read(mesh_obj)
            handler = MeshHandler(md)
            handler.process()
        except Exception as e:
            self.report['errors'].append('孤儿Mesh %r' % e)
            return None
        vc = handler.m_VertexCount
        if not vc or not handler.m_Vertices:
            return None
        try:
            submeshes = handler.get_triangles()
        except Exception:
            return None
        if not any(sm for sm in submeshes):
            return None
        mname = sanitize_name(self._name_of(md) or 'mesh_%d' % mesh_obj.path_id)
        if not hasattr(self, '_used_fbx_files'):
            self._used_fbx_files = set()
        fname = mname
        i = 1
        while (fname + '.fbx').lower() in self._used_fbx_files:
            fname = '%s_%d' % (mname, i)
            i += 1
        self._used_fbx_files.add((fname + '.fbx').lower())
        doc = FbxDoc(fname)
        model_id = doc.new_id()
        model = doc.add_model(model_id, mname, 'Mesh')
        model.sub(b'Version').add_i32(232)
        p70 = model.sub(b'Properties70')
        doc.p_lcl_translation(p70, 'Lcl Translation', (0.0, 0.0, 0.0))
        doc.p_lcl_rotation(p70, 'Lcl Rotation', (0.0, 0.0, 0.0))
        doc.p_lcl_scaling(p70, 'Lcl Scaling', (1.0, 1.0, 1.0))
        doc.p_visibility(p70, 'Visibility', 1.0)
        doc.p_integer(p70, 'DefaultAttributeIndex', 0)
        doc.p_enum(p70, 'InheritType', 1)
        model.sub(b'MultiLayer').add_i32(0)
        model.sub(b'MultiTake').add_i32(0)
        model.sub(b'Shading').add_char(b'\x01')
        model.sub(b'Culling').add_str('CullingOff')
        doc.connect(model_id, 0)

        gid = doc.new_id()
        geom = doc.add_geometry_mesh(gid, mname)
        geom.sub(b'GeometryVersion').add_i32(124)
        va = []
        for v in handler.m_Vertices:
            va.extend((-v[0], v[1], v[2]))
        geom.sub(b'Vertices').add_f64_array(va)
        poly_idx = []
        for sm in submeshes:
            for face in sm:
                if len(face) == 3:
                    a, b, c = face
                    poly_idx.extend((a, c, ~b))
        if not poly_idx:
            return None
        geom.sub(b'PolygonVertexIndex').add_i32_array(poly_idx)
        geom.sub(b'Edges').add_i32_array([])
        normals = handler.m_Normals or []
        uvs = handler.m_UV0 or []
        if normals and len(normals) == vc:
            na = []
            for n in normals:
                na.extend((-n[0], n[1], n[2]))
            lay = geom.sub(b'LayerElementNormal')
            lay.add_i32(0)
            lay.sub(b'Version').add_i32(101)
            lay.sub(b'Name').add_str('')
            lay.sub(b'MappingInformationType').add_str('ByVertice')
            lay.sub(b'ReferenceInformationType').add_str('Direct')
            lay.sub(b'Normals').add_f64_array(na)
        if uvs and len(uvs) == vc:
            ua = []
            for uv in uvs:
                ua.extend((uv[0], uv[1]))
            uv_idx = []
            for sm in submeshes:
                for face in sm:
                    if len(face) == 3:
                        a, b, c = face
                        uv_idx.extend((a, c, b))
            lay = geom.sub(b'LayerElementUV')
            lay.add_i32(0)
            lay.sub(b'Version').add_i32(101)
            lay.sub(b'Name').add_str('UVMap')
            lay.sub(b'MappingInformationType').add_str('ByPolygonVertex')
            lay.sub(b'ReferenceInformationType').add_str('IndexToDirect')
            lay.sub(b'UV').add_f64_array(ua)
            lay.sub(b'UVIndex').add_i32_array(uv_idx)
        layer = geom.sub(b'Layer')
        layer.add_i32(0)
        layer.sub(b'Version').add_i32(100)
        if normals and len(normals) == vc:
            le = layer.sub(b'LayerElement')
            le.sub(b'Type').add_str('LayerElementNormal')
            le.sub(b'TypedIndex').add_i32(0)
        if uvs and len(uvs) == vc:
            le = layer.sub(b'LayerElement')
            le.sub(b'Type').add_str('LayerElementUV')
            le.sub(b'TypedIndex').add_i32(0)
        doc.connect(gid, model_id)
        doc.write(os.path.join(self.out_dir, fname + '.fbx'))
        self.report['meshes'] += 1
        return {'file': fname + '.fbx', 'meshes': 1, 'bones': 0, 'animations': 0}


# ---------------------------------------------------------------------------
# FBX 二进制读取器: 提取内嵌贴图 (Video 节点 Content)
# ---------------------------------------------------------------------------
def _fbx_read_props(data: bytes, p: int, props_len: int):
    """解析属性列表 → [(type_code, value)]。"""
    end = p + props_len
    props = []
    while p < end:
        tc = data[p]
        p += 1
        if tc == 0x49:      # int32
            props.append(('I', struct.unpack_from('<i', data, p)[0])); p += 4
        elif tc == 0x4C:    # int64
            props.append(('L', struct.unpack_from('<q', data, p)[0])); p += 8
        elif tc == 0x59:    # int16
            props.append(('Y', struct.unpack_from('<h', data, p)[0])); p += 2
        elif tc == 0x5A:    # int8
            props.append(('Z', data[p])); p += 1
        elif tc == 0x44:    # float64
            props.append(('D', struct.unpack_from('<d', data, p)[0])); p += 8
        elif tc == 0x46:    # float32
            props.append(('F', struct.unpack_from('<f', data, p)[0])); p += 4
        elif tc == 0x42:    # bool
            props.append(('B', data[p])); p += 1
        elif tc == 0x43:    # char
            props.append(('C', data[p:p + 1])); p += 1
        elif tc in (0x53, 0x52):   # string / raw bytes
            ln = struct.unpack_from('<I', data, p)[0]
            p += 4
            props.append(('S' if tc == 0x53 else 'R', data[p:p + ln]))
            p += ln
        elif tc in (0x69, 0x6C, 0x66, 0x64, 0x62, 0x63):  # 数组
            _ln, enc, clen = struct.unpack_from('<3I', data, p)
            p += 12 + clen
            props.append((chr(tc), None))
        else:
            break
    return props


def _fbx_walk(data: bytes, pos: int, end: int, cb, depth=0):
    """递归遍历 FBX 二进制节点。自动识别 7.4 (u32 偏移) / 7.5+ (u64 偏移)。"""
    while pos + 13 <= end:
        end_offset, num_props, props_len = struct.unpack_from('<3I', data, pos)
        if end_offset == 0 or end_offset > len(data):
            break
        name_len = data[pos + 12]
        name = data[pos + 13:pos + 13 + name_len]
        p = pos + 13 + name_len
        props_end = p + props_len
        if props_end > end_offset:
            break
        cb(name, data, p, props_len, num_props, depth)
        _fbx_walk(data, props_end, end_offset, cb, depth + 1)
        pos = end_offset


def fbx_extract_embedded_textures(fbx_path: str, out_dir: str,
                                  seen_hashes=None, prefix=None):
    """提取 FBX 内嵌贴图 (Video/Content) → PNG/JPG 文件。
    支持 FBX 7.4 (u32 节点头) 与 7.5+ (u64 节点头) 双格式。
    返回 [(显示名, 保存路径或None, 字节数)]，按内容 sha1 去重。"""
    import hashlib
    results = []
    own_seen = seen_hashes is None
    if own_seen:
        seen_hashes = set()
    os.makedirs(out_dir, exist_ok=True)
    data = open(fbx_path, 'rb').read()
    if not data.startswith(b'Kaydara FBX Binary'):
        return results
    version = struct.unpack_from('<I', data, 23)[0]
    big = version >= 7500           # 7.5+: 节点头 3*u64 + 名长 u8
    hdr = 24 if big else 12
    sentinel = hdr + 1

    found = []

    def walk(pos, end):
        while pos + hdr + 1 <= end:
            if big:
                end_offset, num_props, props_len = struct.unpack_from('<3Q', data, pos)
            else:
                end_offset, num_props, props_len = struct.unpack_from('<3I', data, pos)
            if end_offset == 0 or end_offset > len(data):
                break
            name_len = data[pos + hdr]
            name = data[pos + hdr + 1:pos + hdr + 1 + name_len]
            p = pos + hdr + 1 + name_len
            props_end = p + props_len
            if props_end > end_offset:
                break
            if name == b'Video':
                props = _fbx_read_props(data, p, props_len)
                vid_name = None
                for tc, v in props:
                    if tc == 'S' and isinstance(v, (bytes, bytearray)) and b'\x00\x01' in v:
                        vid_name = v.split(b'\x00\x01')[0].decode('utf-8', 'replace')
                        break

                def sub_cb(sname, sbase, sp, slen, snum, sdep):
                    if sname == b'Content':
                        for tc, v in _fbx_read_props(sbase, sp, slen):
                            if tc == 'R' and isinstance(v, (bytes, bytearray)) and len(v) > 8:
                                found.append((vid_name or 'texture', bytes(v)))
                # 子节点遍历 (7.5+ 子节点头长不同, 用同 walk 逻辑)
                def sub_walk(spos, send_):
                    while spos + hdr + 1 <= send_:
                        if big:
                            se, snp, spl = struct.unpack_from('<3Q', data, spos)
                        else:
                            se, snp, spl = struct.unpack_from('<3I', data, spos)
                        if se == 0 or se > len(data):
                            break
                        snl = data[spos + hdr]
                        sn = data[spos + hdr + 1:spos + hdr + 1 + snl]
                        sp2 = spos + hdr + 1 + snl
                        spe = sp2 + spl
                        if spe > se:
                            break
                        if sn == b'Content':
                            for tc, v in _fbx_read_props(data, sp2, spl):
                                if tc == 'R' and isinstance(v, (bytes, bytearray)) and len(v) > 8:
                                    found.append((vid_name or 'texture', bytes(v)))
                        spos = se
                sub_walk(props_end, end_offset)
            else:
                walk(props_end, end_offset)
            pos = end_offset

    walk(27, len(data) - (176 if big else 16))

    base_prefix = sanitize_name(prefix or os.path.splitext(os.path.basename(fbx_path))[0])
    for vid_name, content in found:
        h = hashlib.sha1(content).hexdigest()
        ext = '.png'
        if content[:3] == b'\xff\xd8\xff':
            ext = '.jpg'
        elif content[:4] == b'DDS ':
            ext = '.dds'
        elif content[:4] == b'\x89PNG':
            ext = '.png'
        elif content[:6] in (b'GIF89a', b'GIF87a'):
            ext = '.gif'
        elif content[:2] == b'BM':
            ext = '.bmp'
        elif content[:4] == b'TGA ' or (len(content) > 18 and content[16:17] in (b'\x00', b'\x01', b'\x02', b'\x03', b'\x09', b'\x0a', b'\x0b') and content[1:2] == b'\x00'):
            ext = '.tga'
        if h in seen_hashes:
            results.append((vid_name, None, len(content)))
            continue
        seen_hashes.add(h)
        fname = sanitize_name(vid_name) + ext
        i = 1
        while os.path.exists(os.path.join(out_dir, fname)):
            fname = '%s_%d%s' % (sanitize_name(vid_name), i, ext)
            i += 1
        dst = os.path.join(out_dir, fname)
        last_err = None
        for _ in range(5):
            try:
                with open(dst, 'wb') as f:
                    f.write(content)
                last_err = None
                break
            except PermissionError as e:
                last_err = e
                time.sleep(0.3)
        results.append((vid_name, dst if last_err is None else None, len(content)))
    return results


# ---------------------------------------------------------------------------
# 文件类型识别
# ---------------------------------------------------------------------------
def sniff(path: str) -> str:
    try:
        with open(path, 'rb') as f:
            head = f.read(64)
    except OSError:
        return 'other'
    if head.startswith(b'Kaydara FBX Binary'):
        return 'fbx_binary'
    if head.startswith(b'; FBX') or head.startswith(b'/*'):
        return 'fbx_ascii'
    if head.startswith(b'\x89PNG'):
        return 'png'
    if head[:3] == b'\xff\xd8\xff':
        return 'jpeg'
    if head[:2] in (b'BM',) or head[:4] in (b'II*\x00', b'MM\x00*'):
        return 'image'
    if head.startswith(b'UnityFS') or head.startswith(b'UnityRaw') or head.startswith(b'UnityWeb'):
        return 'unity_bundle'
    if head.startswith(b'%YAML'):
        return 'unity_yaml'
    if head.startswith(b'Unity') or head[:4] == b'\x00\x00\x00\x00':
        return 'unity_serialized'
    if os.path.splitext(path)[1].lower() in ('.assets', '.resource', '.ress', '.asset'):
        return 'unity_serialized'
    if b'\x00' not in head and head[:1].isascii() and head[:1] != b'':
        return 'text'
    return 'other'


# ---------------------------------------------------------------------------
# unitypackage 处理
# ---------------------------------------------------------------------------
def process_unitypackage(path: str, out_dir: str, opts) -> dict:
    """解包 .unitypackage: 还原 Assets 树; FBX 校验直通, 图片直通, YAML 统计报告。"""
    report = {'name': os.path.basename(path), 'fbx': [], 'textures': 0,
              'animations': 0, 'meshes': 0, 'bones': 0, 'errors': [],
              'skipped': Counter()}
    extract_dir = os.path.join(out_dir, '_unitypackage_extract')
    os.makedirs(extract_dir, exist_ok=True)
    with tarfile.open(path, 'r:gz') as t:
        try:
            t.extractall(extract_dir, filter='data')
        except TypeError:   # 旧版 Python 无 filter 参数
            t.extractall(extract_dir)
    n_fbx = n_img = 0
    for d in sorted(os.listdir(extract_dir)):
        adir = os.path.join(extract_dir, d)
        pn = os.path.join(adir, 'pathname')
        asset = os.path.join(adir, 'asset')
        if not os.path.isdir(adir) or not os.path.exists(pn) or not os.path.exists(asset):
            continue
        with open(pn, 'r', encoding='utf-8', errors='replace') as f:
            pathname = f.read().replace('\n00', '').strip()
        rel = pathname[len('Assets/'):] if pathname.startswith('Assets/') else pathname
        rel = rel.replace('..', '__').lstrip('\\/')
        dst = os.path.join(out_dir, rel)
        kind = sniff(asset)
        if kind in ('fbx_binary', 'fbx_ascii'):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil_copy(asset, dst)
            report['fbx'].append({'file': rel, 'meshes': '?', 'bones': '?', 'animations': '?'})
            n_fbx += 1
        elif kind in ('png', 'jpeg', 'image'):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            shutil_copy(asset, dst)
            report['textures'] += 1
            n_img += 1
        else:
            report['skipped'][kind + ':' + (os.path.splitext(pathname)[1] or '(none)')] += 1
    report['summary'] = 'unitypackage 解包: %d FBX, %d 图片, 跳过 %s' % (
        n_fbx, n_img, dict(report['skipped']))
    # 清理解包目录
    shutil_rmtree(extract_dir)
    return report


def shutil_copy(src, dst):
    import shutil
    os.makedirs(os.path.dirname(dst) or '.', exist_ok=True)
    shutil.copy2(src, dst)


def shutil_rmtree(p):
    import shutil
    try:
        shutil.rmtree(p, ignore_errors=True)
    except Exception:
        pass


# ---------------------------------------------------------------------------
# Blender 验证器
# ---------------------------------------------------------------------------
_VERIFY_SCRIPT = r'''
import bpy, sys, json, os
argv = sys.argv[sys.argv.index('--') + 1:]
for path in argv:
    bpy.ops.wm.read_factory_settings(use_empty=True)
    try:
        bpy.ops.import_scene.fbx(filepath=path)
        acts = []
        for a in bpy.data.actions:
            fr = [p.co.x for fc in a.fcurves for p in fc.keyframe_points]
            acts.append({'name': a.name, 'fcurves': len(a.fcurves),
                         'range': [min(fr), max(fr)] if fr else None})
        r = {'file': path, 'ok': True,
             'meshes': len([m for m in bpy.data.meshes if m.vertices]),
             'objects': len(bpy.data.objects),
             'armatures': len([o for o in bpy.data.objects if o.type == 'ARMATURE']),
             'bones': sum(len(a.bones) for a in bpy.data.armatures),
             'actions': len(bpy.data.actions), 'action_detail': acts,
             'images': len([i for i in bpy.data.images if i.size[0] > 0]),
             'materials': len(bpy.data.materials)}
    except Exception as e:
        r = {'file': path, 'ok': False, 'error': str(e)}
    print('VERIFY: ' + json.dumps(r, ensure_ascii=False))
print('VERIFY_DONE')
'''


def blender_verify(files, blender_path=None, batch=8):
    """Blender 导入验证。返回 [{...}]。"""
    if blender_path is None:
        cand = [os.path.join(os.environ.get('TEMP', ''), 'blender_dl',
                             'blender-4.2.23-windows-x64', 'blender.exe'),
                r'C:\Program Files\Blender Foundation\Blender 4.2\blender.exe']
        for c in cand:
            if c and os.path.exists(c):
                blender_path = c
                break
    if not blender_path:
        raise RuntimeError('未找到 Blender; 用 --blender 指定路径')
    import tempfile
    results = []
    fd, script_path = tempfile.mkstemp(suffix='.py')
    with os.fdopen(fd, 'w', encoding='utf-8') as f:
        f.write(_VERIFY_SCRIPT)
    try:
        for i in range(0, len(files), batch):
            chunk = files[i:i + batch]
            cmd = [blender_path, '--background', '--factory-startup',
                   '--python', script_path, '--'] + chunk
            p = subprocess.run(cmd, capture_output=True, text=True,
                               encoding='utf-8', errors='replace', timeout=1800)
            for line in p.stdout.splitlines():
                if line.startswith('VERIFY: '):
                    try:
                        results.append(json.loads(line[8:]))
                    except Exception:
                        pass
    finally:
        try:
            os.unlink(script_path)
        except OSError:
            pass
    return results


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def gather_inputs(inputs):
    """展开输入: 目录 → 递归的 unity 资产文件列表; 文件 → [文件]。"""
    UNITY_EXTS = ('.unitypackage', '.unity3d', '.ab', '.bundle', '.assets',
                  '.resource', '.ress', '.asset')
    files = []
    for p in inputs:
        if os.path.isdir(p):
            for root, _dirs, names in os.walk(p):
                for n in sorted(names):
                    if os.path.splitext(n)[1].lower() in UNITY_EXTS:
                        files.append(os.path.join(root, n))
        elif os.path.isfile(p):
            files.append(p)
        else:
            print('警告: 输入不存在 %s' % p)
    return files


def main(argv=None):
    ap = argparse.ArgumentParser(
        prog='u2f.py',
        description='Unity3D 模型/贴图/动画 → FBX 转换器')
    ap.add_argument('inputs', nargs='+', help='.unitypackage/.unity3d/.assets/.bundle/目录')
    ap.add_argument('-o', '--output', default='u2f_out', help='输出目录 (默认 u2f_out)')
    ap.add_argument('--types', default='model,texture,animation',
                    help='导出类型逗号分隔: model,texture,animation')
    ap.add_argument('--extract-embedded', action='store_true',
                    help='从输出 FBX 中提取内嵌贴图(Video/Content)为独立图片文件')
    ap.add_argument('--verify', action='store_true', help='Blender 导入验证输出 FBX')
    ap.add_argument('--blender', default=None, help='blender.exe 路径')
    ap.add_argument('--report', default=None, help='报告 JSON 输出路径')
    ap.add_argument('-v', '--verbose', action='store_true')
    args = ap.parse_args(argv)

    os.makedirs(args.output, exist_ok=True)
    want = tuple(t.strip() for t in args.types.split(',') if t.strip())
    reports = []

    for path in gather_inputs(args.inputs):
        kind = sniff(path)
        print('>> 处理 %s [%s]' % (path, kind), flush=True)
        if kind == 'unity_bundle' or kind == 'unity_serialized' or \
                os.path.splitext(path)[1].lower() in ('.unity3d', '.ab', '.bundle', '.assets', '.resource'):
            try:
                env = UnityPy.load(path)
                # 补充同目录资源文件 (.resS/.resource), 使跨文件贴图/网格数据可解析
                sib = os.path.dirname(os.path.abspath(path))
                for extra in sorted(os.listdir(sib)):
                    if os.path.splitext(extra)[1].lower() in ('.ress', '.resource', '.resS',
                                                              '.assets', '.assets.resS'):
                        fp = os.path.join(sib, extra)
                        if os.path.abspath(fp) != os.path.abspath(path):
                            try:
                                env.load_file(fp, is_dependency=True)
                            except Exception:
                                pass
                name = os.path.splitext(os.path.basename(path))[0]
                sub = os.path.join(args.output, name)
                os.makedirs(sub, exist_ok=True)
                ex = UnityFBXExporter(name, env.objects, sub,
                                      {'types': want, 'verbose': args.verbose})
                rep = ex.process()
                reports.append(rep)
                print('   meshes=%d textures=%d animations=%d fbx=%d'
                      % (rep.get('meshes', 0), rep.get('textures', 0),
                         rep.get('animations', 0), len(rep.get('fbx', []))))
                for err in rep.get('errors', [])[:10]:
                    print('   [warn] %s' % err)
            except Exception as e:
                import traceback
                traceback.print_exc()
                reports.append({'name': path, 'errors': [repr(e)]})
        elif os.path.splitext(path)[1].lower() == '.unitypackage':
            rep = process_unitypackage(path, args.output, {})
            reports.append(rep)
            print('   %s' % rep.get('summary', ''))
        else:
            print('   跳过 (非 Unity 资产)')

    # 汇总
    all_fbxs = []
    for rep in reports:
        for f in rep.get('fbx', []):
            all_fbxs.append(f['file'])
    total = {'inputs': len(reports),
             'fbx_files': sum(len(r.get('fbx', [])) for r in reports),
             'textures': sum(r.get('textures', 0) for r in reports),
             'animations': sum(r.get('animations', 0) for r in reports),
             'meshes': sum(r.get('meshes', 0) for r in reports if isinstance(r.get('meshes'), int)),
             'reports': reports}

    # 提取 FBX 内嵌贴图
    if args.extract_embedded:
        print('\n== 提取 FBX 内嵌贴图 ==', flush=True)
        seen = set()
        tex_dir = os.path.join(args.output, 'textures')
        n_ok = n_dup = 0
        for root, _d, names in os.walk(args.output):
            for n in sorted(names):
                if not n.lower().endswith('.fbx'):
                    continue
                fp = os.path.join(root, n)
                try:
                    res = fbx_extract_embedded_textures(fp, tex_dir, seen,
                                                        prefix=os.path.splitext(n)[0])
                except Exception as e:
                    print('   [warn] %s: %r' % (n, e), flush=True)
                    continue
                for vid_name, dst, size in res:
                    if dst:
                        n_ok += 1
                    else:
                        n_dup += 1
        total['embedded_textures_extracted'] = n_ok
        total['embedded_textures_dedup'] = n_dup
        print('   提取独立贴图 %d 张 (去重跳过 %d 处重复内嵌)' % (n_ok, n_dup), flush=True)

    # 验证
    if args.verify and all_fbxs:
        print('\n== Blender 验证 %d 个 FBX ==' % len(all_fbxs), flush=True)
        uniq = sorted(set(all_fbxs))
        full = []
        for rep in reports:
            base = rep.get('name', '')
        # 找到实际文件
        vf = []
        for root, _d, names in os.walk(args.output):
            for n in names:
                if n.lower().endswith('.fbx'):
                    vf.append(os.path.join(root, n))
        vf.sort()
        try:
            vres = blender_verify(vf[:200], args.blender)
            total['verify'] = vres
            ok = sum(1 for v in vres if v.get('ok'))
            print('   验证通过 %d/%d' % (ok, len(vf[:200])))
        except Exception as e:
            total['verify_error'] = repr(e)
            print('   验证失败: %r' % e)

    rep_path = args.report or os.path.join(args.output, 'conversion_report.json')
    with open(rep_path, 'w', encoding='utf-8') as f:
        json.dump(total, f, ensure_ascii=False, indent=2, default=str)
    print('\n完成: FBX=%d 贴图=%d 动画=%d 报告=%s'
          % (total['fbx_files'], total['textures'], total['animations'], rep_path))
    return 0


if __name__ == '__main__':
    sys.exit(main())
