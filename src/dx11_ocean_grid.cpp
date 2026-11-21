// ============================================================================
// dx11_ocean_grid.cpp — 3D 海洋网格几何 pass 实现 (#2180 风主钦定方案B)
//
// 每 ring 独立生成 (n+1)² 顶点栅格 + 全三角形; 共享位置的顶点为重复条目,
// VS 对同 xz 采同位移 → 天然水密。VS=vs_ocean_grid.hlsl (参考 water.gdshader
// vertex() 直译), PS=ps_ocean_grid.hlsl (共享 BSDF, alpha=边缘融合权重)。
// D24S8 深度 = 波峰遮波谷自遮挡; alpha blend RGB=SRC_ALPHA/INV, A=ZERO/ONE
// (保持底图 alpha = DComp 窗口透明语义)。
// ============================================================================
#ifdef FCC_USE_DX11

#include "dx11_ocean_grid.h"
#include "dx11_context.h"
#include "adaptive_quality.h"   // #10186 aq::Mode 特效分级
#include "shader_manager.h"
#include "log.h"
#include "platform_time.h"      // platformGetTime (#2218 SO 帧时刻)
#include "weather_system.h"     // (#13802) waveLength 奈奎斯特网格密度

#include <d3dcompiler.h>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>

namespace dx11oceangrid {
namespace {

struct RingDef { float cell; float half; };
// 网格覆盖域 320→1600m (视高10~60m, 延伸至地平线 ~camH/tan2°);
// 每环恒 80 格 (half/cell=80): 环0 cell1.25m (8m 细节波 6.4 采样/波),
// 环1 5m, 环2 20m; 整除关系 (hIn=cell 整数倍) 全档位保持 — 回字形对齐
// 前提成立 (High×0.25/Low×2/小窗×2 均不改整除性)。
// 位移衰减 distance_factor 150m 保持物理域 (参考 GodotOceanWaves 原版,
// 1600m 边缘 exp(-10)≈0 平滑收敛至地平线)。
const RingDef kRings[3] = { {1.25f, 100.0f}, {5.0f, 400.0f}, {20.0f, 1600.0f} };

struct V3 { float x, y, z; };

ID3D11Buffer* s_vb = nullptr;
ID3D11Buffer* s_ib = nullptr;
UINT s_ringBase[3] = {};        // 各 ring 索引起点 (per-ring DrawIndexed)
int s_ringCount[3] = {};
int s_vertCount = 0;            // #2218 调试导出: 当前 VB 顶点数
bool s_meshReady = false;

// #2180 崩溃二分诊断开关 (env 一次性读取, 默认全关=正常路径):
//   FCC_GRID_NODRAW=1 整个 draw 跳过 (编译/adopt 照常)
//   FCC_GRID_NO_PS=1  PS 绑 null (顶点照跑, 隔离像素侧)
//   FCC_GRID_NO_DS=1  不绑 DSV/不清深度 (隔离 D24S8 深度)
//   FCC_GRID_NO_VSRES=1 VS 不绑 t7/s1 (隔离 VS 纹理采样)
//   FCC_GRID_DEBUG=1 GPU侧VS取证 (#10178): r22.w=1 → VS 正交投影
//   直出位移后网格 (x→NDC.x, z→NDC.y), PS 按波浪高度 P.y 上色 — 角度
//   投影链被旁路, VS 计算后的真实顶点分布/位移场直接成像可像素反解
//   FCC_GRID_DEBUG=2 二段取证: r22.w=2 → VS 直出角度投影链终点 scrUV
//   (NDC=scrUV*2-1) — 顶点/位移已证正常, 本模式分离"投影函数"与
//   "光栅化/深度/裁剪"哪一环出错
bool envFlag(const char* k) { const char* e = getenv(k); return e && *e && *e != '0'; }
const bool s_noDraw  = envFlag("FCC_GRID_NODRAW");
const bool s_noPs    = envFlag("FCC_GRID_NO_PS");
const bool s_noDepth = envFlag("FCC_GRID_NO_DS");
const bool s_noVsRes = envFlag("FCC_GRID_NO_VSRES");
const float s_debugProj = getenv("FCC_GRID_DEBUG") ?
                          (float)atof(getenv("FCC_GRID_DEBUG")) : 0.0f;

// 正式槽 (主线程 Create/换装) + 后台编译 blob 暂存 (#2180 根修: bg 线程
// 纯 D3DCompile 零设备调用 — 设备 Create* 与主线程 Present 并发有
// NVIDIA 驱动崩溃路径, Create 全部收归主线程 adoptGrid; ID3DBlob 由
// <d3dcompiler.h> 提供)
ID3D11VertexShader* s_vs = nullptr;
ID3D11PixelShader* s_ps = nullptr;
ID3D11InputLayout* s_il = nullptr;
ID3DBlob* s_bgVsBlob = nullptr;
ID3DBlob* s_bgPsBlob = nullptr;

ID3D11DepthStencilView* s_dsv = nullptr;
ID3D11Texture2D* s_depthTex = nullptr;
int s_depthW = 0, s_depthH = 0;
ID3D11BlendState* s_bsAlpha = nullptr;
ID3D11DepthStencilState* s_dssGrid = nullptr;
ID3D11RasterizerState* s_rsGrid = nullptr;
ID3D11SamplerState* s_pointWrap = nullptr;   // VS s1 WRAP+POINT (参考点采样)
// #2180 线框叠加 pass: WIREFRAME 光栅 + 深度只读 (实体深度上做遮挡测试)
ID3D11RasterizerState* s_rsWire = nullptr;
ID3D11DepthStencilState* s_dssWire = nullptr;
// 本 pass 独立 cbuffer (CBOcean 布局, DYNAMIC WRITE_DISCARD — 不共用
// dx11_ocean s_cb, 避免跨 pass Map 争用)
ID3D11Buffer* s_cb = nullptr;

// 目标网格倍率 (#10186/#10187 分级 + #10150 尺度根修后重标定):
// kRings 已按 200m 取景重定 (cell 1.25/5/20m, 每环80格) — High×4 旧语义
// (cell 0.31m) 在 4K 下已亚像素无意义且 108万顶点 draw 开销 ~1.7ms
// (#10150 风主令帧率回归: High 持久化档 360fps vs Mid 1117fps 实测);
// High=0.5 (cell 0.625/2.5/10m ≈15万顶点, 4K 近场 ~0.8px 精度) /
// Mid=1 (cell 1.25/5/20 ≈5.6万) / Low=2; 显示宽<1280 再×2。
// 倍率均为 2 的幂 → half 仍是 cell 整数倍 (回字形对齐前提成立)。
static float targetMeshMul() {
    float m = 1.0f;
    const int em = aq::effectiveMode();   // #2316: 等效档(Auto随AQ降级)
    if (em == (int)aq::Mode::Low) m = 2.0f;
    else if (em == (int)aq::Mode::Mid) m = 1.0f;
    else if (em == (int)aq::Mode::High) m = 0.5f;
    if (g_dx11.width > 0 && g_dx11.width < 1280) m *= 2.0f;
    // (#13802③风主令) 奈奎斯特网格密度自适应: 顶点间距 (最密环 cell=
    // 1.25×m) ≤ 几何有效最短波长/2 — 画质零损失前提省顶点吞吐。
    // 几何只消费级联0 (VS c1 跳过), c0 谱端 2m 低通是**上限**, 实际能量
    // 由 JONSWAP 谱决定: 峰在 peakLen, 尾巴 w^-5 — λ_e=peakLen/8 处能量
    // ~(1/8)^5≈0.003% 已不可见 (抹除=零视觉损失)。λ_e 下限 1m 防极端;
    // λ8→λ_e1m→mul0.5(与旧High同), λ40→λ_e5m→mul2(顶点÷16)。
    // clipmap 环屏幕采样密度恒定 (cell×距离同比缩) → 单准则管三环。
    // VS 采样已按 cell mip 低通 (#10150 抖动修复), cell 决定几何波下限,
    // 本自适应只放宽无能量波段。参数变化触发 draw 前 rebuild。
    {
        const float peakLen = std::max(weather::params().waveLength, 4.0f);
        const float lamE = (std::max)(peakLen / 8.0f, 1.0f);
        const float mNyq = lamE * 0.5f / 1.25f;
        float p2 = 0.5f;
        while (p2 * 2.0f <= mNyq && p2 < 4.0f) p2 *= 2.0f;
        m = (std::max)(m, p2);
    }
    return m;
}
float s_meshMul = 0.0f;   // 当前 mesh 倍率 (0=未建; 变化时 draw 前重建)

void buildMesh(float mul) {
    std::vector<V3> verts;
    std::vector<uint32_t> idx;
    // reserve: High 档 ~15万顶点/60万索引, 无 reserve 的倍增扩容拷贝
    // 实测 buildMesh 12ms (perf #10150 帧率回归追查) — 一次性预分配
    verts.reserve(200000);
    idx.reserve(800000);
    // #2180 回字形 clipmap (#10150 根修): 原三环全量重叠 — 中心区三层
    // 三角形同位置 (z 相同 → z-fighting 闪烁 / 3x overdraw / 64m 处密度
    // 骤降 4x 断崖)。修复: 每环只画"回"字环带 (外框 [-half,half]² 挖内框
    // [-hIn,hIn]², hIn=前环 half)。hIn 均为 cell 整数倍 → 洞边 quad 无
    // 跨界歧义; 内环边界行顶点是外环边界行子集 (同 xz) → VS 同位移 =
    // 无缝焊接 (GodotOceanWaves clipmap 同构)。
    // 数学验证 temp/m2180_clipmap_verify.py: 全覆盖/零重叠/对齐/共享 4 证明。
    float prevHalf = 0.0f;
    for (int r = 0; r < 3; ++r) {
        const float cell = kRings[r].cell * (float)mul;   // #10186 LOD 倍率
        const float half = kRings[r].half;
        int n = (int)(2.0f * half / cell);
        uint32_t base = (uint32_t)verts.size();
        for (int j = 0; j <= n; ++j)
            for (int i = 0; i <= n; ++i)
                verts.push_back({-half + i * cell, 0.0f, -half + j * cell});
        const float hIn = prevHalf;   // 挖空内框 (ring0 无洞)
        s_ringBase[r] = (UINT)idx.size();
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                float x0 = -half + i * cell;
                float z0 = -half + j * cell;
                if (hIn > 0.0f && x0 >= -hIn && z0 >= -hIn &&
                    x0 + cell <= hIn && z0 + cell <= hIn)
                    continue;   // 洞内 quad 已由更密内环覆盖
                // #10178 相机身后 quad 剔除: 网格方形以相机原点为中心,
                // z<0 半区在虚拟眼背后 — tan(yaw≈±90°) 爆炸值使身后三角形
                // 跨 NDC±∞ 被 GPU 裁剪成横贯屏幕的水平长线 (CPU 诊断实锤
                // z=-2..-4m 顶点投影到 sx≈26000/顶点 sy 高度集中堆叠)。
                if (z0 + cell <= 0.5f)
                    continue;
                uint32_t a = base + (uint32_t)(j * (n + 1) + i);
                uint32_t b = a + 1;
                uint32_t c = a + (uint32_t)(n + 1);
                uint32_t d = c + 1;
                idx.insert(idx.end(), {a, c, b, b, c, d});
            }
        s_ringCount[r] = (UINT)idx.size() - s_ringBase[r];
        prevHalf = half;
    }
    D3D11_BUFFER_DESC bd = {};
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.ByteWidth = (UINT)(verts.size() * sizeof(V3));
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    // #2180 根修: IB 的 InitData 此前误用 verts.data() (只有 VB 一半大小) —
    // 驱动按 IB ByteWidth(1.6MB) 拷贝过尾越界读 → NVDEV_Thunk AV 读违例
    // (崩溃与否取决于堆布局, 时崩时不崩)。VB/IB 各用各的数据指针。
    D3D11_SUBRESOURCE_DATA sdV = {verts.data(), 0, 0};
    if (FAILED(g_dx11.device->CreateBuffer(&bd, &sdV, &s_vb))) { dbgPrint("[oceangrid] VB FAIL\n"); return; }
    bd.ByteWidth = (UINT)(idx.size() * sizeof(uint32_t));
    bd.BindFlags = D3D11_BIND_INDEX_BUFFER;
    D3D11_SUBRESOURCE_DATA sdI = {idx.data(), 0, 0};
    if (FAILED(g_dx11.device->CreateBuffer(&bd, &sdI, &s_ib))) { dbgPrint("[oceangrid] IB FAIL\n"); s_vb->Release(); s_vb = nullptr; return; }
    s_vertCount = (int)verts.size();
    s_meshReady = true;
    dbgPrint("[oceangrid] mesh: %zu verts / %zu indices\n", verts.size(), idx.size());
}

bool ensureStates() {
    if (!g_dx11.device) {
        static bool s_devLogged = false;
        if (!s_devLogged) {
            s_devLogged = true;
            dbgPrint("[oceangrid] ensureStates: device=NULL!\n");
        }
        return false;
    }
    if (!s_bsAlpha) {
        // ⚠ BlendOp/BlendOpAlpha 必须显式 ADD: D3D11_BLEND_OP_ADD=1, 零初始化=0
        // 是非法枚举 → CreateBlendState E_INVALIDARG (0x80070057) — 此前 grid
        // pass 因该 bug 从未激活 (surface 一直全屏版), 2026-10-13 实锤修复
        D3D11_BLEND_DESC bd = {};
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;   // A: 底图保持
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        HRESULT hrB = g_dx11.device->CreateBlendState(&bd, &s_bsAlpha);
        if (FAILED(hrB)) {
            static bool s_bsLogged = false;
            if (!s_bsLogged) {
                s_bsLogged = true;
                dbgPrint("[oceangrid] bsAlpha Create FAIL hr=0x%08lx\n",
                         (unsigned long)hrB);
            }
            return false;
        }
        dbgPrint("[oceangrid] states: bsAlpha ok (device=%p)\n", (void*)g_dx11.device);
    }
    if (!s_dssGrid) {
        D3D11_DEPTH_STENCIL_DESC dd = {};
        dd.DepthEnable = TRUE;
        dd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;   // 线性深度[0,1]近者胜
        dd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        if (FAILED(g_dx11.device->CreateDepthStencilState(&dd, &s_dssGrid)))
            return false;
    }
    if (!s_rsGrid) {
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;                // 低视角需见波谷背面
        rd.DepthClipEnable = TRUE;
        if (FAILED(g_dx11.device->CreateRasterizerState(&rd, &s_rsGrid)))
            return false;
    }
    if (!s_cb) {
        D3D11_BUFFER_DESC d = {};
        d.Usage = D3D11_USAGE_DYNAMIC;
        d.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        d.ByteWidth = 416;    // CBOcean r0~r25 (dx11_ocean static_assert; #2218 +r25水平增益)
        if (FAILED(g_dx11.device->CreateBuffer(&d, nullptr, &s_cb)))
            return false;
    }
    if (!s_pointWrap) {
        // VS 位移采样 WRAP+LINEAR (#10150 长横线根修): 网格顶点=连续世界
        // 坐标 × uvScale, 与 FFT texel 网格无对齐关系 — POINT 采样时相邻
        // 顶点跨 texel 边界位移值跳变 → 三角形拉成横贯屏幕长条 (水平
        // 拉丝)。LINEAR 平滑插值 (GodotOceanWaves texture() 同语义)。
        D3D11_SAMPLER_DESC sd = {};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        if (FAILED(g_dx11.device->CreateSamplerState(&sd, &s_pointWrap)))
            return false;
    }
    if (!s_rsWire) {
        D3D11_RASTERIZER_DESC rw = {};
        rw.FillMode = D3D11_FILL_WIREFRAME;     // #2180 mesh线框
        rw.CullMode = D3D11_CULL_NONE;
        rw.DepthClipEnable = TRUE;
        HRESULT hrW = g_dx11.device->CreateRasterizerState(&rw, &s_rsWire);
        if (FAILED(hrW)) {
            dbgPrint("[oceangrid] rsWire Create FAIL hr=0x%08lx\n", (unsigned long)hrW);
            return false;
        }
    }
    if (!s_dssWire) {
        D3D11_DEPTH_STENCIL_DESC dw = {};
        dw.DepthEnable = TRUE;
        dw.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;   // 读实体pass深度: 波谷线被波峰遮挡
        dw.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;  // 不写 (不污染实体深度)
        HRESULT hrW = g_dx11.device->CreateDepthStencilState(&dw, &s_dssWire);
        if (FAILED(hrW)) {
            dbgPrint("[oceangrid] dssWire Create FAIL hr=0x%08lx\n", (unsigned long)hrW);
            return false;
        }
    }
    return true;
}

bool ensureDepth(int w, int h) {
    if (s_dsv && s_depthW == w && s_depthH == h) return true;
    SAFE_RELEASE(s_dsv); SAFE_RELEASE(s_depthTex);
    s_depthW = w; s_depthH = h;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)w; td.Height = (UINT)h;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    if (FAILED(g_dx11.device->CreateTexture2D(&td, nullptr, &s_depthTex))) {
        s_depthW = s_depthH = 0; return false;
    }
    if (FAILED(g_dx11.device->CreateDepthStencilView(s_depthTex, nullptr, &s_dsv))) {
        SAFE_RELEASE(s_depthTex); s_depthW = s_depthH = 0; return false;
    }
    return true;
}

} // namespace

