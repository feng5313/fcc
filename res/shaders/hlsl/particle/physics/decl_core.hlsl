// ============================================================================
// [cs_physics·decl_core.hlsl] 粒子结构/UAV缓冲/计数器/Env cbuffer/发射器GPU/动态变体系统 声明区
// (DX11译自 glsl/particle/physics/decl_core.glsl)
// SSBO→UAV按规范§2B寄存器表: u0 particles,u1 freeList,u2 counters,u3 emitters,
// u4 slotEpochs(GL binding12),u5 varParams(GL binding13),u6 waterEvents(decl_env_water),
// u7 bioGrid(bio_grid.hlsl)。松散uniform全部并入b1(布局见下)。
// 管线位置: 翻译单元声明区
// ============================================================================

// 粒子/发射器核心结构单一真源(#3113): 布局探针(编译期断言)+CPU侧static_assert双侧锁定
#include "hlsl/particle/common/decl_structs.hlsl"
RWStructuredBuffer<Particle> particles : register(u0);    // GL binding=0 coherent
RWStructuredBuffer<uint>     freeIndices : register(u1);  // GL binding=1 coherent
// 每槽epoch(单调递增uint) — 安全环抢索取时bump; 槽主帧首快照ep0,
// 写回前比对≠即被索取→放弃写回(防128B撕裂)。GLSL核心原子仅标量uint,
// Particle无标量成员 → 独立epoch数组(GL binding=12)
// (事务#2587拆分§4.4修订: 保持RW-u4 — decl_fw_alloc.hlsl CAS索取方编译期活跃(被调用
//  函数体fxc做语义检查不DCE), SRV化非法; u4让位计划取消, physState→u3/emitters→t15)
RWStructuredBuffer<uint>       slotEpoch : register(u4);
// ============================================================================
// b0: Env 块(原std140 UBO, 字段顺序/数量逐字节一致, 全部float4数组)
// 等价C++ struct:
// struct alignas(16) EnvCB {            // 960B = 60 reg
//     XMFLOAT4 uWindBase, uWindParams, uGround, uBoundsMin, uBoundsMax, uFrameParams;
//     XMFLOAT4 uCollision;              // +96
//     XMFLOAT4 uCollision2;             // +112
//     XMFLOAT4 uTypePhysics[17];        // +128
//     XMFLOAT4 uTypeMass[5];            // +400
//     XMFLOAT4 uTypeBuoyancy[5];        // +480
//     XMFLOAT4 uBreezeWind;             // +560
//     XMFLOAT4 uAirwaveWind;            // +576
//     XMFLOAT4 uTypeWindScale[9];       // +592
//     XMFLOAT4 uMouse;                  // +736
//     XMFLOAT4 uMouseRadiusScale;       // +752
//     XMFLOAT4 uViewScale2;             // +768
//     XMFLOAT4 uImgContent;             // +784
//     XMFLOAT4 uScreenRT;               // +800
//     XMFLOAT4 uGlobalWind;             // +816 (粒子面板风废除: xy等效向量 z全局湍流)
//     XMFLOAT4 uMouseTrail[8];          // +832 (#2483 鼠标轨迹环, 见cbuffer注)
// };
// ============================================================================
cbuffer Env : register(b0) {
    float4 uWindBase;        // 风基础向量
    float4 uWindParams;      // .x风噪声尺度 .y时间流速 .w视图缩放(本帧RT比)
    float4 uGround;          // .x地面高度
    float4 uBoundsMin;       // 世界域min (.w=viewScale枢点x)
    float4 uBoundsMax;       // 世界域max (.w=viewScale枢点y)
    float4 uFrameParams;     // .x=dt .y=扫描窗口span .zw=视图平移增量
    float4 uCollision;
    float4 uCollision2;      // .x=RT高
    float4 uTypePhysics[17]; // x=gravity y=bounce z=windFactor w=turbFactor
    float4 uTypeMass[5]; // per-type mass: uTypeMass[type/4][type%4], 0=极轻(高阻力悬浮)
    float4 uTypeBuoyancy[5]; // per-type buoyancy: 正=上升(px/s²)
    float4 uBreezeWind; // 微风风力 xyz (x=右, z=画面深处; 3D水平风#11549; 雨/云雾免疫)
    float4 uAirwaveWind; // 声浪风力 xyz (x=右, z=画面深处; 3D水平风#11549; 雨/云雾免疫)
    float4 uTypeWindScale[9]; // per-type [breezeScale, airwaveScale] packed 2 types per vec4 — 17 types need 9 vec4
    float4 uMouse; // xy=鼠标世界坐标, z=吸引强度(-1~1), w=散开冲量(>0=施加径向力)
    float4 uMouseRadiusScale; // x=鼠标吸引/驱离影响半径倍率 (主系统1.0, FS全屏2.0)
                              // y=#2483鼠标在域标志(1=光标在画面/窗口内) —
                              //   泡泡/气球鼠标破裂(b2b_pop)命中门控
    float4 uViewScale2; // x=viewScaleY(RT高比例) — RT宽高量化/封顶异步跳变时
                         // y分量须按高比跟随(y用宽比会累计纵向漂移)
    float4 uImgContent; // 内容域矩形(居中世界系: min.xy+size.zw, px) —
                         // ⚠不变式: ≡本帧实际FBO/CS世界域(main_dx11在cap/
                         // 量化/云雾降采样全部生效后推送) — 锚点分数≡RT分数
                         // ≡屏幕分数(overlay整幅RT→AABB拉伸精确逆映射)。
                         // b1p钉住粒子锚点绝对定位基准(cs_lua_spawn写锚):
                         // 幂等, 多次dispatch/跳帧/RT量化跳变全免疫, 替代增量
                         // 比例法(量化帧失准=纵横压扁)。zw<1=无效。
    float4 uScreenRT;   // xy=RT宽高(px) — b1p尺寸锚消费(size=锚×h×1080/
                         // rtH; imgRect≡RT域 ⇒ ≡锚×1080出生定死, 屏上∝图片高,
                         // 消除VS screenScale与格距解耦漂移)。std140尾部追加。
    float4 uGlobalWind; // 全局风(粒子面板风废除): xy=等效向量(微风+声浪换算,
                         // X右Y上; 纸折态等形态学消费), z=全局湍流0~2(微风面板)
    // #2483 鼠标轨迹环(泡泡/气球b2b_pop连续轨迹判定): CPU主系统每帧从统一采样层
    // mousesample(水波同源,不二次平滑)记点 — xy=与uMouse.xy同域世界px,
    // z=有效(mouseInside), w=age秒。整槽0=无轨迹(仅主系统写入; FS/无鼠标端恒零)。
    float4 uMouseTrail[8];
    float4 uWorldScale;      // +960 #2720 世界尺度: x=k(图片渲染高/1000, 图片高=100m;
                             //      imgRectFbo_单源CPU直传) y=渲染高px — 重力/坠速按k缩放
    // 声浪事件驱动(节律事件/大音量重低音事件): 昆虫/飞鸟/鱼群 行为层消费,
    // 强度受 per-emitter 声浪系数节制(soundCoeffAmp)
    float4 uSoundEvents;     // x=节律脉冲0~1(0.15s保持) y=驱散脉冲0~1 z=节律事件序号 w=驱散事件序号
    float4 uSoundEvents2;    // xy=节律共享转向(X=右,y=Z深处) z=竖直Y(爬升/俯仰) w=航向保持包络(事件后0.8s衰减)
    float4 uSoundDir;        // x=声浪力度方向x, z=声浪力度方向z(画面深处) — 驱散方向; w=节律活跃0/1(5s内有节律事件)
};
// per-emitter 风 (粒子面板风已废除)
// windEnv.xy=外部系统注入风(天气云风/RPC; 普通粒子恒0), .z=全局湍流,
// .w=复用槽(星尘/旋转vfxF/叶族出生模式)
// 粒子 extra.y = 发射器索引; 越界(无归属/占位粒子)回退 uWindBase
// (CPU恒0=无风, w=全局湍流)
// ⚠ 布局与 uploadEmitterData EmitterGPUData 严格一致 (14×vec4=224B, #3113修正
//   过时13×vec4口径): windEnv 是第9个vec4 → 逐emitter寻址步进224B, 不能当作
//   紧凑vec4数组步进16B!
// velParams.y=vfxB(发光), .z=vfxC(鼠标吸引), .w=vfxA(翅膀频率);
// lightParams/anisoParams/normalWind = per-emitter光照/各向异性/法线+风系数
// (struct定义已并入 common/decl_structs.hlsl 单一真源 #3113)
// (事务#2587拆分§4.4修订: u3→t3 SRV(全局SRV规范槽kTEmitters=3) — 物理链零写入实证
//  (引用面70行全读; 写方=CPU上传链); u3让位physState scratch(phys_state.hlsl声明);
//  C++绑定Phase2: 物理链9单元t3←emitters SRV视图, u3←physState buffer UAV)
StructuredBuffer<EmitterGPU> emitters : register(t3);    // GL binding=3 EmitterWindBuffer
// varParams[type*1024+variant*4+i] (GL binding=13; 与 vs_particle_mesh 同布局):
//   i=0 shape(mode,aspect,scale,bend) / 1 fallA(flutterMul,tumbleMul,yawSpin,swayAmp)
//   / 2 fallB(swayHz,glide,dragMul,massMul) / 3 user(lua自由通道)
//   — 默认=硬编码观感; 256变体×4vec4/类型
// (事务#2587拆分§4.4修订: 保持RW-u5 — 引用面活跃(b2查表链)且本声明全局唯一(跨链共享,
//  emit链写方); physState占位计划取消→无槽可腾; t13先例仅vs_particle_mesh单翻译单元)
RWStructuredBuffer<float4> varParams : register(u5);
// #2483 点到线段最近点向量(2D) — b2b_pop鼠标轨迹连续判定用(水波dropSeg
// 点到线段SDF的CS同款几何): |返回值|<域半径 ⟺ 线段与圆域相交, 无采样死角
float2 segClosestPp(float2 p, float2 a, float2 b){
    float2 ab = b - a;
    float t = dot(p - a, ab) / max(dot(ab, ab), 1e-9);
    t = clamp(t, 0.0, 1.0);
    return p - (a + ab * t);
}
// ============================================================================
// b1: 每shader松散uniform参数块 (原GLSL全部松散uniform并入; 收录本文件与
// decl_env_water.glsl两处声明; 按16字节对齐手工布局, int数组4个/reg打包为int4)
// 等价C++ struct(与HLSL逐字段一致, C++端particle_dx11_bindings.h收录):
// struct alignas(16) CsPhysicsParams {            // 1632B = 102 reg
//     XMFLOAT4 uTypePixelCollision[16];  // +0    (原decl_env_water) 64类型像素碰撞
//     XMFLOAT4 uLuaKillTag[8];           // +256  (原decl_core) Lua标签击杀8×vec4
//     XMFLOAT4 uLuaMove[12];             // +384  (原decl_core) Lua标签批量变换4槽×3vec4
//     XMFLOAT4 uFishMaskRect;            // +576  (原decl_env_water)
//     XMFLOAT4 uOceanAlignA;             // +592
//     XMFLOAT4 uOceanAlignB;             // +608
//     XMFLOAT4 uOceanAlignC;             // +624
//     XMFLOAT4 uOceanAlignD;             // +640
//     XMFLOAT4 uBioGrid;                 // +656  (原decl_env_water)
//     XMFLOAT3 uBioGridMin; float _pad0; // +672
//     XMFLOAT3 uBioGridMax; float _pad1; // +688
//     XMFLOAT3 uBioDim;    float _pad2;  // +704
//     XMFLOAT2 uWaterMaskScreen;         // +720
//     XMFLOAT2 uWaterMaskCenter;         // +728
//     XMFLOAT2 uWaterMaskDisp;           // +736
//     XMFLOAT2 uWaterMaskCosSin;         // +744
//     XMFLOAT2 uWaterFieldInfo;          // +752
//     XMFLOAT2 uWorldScreen;             // +760
//     XMFLOAT2 uFishPerspSpan;           // +768
//     XMFLOAT2 _pad3;                    // +776
//     float uHasSceneBg;   float uWaterMaskActive;  // +784
//     float uViewAngle;    float uRippleHFOn;       // +788
//     float uFishPerspT;   int   uWaterMaskUvLocal; // +792
//     int   uKillFire;     int   uKillType;         // +796
//     int   uEmitterWindCount; int uMaxParticlesPhys; // +800
//     int   _pad4;          int   _pad5;            // +808
//     XMINT4   uKillEmitters4[16];       // +832  GLSL int uKillEmitters[64] (4/reg)
//     XMINT4   uTexBase4[16];            // +1088 GLSL int uTexBase[64]
//     XMUINT4  uBehaviorAlias4[16];      // +1344 GLSL uint uBehaviorAlias[64]
// };                                    // (+uBirdGridA/B #2327 → 1632B=102reg
//                                        //  +uTypeDensity4[16] #2412 → 1888B=118reg
//                                        //  反射布局权威见 particle_dx11_bindings.h)
// ============================================================================
cbuffer PhysicsParams : register(b1) {
    // --- 原 decl_env_water.glsl 段 ---
    float4 uTypePixelCollision[16];  // per-type像素碰撞: uTypePixelCollision[type/4][type%4]: 1.0=启用, 0.0=禁用 (64类型)
    // --- 原 decl_core.glsl 段 ---
    // Lua标签击杀(8×vec4批量): [i]=(类型,tag值,位掩码,enable);
    // 命中=(粒子extra3.x类型匹配 && (extra3.x&mask)==(tag&mask)); w>0.5=有效,
    // 首个w<=0.5即止(CPU端连续填充); 单帧脉冲(kill_tagged RPC队列每帧
    // 最多消费8条); b1p钉住粒子自查(钉住分支不经c2清除脉冲块);
    // 非钉住粒子由c2统一消费。
    float4 uLuaKillTag[8];
    // Lua标签批量变换(4槽×3×vec4): 每槽[i]=[0](type,tag,mask,enable)
    // [1](dx,dy,scale,pivotX) [2](pivotY,sizeScale,0,0) — 命中同uLuaKillTag;
    // 槽[i]有效=[i][0].w>0.5, 首个无效即止; 应用:
    // pos.xy=pivot+(pos.xy-pivot)*scale+delta; size*=sizeScale
    float4 uLuaMove[12];
    // --- 原 decl_env_water.glsl 段 (vec4/vec3) ---
    float4 uFishMaskRect;   // (cx,cy,hw,hh) 屏幕判定域, y上 — mask矩形中心+半宽高
    float4 uOceanAlignA;    // 海洋3D对齐开关(#2100): x>0.5=海洋水体模式; w=粒子相机距离px(cPx=2·displayH)
    float4 uOceanAlignB;    // #9888: x=horizonV(图片v), y=fovV(rad), z=aspect, w=波高m
    float4 uOceanAlignC;    // #9888 粒子域px→图片UV仿射: iuv = pos.xy·C.xy + C.zw (与VS同源)
    float4 uOceanAlignD;    // #9964 浮叶随波漂移: x,y=云风向单位向量, z=峰波相速m/s, w=0
    float4 uBioGrid;        // x=enable(1=开) y=predation(1=开) z=悬殊体长倍率(默认2.0) w=eatScale捕食半径系数(默认0.35)
    float3 uBioGridMin; float _padB1_0;   // 网格域下界(鱼域收紧后值, =出生/目标/网格同源)
    float3 uBioGridMax; float _padB1_1;   // 网格域上界(鱼域收紧后值)
    float3 uBioDim;    float _padB1_2;    // 每轴格数(nx,ny,nz) #9361: xy按图/屏长宽比, z=min(x,y)
    // --- vec2对(两两一寄存器) ---
    float2 uWaterMaskScreen;   // (W,H) px — 世界屏幕尺寸(显示空间) mode3出屏wrap等几何语义
    float2 uWaterMaskCenter;   // mask中心(屏幕px, y向下)
    float2 uWaterMaskDisp;     // mask显示尺寸px
    float2 uWaterMaskCosSin;   // 旋转cos/sin
    float2 uWaterFieldInfo;    // (分辨率, 有水1/无水0) bindWaterMaskUniforms
    float2 uWorldScreen;       // 世界屏幕尺寸(显示空间=粒子世界坐标域)
    float2 uFishPerspSpan;     // 水域纵向范围(mask局部v域[top,bot], 全图水域=[0,1]) 游速透视衰减参考域
    int uContactDynBase;
    int uPaperVariantCount;
    // --- 标量四元组 ---
    float uHasSceneBg;      // 1=背景已上传, 可供暗部亮度采样
    float uWaterMaskActive; // 1=水面线框mask激活
    float uViewAngle;       // 视角滑条全局回退值(c2海洋块视投影; 无归属粒子, sortProgram/VS同款)
    float uRippleHFOn;      // #9888 GL水波sim高度场开关
    float uFishPerspT;      // 水波透视T(0~1, 全局) — 鱼块mode3/fsv9/mode4游速图顶×(1-T)
    int   uWaterMaskUvLocal; // ImageArea模式: FBO即图片矩形
    int   uKillFire;        // 清除火焰粒子 (CPU端发射器销毁/隐藏置1, 单帧脉冲; type=10 → life=0)
    int   uKillType;        // 清除指定类型所有粒子 (参数变更→即时重发射); -1=无
    int   uEmitterWindCount; // 可用风场条目数 (emitters 有效上界)
    int   uMaxParticlesPhys; // 粒子池真实大小 (用于fwAllocChild边界检查, ≠ csRange)
    float uOceanHorizon;  // #10287 海洋几何地平线图片v(-1=无效; 浮叶贴面锚,
                          // dx11ocean::oceanHorizonV — 水流模式替代B.x天际线)
    float uHumidity;      // (#2919)空气湿度0~1 (云覆盖率/云层密度/雨强度合成) —
                          //         电场(sv7)电离放电判定; 原_padB1_5垫片槽
    // --- int数组(4个/reg打包, 经索引helper访问) ---
    // 清除指定发射器所有存量粒子 (面板删除slot→该slot粒子立刻消亡);
    // 粒子 extra.y=发射器槽位(稳定槽位: ==CPU数组下标, 增删不移位);
    // -1=空槽; 单帧脉冲 (CPU端killEmitterParticles置位, update消费)
    // [64]=单帧可移除发射器上界(emitterAlive槽位同宽, 越界丢弃kill脉冲
    // =永生粒子残留满屏)
    int4 uKillEmitters4[16];      // GLSL: int uKillEmitters[64]
    // uTexBase[type]=每类型贴图基址(variantIdx = typeColor.y - base; -1=无变体域)
    // [64]=kMaxParticleTypes — 动态注册类型按原始id寻址
    int4 uTexBase4[16];           // GLSL: int uTexBase[64]
    // 行为域别名表(动态注册类型→内置行为管线; 默认identity)
    uint4 uBehaviorAlias4[16];    // GLSL: uint uBehaviorAlias[64]
    // 鸟群直接映射网格(#2327 v10p, 风主钦定照鱼群架构去哈希):
    // A: xyz=每轴格数(nx,ny,nz), w=格步px(各轴同)
    // B: xyz=域原点min(世界px, 图片内容域min.xy+z深度带min), w=缓冲区uint基址
    //    (=[bioCells 8MB][owner 池×32B]之后的追加区; 每格8槽×4B, stamp自管理)
    float4 uBirdGridA;
    float4 uBirdGridB;
    // #2412 3D物体浮力: per-type密度(g/cm³相对水; 水中物体 ρ<1上浮/=1悬浮/
    // >1下沉; 0=禁用浮力走原路径)。按**原始类型id**(p.typeColor.x)寻址 —
    // 动态注册类型(register_type{density=})自有密度, 不随行为域alias合并。
    // 内置类型恒0(叶族走c2薄片浮力专门分支, 其余类型行为不变)。
    float4 uTypeDensity4[16];    // float[64] 扁平: uTypeDensityAt(i)
    // #12296 per-type渲染尺寸缩放 — 动态mesh域(id≥18)出生psize/摆放pin
    // posSize.w乘数(器物=5: 面板默认10≈50px@1080); 内置/未注册=1.0恒等。
    // 按原始类型id寻址(同uTypeDensity)。
    float4 uTypeSizeScale4[16];  // float[64] 扁平: uTypeSizeScaleAt(i)
};
// int数组索引helper (uXxx[i] → uXxx4[i>>2][i&3], 语义与GLSL逐元素一致)
int  uKillEmitterAt(int i)    { return uKillEmitters4[i >> 2][i & 3]; }
int  uTexBaseAt(int i)        { return uTexBase4[i >> 2][i & 3]; }
uint uBehaviorAliasAt(uint i) { return uBehaviorAlias4[i >> 2][i & 3]; }
float uTypeDensityAt(uint i)  { return uTypeDensity4[i >> 2][i & 3]; }
float uTypeSizeScaleAt(uint i){ return uTypeSizeScale4[i >> 2][i & 3]; }
// GLSL mod为floor语义(HLSL fmod是截断语义, 负数结果不同) — 规范§4: a-b*floor(a/b)
// (main()体内各片段的 mod(...) 统一经此翻译)
float glslMod(float a, float b){ return a - b * floor(a / b); }
// ============================================================================
// 声浪事件驱动行为 — 昆虫/飞鸟/鱼群 统一逻辑(事件脉冲由CPU声浪事件过滤器产生):
//   节律事件: 全体转向同一共享方向(CPU每事件±90°) + 加速30% (脉冲0.15s)
//   大音量重低音事件: 沿声浪力度方向加速50%驱散 (脉冲0.15s, 受RPC开关门控)
//   强度受 per-emitter 声浪系数节制: 档位=airwaveScale/15000 (0=不响应, 0.5档=满幅)
// ============================================================================
float soundCoeffAmp(int emId, uint type) {
    float s = 0.0;
    if (emId >= 0 && emId < uEmitterWindCount) s = emitters[emId].normalWind.w;
    else { uint pairIdx = (type % 2u) * 2u; s = uTypeWindScale[type/2u][pairIdx + 1u]; }
    return clamp(s / 15000.0, 0.0, 2.0);
}
// 声浪事件脉冲×档位: x=节律脉冲, y=驱散脉冲, z=节律事件序号
// x/y 不饱和(∈[0, 2×脉冲]): 加速幅度(soundSpeedMul)∝声浪系数(档位×30%/×50%);
// 权重/门限类消费者(转向 lerp 权重/硬窗/回收门限)自行 min(·,1) 饱和
float3 soundEventAmp(int emId, uint type) {
    float amp = soundCoeffAmp(emId, type);
    if (amp <= 0.0) return float3(0.0, 0.0, 0.0);
    return float3(uSoundEvents.x * amp, uSoundEvents.y * amp, uSoundEvents.z);
}
// 事件速度倍率: 节律 +30% / 重低音驱散 +50% (×档位, 与转向角 θ=档位×45° 同比例∝系数)
float soundSpeedMul(float3 sndA) { return 1.0 + 0.3 * sndA.x + 0.5 * sndA.y; }
// 禁休游: 节律活跃期(uSoundDir.w)且声浪系数非0 → 鱼群禁idle/慢游(#3543)
bool soundRestBlock(int emId, uint type) {
    return (uSoundDir.w > 0.5) && (soundCoeffAmp(emId, type) > 0.0);
}
// 声浪力度方向(世界: x右, z深处 → 粒子域 z取反, 与风力同构); 无方向=0
float3 soundForceDir() {
    float3 d = float3(uSoundDir.x, 0.0, -uSoundDir.z);
    float l = length(d);
    return (l > 1e-4) ? d / l : float3(0.0, 0.0, 0.0);
}
// 节律事件共享转向方向(世界 3D 单位向量, 粒子域 z 取反与风力同构):
// CPU 每个节律事件在上次方向的垂直平面内随机取新方向(相对上次恒 90°, 含
// 爬升/俯仰 y 分量限 ±0.6) — 全部鱼/鸟/虫同一事件同一目标方向(不区分个体/
// 群体; 逐粒子各自随机转向=效果混乱根因; #17136 非仅水平左右)。
// 消费: 鸟/虫/鱼群均经 soundTurnFrom 自当前航向转 θ=档位×45°(转向角∝声浪系数,
// UI 系数 0.5→45°, 1.0→90°); 驱散走 soundForceDir 直达(逃离不缩放)
float3 soundTurnDir() {
    float3 d = float3(uSoundEvents2.x, uSoundEvents2.z, -uSoundEvents2.y);
    float l = length(d);
    return (l > 1e-4) ? d / l : float3(1.0, 0.0, 0.0);
}
// 节律转向方向: 自当前航向 hd 朝共享方向转 θ = 声浪档位×45°(UI 系数
// 0.5 → 45°, 满档 → 90°); 夹角 < θ 直达共享方向; hd 退化 → 共享方向(#3543)
// pitchAmp: 共享方向俯仰角放大(水平分量方向不变)。CPU 俯仰限 ±37° 是鱼/鸟防撞
// 顶/地的折中, 平视下纯水平偏航只呈现为图片面左右转向(#3678); 昆虫传 1.6 →
// ±60°(VS 身体俯仰钳同界), 转向含显著爬升/俯冲 = 3D 空间转向; 鱼/鸟 1.0 不变
float3 soundTurnFrom(float3 hd, int emId, uint type, float pitchAmp = 1.0) {
    float3 d = soundTurnDir();
    if (pitchAmp != 1.0) {
        const float pit = clamp(asin(clamp(d.y, -1.0, 1.0)) * pitchAmp, -1.0472, 1.0472);
        float2 h = d.xz;
        const float hl = length(h);
        h = (hl > 1e-4) ? h / hl : float2(1.0, 0.0);
        d = float3(h.x * cos(pit), sin(pit), h.y * cos(pit));
    }
    const float th = min(soundCoeffAmp(emId, type), 2.0) * 0.78539816;
    if (th >= 1.5707) return d;
    const float hl = length(hd);
    if (hl < 1e-4) return d;
    hd /= hl;
    const float delta = acos(clamp(dot(hd, d), -1.0, 1.0));
    if (delta < 1e-3) return d;
    const float t = min(th / delta, 1.0);
    const float sd = sin(delta);
    return normalize((sin((1.0 - t) * delta) * hd + sin(t * delta) * d) / sd);
}
// ============================================================================
// Counters 结构化缓冲 (u2; GL binding=2, uint单缓冲, 字段偏移与GL完全一致)
// ============================================================================
struct Counters {
    uint freeCount; uint aliveCount; uint emitterAlive[64]; uint fwSfx[4]; uint fwRing;
    uint fwKindAlive[10]; // 烟花随机: 各模型变体(0..9)当前壳/占位场数
    uint maxLiveSlot;  // [81] 子粒子分配索引atomicMax(窗口回落安全下限,
                       // 与cs_defrag/cs_emit同槽 — defrag帧首记活/待回收, 帧中各方记新分配)
    uint _padBio82;    // [82] liveCount (cs_defrag产出, 本CS不读写)
    uint bioGridless;  // [83] 网格占位失败数(满格新生儿, CPU每帧清零)
    uint bioBlocked;   // [84] 满格移动拒绝数(滑动/回退)
    uint bioEaten;     // [85] 被捕食消亡数(生态循环指标)
    uint bioSlotsPeak; // [86] 当前帧最大单鱼占用格数(atomicMax, 大鱼分段占用指标)
    uint schoolDisband;  // [87] 解散截止(uint秒, 0/过期=无) —
                         // 头鱼速度低于脱群阈值时
                         // 解散全群(槽清零), 冷却期内禁止头鱼选举(不组群),
                         // 各鱼自巡游; 到期自动重建. 多物种共用(全局冷却).
    // [88..501] 头鱼槽: 高11位=换届序号, 低21位=粒子idx+1. 0=无.
    // 槽号=物种×9+zone(#2100 海洋3D对齐): zone=bioGrid xy 3×3空间分区
    // (按鱼当前位置) — 每物种9个分区槽, 同物种多群分布全水域; zone=
    // 选举分区+头鱼航点锚定域(群吸附zone), 头鱼跨zone槽失效留守重组
    // =群分裂/聚合动力学。⚠zone勿超3×3(6×6小域航点搜索恒败=GPU爆炸)。
    // 物种槽: 内置0..9, 动态10..45(=speciesQ-246)。
    uint schoolHeads[414];
    uint freeCursor;    // [502] #2540头弹消费游标(与cs_emit/cs_lua_spawn同协议;
                        // 本CS经decl_fw_alloc的fwAllocChild/fwAllocStar消费)
};
RWStructuredBuffer<Counters> counters : register(u2);
