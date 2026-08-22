# 昆虫粒子系统 — 坐标系全链路梳理

> 本文档逐层梳理昆虫(type==16)从Mesh定义到最终屏幕像素的完整坐标变换链。
> 每一步标注：**需求来源**(风主要求)、**数据来源**(变量出处)、**原理**(数学/物理依据)、**正确性**(验证推导)。

---

## 0. 坐标空间总览

### 图片坐标系(风主确认): X+右, Y+上, Z+出屏幕(近), Z-进屏幕(远)

### 粒子CS物理空间 = 屏幕空间(像素): pos.xyz/vel.xyz 与图片坐标系一致

### Mesh坐标系(CPU交换后): X=翅长(左右), Y=翅法线(上下/背部), Z=身体纵轴(头=-Z远方)

### 完整变换链(VS):
```
Mesh空间 (CPU生成, particle_mesh.cpp, Y↔Z交换后)
  ↓ 顶点数据上传GPU SSBO
VS Mesh空间:
  ↓ Step0: 身体颠簸 (mpos.y +=, 仅utag>=2.25)
  ↓ Step1: 翅膀flap变换 (绕Z轴: 翅尖上下扇动, 仅utag<2.25)
  ↓ Step2: roll/pitch旋转 (Rz·Rx: 微弱banking+拍动微俯仰)
  ↓ Step3: heading旋转 (Ry yaw + Rx pitch: 身体朝向pVel飞行方向, 仅type==16)
  ↓ Step4: camPitch旋转 (绕X轴: 视角俯仰 俯视+90°/平视0°/仰视-90°)
World空间 (pos + mesh偏移*size)
  ↓ 透视投影 (focalLen/viewZ)
Screen/NDC空间 (gl_Position)
  ↓ 光栅化
FS 视图空间 (法线/切线/副切线已含上述全部旋转)
```

### heading旋转原理(Step3):
- Mesh头=(0,0,-1), 要旋转到pVel(飞行方向)
- Step3a 绕Y轴(yawH): θ=atan(-fwd.x, -fwd.z) 使-Z朝向fwd水平方向
- Step3b 绕X轴(pitchH): θ=atan(fwd.y, length(fwd.xz)) 抬高/降低到fwd垂直分量
- 验证: vel=(1,0,0)→头朝+X✓, vel=(0,1,0)→头朝+Y✓, vel=(0,0,1)→头朝+Z✓
  ↓         头(-Z)旋转到vel.xz水平投影方向
  ↓ Step4: camPitch旋转 (绕X轴 — 视角俯仰)
  ↓         俯视+90°/平视0°/仰视-90°
World空间 (pos + mesh偏移*size)
  ↓ 透视投影
Screen/NDC空间 (gl_Position)
  ↓ 光栅化
FS 视图空间 (法线/切线/副切线已含上述全部旋转)
```

### 0.1 坐标系定义(风主确认)

**图片/屏幕坐标系**:
| 分量 | 含义 | 正方向 |
|------|------|--------|
| X | 水平 | +X = 右 |
| Y | 垂直 | +Y = 上 |
| Z | 深度 | +Z = 出屏幕(近/朝观察者), -Z = 进屏幕(远) |

**Mesh空间(交换后)**:
| 分量 | 含义 | 正方向 |
|------|------|--------|
| X | 翅长方向 | +X = 右翅展开 |
| Y | 翅膀法线 | +Y = 背部朝天(上) |
| Z | 身体纵轴 | -Z = 头部(远方), +Z = 尾部(近处) |

平视(camPitch=0)时, Mesh轴 = 屏幕轴, 一一对应。

---

## 1. Mesh空间定义 — CPU `particle_mesh.cpp`

**文件**: `src/particle/particle_mesh.cpp` `generateInsectMesh()` (行820起)

### 1.1 当前坐标轴定义

| 轴 | 含义 | 正方向 | 代码出处 |
|----|------|--------|----------|
| X  | 翅长方向(左右) | +X = 右翅展开方向 | `addWing` 行1042: `x1 = dirX * wingLen * 1.1f` |
| Y  | 身体纵轴 | +Y = 头部 | 行840: `bodyHeadY = ip.bodyLen` (正) |
| Z  | 翅膀法线 | +Z = 翅膀正面(背面) | 行1056-1061: 所有翅膀顶点 `z = zOffset(=0)`, 法线 = `(0,0,1)` |

### 1.2 身体几何

```
       +Y (头部, bodyHeadY = +ip.bodyLen)
       ↑
       │  头球(球形) → 颈部(收窄) → 胸部(纺锤形, 最粗) → 腹部(锥形渐细)
       │
  ─────┼────→ +X (右翅展开)
       │
       │  腹部末端(bodyTailY = -ip.bodyLen * 0.72f)
       ↓
       -Y (尾部)
```

- 身体截面: 行885-897, 每段截面用 `r*cos(a), y, r*sin(a)*bodyFlatZ` 生成。
  - **X分量** = `r * cos(angle)`, **Z分量** = `r * sin(angle) * bodyFlatZ`
  - bodyFlatZ = 1/bodyAspect: 蜻蜓细长(bodyAspect大→Z压扁), 甲虫圆胖(bodyAspect小→Z接近圆)
- **法线** (行895): `(cos(a), 0, sin(a))` — 径向朝外, 无Y分量

### 1.3 翅膀几何 (行1034-1066) — 当前状态

```
  addWing(dirX, rootY, wingLen, wingWid, ...) 参数:
    dirX   = ±1 (左/右)
    rootY  = 翅根Y坐标 (bodyWaistY + offset)
    wingLen= 翅长
    wingWid= 翅宽
    zOffset= 0.0 (平坦, 无z偏移)