// 后台线程 (ocean compileShadersBg 链): 纯 D3DCompile 产 blob — 零设备调用。
// (#2180 崩溃根修: bg 线程设备 Create* 与主线程 Present 并发在 NVIDIA 驱动
// 存在崩溃路径 — d8ea1 实证: 崩溃点=bg Create* 完成瞬间, stage=present,
// NVDEV_Thunk AV; d56fe 时代 grid 编译失败(X3206)从未 Create 故不崩。
// 设备对象创建全部收归主线程 adoptGrid。)
bool compileGridBg() {
    // #2180 崩溃二分: 禁 grid 编译链 (假装成功不产 blob → adopt 无事发生)
    static const bool s_noCompile = [] {
        const char* e = getenv("FCC_GRID_NO_COMPILE");
        return e && *e && *e != '0';
    }();
    if (s_noCompile) return true;
    std::string vsSrc, psSrc;
    if (!shaderMgr::getSourceCopy("hlsl/ocean/vs_ocean_grid.hlsl", "ocean", vsSrc) ||
        !shaderMgr::getSourceCopy("hlsl/ocean/ps_ocean_grid.hlsl", "ocean", psSrc))
        return false;
    ID3DBlob* vsBlob = nullptr;
    if (!dx11CompileShader(vsSrc.c_str(), "main", "vs_5_0", &vsBlob) || !vsBlob)
        return false;
    ID3DBlob* psBlob = nullptr;
    if (!dx11CompileShader(psSrc.c_str(), "main", "ps_5_0", &psBlob) || !psBlob) {
        vsBlob->Release();
        return false;
    }
    dbgPrint("[oceangrid] grid compile bg OK: vs=%zu ps=%zu bytes (blob, 主线程Create)\n",
             vsBlob->GetBufferSize(), psBlob->GetBufferSize());
    SAFE_RELEASE(s_bgVsBlob); SAFE_RELEASE(s_bgPsBlob);
    s_bgVsBlob = vsBlob; s_bgPsBlob = psBlob;
    return true;
}

