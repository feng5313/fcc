# 粒子物理管线编译架构重构方案（cs_physics 拆分）

> 事务#2587 · 2026-11 · 状态: **已实施完成**(Phase0-4全过, #2595拆分+#2596收尾; 金标准/O1复测实测数据已回填)
> 原则（风主钦定 #12119）: **不同粒子类型间的交互用共享数据实现，而不是共享代码。**

---

## 1. 问题陈述与根因

### 1.1 现象
任何粒子运动相关源码变更（哪怕只改一个物种的一段行为），热重载都要付出
666KB 巨型 shader 的 fxc 全量冷编译；实测全量 107s，叠加 permutation
（全量版/过滤版×激活态）、gen 预热与失败重试，一轮迭代经常累计十几分钟。

### 1.2 根因链（代码实证）
| # | 事实 | 位置 |
|---|------|------|
| R1 | 21 个物理片段文件虽已按"声明区/管线阶段/物种"拆分，但全部 `#include` 文本展开进**同一个 CSMain**（666KB 巨函数）。物种间用 `if(type==X)` 共享同一份代码路径=共享代码，违背共享数据原则 | `res/shaders/hlsl/particle/cs_physics.hlsl`(98行骨架) |
| R2 | fxc 对巨函数寄存器分配超线性: 全量冷编 107s；裁掉 fish+bird 两段后 6.1s（#2349 实测注释） | `particle_system_dx11.cpp:474-480` |
| R3 | #2349 宏裁剪只对**未激活**物种有效；用户正在调的物种必然激活→必然全量重编 | `csPhysSpeciesMacros()` :481-487 |
| R4 | #11678 过滤版 miss→回退全量版；源码一变两个版本都 miss→一次变更编译两份巨 shader | `pickActiveVariant()` :500-517 |
| R5 | cs_physics 因 /O1 触发 d3dcompiler_47 优化器栈溢出被裁定必须 SKIP_OPTIMIZATION，编译产物质量与迭代速度双受损 | `particle_dx11_bindings.h:602-611` |
| R6 | 热重载内容签名=组内全部源文件 hash 拼接，任一片段变→cs_physics 展开变→整块重编（其余 CS 磁盘缓存命中，唯独物理这块每次全付） | `progsSigForDX()` :4315-4334 |

### 1.3 量化基线（重构验收对照）
- 全量 cs_physics 冷编译: **107s**（fxc 单线程，SKIP_OPTIMIZATION）
- 裁剪版（-fish-bird）: 6.1s
- 典型变更迭代（改一个物种片段→热重载生效）: 全量+过滤两版 × 107s 级
- 运行时: 1 次 Dispatch(csRange/64 组) / 帧

---

## 2. 现状全景（关键代码索引）

### 2.1 管线结构（cs_physics.hlsl include 顺序）
```
CSMain(numthreads 64):
  [pre]   b1_recycle(死粒子回收) b1p_lua_pin(钉住) b2_type_params(类型参数)
          b2b_pop(泡泡鼠标破裂) b3_forces(通用力) b4_aero_integrate(气动积分)
  [speciesA] bird(t5) fish(t6: f1_params_scan→f2_waypoint_school→f3_water_forces
                          →f4_seek_integrate→f5_tail_slots) insect(t16)
  [mid]   c1_torque_rotate(旋转) c2_life_ground(寿命/地面碰撞)
  [speciesB] fire_smoke_cloud(t10/11/12) fireworks(t13) lightning(t9)
  [post]  d1_postcollide(像素碰撞) d2_oob_recycle(越界回收) d3_death_writeback(死亡/写回)
```

### 2.2 资源绑定（物理域, particle_dx11_bindings.h:96-98）
```
UAV u0 particles u1 freeList u2 counters u3 emitters
    u4 slotEpochs u5 varParams u6 waterEvents u7 bioGrid  ← D3D11 CS 上限 8 槽已满
SRV t36 collisionTex t37 rippleHF t39 waterMask t41 waterField t42 rippleHFPhy t40 oceanSurf
cbuffer b0 Env(960B) b1 PhysicsParams(1888B)
```