```

翅膀是 **平坦单层双面面片**:
- 顶点: `(x, y, zOffset)`, 其中 x 从0到dirX*wingLen*1.1, y从rootY±wingWid*0.55
- **Z恒定=0** → 翅膀完全在XY平面内
- **法线恒定=(0,0,1)** → 正面朝+Z
- UV: u = uvBase + 翅长方向比例, v = 翅宽方向比例
- 双面光照通过FS中 `abs(dot(N,V))` 实现, 不生成背面几何

### 1.4 ⚠️ 当前Mesh定义的核心矛盾

**问题**: 翅膀在XY平面展开, 法线=+Z。

- 平视(camPitch=0°): 相机沿-Z看, 翅膀法线正对相机 → **看到翅膀展开面(正面)**
- 俯视(camPitch=+90°): 绕X轴旋转后, +Y(头)→+Z(朝相机), +Z(翅法线)→-Y → 翅膀水平展开 → **看到背部**
- 仰视(camPitch=-90°): 绕X轴旋转后, +Y(头)→-Z(远离相机), +Z(翅法线)→+Y → **看到腹部**

**这看起来正确？不！** 问题在于：
- 平视时翅膀法线正对相机, 翅膀是展开面朝向相机 → 但平视时昆虫应该是侧面飞行, 翅膀上下扇动!
- **平视要求**: 翅膀水平(XZ平面), 从侧面看到翅膀上下扇动
- **俯视要求**: 翅膀水平(XZ平面), 从上方看到翅膀展开面(背部)

→ **结论: 当前Mesh翅膀在XY平面, 平视时翅膀面对相机, 这在视觉上是"昆虫展平在XY平面飞", 不符合自然飞行**

### 1.5 正确的Mesh空间定义(方案A — 待实施)

翅膀应改为 **XZ平面展开**, 法线=(0,1,0):

| 轴 | 含义 | 正方向 |
|----|------|--------|
| X  | 翅长方向(左右) | +X = 右翅 |
| Y  | 翅膀法线 | +Y = 翅膀正面(背部) |
| Z  | 身体纵轴 | +Z = 头部 |

- 翅膀顶点: `(x, 0, z)`, x=翅长, z=翅宽, 法线=(0,1,0)
- 身体: 沿Z轴, 头=+Z
- 平视(无旋转): 翅膀在XZ水平面 → 从侧面看到翅膀上下扇动 ✓
- 俯视(绕X轴+90°): 翅膀法线从+Y→+Z(朝相机) → 看到翅膀展开面(背部) ✓
- 仰视(绕X轴-90°): 翅膀法线从+Y→-Z(远离相机) → 看到腹部/翅背 ✓

---

## 2. CS物理空间 — `kCS_Physics`

**文件**: `src/particle/particle_shaders.h` 行33起

### 2.1 粒子位置/速度坐标

**数据来源**: `Particle.posSize.xyz` (行162), `Particle.velLife.xyz` (行162)

| 分量 | 含义 | 代码出处 |
|------|------|----------|
| pos.x | 屏幕水平位置(像素) | posSize.x |
| pos.y | 屏幕垂直位置(像素) | posSize.y |
| pos.z | 深度(像素, 正=远处) | posSize.z |
| vel.x | 水平速度(px/s) | velLife.x |
| vel.y | 垂直速度(px/s) | velLife.y |
| vel.z | 深度速度(px/s) | velLife.z |

- **屏幕坐标系**: 左下角原点, +X右, +Y上, +Z远离观察者(进入屏幕)
- 飞行物理完全在屏幕空间进行, 不涉及世界空间变换

### 2.2 旋转参数

**数据来源** (行164-165):
```
roll  = p.rotation.x    — 绕Z轴旋转(屏幕平面内倾斜)
pitch = p.rotation.y    — 绕X轴旋转(俯仰)
```

- **roll**(行587-603): banking turn — 向右飞时右倾, 向左飞时左倾
  - `bankFactor = vel.x / (speedXY + 20.0)` → vel.x>0(右飞)时bank>0(右倾)
  - 范围 clamp ±0.45 (±26°)
  - 蝶类叠加翅膀拍动摇摆: `sin(time * wingFreq * 0.5) * 0.08`
- **pitch**(行572-585): 俯仰跟随垂直运动
  - `targetPitch = atan(-vel.y, speedXY) * 0.3` → vel.y<0(向下飞)时pitch>0(低头)
  - 范围 clamp ±0.3 (±17°)

### 2.3 鼠标交互 (行321-357)

**数据来源**: `uMouse.xy` = 鼠标屏幕坐标(像素), `uMouse.z` = 吸引强度(-1~1), `uMouse.w` = 散开冲量

交互完全在屏幕XY平面:
- `toMouse = uMouse.xy - pos.xy` (行327)
- **吸引(attract>0)**: orbitR绕飞, 切向力垂直于径向
  - influenceRadius = 150 + attract*350 (行335): attract越大影响范围越大
  - orbitR = mix(200, 40, attract) (行337): attract越大绕飞圈越紧
  - 径向力(行342): 远离orbitR时拉回, 接近时停止
  - 切向力(行346): 垂直于径向方向 → 绕飞
- **驱散(attract<0)**: 径向远离
  - repelRadius = 200 + (-attract)*600 (行352): 值越小驱散半径越大
  - 力方向: dir * repelForce, repelForce = attract * 5000 * falloff (行354)

---

## 3. VS变换链 — `kVS_ParticleMesh`

**文件**: `src/particle/particle_shaders.h` 行2994起

### 3.0 数据读取 (行3009-3013)

```glsl
vec3 mpos = d0.xyz;       // mesh顶点位置(Mesh空间)
vec2 muv  = vec2(d0.w,d1.x); // mesh UV
vec3 mnor = d1.yzw;        // mesh顶点法线(Mesh空间)
vec3 pos  = particleData[base+0..2]; // 粒子位置(CS物理空间, 屏幕像素)
```

### 3.1 camPitch角度计算 (行3018-3027)

**需求来源**: 风主要求视角参数 0=俯视, 0.5=平视, 1=仰视
**数据来源**: `uViewAngle` uniform, CPU从 `particle_ui.cpp` 的 `viewAngle_` 传入

```glsl
float t = clamp(uViewAngle, 0.0, 1.0);
camPitchAng = (t < 0.5)
    ? mix(1.5708, 0.0, t * 2.0)           // 0→+90°, 0.5→0°
    : mix(0.0, -1.5708, (t - 0.5) * 2.0);  // 0.5→0°, 1→-90°