// 主线程换装 (ocean adoptShaders 链 / frame() 自愈重试): bg blob → 设备对象
// + 懒建 mesh/state。幂等: blob 未消费/对象缺失时逐项补; Create 失败保留
// blob 下次重试 (设备瞬时 removed/系统资源临界时自愈, 恢复后自动激活)。
void adoptGrid() {
    if (!g_dx11.device) return;
    if (s_bgVsBlob) {
        ID3D11VertexShader* vs = nullptr;
        if (SUCCEEDED(g_dx11.device->CreateVertexShader(
                s_bgVsBlob->GetBufferPointer(), s_bgVsBlob->GetBufferSize(),
                nullptr, &vs)) && vs) {
            const D3D11_INPUT_ELEMENT_DESC lay[] = {
                {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                 D3D11_INPUT_PER_VERTEX_DATA, 0},
            };
            ID3D11InputLayout* il = nullptr;
            if (FAILED(g_dx11.device->CreateInputLayout(
                    lay, 1, s_bgVsBlob->GetBufferPointer(),
                    s_bgVsBlob->GetBufferSize(), &il)) || !il) {
                vs->Release();   // IL 失败: VS 无意义一并弃 (blob 保留重试)
            } else {
                SAFE_RELEASE(s_vs); SAFE_RELEASE(s_il);
                s_vs = vs; s_il = il;
                dbgPrint("[oceangrid] grid VS+IL adopt (主线程Create)\n");
                s_bgVsBlob->Release(); s_bgVsBlob = nullptr;   // 消费成功
            }
        }
    }
    if (s_bgPsBlob) {
        ID3D11PixelShader* ps = nullptr;
        if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                s_bgPsBlob->GetBufferPointer(), s_bgPsBlob->GetBufferSize(),
                nullptr, &ps)) && ps) {
            SAFE_RELEASE(s_ps);
            s_ps = ps;
            dbgPrint("[oceangrid] grid PS adopt (主线程Create)\n");
            s_bgPsBlob->Release(); s_bgPsBlob = nullptr;   // 消费成功
        }
    }
    // #10186 分级: 倍率变化 (特效级别/分辨率切换) → 重建 mesh
    // (buildMesh High档~1M顶点≈20ms 主线程一次性可接受; VB/IB 换新释放)
    float want = targetMeshMul();
    if (s_meshReady && want != s_meshMul) {
        SAFE_RELEASE(s_vb); SAFE_RELEASE(s_ib);
        s_meshReady = false;
        s_vertCount = 0;
        dbgPrint("[oceangrid] mesh LOD %gx→%gx 重建\n", s_meshMul, want);
    }
    if (!s_meshReady) {
        s_meshMul = want;
        buildMesh(want);
    }
    ensureStates();
}