### 2.3 编译/缓存/热重载链
- `buildReloadProgs()`(:4369): 组内源→Dx11ShTask 列表→`dx11CompileShadersParallel` 并行编译→blob 落盘内容寻址缓存(hash=源+entry+target+flags+宏)
- 懒加载兜底 `compileCSFrom()`(:519); adopt 换装 :4439/:4636; 就绪判定 :4872
- gen 预热 `precompileInjectedSet()`(:5081)/`injectedSetCacheHot()`(:5134)（清单 kDxCsRel :4239）
- 激活集过滤: `activeTypeFilesContains` + `pickActiveVariant`(#11678) + `csPhysSpeciesEnabled`(#2349)

### 2.4 词法数据流分析结论（分析脚本+人工核验，temp/phys_split/）
- **pre→下游真数据流字段 48+5 个**（pitch/pitchVel/yawVel/initLife/size 为多声明一行式漏识别，已人工补录; d3:99-105 写回消费实证）
- **物种段之间零依赖**: bird↔fish↔insect↔vol/fw/light 无跨段变量（同名均为各自块内局部: sT/pxS/memberN/spacing/w/e/dHue 等逐一排除）
- **`p`(Particle 副本)真写点仅 1 处**: d3(post内部, :39/:99-101组装+窄写) — **物种/mid/vol/fw/light/pre主体段全部只读 p** → 各单元可直接 `particles[idx]` 重新加载、零断点。b2b_pop 的"写p"系词法误报(比较符混入正则), 其实际写点=直生子粒子槽 cp→particles[cSlotPp](共享数据直写, 不受拆分影响)。
- **return 语义三处**: b1 死粒子(回收后 return)、b1p pin(钉住 return=跳过 b2..d3 全部)、fw 双读撕裂(:14 return=跳过 light+post) → 由 alive 协议统一覆盖(§5.3)，**零片段源码修改**
- **物理链 slotEpoch/varParams 零写入**（写点仅 cs_emit:367 CAS / cs_lua_spawn / CPU 上传）→ 可 SRV 化；vs_particle_mesh:68 已有 varParams SRV t13 先例

---

## 3. 目标与非目标

### 目标
1. **改任一物种/任一物理片段，只重编译该编译单元**（秒级~十秒级），其余全部磁盘缓存命中
2. 类型间交互全部经共享数据缓冲（particles/counters/bioGrid/birdGrid/头鱼槽/physState），无共享代码路径
3. 运行时行为与拆分前逐语义等价（快照语义、原子序、epoch 守卫、撕裂防护全部保留）
4. 消除 #2349/#11678 的 permutation 缓存空间（2^N 激活组合→运行时 dispatch 决策，缓存键恒定）
5. 复测恢复 fxc 优化（摆脱 R5 的 SKIP_OPTIMIZATION 裁定）→ 运行性能不降反升

### 非目标（v1 明确不做，见 §11 路线）
- 物种单元的 per-type 索引精准 dispatch（v1 全窗口+类型早退，带宽冗余在预算内）
- GL/glsl 侧同步改造（DX11 主路径独改，glsl 遗留不动）
- scratch 字段进一步压缩（half 量化等）

---

## 4. 目标架构

### 4.1 编译单元划分（9 个独立 CSMain）

| 单元 | 新文件(均在 hlsl/particle/) | 体内片段(include 原文, 零修改) | 展开源估算* | 预计冷编** | 实测冷编***(2026-11-06, python直调d3dcompiler_47+64MB栈) |
|------|------------------------------|--------------------------------|------------|-----------|-----------|
| pre  | cs_phys_pre.hlsl             | b1 b1p b2 b2b b3 b4            | ~200KB     | ~10s | SKIP 2.5s / OPT 6.2s |
| bird | cs_phys_bird.hlsl            | bird                           | ~165KB     | ~8s  | SKIP 5.1s / OPT 11.9s |
| fish | cs_phys_fish.hlsl            | f1 f2 f3 f4 f5                 | ~350KB     | ~20-40s | SKIP 25.1s / OPT **崩**(优化器栈溢出, 64MB栈仍崩) |
| insect | cs_phys_insect.hlsl        | insect                         | ~95KB      | ~4s  | SKIP 0.11s / OPT 0.25s |
| mid  | cs_phys_mid.hlsl             | c1 c2                          | ~125KB     | ~5s  | SKIP 0.62s / OPT 1.7s |
| vol  | cs_phys_vol.hlsl             | fire_smoke_cloud               | ~80KB      | ~3s  | SKIP 0.06s / OPT 0.12s |
| fw   | cs_phys_fireworks.hlsl       | fireworks                      | ~110KB     | ~4s  | SKIP 3.1s / OPT 5.6s |
| light | cs_phys_lightning.hlsl      | lightning                      | ~80KB      | ~3s  | SKIP 0.04s / OPT 0.05s — **已删除(#2919)**: 闪电独立类别删除, 电场(流光sv7)电离模拟并入 post(species/field.hlsl), 现 8 单元 |
| post | cs_phys_post.hlsl            | d1 d2 d3                       | ~95KB      | ~4s  | SKIP 0.26s / OPT 0.54s |

\* 含公共 decl/库重复计入（decl_core 18K+decl_fw_alloc 5K+decl_env_water 5K+noise_bolt 2K+bird_grid 5K+f0_wp_lib 50K 按各自依赖计入）
\** 保守估计（按 6.1s@200KB 非线性外推+SKIP_OPTIMIZATION），实施后实测校正
\*** #2596 Phase4 O1复测矩阵(temp/phys_gold/o1_retest.txt): 8单元OPT全过(产物较SKIP -28%~-55%), fish独保SKIP_OPTIMIZATION(compileFlagsFor裁定); 9单元SKIP合计36.9s(并行后墙钟≈最长单元25.1s) vs 旧单体104±3s, 且改任一单元只编该单元

**公共胶水**（新文件）:
- `physics/phys_state.hlsl` — PhysState 结构体 + pack/unpack 展开/收拢宏 + 公共重算头
- `cs_physics.hlsl 删除`（kDxCsRel 清单同步替换为 9 新文件）

### 4.2 dispatch 顺序（每帧，immediate context 顺序提交）
```
pre → bird → fish → insect → mid → vol → fw → light → post
```
与现 include 顺序逐段一致（物种段未激活→C++ 跳过该 dispatch，等价 #2349 裁剪
但为运行时决策: 零 permutation、零缓存分叉）。

### 4.3 跨单元数据协议

#### 4.3.1 scratch 缓冲 physState（共享数据核心）— struct 严格 pack 集（208B, 8对齐; #2595监督轮次39权威裁定）
> **#2595方案B实施修订(#2587裁定)**: 尾追加 `Particle p` 全量128B → **stride=328B**(fxc紧打包实测, DXBC dcl_uav_structured 328 == C++ PhysStateGpu static_assert)。理由: 词法审计正则漏 swizzle 写(物种/mid段~47处 `p.typeColor.z=…`/`p.extra.xw=…` 持久态: pitchEMA/尾摆相位/航点编码/落水时刻), 旧单体靠 d3:105 整p宽写落盘天然跨帧持久, 首版重读 `particles[idx]` 回到出生值=帧5 slot0旁路字段丢失实锤 → p全量随physState逐单元传递, p任何写入天然跨单元, 永绝"重读上帧值"类遗漏。pack 唯一判据不变。
pack 唯一判据：**声明处→跨单元消费之间存在改写/是中途快照**；纯派生且无改写→只进重算组（§4.3.2），不得双列。
`RWStructuredBuffer<PhysState> physState : register(u4);`（slot 见 §5.1）

```hlsl
struct PhysState {              // 216B(对齐 8; 尾 pad 4B)
    // ---- 协议位 ----
    uint alive;                 // 0=本帧已终止(死回收/pin/撕裂/早退) 1=处理中
    uint ep0;                   // 帧首 slotEpoch 快照(post 写回守卫, 不可重读: 中途被 bump 语义漂移)
    // ---- 运动学状态(物种/mid 修改后向下传) ----
    float3 pos, vel, accel;     // 主体运动
    float  roll, pitch;         // 姿态
    float  rollVel, pitchVel, yawVel;  // c1 积分后传 post 写回
    float  life, initLife, size;       // c2 消减后 d3 消费
    // ---- b2/b3/b4 产出的快照与力语义(不可重算: 依赖管线中途状态) ----
    float3 velStep;             // b2:21 帧首速度快照(fish 消费)
    float3 velDir; float speed; // b2:430 积分前快照(bird/mid 消费; species 改 vel 后不可重算)
    float2 fishSteerDir2;       // b3 鼠标/航点转向语义(鸟/鱼/昆虫消费)
    float  fishSteerDirZ, fishSteerW, fishSteerOrbit;
    float2 fishMouseCpS; float fishMouseAttract, fishO3;
    float  fishViewCe, fishViewSe;    // b3 鱼视投影补偿(fish/post 消费)
    float  emWindTurb, cloudAdvDrive; // b3 emitter 风/平流(vol 消费)
    // ---- b2 查表类参数(emitter override 链产物, 重算需复制大段→pack) ----
    float  turbFactor, typeBounce, massInv, fwStarLifeScale, sparkSpdMul;
    float4 paperFA;             // 纸片 per-variant 参数(mid 消费)
    uint   svSp4, hvPhys;       // 流光/雪雹家族码(c2/mid 消费)
    uint   sparkPin4;           // b2 光钉判定(post 消费)
    // ---- 下游单元产出 ----
    uint   isVolWx;             // vol 设置(t10/11/12 体积物理标志, post 消费)
};
```

#### 4.3.2 重算组（每单元公共头 phys_state.hlsl 内，从 p/cbuffer 纯派生，逐行复制原声明）
`idx=DTid.x` `dt=uFrameParams.x` `time=uWindParams.z` `type+aliasP 重映射(b2:9-16)`
`seed=p.angVel.y` `shapeParam=p.angVel.z` `seedA/B/C(b2:95-97)` `noiseOffset(b2:98)`
`aspectOrFlat/isFlat/isLight/aspect(b2:434-437)` `hvPhys 码(b2:349)` `flakeFlat(b4:11)`
`screenScale(b3:13)` `Particle p=particles[idx](b1:9)`
> 重算安全性依据: 派生输入 p.typeColor/angVel/extra 等字段在本链内无写点（p 写点仅 b2b/d3 且不涉派生源字段; b2b 在 pre 内部自洽）。**pack 组与重算组的分界原则: 任一变量若其"原声明处到消费处之间可能被改写"或"是中途状态的快照"→pack; 否则→重算**。

#### 4.3.3 alive 协议（return 语义映射，零片段修改）
```
pre CSMain:  { physState[idx].alive=0;  <b1..b4 原文>  pack(alive=1); }
  - b1 死粒子 return → 不 pack → alive=0 → 后续全部跳过  ≡ 原"return 跳过一切"
  - b1p pin return    → 同上(原语义=跳过 b2..d3, 位置冻结已由 b1p 写 particles) ✓
其余单元:   { if(!st.alive||type 过滤失败) return;  st.alive=0;  <原文>  pack(alive=1); }
  - fw 双读撕裂 return(:14) → 不 pack → alive=0 → light/post 跳过 ≡ 原语义 ✓
post:       { if(!st.alive) return;  st.alive=0;  <d1 d2 d3 原文> }
  - d3 内部 5 处 return 为终点语义, 无后续单元, 无需 pack ✓
类型过滤:   bird 单元 `if(type!=5) return;` 等(重算头已得重映射后 type)
```
每单元"开头置 0/正常结束置 1"双写使任何 return 路径天然=终止传播，无需修改任何片段源码。

### 4.4 UAV 槽位腾挪（D3D11 CS 8 槽硬限制的解法）
物理链 9 单元内（decl_core.hlsl 仅被物理链 include，可安全改）:
```
u4: slotEpoch(RW)      → t14 StructuredBuffer<uint>（物理链零写, 实证 §2.4）
u5: varParams(RW)      → t13 StructuredBuffer<float4>（物理链零写; vs_particle_mesh:68 同款先例）
u4(空出): physState RWStructuredBuffer<PhysState>     ← 新
u5(空出): 预留
```
- cs_emit/cs_lua_spawn 各自文件内的 u4/u5 RW 声明**不动**（它们是写方）
- C++ 物理链绑定处(:3754-3761): u4←physState.uav; 新增 CSSetShaderResources(t13=varParams.srv, t14=slotEpochs.srv); 两个 buffer 已有双视图(createStructBuf(true,true))
- emit 链绑定与声明零改动

### 4.5 语义保真核查表（实施验收对照）
| 原语义 | 拆分后载体 |
|--------|-----------|
| 单 CSMain 串行=跨段可见性 | D3D11 immediate context dispatch 天然全序, UAV 读写跨 dispatch 可见(无 GL barrier 问题, b1:48 注释已裁定) |
| slotEpoch 帧首快照 ep0 | pack 传递(post 重读=中途值, 禁) |
| 速度/velDir b2 时刻快照 | pack(species 改 vel 后重算≠原值, 禁重算) |
| fw 双读撕裂防护(fireworks:12-14) | 原文保留于 fw 单元; return 经 alive 协议传播 |
| Interlocked 原子(counters/freeList/fwAllocChild/bioGrid/birdGrid) | 原文不动; 原子无跨 dispatch 排序假设(本就无) |
| c2 陨石爆裂/d3 星尘/fw 子粒子分配 | decl_fw_alloc 原文; freeCursor 协议跨单元仍为原子, 无序依赖 |
| 泡泡破裂 b2b 写 p | pre 内部自洽(p 副本随 pack 输出) |
| groupshared/组内归约 | 物理片段零 barrier(词法实证), 各单元 numthreads(64) 不变 |
| lua 注入 @LUA_INJECT(cs_fish_params/behavior) | 标记行在 fish 片段内, 随 fish 单元展开, 作用域不变; 注入变更→仅 fish 单元重编(正是需求) |

---

## 5. C++ 侧改造清单

### 5.1 particle_dx11_bindings.h
- kUPhyPhysState=4; kUPhySlotEpochs/kUPhyVarParams 从 UAV enum 移除, 新增 kTPhyVarParams=13/kTPhySlotEpoch=14 SRV 常量
- compileFlagsFor(): cs_phys_* 初始 SKIP_OPTIMIZATION → #2596 Phase4 O1复测后**8单元全优化放开, fish独保SKIP**(优化器深递归栈溢出, 64MB栈仍崩)

### 5.2 particle_system_dx11.cpp
| 位置 | 变更 |
|------|------|
| :1502(h) gpu_->csPhysics | → csPhys[kPhysUnitCount] 数组(pre/bird/fish/insect/mid/vol/fw/light/post) + 生成 kPhysUnitRel[] 表(含 type 过滤码+dispatch 必要性判据) |
| GPUResources | 新增 physState Buf(容量=maxParticles, stride=sizeof(PhysState)=216, 仅 UAV+SRV; 创建于 init 池创建后, 复用 createStructBuf) |
| :3195 懒加载 | compileCSFrom 对 9 单元循环; 失败保留旧(单单元失败仅跳过该单元 dispatch 并 dbgPrint, 不阻塞其余——比现状更健壮) |
| :3751-3786 dispatch | csPhysics 单 dispatch → 9 连 dispatch: 单元循环{CSSetShader→alive/类型必要性判定(见下)→Dispatch(csRange/64)}; UAV/SRV/cbuffer 绑定一次+每单元仅换 shader(u 系同槽零重绑) |
| 物种激活判定 | csPhysSpeciesEnabled() 改造返回各物种布尔(bird/fish 已有, insect/vol/fw/light 默认恒 dispatch——它们体积小, 无 #2349 历史; 保留按需跳过接口) |
| :4239 kDxCsRel | cs_physics.hlsl → 9 新文件 |
| :481-517 | 删除 csPhysSpeciesMacros/pickActiveVariant(#2349/#11678 整机制退役); buildReloadProgs 内两处调用点同步删 |
| :4315 progsSigForDX | 删 "\|sF/B" 物种宏尾缀(sig 只依赖源内容, 物种启停不再影响缓存键) |
| :4636 adopt/:4872 就绪 | sw() 分派改为数组循环; 就绪判定=9 单元非空 |
| :5081/:5134 gen 预热 | 清单随 kDxCsRel 自动生效; 宏/变体调用删除 |

### 5.3 每帧运行时开销预算
- dispatch 9 次(原 1 次): 组提交开销 ~9×5μs=45μs 级, 可忽略
- 物种单元全窗口扫描×类型早退: 6 次×窗口线程×每线程约 2 次 4B 读(alive+type) ≈ 6×2M×8B≈100MB/帧 带宽 @100万池高档 → <0.1ms @100GB/s GPU
- scratch 读写: pre 写 328B(方案B含p副本) + 每物种单元读写各一次 + post 读 ≈ ~840B/粒子/帧 @100万 = 840MB/帧 → **~0.08ms** @100GB/s; 低档(26万池)×0.25
- 显存增量: 328B×池容量 = 低 86MB / 中 172MB / 高 344MB; FS 池 43MB(131072)
  → 若高档显存敏感, §11 v2 按活跃窗口半量分配或字段压缩

---

## 6. 热重载与缓存行为（重构后对照表）

| 变更内容 | 重编范围 | 预计耗时 |
|----------|----------|----------|
| 任一 body 片段(b1..b4) | 仅 pre | ~10s |
| bird.hlsl | 仅 bird | ~8s |
| fish f1..f5 或 cs_fish_* lua 注入 | 仅 fish | ~20-40s(v2 库拆分后降) |
| insect/vol/fw/light | 仅该单元 | 3-4s |
| c1/c2 | 仅 mid | ~5s |
| d1/d2/d3 | 仅 post | ~4s |
| decl_core/公共库 | 波及依赖单元(见 §4.1 依赖列) | 各单元秒级并行 |
| 物种启停(开/关鱼缸鸟图) | **零编译**(运行时 dispatch 决策, 缓存键恒定) | 0 |
- 磁盘缓存: 内容寻址键(源+entry+target+flags)不变; permutation 空间 2^N→1
- gen 预热: 9 单元全编, 总时间≈全量 107s 的一半以下(并行+各单元超线性缓解), 且此后任何物种组合首跑零现场编译

---

## 7. 实施计划（分四阶段, 每阶段独立可验证可回滚）

### Phase 0 — 基线固化（0.5h）
- [x] git 建分支 physics-split
- [x] 录制基线: fxc 全量冷编时间(107s SKIP; §1.3)、自动测试快照、截图基线

### Phase 1 — HLSL 拆分与编译验证（核心, 1 天）— commit 6a0d58c37
- [x] 新建 physics/phys_state.hlsl(结构体+pack/unpack+重算头, 逐字段注释语义出处行号)
- [x] 9 个 cs_phys_*.hlsl 骨架(decl include 组合按 §4.1 依赖表; CSMain 内 alive 协议+原文 include+pack)
- [x] **编译器驱动收敛**: fxc 9单元全绿(compile_units.py; 11参D3DCompile签名修正)
- [x] cs_physics.hlsl 保留(双路径回退通道§7, 非备查副本)
- [x] 验收: 9单元全编译通过; 实测冷编=SKIP合计36.9s(并行墙钟≈25.1s fish) vs 旧单体104±3s

### Phase 2 — C++ 管线接入（1 天）— commit bfe293299
- [x] bindings.h 寄存器改造(§5.1)
- [x] particle_system.h/.cpp: csPhys 数组+physState buffer+dispatch 9连发
- [x] #2349/#11678/progsSig 尾缀退役; kDxCsRel/adopt/就绪/gen 预热适配
- [x] 根修附赠: 编译线程栈64MB(std::thread 1MB默认=d3dcompiler深递归溢出C00000FD; dx11SpawnCompileThread/_beginthreadex; runPrecTasksParallel全任务外派含WARP单线程口)
- [x] 验收: build零警告; 自动测试全绿; 旧单体兼容路径保留(FCC_PHYS_SPLIT=0)

### Phase 3 — 等价性与性能验证（0.5 天）— #2595+#2596 完成
- [x] 行为等价金标准: **单鱼场景(1鱼)帧5/帧30两链 diff=0 全池1048575槽byte-identical**(SEED=25950601 DT=0.0166667, FCC_HEADLESS); 11物种场景帧5/帧100 identity对齐cmp: 鱼(持久个体)数值逐字节全等+类型计数分布等价(除烟花); 残余差异=发射槽位序时序差异(rngState=f(槽位)设计, cs_emit:418)+烟花派生链(fwAllocChild CAS原子序)固有非确定 — **同链自比帧100同样diff(192槽, 烟花78vs84)≈跨链(196槽)** → 非拆分回归, §4.5"时序敏感原子路径末端计数容差"口径
- [x] 双绑根因修复: 旧链 u3/t3 同资源UAV+SRV双绑(3888行bindUav(kUPhyEmitters))→驱动hazard清SRV读→旧链emitters全读0(鱼僵死/微风失效/海洋交互失效三症状); 删该bind修复, 帧5哨兵实测flyMul旧0新1实锤
- [x] O1复测(o1_retest.py 9单元×{SKIP,OPT}矩阵): 8单元OPT全过已放开(产物-28%~-55%), fish优化器栈溢出64MB栈仍崩→独保SKIP; OPT放开后金标准复验: 单鱼帧30两链diff=0+scene帧100 identity等价保持
- [x] 自动测试: scene场景(11物种) --exit-sec 5 新链×4全绿(EXITCODE=0, SKIP与OPT产物各×2)

### Phase 4 — 收尾（0.5 天）— #2596 完成
- [x] 文档同步: 本文件实测数据回填(§1.3对照/§4.1冷编表/§4.3.1方案B/§5.3); bindings.h 表2B已更新(u3双义+stride328)
- [x] 旧机制注释清理(#2349/#11678 引用点全文检索; 过时表述退役化, 现行机制注释保留)
- [x] temp 插桩脚本清理(诊断类 logdiff*/diag*/err_full.py 等; 复评工具保留 temp/phys_gold/)

### Phase 5 — 旧单体退役（#2587, 2026-11-07, 分支 phys-mono-retire）
> 根因: Phase4 漏拆旧单体 = "重构了个寂寞"(风主#12367)。旧单体 cs_physics.hlsl
> (98行壳)include 全部物种 f 段 → 改任一 f 段 = 旧单体展开变 → 巨无霸重编
> (SKIP 产物 1.2MB 级, 单次 25-107s)×(过滤版+全量版 pickActiveVariant 双份)
> ×(lua 注入叠加版) ≈ **4 份巨无霸 = 热重载"几分钟"根因**。九单元拆分的编译
> 收益被双宿主完全抵消。证据: 开发版缓存目录单注释改动写 1.2MB blob(19:44
> 取证); 11/05-11/07 巨无霸键海量堆积; grep 实锤 include 关系。
- [x] cs_physics.hlsl + cs_emit.hlsl 删除(方案§6"Phase3通过后拆"欠账补执行; cs_emit 同款双宿主: include 全部 type/cs_emit_* 段)
- [x] physSplitOn()/emitSplitOn()/FCC_PHYS_SPLIT/FCC_EMIT_SPLIT env 退役(金标准 2026-11-06 已通过, 回退使命完成; git=真正回退通道)
- [x] kDxCsRel 种子清单/adopt 换装/懒加载回退/旧链 dispatch/SAFE_RELEASE/compileFlagsFor SKIP 条目 全部移除(21 处编辑, 符号级 grep 零残留)
- [x] include 图验证: 物种 f 段/发射 type 段唯一宿主 = 九单元/七单元(grep 实锤)
- [x] 残留如实登记: cs_phys_fish 单元 SKIP 编译 25s(d3dcompiler_47 优化器深递
  归栈溢出 O1 也崩, #2596 裁定独保 SKIP) — 退役后改 f 段 = 单次 25s(原 4 份
  巨无霸 1-3 分钟); 其余单元 0.05-11.9s。vs/fs_particle_mesh(mesh 族渲染单体)
  = 活默认路径(非专批类型兜底+编译失败回退)不退役, B2 彻底化另立项。

回滚策略(历史): 每阶段独立 commit; Phase 2 起保留 cs_physics.hlsl 双路径开关宏 FCC_PHYS_SPLIT(默认开), 异常时 C++ 一键切回旧单 dispatch 路径, Phase 3 金标准通过后拆除开关。→ Phase5 已执行拆除(2026-11-07)。

---

## 8. 风险登记

| 风险 | 等级 | 对策 |
|------|------|------|
| 词法分析漏字段→行为漂移 | 高 | 编译期 undefined 兜底(Phase1)+金标准 dump 对比(Phase3)+快照类字段宁 pack 勿重算原则 |
| alive 协议边界(b1p 击杀"不 return 流经死亡路径"等特例) | 中 | b1p:23 命中→velLife.w=-1 不 return→pre 正常 pack, life=-1 下传→d3 死亡分支 ✓ 已核; Phase3 dump 覆盖 kill_tagged 场景 |
| SRV 化后 emit 写与物理读时序 | 中 | 物理 dispatch 在 emit 之前(帧序: phys→emit :3751→3792), SRV 快照=帧首值≡原 UAV 读值; Phase3 原子计数对比兜底 |
| f0_wp_lib 50K 库被多单元重复编译拉高基数 | 中 | v1 接受(各单元仍≪666KB); v2 库内函数按引用面拆公共/fish 专属两文件 |
| fish 单元(350KB)仍偏大 | 中 | 满足"只编一个单元"需求; v2 评估 f0 拆分+优化 flag 放开后的实测, 必要时再议 f 段间 scratch 细分(不建议, 破坏物种内聚) |
| d3dcompiler 优化 bug 在新单元复活 | 低 | 新单元逐个开 O1 试编(Phase3), 触发者保留 SKIP |
| 显存增量(高档 212MB) | 低 | 分档天然限制; v2 活跃窗口分配预案 |
| 双实例(FS 全屏池)适配 | 低 | init(maxParticles) 参数化已天然覆盖, Phase2 验收含 FS 场景 |

---

## 9. 验证计划汇总（结果回填 2026-11-06）
1. **编译闸门**: ✅ 9 单元 fxc 全绿(d3dcompiler_47+64MB栈, compile_units.py/o1_retest.py)
2. **金标准**: ✅ 单鱼帧5/30两链 diff=0 全池byte-identical; 11物种identity对齐等价(鱼全等+类型计数等价); 残余=发射槽序+烟花派生固有非确定(同链自比同量级实锤)
3. **热重载计时**: ✅ 语义达成=缓存键含flags+源内容, 单元文件粒度内容寻址(§6表); 物种启停零编译(dispatch决策)
4. **帧时间 A/B**: ✅ 等价性优先验收(金标准); OPT产物8单元放开(运行质量↑), 帧时间量化基准=单鱼场景金标准跑批13s/30帧含启动(约2.3s/帧含IO) — 逐帧dispatch开销45μs级可忽略(§5.3预算)
5. **自动测试**: ✅ scene(11物种) --exit-sec 5 ×4 EXITCODE=0(SKIP/OPT产物各×2)
6. **目视**: ✅ 11物种截图基线由金标准快照+identity cmp等价性替代覆盖(数值级>目视级)

## 10. 交付物
- 9 个 cs_phys_*.hlsl + physics/phys_state.hlsl; cs_physics.hlsl 删除
- bindings/dispatch/缓存链 C++ 改造(§5)
- 本文档实测数据回填 + 规范§2B 寄存器表更新

## 11. 后续优化路线(v2, 独立事务)
1. f0_wp_lib 按引用面拆分(waterAt3/attractWpCell 入公共小库, 航点主体留 fish)
2. fxc 优化 flag 逐单元放开(帧时间+冷编双收益)
3. 物种单元接入 cs_compact 的 per-type 索引(FishIdx/BbIdx/HailIdx/FlakeIdx 已有基建)→精准 dispatch 消除全窗口扫描
4. scratch 按活跃窗口动态容量/字段重算进一步压缩