```

| uViewAngle | camPitchAng | 含义 |
|------------|-------------|------|
| 0.0 | +1.5708 (+90°) | 俯视 |
| 0.5 | 0.0 (0°) | 平视 |
| 1.0 | -1.5708 (-90°) | 仰视 |

**深度偏移** (行3024-3026):
```glsl
float depthShift = pos.z * sin(camPitchAng) * 0.3;
pos.y += depthShift;
```
- 俯视(sin=+1): pos.z>0(远处)的昆虫屏幕Y偏上 → 模拟"高处更远"
- 平视(sin=0): 无偏移
- 仰视(sin=-1): pos.z>0的昆虫屏幕Y偏下
- **注意**: 只偏移pos.y, 不旋转pos.xy → 飞行方向在任何视角下保持一致

### 3.2 翅膀flap变换 (行3232-3290) — 仅type==16, utag<2.25(翅膀顶点)

**需求来源**: 翅膀扇动动画
**数据来源**: `uTime`, `uTypeVfx[16].x`(wingFreq Hz), `seed`(per-particle相位), `muv.x`(utag判断前后翅)

#### 3.2.1 flap角度计算

```glsl
float sinPhase = sin(uTime * wingFreq + phase);
float flap01 = pow(sinPhase * 0.5 + 0.5, 0.45); // 非对称beat(下扇猛烈)
float ang = flap01 * flapRange + flapMin;        // 映射到角度范围
if(isLeft) ang = -ang;                            // 左翅反向
```

| 物种 | flapRange | flapMin | 角度范围 |
|------|-----------|---------|----------|
| 蝶类(0-3,8,9) | 1.5 | -0.25 | -14°~+72° |
| 蜜蜂(4) | 1.4 | -0.2 | -11°~+69° |
| 甲虫(5) | 0.20 | 0.10 | 鞘翅微开 |
| 蜻蜓/豆娘(6,7) | 0.9 | -0.15 | -9°~+42° |

#### 3.2.2 ⚠️ 当前flap旋转 — 绕Y轴 (适用于XY平面翅膀)

```glsl
// 行3260-3264: 绕Y轴旋转
float ca = cos(ang), sa = sin(ang);
float px = mpos.x;
mpos.x = ca * px;                    // X分量缩放
mpos.z = mpos.z + sa * px;           // Z增加 = 翅尖抬起/下压
```

**原理**: 绕Y轴旋转矩阵作用于:
- 初始翅膀顶点(x, y, 0) → 旋转后(ca*x, y, sa*x)
- 翅尖(x最大)位移最大, 翅根(x≈0)不动 → 翅膀沿X轴扇动

**法线同步旋转** (行3279-3281):
```glsl
float norX_old = mnor.x, norZ_old = mnor.z;
mnor.x = norX_old * ca + norZ_old * sa;   // 绕Y轴
mnor.z = -norX_old * sa + norZ_old * ca;
```
- 初始法线(0,0,1) → 旋转后(sa, 0, ca) → flap 30°时 (0.5, 0, 0.88)

**扭转** (行3266-3274): 沿翅长轴(X)的扭转, 翅根刚性翅尖柔性
```glsl
float twist = wingDist * wingDist;       // wingDist = UV.u (0=翅根, 1=翅尖)
float twistAng = flap01 * twist * 0.6;   // 扭转角度随翅尖距离二次增长
// 绕X轴扭转: Y/Z分量旋转
mpos.y += wingHalf * sin(twistAng) * 0.4;
mpos.z += wingHalf * (cos(twistAng) - 1.0) * 0.4;
```

#### 3.2.3 如果改用方案A(XZ平面翅膀) — flap应改为绕Z轴(身体轴)

翅膀在XZ平面 → 扇动 = 绕Z轴旋转(X→Y):
```
初始顶点(x, 0, z) → 绕Z旋转(ca*x, sa*x, z)
翅尖x最大 → Y方向位移最大 → 翅膀上下扇动
法线(0,1,0) → 绕Z轴旋转 → (-sa, ca, 0)
```

### 3.3 Roll/Pitch旋转 (行3386-3389) — 全类型

```glsl
float cr = cos(roll), sr = sin(roll);
float cp = cos(pitch), sp = sin(pitch);
mat3 mx = mat3(1,0,0, 0,cp,-sp, 0,sp,cp);    // 绕X轴(俯仰)
mat3 mz = mat3(cr,-sr,0, sr,cr,0, 0,0,1);    // 绕Z轴(横滚)
vec3 rp = mz * mx * mpos;                      // 先pitch后roll
vec3 rn = mz * mx * mnor;
```

**变换顺序**: `M = Rz(roll) · Rx(pitch)`
- 先做pitch(绕X轴): 身体俯仰
- 再做roll(绕Z轴): 屏幕平面内倾斜(banking)
- **正确性**: pitch影响Y/Z, roll影响X/Y, 先pitch后roll确保banking不干扰俯仰方向

**切线/副切线** (行3391-3392):
```glsl
vec3 rtan = mz * mx * vec3(1,0,0);  // 切线 = mesh X轴(翅长方向)经roll/pitch
vec3 rbit = mz * mx * vec3(0,1,0);  // 副切线 = mesh Y轴(身体轴)经roll/pitch
```

### 3.4 ❌ 残留的预旋转代码 (行3393-3406)

**当前状态**: 注释说"不需要预旋转", 但行3401-3406仍有代码引用未定义的`psin/pcos`变量!

```glsl
// 行3393-3400: 注释块
// === 昆虫基准朝向预旋转(仅type==16) ===
// 不需要预旋转! ...
// 行3401-3406: 引用 psin/pcos — ⚠️ 未定义变量! 编译可能报错或被优化器删除
    float tz = -rtan.y*psin + rtan.z*pcos;  // ⚠️ psin/pcos未定义!
    rtan = vec3(rtan.x, ty, tz);             // ⚠️ ty也未定义!
    ...
