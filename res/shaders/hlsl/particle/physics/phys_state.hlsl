// ============================================================================
// [cs_physics·phys_state.hlsl] 物理编译单元间共享数据协议 (事务#2587方案§4.3)
// 不同物种间交互=共享数据, 不共享代码 — 9个独立CSMain单元经 physState scratch
// 缓冲逐帧传递跨段状态; 片段源码零修改(声明区6件套+本体片段原文include)。
//
// 骨架标准顺序(非pre单元):
//   PS_DECLARE → PS_GATE(idx/窗口过滤b1:8/alive门) → PS_UNPACK → PS_RECOMPUTE(纯派生)
//   → [类型过滤(bird/fish)] → PS_KILL(置0双写) → 片段原文 → PS_PACK(读-改-写+alive=1)
// pre特殊: CSMain首行 physState[DTid.x].alive=0u; → b1..b4原文(全字段自声明) → PS_PACK
//   (死亡/钉住return=不pack → alive保持开头0值; post无pack — d3写回=共享数据直写)
//
// §4.4 寄存器腾挪(本文件负责声明, C++绑定Phase2同步):
//   u4=physState(新) | slotEpoch→t14 SRV | varParams→t13 SRV (物理链零写实证§2.4;
//   decl_core.hlsl对应声明Phase2改SRV — 本轮X4500重叠在C++接入前用本文件占位规避:
//   ⚠ physState暂用u4需decl_core同步, 见文件尾T13/T14桥接段)
//
// 字段布局(§4.3.1权威+shapeParam writecheck修正; isVolWx=纯派生→重算组非pack):
//   35 pack字段(+Particle p全量128B方案B #2587裁定); svSp4/hvPhys/isVolWx纯派生归重算组
//   (#2587裁决+fire_smoke_cloud:7实证) — p全量传递=物种/mid段swizzle写p(~47处持久态)
//   跨单元等价(旧链靠d3:105整p宽写落盘; 词法正则漏swizzle致首版丢传=帧5 slot0实锤)
// ============================================================================

// ———— scratch缓冲(共享数据核心) ————
struct PhysState {
    // ---- 协议位 ----
    uint alive;                 // 0=本帧已终止(死回收/pin/撕裂/早退) 1=处理中
    uint ep0;                   // 帧首slotEpoch快照(b1:10; post d3写回守卫, 不可重读)
    // ---- 运动学状态(物种/mid修改后向下传) ----
    float3 pos, vel, accel;     // 主体运动(b2:19/b3:9; b4积分改vel)
    float  roll, pitch;         // 姿态(b2:24行)
    float  rollVel, pitchVel, yawVel;  // c1积分后传post写回(b2:25行)
    float  life, initLife, size;       // c2消减后d3消费(b2:23行)
    float  shapeParam;          // b2:18声明+vol/mid改写→pack(writecheck实证)
    // ---- b2/b3产出快照与力语义(不可重算: 依赖管线中途状态) ----
    float3 velStep;             // b2:21 帧首速度快照(fish f5消费)
    float3 velDir; float speed; // b2:430-431 积分前快照(bird/mid消费; species改vel后禁重算)
    float2 fishSteerDir2;       // b3 鼠标/航点转向语义(鸟/鱼/昆虫消费)
    float  fishSteerDirZ, fishSteerW, fishSteerOrbit;
    float2 fishMouseCpS; float fishMouseAttract, fishO3;
    float  fishViewCe, fishViewSe;    // b3鱼视投影补偿(fish/post消费)
    float  emWindTurb, cloudAdvDrive; // b3 emitter风/平流(vol消费)
    // ---- b2查表类参数(emitter override链产物, 重算需复制大段→pack) ----
    float  turbFactor, typeBounce, massInv, fwStarLifeScale, sparkSpdMul;
    float4 paperFA;             // 纸片per-variant参数(mid消费)
    uint   sparkPin4;           // b2光钉判定(b2:136→429改写链, post消费)
    // ---- p副本全量(方案B #2587裁定): 旧链d3:105存活写回=整p宽写128B, 物种/mid段
    // swizzle写p(typeColor.z/w/extra.xw/extra2.xyzw/extra3.xyzw等~47处持久态:
    // pitchEMA/尾摆相位/航点编码/落水时刻)靠该宽写跨帧持久 — 全量随physState
    // 逐单元传递, p的任何写入天然跨单元, 永绝"重读上帧值"类遗漏 ----
    Particle p;                 // pre=b1:9帧首加载; 下游UNPACK恢复; post d3:99-105重组+守卫宽写
};
static const uint PS_STRIDE = 328;   // fxc紧打包实测(尾追加128B, p_list.txt基准200B+128)
// 槽位表(第9轮定稿, fxc实测规则: 声明期同槽重叠X4500静态报error; 被调用函数体做语义检查
// 不DCE → 编译面声明=运行期绑定槽, 全局声明唯一无重叠):
//   u0 particles | u1 freeList | u2 counters | **u3 physState(本文件)** | u4 slotEpoch RW(decl_core)
//   u5 varParams RW(decl_core) | u6 waterEvents | bioGrid(bird_grid自身声明槽)
//   **t3 emitters SRV(decl_core; 全局SRV规范槽kTEmitters; 物理链零写实证§2.4: 70引用行全读)**
//   — C++绑定Phase2按此表(§5.1: kUPhyPhysState=3)
RWStructuredBuffer<PhysState> physState : register(u3);

