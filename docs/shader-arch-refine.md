# 全量 Shader 编译架构重构方案（cs_physics 之外的其余大 shader）

> 事务#2587 · 2026-11 · 状态: 方案定稿待批
> 姊妹文档: [particle-physics-refine.md](particle-physics-refine.md)（cs_physics 106s 巨函数拆分, 已完成方案）
> 总原则（风主钦定）: **类型间交互用共享数据实现，而不是共享代码。**

---

## 1. 全量盘点与编译耗时基准（实测, D3DCompile/d3dcompiler_47, 本机）

全部 179 个 shader 按 include 展开（复刻 shader_manager 的宽松引号匹配+resolveInclude 相对当前文件目录语义）后的实测:

| shader | 展开KB | SKIP-OPT | OPT(全优化) | 项目实际裁定 | 展开的片段数 |
|--------|--------|----------|-------------|--------------|--------------|
| **particle/cs_physics** | 550 | **106.2s** | 栈溢出(#2162) | SKIP(强制) | 31 |
| **particle/fs_particle_mesh** | **168** | **7.75s** | 优化器internal error | SKIP(强制) | 17 (type/) |
| **particle/cs_emit** | 94 | 2.39s | **12.79s** | **OPT(默认)** | 7 (type/) |
| particle/vs_particle_mesh | 132 | 1.07s | 4.38s | OPT | 12 (type/) |
| particle/fs_particle | 50 | 1.11s | 优化器bug | SKIP(强制) | 10 (type/bb_*) |
| sky/ps_sky | 66 | 1.99s | 6.79s | OPT | 1 |
| ocean/ps_ocean | 46 | 0.31s | 1.27s | OPT | 2 |
| sky/ps_clouds | 30 | 0.76s | 1.42s | OPT | 1 |
| ocean/ps_ocean_surface | 47 | 0.03s | 0.08s | OPT | 2 |
| scene/fs_scene_mesh | 18 | 0.04s | 0.12s | OPT | 1 |
| sway/ps_sway | 16 | 0.04s | 0.15s | OPT | 0 |
| particle/vs_particle | 32 | 0.16s | 0.48s | OPT | 0 |
| 其余 ~160 个 | <16 | <0.2s | — | — | — |

结论:
1. cs_physics 一枝独秀（106s）, 方案已定稿（姊妹文档）
2. **第二梯队 = 粒子发射/渲染四宿主**（cs_emit 12.8s + fs_particle_mesh 7.75s + vs_particle_mesh 4.4s + fs_particle 1.1s）——它们全部携带 **#10646 type/ 模块激活集过滤**机制, 与 cs_physics 同构的 permutation 痛点: 改任一 type/ 片段→宿主全量重编; 激活集切换→组合爆炸缓存(#11678 全量版兜底)
3. 环境族（sky/ocean/scene/sway）≤6.8s 且变更频率低——非重点
4. d3dcompiler_47 优化器 bug 的受害者是**巨函数**: fs_particle_mesh(168KB)/fs_particle(50KB) 被迫 SKIP_OPTIMIZATION（运行性能损失）

## 2. 痛点机制（与 cs_physics 同构）

四宿主的 #10646 机制（shader_manager.cpp:99-102, 713-728）:
- `g_activeTypeFiles` 激活集 → expandIncludes 时未激活的 type/ 模块输出空行（1:1 行号占位）
- 优点: 过滤版更小更快
- 缺点: ①组合 2^N 不可枚举→缓存键爆炸; ②#11678 全量版回退→一次变更编两份; ③gen 预热恒全量键→首跑过滤版必 miss
- cs_emit 同时是 #11678/pickActiveVariant 回退名单四文件之一 → 实际每次变更 2 份 ×12.8s

## 3. 重构方案

### 3.0 总体策略
延续 cs_physics 方案的两大武器, 按管线形态落地:
- **计算管线（CS）**: 多 dispatch + 独立编译单元（共享数据缓冲传递状态）
- **渲染管线（VS/PS）**: **per-type 特化 shader + 既有 per-type draw 批一一对应**（渲染的正确性约束——透明 billboard 需全局深度排序——决定了 bb 族保留单批 uber; 而 mesh 族早已逐类型分批, 特化是零架构风险的对位升级）
- **permutation 机制全退役**: #10646/#11678/pickActiveVariant 在各域逐个拆除, 激活=运行时 shader 选择（激活集变化零编译）

### 3.1 P1 — cs_emit 发射拆分（预计收益: 12.8s×2份 → <1s×1单元）

**现状**（cs_emit.hlsl:375-409）: 单 CSMain(numthreads 64), 线程=出生配额序号 ei → 线性扫 emitters 求和映射 (em, li) → `type/cs_emit_*` 7 片段 if 分支 → emitterAlive 配额 Interlocked → freeList pop（#2540 头弹 cursor）→ 写粒子。

**拆分设计**（与 cs_phys 同构, 发射天然 per-emitter 无跨类型交互）:
```
新建: hlsl/particle/cs_emit_base.hlsl   — decl+EmitterGPU映射+配额/头弹/分配库(cs_emit:330-409 抽取)
      hlsl/particle/cs_emit_fish.hlsl   — CSMain{公共头 + type/cs_emit_fish.hlsl}
      cs_emit_bird / cs_emit_snow / cs_emit_fire / cs_emit_fw / cs_emit_spark / cs_emit_fishspawn  同构
      (cs_emit.hlsl 删除)
C++:  dispatch 由 1 次 → ≤8 次(按发射器类型分组; CPU 已知各 emitter 类型——uploadEmitterData 上传侧):
      每类型一次 Dispatch(该类型 emitters 总配额/64), CSMain 内只处理 typeParams.x==本类型 的 emitters
      (候选集过滤=每线程一次 if, 语义≡原 (em,li) 映射+分支)
交互面核查: emitterAlive/freeList/freeCursor/fwRing/maxLiveSlot 全为 Interlocked 原子——
      多次 dispatch 与单 dispatch 内多线程竞争语义完全一致, 无跨 dispatch 顺序依赖 ✓
退役: #10646 对 cs_emit 的过滤 + #11678/pickActiveVariant 对 cs_emit 的回退(整体删除于四文件名单)
收益: 改 cs_emit_fish 片段 → 只编 cs_emit_fish(~20KB, <1s); 其余类型缓存命中
```

### 3.2 P2 — mesh 渲染族 per-type 特化（预计收益: 7.75s/4.4s → 每类型 <1s）

**现状**:
- vs_particle_mesh(132KB): 单 VSMain 巨函数, type 分支遍布 1500 行; 12 个 type/ 片段以**三段式**注入函数体不同位置: `vs_fish_a`(643 主变形段)/`vs_fish_b`(951 皮肤段)/`vs_fish_c`(1046 细节段), bird/insect 同构 a/b
- fs_particle_mesh(168KB): PSMain 薄壳(:1393) → mainBody() 巨函数含 17 个 type/ 片段分支
- **draw 侧已 per-type 化**（这是本方案零架构风险的根基, render.cpp 实证）:
  - 鱼专批 `DrawInstanced(fishDrawVerts, drawFishPad_)`(:1906)
  - 雹专批 `DrawInstanced(hailDV, drawHailPad_)`(:1863)
  - 雪flake专批 `DrawInstanced(6, drawFlakePad_)`(:1849, #2527 索引)
  - 纸片真深度专 pass `uCurrentType=3`(:2031-2032, VS 内类型裁剪)
  - 昆虫halo专 pass `uHaloPass=1`(:2005)
  - 阴影 caster pass `uCurrentType=-4`(:1682)
  - mesh 大类 mega-draw `DrawInstanced(maxDraw, drawMeshPad_)`(:2012, #2485 哨兵范围, VS 动态裁剪)

**拆分设计**:
```
VS 重组: vs_particle_mesh.hlsl → vs_mesh_base.hlsl(decl/PsoIn公共段/类型无关光照雾)
         + 每类型宿主: vs_mesh_fish.hlsl = base + vs_fish_a + vs_fish_b + vs_fish_c (三段拼回单一 VSMain)
         vs_mesh_bird/bird_a+bird_b / vs_mesh_insect / vs_mesh_paper / vs_mesh_snow / vs_mesh_smoke / …
         片段源零修改; per-type 宿主内 type 恒为常量分支上下文 → fxc 死代码消除(残余 if 均可常量折叠)
         ⚠ 片段外层 if(type==X){} 壳的剥离需逐片段编译验证(块作用域/return 语义, fxc undefined 兜底)
FS 重组: fs_particle_mesh.hlsl → fs_mesh_base.hlsl(PsoIn/gl_FragCoord翻转/mainBody骨架)
         + fs_mesh_fish/bird/insect/snow/paper/… (type 片段各入对应宿主)
draw 对位: 已有专批/专pass(鱼/雹/flake/纸片/halo/caster) 直接换特化 shader;
         mesh mega-draw 拆 per-type draw: cs_compact 扩展 per-mesh-type 索引列表
         (#2527 FlakeIdx 同款模式: counters 新增 [506..510+] BIRD/INSECT/PAPER/SMOKE/…Idx + cs_compact 归类 + draw 循环 N 批)
         → 类型裁剪从"VS 动态分支×mega实例数"变为"draw 粒度", 顶点着色量随激活类型缩减(运行性能顺带收益)
退役: #10646 对 vs/fs_particle_mesh 的过滤 + pickActiveVariant 名单项
优化器bug: 每类型单元 ~20-60KB, 逐个复测开 O1(#2162 裁定仅因巨函数触发) → 摆脱 SKIP, 渲染质量/性能双收益
收益: 改 fs_fish.hlsl(鱼皮肤) → 只编 fs_mesh_fish(<1s); 改鱼游动动画 → 只编 vs_mesh_fish
```

### 3.3 P3 — billboard 族（fs_particle/vs_particle）: **维持现状**

**理由**（渲染正确性约束, 非惰性）:
- billboard 全类型单批绘制是**透明深度排序约束**（cs_bb_sort 全局 -z 排序 → 单批 back-to-front; 分类型批=排序破坏=半透明错误）
- fs_particle 实测仅 1.1s（SKIP), vs_particle 0.5s——第二梯队里最不痛
- #10646 过滤版对这些宿主已经有效且小
- 唯一可做的小优化（可选）: fs_particle 的 bb_fn_*/bb_call_* 7+7 片段本已按类型文件化, 无需动作

### 3.4 P4 — sky 族可选优化（低优先级）

ps_sky 6.8s(OPT): 单文件 53KB + sky_common 12KB(被 6+ shader 共享)。
- 按功能拆 include(大气散射/Rayleigh/Mie/星星/月亮各成文件)——**改善的是可维护性而非编译时间**(总源不变, 编译时间≈不变, 仅热重载粒度细化到文件级缓存)
- 可选: 特征裁剪宏(昼/夜/星轨等运行时恒定特征编译期固定)——需产品确认
- **建议: 暂不动**(低频域), 仅登记

### 3.5 P5 — 明确不动清单（数据支撑）

| 域 | 实测 | 理由 |
|----|------|------|
| ocean 全族 | 0.03-1.3s | 不痛 |
| scene/sway/render/backend/softbody/contour | <0.2s | 不痛 |
| fs_fullscreen_rain/fs_inject 族 | <1s | 不痛 |
| glsl/ 遗留目录 | — | src 活代码仅 lua_pipeline.cpp 一处引用; GL 后端废弃中, 随 GL 清理专项处理, 不在本方案范围 |

## 4. d3dcompiler_47 优化器 bug 的根治路径

#2162 裁定（bindings.h:602-611）: cs_physics(8.6k行)/fs_particle/fs_particle_mesh 三者 /O1 触发 internal error("argument pulled into unrelated predicate"/栈溢出) → 强制 SKIP_OPTIMIZATION。
- cs_physics → 物理拆分方案内复测（9 单元）
- fs_particle_mesh/fs_particle → P2 拆分后每类型单元逐个复测
- **根因是巨函数**: 拆分后 O1 通过概率高; 若个别单元仍触发, 该单元保 SKIP 并登记（局部化损失）

## 5. 实施计划（依赖顺序 + 每阶段可回滚）

```
Phase A: cs_emit 拆分 (0.5-1 天, 与渲染零耦合, 先行验证"per-type CS"模式)
  A1 基线: cs_emit 三激活态编译计时 + 发射行为截图/计数基线
  A2 cs_emit_base 抽取 + 7 类型宿主 + C++ 分组 dispatch
  A3 #10646/#11678 名单剔除 cs_emit; gen 预热清单更新
  A4 验证: 全类型发射等价(计数/位置分布金标准), 热重载计时实测
Phase B: mesh 渲染特化 (2-3 天, 依赖 A 的模式与 compact 扩展)
  B1 cs_compact per-mesh-type 索引扩展(BIRD/INSECT/PAPER/SMOKE/…) + draw 循环改造
  B2 vs_mesh/fs_mesh base 抽取 + 逐类型宿主(按 fish→bird→insect→snow→paper→smoke 顺序, 每类型: 宿主+draw 对位+编译验证+像素金标准, 完成一个再下一个)
  B3 优化器 O1 复测(逐单元)
  B4 #10646/#11678 对 mesh 四文件退役
Phase C: 收尾 (0.5 天)
  C1 热重载全链路计时表(与本文档基准对照)回填
  C2 全场景目视回归(11 物种+paper 深度+halo+caster+阴影)
  C3 文档同步(bindings §编译flag裁定表更新/规范§2)
Phase D(可选): ps_sky 拆 include(0.5 天, 产品确认后)
```
总工作量: **A+B+C ≈ 3-4.5 天**(不含 D)。建议 cs_physics 方案（姊妹文档）先落地或与本方案 Phase A 并行（二者无文件交集, 唯共享 gen_warmup 清单合并需协调——注意与 #2586 事务的 gen_warmup 改动协调）。

## 6. 风险登记

| 风险 | 等级 | 对策 |
|------|------|------|
| type/ 片段剥壳的块作用域/return 依赖 | 中 | fxc undefined 兜底 + 每类型独立验证(完成一个再下一个, B2 串行策略) |
| mesh per-type draw 的索引列表扩容破坏 compact/defrag 协议 | 中 | 复用 #2527 FlakeIdx 成熟模式; counters 容量核查(kCounterU32=506, 头鱼槽占至 502, [503..505] 仅 3 余量→需扩容决策, 列入 B1 首项) |
| mega-draw 拆 N 批的 CPU draw 调用开销 | 低 | N≤17, 每批 GPU-driven 哨兵范围(既有模式), 主线程仅换 shader+offset |
| 三段式片段(a/b/c)跨阶段共享局部变量 | 中 | 同一 VSMain 内顺序拼接, 作用域不变; 词法分析脚本(temp/phys_split/)复用做依赖核查 |
| cs_emit 多 dispatch 的 freeList 竞争公平性变化 | 低 | 原子语义不变; #2540 头弹游标协议跨 dispatch 仍成立(帧内顺序) |
| caster/halo 等特化 pass 的 uCurrentType 门控遗漏 | 中 | 每专 pass 像素级金标准对比(阴影图/halo 通道) |
| #10646 退役后激活集切换首跑冷编 | 低 | per-type shader 数量少(<17), 全集预热秒级, 无组合爆炸 |

## 7. 验证计划
1. **编译闸门**: 每类型单元三激活态 fxc 全绿
2. **渲染金标准**: 固定种子+固定镜头逐像素 diff(鱼/鸟/虫/雪/纸片/烟雾各一张; 阴影/halo 通道单独)
3. **发射金标准**: 固定种子 N 帧粒子 buffer dump 对比(计数/首槽位置/类型分布)
4. **热重载计时**: 改 type/cs_emit_fish→仅 cs_emit_fish 重编 <1s; 改 fs_fish→仅 fs_mesh_fish; 全链路表回填
5. **帧时间 A/B**: mesh 场景 mega-draw 拆批前后
6. **优化器复测**: 每新单元 O1 编译通过率记录

## 8. 与既有机制的关系总结
| 机制 | cs_physics 方案 | 本方案 | 最终状态 |
|------|------------------|--------|----------|
| #10646 激活集过滤 | 退役(物理域) | 退役(cs_emit/mesh 域) | 仅 bb 族保留(fs_particle/vs_particle, 单批 uber 约束) |
| #11678 全量版回退 | 退役 | 退役(同上两域) | 仅 bb 族保留 |
| #2349 物种宏 | 退役 | — | — |
| #2527 FlakeIdx 模式 | — | 扩展为 per-mesh-type 通用模式 | 复用基建 |
| #2162 SKIP 裁定 | 复测 | 复测(fs_mesh/fs_particle) | 局部化或解除 |

## 9. 实测结果回填 (#2597, 2026-11-06, shader-arch 分支)

### 9.1 Phase A — cs_emit 拆分 (commit 1e580abd8)

fxc 实测七单元全 OPT 绿(gen 0.91 / spark 0.39 / bird 0.71 / fish 5.84(含 fishspawn 主体) / snow 0.45 / fire 0.43 / fw 0.81s)。
**原 12.79s×2 份 → 单单元 <1s(fish 除外)**。金标准: 单鱼零竞争 3000 帧全池换血跨链 diff=0 铁证 ×2 + 11 物种帧 100 跨链≈同链自比量级 + gate 双链全 rc=0。FCC_EMIT_SPLIT=0 双路径回滚通道。

### 9.2 Phase B1 — cs_compact per-mesh-type 索引 (commit 1ed7ca3b5)

bird[0,N)/insect[N,2N)/paper[2N,3N)/smoke[3N,4N) 四域并置单 buffer(typeIdx, uint[4N] 段视图 — ⚠D3D11 CS 5_0 UAV 上限 8, 四独立 UAV 的 CreateComputeShader E_INVALIDARG 实测后重构)。aliveCounter 空位[5..8]计数(counters 不动)。验收: single 3000 帧 diff=0×1048575 + scene 100 帧 219 槽=nA==nB(warp 固有) + 渲染计数守恒 183 + 4K 截图目视。

### 9.3 Phase B2 — mesh 渲染宿主单源特化 (commit 6bbd7635d)

12 宿主(vs/fs_mesh_{fish,bird,insect,snow,paper,smoke}, 3 行式 define+include uber):
- **VS 宿主 6 单元 OPT 全绿**(0.82-1.99s, 产物 35-56KB=折叠生效; uber 4.38s 对照, 2-5×提速)
- **PS 宿主 6 单元保 SKIP**(SKIP 全绿 0.16-1.65s/19-98KB; OPT 6/6 崩 #2162 internal error — **模式级而非巨函数级**, fs_particle_mesh 特定代码模式, 拆分不消解)
- ⚠实现坑: compileFlagsFor/rsSkipCoreOnly 前缀 "hlsl/particle/fs_mesh_" 恰 **22 字符**, strncmp n=23 时第 23 字节比 '\0' vs 'f' 永不等 → SKIP 静默失效 → PS 宿主全走 OPT 崩(gen exit 3 阻断构建)。失败文本仅在 error blob **末行**, 前几行全是 warning 易误导。
- include 机制坑: expandIncludes 递归传裸 inc 名 → 宿主 include uber 必须**全路径**("hlsl/particle/vs_particle_mesh.hlsl")
- 金标准: FCC_MESH_HOST=0/1 双链(同二进制热态) single 3000 帧**粒子池 diff=0×1048575 铁证** + scene 100 帧 194 槽 nA==nB + 4K 截图双 host 目视/统计一致(meanAbsDiff 0.5%) + gate 双链 PASS + 5 连跑 rc=0。VS_HOST_FISH 例外保动态鱼缸(bh6)运行时 ti。
- hostKickBg_+#2228 后台自愈链实证(mesh host build FAILED→回退 uber 渲染不断流→lazy build OK)。

### 9.4 Phase B4 — #10646 mesh 域退役 + uber 鱼族死片段剔除 (commit 95c89df0f)

- uber 链(栈/curRel 含 vs/fs_particle_mesh 且无宿主栈)退出激活集过滤(场景无关单一版本, 激活集切换不再重编 uber)
- 鱼族 5 片段(vs_fish_a/b/c + fs_fish + fs_snowvol)空行占位物理剔除 — bh6 全走鱼批宿主(fishIdx 全收), uber 所有 pass 排除 bh6; ⚠**只有鱼族可剔**(动态 bh5/12/16 走 mega 残, 鸟/虫/烟/纸/雪片段 uber 必留); fs_snowvol=else if(type==6u) 雪花体积走鱼 body 域(鱼批)
- pickActiveVariant 退役 mesh 族(uber+宿主恒全量无变体); typeFilesFor case6 注册退役
- **热重载收益实证**: 改 type/fs_fish.hlsl → 仅 fs_mesh_fish 重编(基础 202KB + 注入 218KB, SKIP 0.3-0.8s×2) **uber 零重编**(B4 前: uber 209KB×16s 级)
- gen 重编一次性(uber 源变 MISS 3.4/6.2s)+宿主 HIT=剔除生效铁证

### 9.5 编译总账(热重载链)

| 变更点 | B4 前(旧) | B4 后(新) |
|--------|-----------|-----------|
| 改 type/fs_fish.hlsl | fs_particle_mesh 基础+注入+fs_mesh_fish ≈ 209KB×2×10s+ | **仅 fs_mesh_fish** 202/218KB SKIP 0.3-0.8s×2 |
| 改 type/cs_emit fish 段 | cs_emit 94KB 12.79s×2 份 | 仅 cs_emit_fish 5.84s |
| 激活集切换(场景换图) | uber/mesh 全量重编组合爆炸 | **零重编**(uber 恒全量单一版本+宿主恒全量) |
| 新增动态类型注册 | 视行为域可能重编 uber | 零重编(uber 恒全量) |

### 9.6 O1 复测结论(§4 根治路径验证)

"巨函数是根因"假设**部分成立**: cs_emit(12.79s OPT→七单元全绿)与 cs_phys(8/9 放开)证实拆分解除; 但 fs_particle_mesh 的 #2162 internal error 是**模式级**(PS 宿主 6 单元拆到 19-98KB 仍全崩) — 该代码模式待 d3dcompiler 更新或代码模式重构, SKIP 局部化保留(与 uber 同 flag 零回退)。裁定已登记 bindings.h §编译flag裁定表。