```

**问题**: 这段代码引用了 `psin`, `pcos`, `ty`, `by` 等未定义变量, 是之前修改的残留。
**必须删除!**

### 3.5 camPitch旋转 (行3408-3423)

**需求来源**: 视角俯仰(俯视/平视/仰视)
**原理**: 绕X轴旋转mesh顶点的Y/Z分量, 模拟相机俯仰

```glsl
float cca = cos(camPitchAng), csa = sin(camPitchAng);
// 位置 rp
float ry = rp.y*cca - rp.z*csa;
float rz = rp.y*csa + rp.z*cca;
rp = vec3(rp.x, ry, rz);
// 法线 rn (同样旋转)
float rny = rn.y*cca - rn.z*csa;
float rnz = rn.y*csa + rn.z*cca;
rn = vec3(rn.x, rny, rnz);
// 切线/副切线 (同样旋转)
```

**变换矩阵**: 绕X轴旋转角度camPitchAng

| camPitchAng | Y→ | Z→ | 效果 |
|-------------|----|----|------|
| +90°(俯视) | +Y→+Z(朝相机) | +Z→-Y(朝下) | 头朝相机, 翅膀水平 |
| 0°(平视) | 不变 | 不变 | 翅膀面对相机(XY平面翅) |
| -90°(仰视) | +Y→-Z(远离) | +Z→+Y(朝上) | 头远离, 翅膀朝上 |

### 3.6 世界空间合成 + 透视投影 (行3485-3507)

```glsl
vec3 worldPos = pos + rp * size * screenScale;  // 粒子位置 + mesh偏移
float cameraDist = uScreenSize.y * 3.0;
float focalLen   = uScreenSize.y * 3.0;
float viewZ = cameraDist - worldPos.z;          // 视图空间Z(正值=前方)
float persp = focalLen / viewZ;
vec2 screenPos = worldPos.xy * persp;            // 透视除法
gl_Position = vec4(screenPos / (uScreenSize*0.5), depthNDC*2-1, 1.0);
```

- **pos**(CS物理位置) 已经在屏幕像素坐标系
- **rp**(mesh偏移) 已经经过 flap→roll/pitch→camPitch 全部旋转
- worldPos = pos + rp*size → 世界空间顶点位置
- 透视投影: screenPos = worldPos.xy * focalLen / viewZ
  - z越大(远) → persp越小 → 屏幕上越小 → 透视效果

### 3.7 vRim计算 (行3559附近)

```glsl
vRim = pow(1.0 - max(dot(rn, vec3(0,0,1)), 0.0), 2.0);
```
- rn已含camPitch旋转 → vRim反映法线与视线的夹角
- 法线正对相机 → dot≈1 → vRim≈0
- 法线侧对相机 → dot≈0 → vRim≈1

---

## 4. FS光照空间 — `pbrShadeMesh`

**文件**: `src/particle/particle_shaders.h` 行3989起

### 4.1 视线方向

```glsl
vec3 V = vec3(0.0, 0.0, 1.0);  // 相机看-Z方向, 但mesh面向相机 → V=(0,0,1)
```

**正确性**: VS中rp已包含camPitch旋转, worldPos已在"相机对齐空间", 因此FS中V=(0,0,1)正确。

### 4.2 法线

```glsl
vec3 N = normalize(vNormalVS);   // VS输出的rn(已含flap+roll/pitch+camPitch旋转)
vec3 geoN = N;                    // 几何法线(平滑), 用于菲涅耳
```

### 4.3 法线贴图(N_spec) — 只用于高光

```glsl
vec3 N_spec = N;  // 默认=几何法线
if(uUseNormalMap != 0 && normalStrength > 0.001){
    // Perlin噪声生成鳞片凹凸高度场
    float h   = perlin3D(vec3(uv * normalFreq, seed*0.1));
    float hpx = perlin3D(...) + eps_x;
    float hpy = perlin3D(...) + eps_y;
    float dhdx = normalFreq * (hpx - h);  // 梯度
    float dhdy = normalFreq * (hpy - h);
    // 扰动法线: 沿切线/副切线方向偏移
    N_spec = normalize(geoN - (T * dhdx + B * dhdy) * normalStrength * 0.01);
}
```

- N_spec只用于GGX specular的NdotH (行4058)
- geoN用于菲涅耳(行4125) → **无棋盘纹**

### 4.4 菲涅耳散射

```glsl
float geoNdotV = max(abs(dot(geoN, V)), 0.001);
float fresnelFactor = pow(1.0 - geoNdotV, 2.0);
// 各向异性
float anisoT = abs(dot(geoN, T));
float anisoB = abs(dot(geoN, B));
float anisoRatio = anisoT / max(anisoT + anisoB, 0.001);
float anisoFactor = 1.0 + (anisoRatio - 0.5) * 1.6;
// 最终
vec3 fresnelGlow = uFresnel.xyz * fresnelFactor * anisoFactor * uFresnel.w;
```

- `uFresnel.w = 0` → fresnelGlow = 0 → **完全关闭** ✓
- 用abs(dot): 双面面片背面也有菲涅耳 ✓

---

## 5. 完整变换链总结

### 5.1 当前(实际)变换链

```
[Mesh空间]
  翅膀顶点: (x, y, 0), 法线(0,0,1)    — XY平面
  身体顶点: (r*cos a, y, r*sin a)     — Y轴身体
  ↓
