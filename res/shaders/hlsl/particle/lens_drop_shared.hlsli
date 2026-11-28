// lens_drop_shared.hlsli — (#2904重写) 3A级镜头水滴系统共享定义
// 现代3A wet-lens四层结构: 静态微滴层(预烘焙折射图)+模拟大滴对象池
// (SPLAT出生环→REST静止蒸发/补击增重→临界失稳→SLIDE粘滑+风倾斜+吞并
// 增重→出屏/寿命回收)+尾迹湿痕(wetMask半分辨率双层:清除量+水量)。
// 风主量级令(#14754/#14772): 平均spawn≤3滴/s(满雨满风峰值),
// 单滴寿命≤30s, 大雨大滴/小雨细碎小滴, 滑落姿态受风力风向。
// 消费: cs_lens_decay / cs_lens_sim / vs_lens_quad / fs_lens_quad /
// fs_lens_trail / fs_lens_layer (fs_lens_layer的VS=vs_fullscreen_rain)。
// ====================================================================

#ifndef FCC_LENS_DROP_SHARED_HLSLI
#define FCC_LENS_DROP_SHARED_HLSLI

// ---- 池容量(与C++ kLensDropMax同步) ----
#define LENS_DROP_MAX 256       // 对象池槽位(3/s×30s=90峰值+吞并/诊断余量)

// ---- 水滴对象(40B, 与C++ stride=40一致; float2前置8B对齐) ----
// pos/vel为屏幕uv域(DX原生y向下: 重力滑落=+y); r相对屏高
struct LensDrop {
    float2 pos;    // @0  中心uv
    float2 vel;    // @8  速度(uv/s, SLIDE域)
    float  r;      // @16 半径(相对屏高0~1)
    float  state;  // @20 0=FREE 1=SPLAT 2=REST 3=SLIDE
    float  age;    // @24 当前状态年龄(s, 状态切换时重置)
    float  life;   // @28 总寿命(s, >LENS_LIFE_MAX强制回收)
    float  seed;   // @32 [0,1) 每滴独立随机(形状/失稳阈值/粘滞/蒸发相位)
    float  stuck;  // @36 stick-slip钉住计时(s, SLIDE低速累积, 复位重钉扎)
};

// ---- counter buffer布局(u1; C++帧首仅写[0]) ----
// [0]     = 本帧spawn预算(CS FREE槽原子抢占, 减到<0自然停)
// [1..256]= 每槽被吞体积(u32, 量化1e-8m³; REST滴被吞时原子登记到
//           吞并者槽, 吞并者帧首读走合并质量并清零 — 竞争丢失≈
//           单帧吞并量, 无状态撕裂, 物理上等效微蒸发)
#define LENS_COUNTER_ELEMS (1 + LENS_DROP_MAX)

// ---- 状态值 ----
#define LENS_ST_FREE  0.0
#define LENS_ST_SPLAT 1.0
#define LENS_ST_REST  2.0
#define LENS_ST_SLIDE 3.0

// ---- 物理标定(uv域, 屏高=1; 720p图rPx=r*720) ----
// 风主令#14772: 大雨大水滴/小雨细碎小水滴 → 出生半径域随inten滑动
// (inten01=0小雨→2.4~4.2px@720p细碎; =1暴雨→4.5~11px大滴)
#define LENS_R_LO_SMALL 0.0033   // 小雨出生半径下限
#define LENS_R_HI_SMALL 0.0058   // 小雨出生半径上限
#define LENS_R_LO_BIG   0.0062   // 暴雨出生半径下限
#define LENS_R_HI_BIG   0.0153   // 暴雨出生半径上限
#define LENS_R_MAX      0.0230   // 吞并增重上限(直径33px@720p)
// 临界失稳半径(表面张力钉扎极限): 低于此滴几乎永滑不动(蒸发/被吞),
// 超过即失稳滑落; 风推侧向力降低阈值(风大→更易滑)
#define LENS_RCRIT_LO   0.0115
#define LENS_RCRIT_HI   0.0145
// 滑落动力学: 粘滑(stick-slip)重力/风加速度/速度阻尼(uv/s^2, uv/s)
#define LENS_G_ACC      0.16     // 重力加速度基值(大滴质量项放大)
#define LENS_WIND_ACC   0.55     // 风力加速度系数(风01×此值, 方向=风屏投影)
#define LENS_DRAG_LO    2.2      // 小滴粘滞强(接触线摩擦)
#define LENS_DRAG_HI    1.1      // 大滴粘滞弱
#define LENS_V_STOP     0.010    // 低速阈值(uv/s): 持续0.45s→重钉扎回REST
#define LENS_STUCK_MAX  0.45
// 蒸发(REST质量损失率, r³立方域≈1e-8~1e-5; 小滴6s蒸干/大滴30s仅损
// 10%, 由evapScale再标度: 小雨1.6快干/暴雨0.7持续湿润)
#define LENS_EVAP_BASE  6.0e-9
// 尾迹(wetMask写入强度域): 湿痕长度∝速度, 帧内由fs_lens_trail光栅化
#define LENS_TRAIL_LEN_MAX 0.34  // 尾迹最大长(uv, 高速大滴)
// 寿命上限(风主令#14772: ≤30s)
#define LENS_LIFE_MAX   30.0
// SPLAT出生环动画时长(s)
#define LENS_SPLAT_T    0.14

// ---- CS参数块 b0 (LensDropSimParams, C++ bindings.h同源) ----
// uScreenSize=RT像素; uDt=步长(clamp≤0.05); uTime=秒;
// uIntensity=雨强度(queryRainDrawParams域0.35~2.2);
// uWind.xy=屏幕投影风(SnowHail系数通道, 同雨帘倾斜域);
// uLensStrength=vfxD镜头水滴强度; uEvapScale=蒸发标度(小雨1.6/暴雨0.7);
// uWetSize.xy=wetMask像素尺寸; uHumidity=湿度0~1(微滴层渲染门控/衰减恢复)

// ---- 渲染参数块 b1 (LensDropRenderParams, C++ bindings.h同源) ----
// VS+FS共享: uScreenSize/uTime/uIntensity/uWind.xy/uLensStrength/
// uOpacity/uWeatherLight.rgb/uHasScene/uMicroDens/uTrailRefr

#endif // FCC_LENS_DROP_SHARED_HLSLI