// isVolWx声明段(纯派生归重算组; vol单元片段:7自声明不用此段—铁律:片段零修改)
#define PS_DECLARE_IVW bool isVolWx;
#define PS_DECLARE_CORE \
    uint idx; \
    Particle p; \
    uint ep0; \
    float dt, time; uint type; bool aliasP; \
    float seed, seedA, seedB, seedC; float3 noiseOffset; \
    float aspectOrFlat, aspect, screenScale, hvPhys, svSp4; \
    bool isFlat, isLight, flakeFlat; \
    float3 pos, vel, accel; \
    float roll, pitch, rollVel, pitchVel, yawVel; \
    float life, initLife, size, shapeParam; \
    float3 velStep, velDir; float speed; \
    float2 fishSteerDir2; float fishSteerDirZ, fishSteerW, fishSteerOrbit; \
    float2 fishMouseCpS; float fishMouseAttract, fishO3; \
    float fishViewCe, fishViewSe; \
    float emWindTurb, cloudAdvDrive; \
    float turbFactor, typeBounce, massInv, fwStarLifeScale, sparkSpdMul; \
    float4 paperFA; bool sparkPin4;
#define PS_DECLARE PS_DECLARE_CORE PS_DECLARE_IVW

// ———— 门: idx/窗口过滤(b1:8原语义)/alive检查(开头置0协议) ————
#define PS_GATE \
    idx=DTid.x; \
    if(idx>=uint(uFrameParams.y))return; \
    if(physState[idx].alive==0u)return;

// ———— 重算组(§4.3.2纯派生, 逐行复制原声明; 在UNPACK后—shapeParam等为当前值) ————
// 方案B: p不再重读particles[idx](重读=回到出生值, 丢弃上游swizzle写) — p由UNPACK恢复
#define PS_RECOMPUTE_CORE \
    dt=uFrameParams.x;                                                   /* b2:7 */ \
    time=uWindParams.z;                                                  /* b2:8 */ \
    type=uint(p.typeColor.x);                                            /* b2:9 */ \
    aliasP=(uBehaviorAliasAt(min(type,63u))!=type);                      /* b2:15 */ \
    if(aliasP) type=uBehaviorAliasAt(min(type,63u));                     /* b2:16 */ \
    seed=p.angVel.y;                                                     /* b2:17 */ \
    seedA=frac(sin(seed*0.013)*43758.5453);                              /* b2:95 */ \
    seedB=frac(sin(seed*0.0291)*16384.0+0.5);                            /* b2:96 */ \
    seedC=frac(sin(seed*0.0737)*8192.0+0.3);                             /* b2:97 */ \
    noiseOffset=float3(seedA*500.0,seedB*500.0,seedC*500.0);             /* b2:98 */ \
    hvPhys=(type==8u)?uint(clamp(p.typeColor.y-82.0,0.0,9.0)):0u;        /* b2:349 */ \
    svSp4=(type==4u)?uint(clamp(p.typeColor.y-42.0,0.0,9.0)):0u;         /* b2:125 */ \
    aspectOrFlat=shapeParam;                                             /* b2:434(=unpack值) */ \
    isFlat=type==3u||(type<=2u&&aspectOrFlat>0.1);                                 /* b2:435 */ \
    isLight=(type<=2u||type==6u||type==7u);                              /* b2:436 */ \
    aspect=shapeParam;                                                   /* b2:437 */ \
    screenScale=max(uWorldScreen.x,uWorldScreen.y)/1080.0;               /* b3:13 窗口基准(力不随图片AABB缩放) */ \
    flakeFlat=(type==8u&&hvPhys<=3u&&aspectOrFlat>0.1);                  /* b4:11 */