[Step1: flap变换]
  绕Y轴旋转: mpos.x=ca*px, mpos.z+=sa*px
  法线同步: mnor = RY(ang) * mnor
  扭转: 绕X轴, 翅尖最大
  ↓
[Step2: roll/pitch旋转]
  rp = Rz(roll) · Rx(pitch) · mpos
  rn = Rz(roll) · Rx(pitch) · mnor
  rtan = Rz(roll) · Rx(pitch) · (1,0,0)
  rbit = Rz(roll) · Rx(pitch) · (0,1,0)
  ↓
[Step3: camPitch旋转]
  rp = Rx(camPitchAng) · rp     (绕X轴旋转Y/Z)
  rn = Rx(camPitchAng) · rn
  rtan = Rx(camPitchAng) · rtan
  rbit = Rx(camPitchAng) · rbit
  ↓
[Step4: 世界空间合成]
  worldPos = pos + rp * size * screenScale
  ↓
[Step5: 透视投影]
  viewZ = cameraDist - worldPos.z
  persp = focalLen / viewZ
  screenPos = worldPos.xy * persp
  gl_Position = NDC(screenPos, viewZ)
```

### 5.2 平视(uViewAngle=0.5)时的实际效果

camPitchAng = 0 → Step3不旋转。

Mesh翅膀(x,y,0)经flap后: (ca*x, y, sa*x) → 翅膀在XY平面上下变形
→ 经过roll/pitch(小角度) → rp≈(x, y+sa*x, 0)
→ worldPos.xy = pos.xy + (x, y+sa*x) * size
→ **翅膀展开面正对相机, 扇动时X/Z方向位移但Z≈0 → 几乎看不出扇动!**

**这就是风主说的"平视昆虫展平在xy平面飞"的根因。**

### 5.3 俯视(uViewAngle=0)时的实际效果

camPitchAng = +90° → Step3绕X轴旋转90°:
- rp.y → rp.z, rp.z → -rp.y
- 翅膀(x, y+sa*x, 0) → (x, 0, -(y+sa*x))
- worldPos.z = pos.z + rp.z * size = pos.z - (y+sa*x) * size
- 头部(+Y) → +Z → 朝相机

**但问题是: 翅膀从XY平面旋转到XZ平面, 看到的是翅膀侧面而非展开面!**
→ 与"俯视应看到翅膀展开的背部"矛盾。

---

## 6. ⚠️ 当前所有问题汇总

### 问题1: 平视时翅膀展开面正对相机(看不到扇动)

**根因**: Mesh翅膀在XY平面, 平视camPitch=0不旋转 → 翅膀展开面正对相机
**影响**: 平视时昆虫看起来是展平的, 翅膀扇动几乎不可见
**解决**: 方案A — 翅膀改为XZ平面展开

### 问题2: 俯视/仰视方向混乱

**根因**: camPitch绕X轴旋转, 但Mesh翅膀法线=+Z → 旋转后法线方向与预期不符
**解决**: 方案A — 翅膀改到XZ平面后, 法线=+Y, camPitch旋转效果自然正确

### 问题3: 残留的未定义变量代码(行3393-3406) — ⚠️ 确认BUG

**精确分析**:
- 行3393-3400: 全是注释(说"不需要预旋转")
- 行3401: `float tz = -rtan.y*psin + rtan.z*pcos;` — **psin, pcos 未定义!**
- 行3402: `rtan = vec3(rtan.x, ty, tz);` — **ty 未定义!**
- 行3403-3404: 同样引用 psin, pcos
- 行3405: `rbit = vec3(rbit.x, by, bz);`
- 行3406: `}` — **没有对应的 `{`!**

grep确认: psin/pcos 在整个6003行文件中仅出现在行3401/3403/3404, 从未定义。

**根因**: 之前修改时删除了 `if(type==16u){ float pcos=...; float psin=...; ...}` 块的开头和变量声明, 但残留了块内代码和闭括号。

**影响**:
- 如果shader编译器严格报错 → shader编译失败 → 但可能被shader缓存掩盖(读旧缓存)
- 如果shader编译器宽松(GLSL隐式初始化为0) → rtan/rbit被错误计算为垃圾值 → **切线/副切线错误 → 菲涅耳各向异性计算错误**

**解决**: 彻底删除行3393-3406(注释+残留代码+孤立的`}`)

### 问题4: 代码注释与实际逻辑不一致

多处注释(如行3393-3400)描述的预期行为与代码实际效果不符, 需要修正注释。

---

## 7. 方案A: 新Mesh坐标系定义 — 完整推导与修改计划

### 7.1 核心原则 — 从自然观察推导坐标轴

真实昆虫的解剖学结构：
- **身体纵轴**：头朝前(+前方)，腹朝后(尾端)，这是翅膀扇动的旋转轴
- **翅长方向**：垂直于身体纵轴，向左右两侧水平展开
- **翅宽方向**：沿身体纵轴方向(翅根在前/胸部，翅尖方向不变)
- **翅膀法线**：垂直于翅膀面 = 上下方向(背部朝天)
- **扇动运动**：翅尖上下运动 = 绕身体纵轴旋转

### 7.2 关键约束 — 法线 ≠ 旋转轴

**扇动旋转轴 = 身体纵轴，身体纵轴在翅膀面内。**
**翅膀法线 ⊥ 翅膀面，因此法线 ⊥ 旋转轴。**

这意味着扇动旋转**必然改变法线方向** → 光照随扇动变化可见。

反面验证：如果法线 ∥ 旋转轴(如翅膀法线=+Y且扇动绕Y轴)，旋转不改变法线，光照上看不到扇动。这正是**当前代码的根本问题**。

### 7.3 新坐标系定义

| 轴 | 含义 | 正方向 | 与当前的关系 |
|----|------|--------|-------------|
| X  | 翅长(左右展开) | +X = 右翅 | 不变 |
| Y  | 翅膀法线(上下) | +Y = 翅膀正面(背部朝天) | 原来的Z |
| Z  | 身体纵轴(前后) | +Z = 头部 | 原来的Y |

**等效变换**：旧坐标 `(x, y, z)` → 新坐标 `(x, z, y)` — 交换Y和Z。

### 7.4 验证 — 三种视角的完整推导

**新Mesh空间下翅膀顶点 `(x, 0, z)`，法线 `(0,1,0)`，flap绕Z轴旋转角度ang：**

flap后：
- 位置：`(cos(ang)*x, sin(ang)*x, z)` — 翅尖(x最大)的Y方向位移最大 → 上下扇动 ✓
- 法线：`(-sin(ang), cos(ang), 0)` — 随扇动改变方向 → 光照变化 ✓

**平视 (camPitchAng = 0°，绕X轴不旋转)：**
- rp = (cos(ang)*x, sin(ang)*x, z)
- worldPos.xy = pos.xy + (cos(ang)*x, sin(ang)*x) * size
- 翅尖在屏幕Y方向上下运动 → **看到翅膀扇动** ✓
- 翅膀水平展开(XZ平面)，从侧面观察 ✓

**俯视 (camPitchAng = +90°，绕X轴旋转)：**
- Y→Z, Z→-Y（绕X轴+90°的旋转矩阵作用于Y/Z分量）
- 位置变为：rp = (cos(ang)*x, 0, sin(ang)*x)（z分量→-Y被压平）
  - 实际：rp.y = old_y*cos(90°) - old_z*sin(90°) = -z
  - rp.z = old_y*sin(90°) + old_z*cos(90°) = sin(ang)*x
- 翅膀法线(-sin(ang), cos(ang), 0)经绕X轴+90°: → (-sin(ang), 0, cos(ang))
  - 法线Z分量=cos(ang)≈1(扇动角度小时) → 正对相机 → **看到翅膀背部展开面** ✓
- 身体头(+Z) → rp.z增大 → +Y方向(Z经绕X+90°→+Y)... 
  - 等等：身体头部坐标 z=+bodyLen，经绕X轴+90°：y' = 0*cos-z*sin = -z，z' = 0*sin+z*cos = 0
  - 头部y' = -bodyLen → 屏幕下方 → 从上往下看时头部在近处(下方) → 正确 ✓

**仰视 (camPitchAng = -90°，绕X轴旋转)：**
- Y→-Z, Z→+Y
- 翅膀法线(-sin(ang), cos(ang), 0)经绕X轴-90°: → (-sin(ang), 0, -cos(ang))
  - 法线Z分量=-cos(ang)≈-1 → 背离相机 → **看到翅膀背面/腹部** ✓
- 身体头(+Z) → +Y方向 → 屏幕上方 → 从下往上看头部在远处上方 ✓

### 7.5 flap变换新代码

```glsl
// === 翅膀扇动: 绕Z轴(身体纵轴)旋转 ===
// 需求来源: 新坐标系下身体纵轴=Z，翅膀法线=+Y，扇动=翅尖上下运动
// 原理: 绕Z轴旋转影响X/Y分量，翅尖(x最大)获得最大Y方向位移
float ca = cos(ang), sa = sin(ang);
// 位置: 绕Z轴旋转
float px = mpos.x;
mpos.x = ca * px - sa * mpos.y;   // X分量: cos*x (y初始=0)
mpos.y = sa * px + ca * mpos.y;   // Y分量: sin*x → 翅尖上下扇动
// mpos.z不变(翅宽方向=身体前后, 不参与扇动)