// ── #2233 首帧分帧换装: VS/PS Create 各含 ~200ms NV 驱动同步 JIT (77KB
// PS 后端编译), 一次性全链(VS+PS+mesh+states)全挤一帧 = 出图后 831ms
// 冻结; 拆三步每帧推一步(每帧 ≤~250ms), 未 ready 前 draw 走既有全屏版
// 语义 (gridDraw=false, 画面渐进出现)。新 blob 到达沿(热重载重建)重置
// 从头分帧; Create 失败(blob 保留)停当前步下帧重试 = 既有自愈语义。──
static int s_adoptStep = 0;        // 0=VS+IL 1=PS 2=mesh+states 3=done
static bool s_hadVsBlob = false, s_hadPsBlob = false;

void adoptGridStep() {
    if (!g_dx11.device) return;
    // 新 blob 到达沿: 从头分帧 (热重载/重建产物, VS 与 PS 沿独立检测)
    {
        bool hasVs = s_bgVsBlob != nullptr, hasPs = s_bgPsBlob != nullptr;
        if ((hasVs && !s_hadVsBlob) || (hasPs && !s_hadPsBlob))
            s_adoptStep = 0;
        s_hadVsBlob = hasVs;
        s_hadPsBlob = hasPs;
    }
    if (s_adoptStep == 0) {
        bool done = !s_bgVsBlob;              // 无 blob 在途 = 本步完成
        if (s_bgVsBlob) {
            ID3D11VertexShader* vs = nullptr;
            if (SUCCEEDED(g_dx11.device->CreateVertexShader(
                    s_bgVsBlob->GetBufferPointer(), s_bgVsBlob->GetBufferSize(),
                    nullptr, &vs)) && vs) {
                const D3D11_INPUT_ELEMENT_DESC lay[] = {
                    {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0,
                     D3D11_INPUT_PER_VERTEX_DATA, 0},
                };
                ID3D11InputLayout* il = nullptr;
                if (FAILED(g_dx11.device->CreateInputLayout(
                        lay, 1, s_bgVsBlob->GetBufferPointer(),
                        s_bgVsBlob->GetBufferSize(), &il)) || !il) {
                    vs->Release();            // IL 失败: blob 保留下帧重试
                } else {
                    SAFE_RELEASE(s_vs); SAFE_RELEASE(s_il);
                    s_vs = vs; s_il = il;
                    dbgPrint("[oceangrid] grid VS+IL adopt(step1/3, 分帧)\n");
                    s_bgVsBlob->Release(); s_bgVsBlob = nullptr;
                    done = true;
                }
            }
        }
        if (done) s_adoptStep = 1;
        return;
    }
    if (s_adoptStep == 1) {
        bool done = !s_bgPsBlob;
        if (s_bgPsBlob) {
            ID3D11PixelShader* ps = nullptr;
            if (SUCCEEDED(g_dx11.device->CreatePixelShader(
                    s_bgPsBlob->GetBufferPointer(), s_bgPsBlob->GetBufferSize(),
                    nullptr, &ps)) && ps) {
                SAFE_RELEASE(s_ps);
                s_ps = ps;
                dbgPrint("[oceangrid] grid PS adopt(step2/3, 分帧)\n");
                s_bgPsBlob->Release(); s_bgPsBlob = nullptr;
                done = true;
            }
        }
        if (done) s_adoptStep = 2;
        return;
    }
    if (s_adoptStep == 2) {
        if (!s_vs || !s_ps) return;   // VS/PS 未就绪: 等前序步(blob在途/
                                      // Create失败重试), 不提前建 mesh
        float want = targetMeshMul();
        if (s_meshReady && want != s_meshMul) {
            SAFE_RELEASE(s_vb); SAFE_RELEASE(s_ib);
            s_meshReady = false;
            s_vertCount = 0;
            dbgPrint("[oceangrid] mesh LOD %gx→%gx 重建\n", s_meshMul, want);
        }
        if (!s_meshReady) {
            s_meshMul = want;
            buildMesh(want);
        }
        ensureStates();
        if (ready()) s_adoptStep = 3;
        return;
    }
    // step==3: 稳态 — 仅 LOD 变化兜底(draw 内已有同逻辑, 此处幂等)
    if (s_meshReady && targetMeshMul() != s_meshMul) {
        SAFE_RELEASE(s_vb); SAFE_RELEASE(s_ib);
        s_meshReady = false;
        s_vertCount = 0;
    }
    if (!s_meshReady && s_vs && s_ps) {
        s_meshMul = targetMeshMul();
        buildMesh(s_meshMul);
    }
}