// isVolWx重算段(§4.3.2纯派生全单元统一; vol单元片段:7原文自声明+赋值, 用CORE版)
#define PS_RECOMPUTE_IVW isVolWx=((type>=7u&&type<=12u)&&type!=8u&&type!=9u)||type==14u||type==15u;
#define PS_RECOMPUTE PS_RECOMPUTE_CORE PS_RECOMPUTE_IVW

// ———— 收拢(读buffer; ep0=帧首快照经pack传递禁重读§4.3.1) ————
#define PS_UNPACK \
    { PhysState st0=physState[idx]; \
      ep0=st0.ep0; pos=st0.pos; vel=st0.vel; accel=st0.accel; \
      roll=st0.roll; pitch=st0.pitch; rollVel=st0.rollVel; pitchVel=st0.pitchVel; yawVel=st0.yawVel; \
      life=st0.life; initLife=st0.initLife; size=st0.size; shapeParam=st0.shapeParam; \
      velStep=st0.velStep; velDir=st0.velDir; speed=st0.speed; \
      fishSteerDir2=st0.fishSteerDir2; fishSteerDirZ=st0.fishSteerDirZ; fishSteerW=st0.fishSteerW; fishSteerOrbit=st0.fishSteerOrbit; \
      fishMouseCpS=st0.fishMouseCpS; fishMouseAttract=st0.fishMouseAttract; fishO3=st0.fishO3; \
      fishViewCe=st0.fishViewCe; fishViewSe=st0.fishViewSe; \
      emWindTurb=st0.emWindTurb; cloudAdvDrive=st0.cloudAdvDrive; \
      turbFactor=st0.turbFactor; typeBounce=st0.typeBounce; massInv=st0.massInv; fwStarLifeScale=st0.fwStarLifeScale; sparkSpdMul=st0.sparkSpdMul; \
      paperFA=st0.paperFA; sparkPin4=(st0.sparkPin4!=0u); \
      p=st0.p; }

// ———— 双写协议: 过滤全通过后置0(片段中途return天然=终止传播) ————
#define PS_KILL  physState[idx].alive=0u;

// ———— 展开写回(读-改-写初始化+全字段从作用域; 全单元统一; isVolWx纯派生归重算组不入struct) ————
#define PS_PACK \
    { PhysState st1=physState[idx]; \
      st1.alive=1u; st1.ep0=ep0; \
      st1.pos=pos; st1.vel=vel; st1.accel=accel; \
      st1.roll=roll; st1.pitch=pitch; st1.rollVel=rollVel; st1.pitchVel=pitchVel; st1.yawVel=yawVel; \
      st1.life=life; st1.initLife=initLife; st1.size=size; st1.shapeParam=shapeParam; \
      st1.velStep=velStep; st1.velDir=velDir; st1.speed=speed; \
      st1.fishSteerDir2=fishSteerDir2; st1.fishSteerDirZ=fishSteerDirZ; st1.fishSteerW=fishSteerW; st1.fishSteerOrbit=fishSteerOrbit; \
      st1.fishMouseCpS=fishMouseCpS; st1.fishMouseAttract=fishMouseAttract; st1.fishO3=fishO3; \
      st1.fishViewCe=fishViewCe; st1.fishViewSe=fishViewSe; \
      st1.emWindTurb=emWindTurb; st1.cloudAdvDrive=cloudAdvDrive; \
      st1.turbFactor=turbFactor; st1.typeBounce=typeBounce; st1.massInv=massInv; st1.fwStarLifeScale=fwStarLifeScale; st1.sparkSpdMul=sparkSpdMul; \
      st1.paperFA=paperFA; st1.sparkPin4=sparkPin4?1u:0u; \
      st1.p=p; \
      physState[idx]=st1; }