// 法线(0,1,0)绕Z轴: → (-sin, cos, 0), 随扇动改变
float norX_old = mnor.x, norY_old = mnor.y;
mnor.x = norX_old * ca - norY_old * sa;
mnor.y = norX_old * sa + norY_old * ca;
// mnor.z不变

// 扭转: 沿翅长方向(X)，翅根刚性翅尖柔性
// 扭转绕X轴: Y/Z分量旋转 (与当前代码相同, 不需改!)
float twist = wingDist * wingDist;
float twistAng = flap01 * twist * 0.6;
float wingHalf = (muv.y - 0.5);
mpos.y += wingHalf * sin(twistAng) * 0.4;
mpos.z += wingHalf * (cos(twistAng) - 1.0) * 0.4;
// 法线扭转也相同(Y/Z旋转)
```

### 7.6 roll/pitch在新坐标系下的含义 — 不需要改矩阵!

当前VS代码(行3386-3389):
```glsl
mat3 mx = mat3(1,0,0, 0,cp,-sp, 0,sp,cp);    // Rx(pitch) — Y/Z旋转
mat3 mz = mat3(cr,-sr,0, sr,cr,0, 0,0,1);    // Rz(roll)  — X/Y旋转
rp = mz * mx * mpos;                           // 先pitch后roll
```

新坐标系下：
- **pitch(绕X轴)**: 旋转Y/Z → 俯仰(抬头/低头) — 含义不变 ✓
- **roll(绕Z轴)**: 旋转X/Y → 绕身体纵轴倾斜 = **banking**(转弯倾斜)
  - 身体轴现在是Z，绕Z轴=绕身体轴 = 翅膀面内倾斜 ✓
  - 与flap同轴但角度小(±26° vs ±72°)，两者叠加自然

**结论：VS的roll/pitch矩阵定义完全不需要修改！** 只需要：
1. Mesh坐标轴Y↔Z交换
2. flap旋转轴从Y改为Z
3. 身体颠簸方向从Y改为Z(新身体轴)
4. 删除残留错误代码(行3393-3406)

---

## 8. 修改清单

### 8.1 Mesh修改 (`particle_mesh.cpp`)

| 改动 | 位置 | 当前 | 目标 |
|------|------|------|------|
| 身体轴向 | 行840-843 | bodyHeadY=+bodyLen (Y轴) | bodyHeadZ=+bodyLen (Z轴) |
| 身体截面 | 行891-896 | (r*cos a, y, r*sin a) | 需要重新映射到新坐标系 |
| 触角 | 行900-929 | 沿Y轴延伸 | 沿Z轴延伸 |
| 腿 | 行931-989 | Y/Z混合 | 重新映射 |
| 复眼 | 行991-1024 | 中心在Y=eyeCy | 中心在Z=eyeCz |
| addWing顶点 | 行1058-1061 | (vx, vy, zOffset) 法线(0,0,1) | (vx, 0, vz) 法线(0,1,0) |
| addWing参数 | 行1040-1044 | rootY=翅根Y | rootZ=翅根Z |

**或者, 更简单的等效方案**: 在`generateInsectMesh`返回前, 对整个mesh做一个坐标系变换:
- 旧(x,y,z) → 新(x,z,y) (交换Y和Z)
- 这样身体自动从Y轴→Z轴, 翅膀自动从XY平面→XZ平面
- 法线(0,0,1)→(0,1,0) ✓

### 8.2 Shader修改 (`particle_shaders.h`)

| 改动 | 位置 | 当前 | 目标 |
|------|------|------|------|
| flap旋转 | 行3260-3264 | 绕Y轴(X→Z) | 绕Z轴(X→Y) |
| flap法线 | 行3279-3281 | 绕Y轴 | 绕Z轴 |
| flap扭转 | 行3266-3274 | 绕X轴 | 绕X轴(不变, 扭转翅宽方向) |
| 残留代码 | 行3401-3406 | psin/pcos未定义 | **删除** |
| 身体颠簸 | 行3226-3227 | mpos.y += | mpos.z += (新身体轴) |
| 横向摇摆 | 行3230 | mpos.x += | mpos.x += (不变, X仍是左右) |

**flap绕Z轴的新代码**:
```glsl
// 位置: 绕Z轴旋转
float ca = cos(ang), sa = sin(ang);
float px = mpos.x;
mpos.x = ca * px - sa * mpos.y;  // X分量
mpos.y = sa * px + ca * mpos.y;  // Y分量(翅尖上下)
// 翅尖px最大 → mpos.y = sa*px → 上下扇动
// mpos.z不变(翅宽方向不受扇动影响)