bool ready() {
    // #2180 诊断: ready 结果变化时打印分量快照 (定位 wire 引入后 false 的原因)
    static int s_last = -1;
    bool ok = s_meshReady && s_vs && s_ps && s_il &&
              s_bsAlpha && s_dssGrid && s_rsGrid && s_cb &&
              s_rsWire && s_dssWire;
    if ((int)ok != s_last) {
        s_last = (int)ok;
        dbgPrint("[oceangrid] ready=%d (mesh=%d vs=%d ps=%d il=%d bs=%d dssG=%d rsG=%d cb=%d rsWire=%d dssWire=%d)\n",
                 (int)ok, (int)s_meshReady, (int)(s_vs != nullptr),
                 (int)(s_ps != nullptr), (int)(s_il != nullptr),
                 (int)(s_bsAlpha != nullptr), (int)(s_dssGrid != nullptr),
                 (int)(s_rsGrid != nullptr), (int)(s_cb != nullptr),
                 (int)(s_rsWire != nullptr), (int)(s_dssWire != nullptr));
    }
    return ok;
}

MeshInfo meshInfo() {   // #2218 调试导出: 读静态网格结构 (主线程)
    MeshInfo mi = {};
    for (int r = 0; r < 3; ++r) {
        mi.cell[r] = kRings[r].cell * (s_meshMul > 0 ? s_meshMul : 1.0f);
        mi.half[r] = kRings[r].half;
        mi.ringIndices[r] = s_ringCount[r];
        mi.idxCount += s_ringCount[r];
    }
    mi.vertCount = s_vertCount;
    mi.meshMul = s_meshMul;
    mi.meshReady = s_meshReady;
    return mi;
}

// ── #2218 SO 顶点坐标导出 (风主令: grid数据=顶点坐标, GPU真实VS输出) ──
// gs_ocean_grid_so.hlsl 直通 GS (NO_RASTERIZED_STREAM): POINTLIST 重放
// VB, 每顶点 VS→GS→SO, 零像素零画面劫持; 每帧 CopyResource→staging→落盘。
static ID3D11GeometryShader* s_soGs = nullptr;
static ID3D11Buffer* s_soBuf = nullptr;    // SO target (DEFAULT)
static ID3D11Buffer* s_soStage = nullptr;  // staging 回读
static int s_soVertCap = 0;                // 建 buffer 时顶点数 (mesh 重建则换)
static int s_soFrames = 0, s_soTotal = 0, s_soDone = 0;
static std::string s_soDir;
static std::string s_soErr;
static double s_soT0 = 0.0;

static bool ensureSo() {
    if (!s_meshReady || !g_dx11.device || !g_dx11.context) return false;
    if (s_soGs && s_soBuf && s_soVertCap == s_vertCount) return true;
    // mesh 重建 (画质/分辨率切换) → 换 buffer
    if (s_soVertCap != s_vertCount) {
        SAFE_RELEASE(s_soBuf); SAFE_RELEASE(s_soStage);
        s_soVertCap = 0;
    }
    if (!s_soGs) {
        std::string gsSrc;
        if (!shaderMgr::getSourceCopy("hlsl/ocean/gs_ocean_grid_so.hlsl",
                                      "ocean", gsSrc)) {
            s_soErr = "gs source not found";
            return false;
        }
        ID3DBlob* gsBlob = nullptr;
        if (!dx11CompileShader(gsSrc.c_str(), "main", "gs_5_0", &gsBlob) ||
            !gsBlob) {
            s_soErr = "gs compile failed";
            return false;
        }
        // SO 声明: TEXCOORD2 xyz (wp), stride=12B, 不光栅化
        D3D11_SO_DECLARATION_ENTRY decl[1] = {
            {0, "TEXCOORD", 2, 0, 3, 0},
        };
        UINT strides[1] = {12};
        HRESULT hr = g_dx11.device->CreateGeometryShaderWithStreamOutput(
            gsBlob->GetBufferPointer(), gsBlob->GetBufferSize(),
            decl, 1, strides, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
            &s_soGs);
        gsBlob->Release();
        if (FAILED(hr) || !s_soGs) {
            s_soErr = "CreateGeometryShaderWithStreamOut failed";
            return false;
        }
    }
    if (!s_soBuf) {
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.ByteWidth = (UINT)(s_vertCount * 12);
        bd.BindFlags = D3D11_BIND_STREAM_OUTPUT;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_soBuf))) {
            s_soErr = "SO buffer create failed";
            return false;
        }
        bd.Usage = D3D11_USAGE_STAGING;
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &s_soStage))) {
            s_soErr = "staging create failed";
            return false;
        }
        s_soVertCap = s_vertCount;
    }
    return true;
}