// 法线(0,1,0)绕Z轴:
float norX_old = mnor.x, norY_old = mnor.y;
mnor.x = norX_old * ca - norY_old * sa;
mnor.y = norX_old * sa + norY_old * ca;
// 初始(0,1,0) → (-sa, ca, 0) → 扇动时法线变化 ✓
```

### 8.3 CS物理修改 (`particle_shaders.h`)

| 改动 | 位置 | 当前 | 目标 |
|------|------|------|------|
| banking计算 | 行587-603 | vel.x/(speedXY+20) | 不变(X仍是左右, Z是前后) |
| pitch计算 | 行572-585 | atan(-vel.y, speedXY) | atan(-vel.y, speedXY)不变(屏幕Y仍是上下) |

→ **CS物理空间不涉及Mesh坐标轴, 不需要改!** CS物理完全在屏幕XY空间操作。

---

## 9. 数据流验证 (方案A实施后)

### 9.1 平视(uViewAngle=0.5)

```
camPitchAng = 0
Mesh翅膀顶点: (x, 0, z), 法线(0,1,0)
↓ flap绕Z轴: (ca*x, sa*x, z), 法线(-sa, ca, 0)
↓ roll绕Z轴(小角度): 翅膀面内微倾
↓ pitch绕X轴(小角度): 俯仰微调
↓ camPitch绕X轴(0°): 不变
→ worldPos.xy = pos.xy + (ca*x, sa*x) * size
→ 翅尖(x大)在屏幕Y方向上下运动 → 看到翅膀扇动 ✓
→ 法线Y分量(ca)随flap变化 → 光照随扇动变化 ✓
```

### 9.2 俯视(uViewAngle=0)

```
camPitchAng = +90°
Mesh翅膀顶点: (x, 0, z), 法线(0,1,0)
↓ flap绕Z轴: (ca*x, sa*x, z), 法线(-sa, ca, 0)
↓ roll/pitch(小角度)
↓ camPitch绕X轴(+90°): Y→Z, Z→-Y
  位置: (ca*x, 0→Z, z→-Y) = rp = (ca*x, -z, sa*x)  
  → 翅膀展开面朝相机(法线(-sa,0,ca), ca≈1正对相机)
  → 看到翅膀背部展开面 ✓
  → 头部(+Z)→-Y(屏幕下方)? 不对, 头应朝远处或上方

→ 需要验证头部方向!
  身体头=+Z, 经camPitch(+90°绕X轴): +Z→-Y(屏幕下方)
  → 俯视时头部朝屏幕下方 = 朝向观察者 = 正确(从上往下看, 头在近处)
```

### 9.3 仰视(uViewAngle=1)

```
camPitchAng = -90°
↓ camPitch绕X轴(-90°): Y→-Z, Z→+Y
  位置: (ca*x, z, -sa*x) → 但Z分量(深度)变化大
  法线: (-sa, 0, -ca) → ca>0时法线-Z(远离相机) → 看到翅膀背面
  头部(+Z)→+Y(屏幕上方) → 从下往上看, 头在上方 ✓
```

---

## 附录A: 旋转矩阵速查

### 绕X轴旋转角度θ (影响Y,Z):
```
| 1    0     0  |
| 0   cos  -sin |
| 0   sin   cos |
```

### 绕Y轴旋转角度θ (影响X,Z):
```
| cos   0   sin |
|  0    1    0  |
|-sin   0   cos |
```

### 绕Z轴旋转角度θ (影响X,Y):
```
| cos  -sin  0 |
| sin   cos  0 |
|  0    0    1 |
```

## 附录B: 关键代码位置索引

| 功能 | 文件 | 行号 |
|------|------|------|
| CS物理: 飞行力 | particle_shaders.h | 435-614 |
| CS物理: 鼠标交互 | particle_shaders.h | 321-357 |
| CS物理: roll/pitch积分 | particle_shaders.h | 572-603 |
| VS: camPitch计算 | particle_shaders.h | 3018-3027 |
| VS: flap变换 | particle_shaders.h | 3232-3290 |
| VS: roll/pitch旋转 | particle_shaders.h | 3386-3389 |
| VS: 残留错误代码 | particle_shaders.h | 3393-3406 |
| VS: camPitch旋转 | particle_shaders.h | 3408-3423 |
| VS: 透视投影 | particle_shaders.h | 3485-3507 |
| FS: pbrShadeMesh | particle_shaders.h | 3989-4151 |
| FS: 法线贴图 | particle_shaders.h | 4033-4043 |
| FS: 菲涅耳散射 | particle_shaders.h | 4124-4141 |
| Mesh: generateInsectMesh | particle_mesh.cpp | 820-1080 |
| Mesh: addWing | particle_mesh.cpp | 1040-1066 |
| UI: viewAngle_ | particle_ui.cpp | ~364 |
| UI: mouseAttract_ | particle_ui.cpp | ~368 |
| UI: fresnel_ | particle_ui.cpp | ~462 |