void startGridSo(int frames, const char* dir) {
    s_soFrames = frames > 0 ? frames : 0;
    s_soTotal = s_soFrames;
    s_soDone = 0;
    s_soDir = dir ? dir : "";
    s_soErr.clear();
    s_soT0 = platformGetTime();
    if (!s_soDir.empty()) CreateDirectoryA(s_soDir.c_str(), nullptr);
}

bool gridSoStatus(int* done, int* total, const char** err) {
    if (done) *done = s_soDone;
    if (total) *total = s_soTotal;
    if (err) *err = s_soErr.c_str();
    return s_soFrames <= 0;   // true=完成
}

static void captureSo() {   // draw() 实体+线框 pass 之后调用 (主线程)
    if (s_soFrames <= 0) return;
    if (!ensureSo()) {
        if (s_soErr.empty()) s_soErr = "ensureSo failed (mesh/device not ready)";
        s_soFrames = 0;
        return;
    }
    // POINTLIST 重放 VB (顶点序=VB 序, 帧间身份对齐)
    g_dx11.context->GSSetShader(s_soGs, nullptr, 0);
    ID3D11Buffer* soB = s_soBuf;
    UINT soOff = 0;
    g_dx11.context->SOSetTargets(1, &soB, &soOff);
    g_dx11.context->IASetPrimitiveTopology(
        D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    g_dx11.context->Draw(s_vertCount, 0);
    ID3D11Buffer* nullB = nullptr;
    UINT nullO = 0;
    g_dx11.context->SOSetTargets(1, &nullB, &nullO);
    g_dx11.context->GSSetShader(nullptr, nullptr, 0);
    g_dx11.context->IASetPrimitiveTopology(
        D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);   // 恢复 (下帧 draw 全量重设)
    // 回读落盘: vNNNN.f32 = 每顶点 xyz float32 (纯顶点坐标, 无其他)
    g_dx11.context->CopyResource(s_soStage, s_soBuf);
    D3D11_MAPPED_SUBRESOURCE mr = {};
    if (SUCCEEDED(g_dx11.context->Map(s_soStage, 0, D3D11_MAP_READ, 0, &mr))) {
        if (!s_soDir.empty()) {
            char path[MAX_PATH];
            snprintf(path, sizeof(path), "%s\\v%04d.f32",
                     s_soDir.c_str(), s_soDone);
            std::ofstream f(path, std::ios::binary);
            f.write((const char*)mr.pData,
                    (std::streamsize)(s_vertCount * 12));
            char meta[128];
            snprintf(meta, sizeof(meta), "%.6f\n",
                     platformGetTime() - s_soT0);
            f.write(meta, (std::streamsize)strlen(meta));
        }
        g_dx11.context->Unmap(s_soStage, 0);
    }
    s_soDone++;
    s_soFrames--;
    if (s_soFrames == 0)
        dbgPrint("[oceangrid] SO capture done: %d frames -> %s\n",
                 s_soDone, s_soDir.c_str());
}

void draw(const DrawCtx& ctx) {
    // #10186 分级: 倍率变化时每帧检测重建 (adoptGrid 仅换装/自愈时进入,
    // ready 后不再被调 → LOD 切换在此兜底)
    {
        float want = targetMeshMul();
        if (s_meshReady && want != s_meshMul) {
            SAFE_RELEASE(s_vb); SAFE_RELEASE(s_ib);
            s_meshReady = false;
            dbgPrint("[oceangrid] mesh LOD %gx→%gx 重建\n", s_meshMul, want);
        }
        if (!s_meshReady && g_dx11.device && s_vs && s_ps) {
            s_meshMul = want;
            buildMesh(want);
        }
    }
    if (!ready() || !g_dx11.context) return;
    if (s_noDraw) return;   // #2180 二分诊断: 编译/状态照常, 仅跳过 draw
    if (ctx.w < 1 || ctx.h < 1 || !ctx.dispSrv) return;
    if (!ctx.cbData || ctx.cbSize != 416) return;   // CBOcean 布局一致性 (r0~r25, #2218 +r25)
    if (!ensureDepth(ctx.w, ctx.h)) return;

    // PS t0~t13 + s0~s2 进入时保存, 退出恢复 (#9656十六轮纪律: pass 不得
    // 给主管线留陌生绑定 — 本 pass 自绑全部槽位, 恢复入态)
    ID3D11ShaderResourceView* srvGet[14] = {};
    g_dx11.context->PSGetShaderResources(0, 14, srvGet);
    ID3D11SamplerState* sampGet[3] = {};
    g_dx11.context->PSGetSamplers(0, 3, sampGet);
    // VS/IA/RS/OM 同纪律保存恢复 (虽然下帧 drawQuad 全量覆盖, pass 自身
    // 不得依赖调用方状态假设; Get* 引用+1 用毕 Release)
    ID3D11VertexShader* vsGet = nullptr;
    ID3D11Buffer* vsCbGet = nullptr;
    g_dx11.context->VSGetShader(&vsGet, nullptr, 0);
    g_dx11.context->VSGetConstantBuffers(0, 1, &vsCbGet);
    UINT iaStride = 0, iaOff = 0;
    ID3D11Buffer* vbGet = nullptr;
    g_dx11.context->IAGetVertexBuffers(0, 1, &vbGet, &iaStride, &iaOff);
    DXGI_FORMAT ibFmt = DXGI_FORMAT_R32_UINT;
    UINT ibOff = 0;
    ID3D11Buffer* ibGet = nullptr;
    g_dx11.context->IAGetIndexBuffer(&ibGet, &ibFmt, &ibOff);
    ID3D11InputLayout* ilGet = nullptr;
    g_dx11.context->IAGetInputLayout(&ilGet);
    ID3D11RasterizerState* rsGet = nullptr;
    g_dx11.context->RSGetState(&rsGet);
    ID3D11BlendState* bsGet = nullptr;
    ID3D11DepthStencilState* dssGet = nullptr;
    g_dx11.context->OMGetBlendState(&bsGet, nullptr, nullptr);
    g_dx11.context->OMGetDepthStencilState(&dssGet, nullptr);

    D3D11_VIEWPORT vp = {};
    vp.Width = (float)ctx.w; vp.Height = (float)ctx.h; vp.MaxDepth = 1.0f;
    g_dx11.context->RSSetViewports(1, &vp);
    g_dx11.context->RSSetState(s_rsGrid);

    ID3D11RenderTargetView* rtv = ctx.rtv ? ctx.rtv : g_dx11.rtv;   // #2406 目标RT
    if (s_noDepth) {   // #2180 二分诊断: 隔离 D24S8 深度
        g_dx11.context->OMSetRenderTargets(1, &rtv, nullptr);
    } else {
        g_dx11.context->OMSetRenderTargets(1, &rtv, s_dsv);
        g_dx11.context->ClearDepthStencilView(s_dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        g_dx11.context->OMSetDepthStencilState(s_dssGrid, 0);
    }
    g_dx11.context->OMSetBlendState(s_bsAlpha, nullptr, 0xffffffff);

    // cbuffer: 调用方 CBOcean 数据 Map 进本 pass 独立 CB, VS/PS b0 同绑
    // FCC_GRID_DEBUG: r21.y=1 正交取证 / =2 scrUV 取证
    // (r21.y=ohPad[0]真保留位恒0; 勿用 r22.w=gridRadius / r20.w=morphPhase
    // — 两者运行期恒>0.5 会劫持正常渲染, 均已踩坑实锤)
    float cbLocal[104];  // 416B = 26×float4 (CBOcean r0~r25, #2218 +r25)
    const void* cbSrc = ctx.cbData;
    if (s_debugProj > 0.5f && ctx.cbSize == sizeof(cbLocal)) {
        memcpy(cbLocal, ctx.cbData, sizeof(cbLocal));
        cbLocal[21 * 4 + 1] = s_debugProj;   // r21.y = debugProj (1 or 2)
        cbSrc = cbLocal;
    }
    D3D11_MAPPED_SUBRESOURCE mapped;
    bool cbOk = SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD,
                                              0, &mapped));
    if (cbOk) {
        memcpy(mapped.pData, cbSrc, ctx.cbSize);
        g_dx11.context->Unmap(s_cb, 0);
    }

    if (cbOk) {   // Map 失败只恢复绑定不绘 (#9656十六轮: 绑定必恢复防残留)
        ID3D11Buffer* cb = s_cb;
        g_dx11.context->VSSetConstantBuffers(0, 1, &cb);
        g_dx11.context->PSSetConstantBuffers(0, 1, &cb);

        UINT stride = sizeof(V3), offset = 0;
        ID3D11Buffer* vb = s_vb;
        g_dx11.context->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
        ID3D11Buffer* ib = s_ib;
        g_dx11.context->IASetIndexBuffer(ib, DXGI_FORMAT_R32_UINT, 0);
        ID3D11InputLayout* il = s_il;
        g_dx11.context->IASetInputLayout(il);
        g_dx11.context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        ID3D11VertexShader* vs = s_vs;
        ID3D11PixelShader* ps = s_ps;
        g_dx11.context->VSSetShader(vs, nullptr, 0);
        if (s_noPs) ps = nullptr;   // #2180 二分诊断: 隔离像素侧
        g_dx11.context->PSSetShader(ps, nullptr, 0);

        ID3D11ShaderResourceView* srv[18] = {
            ctx.sceneSrv, ctx.maskSrv, ctx.rippleSrv, ctx.obstSrv, ctx.histSrv,
            ctx.partSrv, ctx.worleySrv, ctx.dispSrv, ctx.normSrv, ctx.skyMaskSrv,
            ctx.shoreSrv,   // t10 岸距离场 (#10150; null=纹理未绑, 深水语义)
            ctx.deformSrv,  // t11 布料变形场 (#2191; null=布料未激活)
            nullptr,        // t12 保留
            ctx.trailSrv,   // t13 云轨迹交互场 (#2663)
            ctx.trailRadSrv, // t14 笔迹半径记录场 (#2730)
            ctx.waterLutSrv, // t15 水线LUT (#2795; null=shader回退二分)
            ctx.cloudShadSrv, // t16 云影LUT (#2795; null=回退实时)
            ctx.radLutSrv }; // t17 天空辐射LUT (#2795; null=回退解析链)
        g_dx11.context->PSSetShaderResources(0, 18, srv);
        ID3D11SamplerState* samps[3] = { ctx.sampClamp, ctx.sampClamp, ctx.sampWrap };
        g_dx11.context->PSSetSamplers(0, 3, samps);
        // VS: t7 位移图 + s1 WRAP LINEAR (FFT 位移采样)
        //     t1 岸距离场 R32F + s2 CLAMP (#10150 岸坡物理 — 连续距离场,
        //     替代二值mask采样; null 时绑 mask 占位, VS shoreM≈0 会压扁
        //     波幅 — 距离场缺失时禁岸交互由 CPU 侧保证非null)
        if (!s_noVsRes) {   // #2180 二分诊断: 隔离 VS 纹理采样
            ID3D11ShaderResourceView* disp = ctx.dispSrv;
            ID3D11SamplerState* pnt = s_pointWrap;
            g_dx11.context->VSSetShaderResources(7, 1, &disp);
            g_dx11.context->VSSetSamplers(1, 1, &pnt);
            ID3D11ShaderResourceView* shore = ctx.shoreSrv
                ? ctx.shoreSrv : ctx.maskSrv;   // 占位防未绑UB (距离场缺失时
                                                 // mask 值 0~1≈近岸 → 保守)
            ID3D11SamplerState* clp = ctx.sampClamp;
            g_dx11.context->VSSetShaderResources(1, 1, &shore);
            g_dx11.context->VSSetSamplers(2, 1, &clp);
            // #2209 交互波 3D 化: VS t2 = 交互波高度场 (顶点位移涟漪;
            // null=未就绪, shader rippleOnVS=0 不采样)
            ID3D11ShaderResourceView* rip = ctx.rippleSrv
                ? ctx.rippleSrv : ctx.maskSrv;
            g_dx11.context->VSSetShaderResources(2, 1, &rip);
        }

        for (int r = 0; r < 3; ++r)
            g_dx11.context->DrawIndexed(s_ringCount[r], s_ringBase[r], 0);

        // #2180 风主令: mesh线框叠加 — 同一 VS/PS/绑定, cb 拷贝改
        // wireOn(r18.w)=1 → PS 线框分支 (青色+远距淡出); RS=WIREFRAME
        // 只画三角边; 深度只读 (实体pass深度上遮挡测试, 不污染)
        if (ctx.wireframe && !s_noDepth) {
            float wireCb[104];  // 416B = 26×float4 (CBOcean r0~r25, #2218 +r25)
            memcpy(wireCb, cbSrc, ctx.cbSize);
            wireCb[18 * 4 + 3] = 1.0f;   // r18.w = wireOn
            static bool s_wireLogged = false;
            if (!s_wireLogged) {
                s_wireLogged = true;
                dbgPrint("[oceangrid] wire pass first exec: r18w=%.2f rsWire=%p dssWire=%p\n",
                         wireCb[75], (void*)s_rsWire, (void*)s_dssWire);
            }
            D3D11_MAPPED_SUBRESOURCE wm;
            if (SUCCEEDED(g_dx11.context->Map(s_cb, 0, D3D11_MAP_WRITE_DISCARD,
                                              0, &wm))) {
                memcpy(wm.pData, wireCb, ctx.cbSize);
                g_dx11.context->Unmap(s_cb, 0);
                g_dx11.context->RSSetState(s_rsWire);
                g_dx11.context->OMSetDepthStencilState(s_dssWire, 0);
                for (int r = 0; r < 3; ++r)
                    g_dx11.context->DrawIndexed(s_ringCount[r], s_ringBase[r], 0);
                g_dx11.context->RSSetState(s_rsGrid);          // 复原实体态
                g_dx11.context->OMSetDepthStencilState(s_dssGrid, 0);
            }
        }

        // #2218 SO 顶点坐标捕获 (风主令: grid数据=顶点坐标): wire pass 后
        // POINTLIST 重放 (VS 纹理/CB 绑定仍在本 pass 作用域内)
        captureSo();

        // VS 槽恢复空 (防下帧主管线残留本 pass 资源)
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11SamplerState* nullSamp = nullptr;
        g_dx11.context->VSSetShaderResources(7, 1, &nullSrv);
        g_dx11.context->VSSetSamplers(1, 1, &nullSamp);
        g_dx11.context->VSSetShaderResources(1, 1, &nullSrv);
        g_dx11.context->VSSetSamplers(2, 1, &nullSamp);
        g_dx11.context->VSSetShaderResources(2, 1, &nullSrv);   // #2209 交互波
    }

    // 恢复主管线绑定 (#9656十六轮驱动崩溃修复纪律)
    g_dx11.context->PSSetShaderResources(0, 14, srvGet);
    for (int i = 0; i < 14; i++) if (srvGet[i]) srvGet[i]->Release();
    g_dx11.context->PSSetSamplers(0, 3, sampGet);
    for (int i = 0; i < 3; i++) if (sampGet[i]) sampGet[i]->Release();
    // VS/IA/RS/OM 恢复入态
    g_dx11.context->VSSetShader(vsGet, nullptr, 0);
    if (vsGet) vsGet->Release();
    g_dx11.context->VSSetConstantBuffers(0, 1, &vsCbGet);
    if (vsCbGet) vsCbGet->Release();
    g_dx11.context->IASetVertexBuffers(0, 1, &vbGet, &iaStride, &iaOff);
    if (vbGet) vbGet->Release();
    g_dx11.context->IASetIndexBuffer(ibGet, ibFmt, ibOff);
    if (ibGet) ibGet->Release();
    g_dx11.context->IASetInputLayout(ilGet);
    if (ilGet) ilGet->Release();
    g_dx11.context->RSSetState(rsGet);
    if (rsGet) rsGet->Release();
    g_dx11.context->OMSetBlendState(bsGet, nullptr, 0xffffffff);
    if (bsGet) bsGet->Release();
    g_dx11.context->OMSetDepthStencilState(dssGet, 0);
    if (dssGet) dssGet->Release();
}

void shutdown() {
    SAFE_RELEASE(s_vb); SAFE_RELEASE(s_ib);
    SAFE_RELEASE(s_vs); SAFE_RELEASE(s_ps); SAFE_RELEASE(s_il);
    SAFE_RELEASE(s_bgVsBlob); SAFE_RELEASE(s_bgPsBlob);
    SAFE_RELEASE(s_dsv); SAFE_RELEASE(s_depthTex);
    SAFE_RELEASE(s_bsAlpha); SAFE_RELEASE(s_dssGrid); SAFE_RELEASE(s_rsGrid);
    SAFE_RELEASE(s_rsWire); SAFE_RELEASE(s_dssWire);
    SAFE_RELEASE(s_pointWrap);
    SAFE_RELEASE(s_cb);
    SAFE_RELEASE(s_soGs); SAFE_RELEASE(s_soBuf); SAFE_RELEASE(s_soStage);
    s_soVertCap = 0; s_soFrames = 0;
    s_meshReady = false;
    s_vertCount = 0;
    s_depthW = s_depthH = 0;
    s_adoptStep = 0;                    // #2233 分帧状态机复位
    s_hadVsBlob = s_hadPsBlob = false;
    for (int r = 0; r < 3; ++r) { s_ringBase[r] = 0; s_ringCount[r] = 0; }
}

} // namespace dx11oceangrid

#endif
