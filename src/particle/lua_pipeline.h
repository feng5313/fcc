// ============================================================================
// lua_pipeline.h — Lua自注册渲染/计算管线 (xgl域)
//
// 纯Lua扩展经 RPC 域 "xgl" 注册自定义管线:
//   pipeline_register {name, vs, fs, cs?, buffers=[{itemSize, capacity}]≤4}
//     - vs+fs: 实例化渲染管线(render末尾绘制; dummyVAO + gl_InstanceID
//       索引 SSBO[0]; VS自管投影/顶点展开)
//     - cs:    计算管线(update末尾 dispatch; 组数=ceil(count/64))
//     - buffers: 最多4个SSBO → binding 20..23; SSBO[0]的条目数
//       = uInstanceCount(渲染实例数/CS工作项数)
//   buffer_upload {name, idx, data=[floats]}  — 全量替换(bound检查)
//   uniforms {name, kv={key: v | [v,v,v,v]}}  — float/vec4混合声明
//   pipeline_remove {name} / pipelines
//
// 自动uniform(VS/FS/CS声明即生效): uTime(float 秒), uScreenSize(vec2 RT像素),
//   uInstanceCount(int = SSBO[0]条目数), uBufferCount(int[4] 各SSBO条目数)
// GLSL侧声明模板(binding 20..23):
//   layout(std430, binding=20) buffer Buf0 { float data0[]; };
//
// === DX11域(F#2173) ===
//   shader语言=HLSL(P: Windows构建注入域切hlsl; entry=CSMain/VSMain/PSMain,
//   target=cs_5_0/vs_5_0/ps_5_0, 规范§4); 缓冲=StructuredBuffer<float>
//   stride4: CS侧u0..u3(UAV), VS/FS侧t0..t3(SRV) — 同一buffer双视图;
//   uniform=cbuffer任意布局($Globals松散uniform亦可) — 本模块经D3DReflect
//   逐name定位cbuffer寄存器/字节偏移后打补丁(与GL glGetUniformLocation
//   逐name语义1:1, 用户uniform无需模板约定)。
//   renderVSFS的dummyVAO参数保留: 0=禁用早退(E的调用点联调激活改传1)。
//
// 线程模型: GL构建=粒子owner线程(particleRunOnOwner路由); DX构建=主线程
// (D3D11设备无SINGLETHREADED标志, 上下文调用线程安全)。
// 混合状态/深度由本模块自管(预乘alpha ONE/ONE_MINUS_SRC_ALPHA,
// depth LEQUAL不写), 与粒子渲染正交。
// ============================================================================
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <atomic>
#ifdef FCC_USE_DX11
#include "../dx11_context.h"   // ID3D11*/ID3DBlob(dx11CompileShader/g_dx11)
#endif

namespace particles {

class LuaPipelineSet {
public:
    static constexpr int kMaxBuffers = 4;      // SSBO 20..23
    static constexpr int kBindingBase = 20;

#ifdef FCC_USE_DX11
    // ---- DX11: 单stage(VS/PS/CS)的cbuffer反射表(公开于Pipeline成员) ----
    // D3DReflect逐name定位(variable→cbuffer索引/字节偏移/字节数);
    // 打补丁到CPU影子, 每dispatch/draw整体UpdateSubresource(=GL glUniform
    // 逐name语义的DX等价物, 不依赖shader模板cbuffer布局约定)。
    // srvMask/uavMask: 本stage反射到的StructuredBuffer槽位(t0..3/u0..3,
    // 位i=1) — dispatch/draw按声明绑定(禁同资源SRV+UAV双挂=D3D11非法)。
    struct StageCBs {
        struct CB {
            ID3D11Buffer* buf = nullptr;   // 懒建(DEFAULT堆)
            int slot = 0;                  // b寄存器(反射BindPoint)
            int size = 0;                  // 字节
            std::vector<char> shadow;      // CPU影子
            bool dirty = false;
        };
        struct UniRef { int cb = -1; int off = 0; int bytes = 0; };
        std::vector<CB> cbs;
        std::map<std::string, UniRef> uni;
        unsigned srvMask = 0, uavMask = 0;
        void release() {
            for (auto& c : cbs)
                if (c.buf) { c.buf->Release(); c.buf = nullptr; }
            cbs.clear();
            uni.clear();
        }
        void patch(const std::string& name, const void* data, int bytes) {
            auto it = uni.find(name);
            if (it == uni.end()) return;
            const UniRef& u = it->second;
            int n = bytes < u.bytes ? bytes : u.bytes;
            memcpy(cbs[u.cb].shadow.data() + u.off, data, (size_t)n);
            cbs[u.cb].dirty = true;
        }
    };
#endif

    struct Pipeline {
        std::string name;
#ifndef FCC_USE_DX11
        uint32_t programVSFS = 0;              // 0=无渲染管线(cs-only)
        uint32_t programCS = 0;                // 0=无计算
        uint32_t ssbo[kMaxBuffers] = {0, 0, 0, 0};
#else
        // ---- DX11域: shader句柄 + 缓冲双视图(SRV/UAV) ----
        ID3D11VertexShader* vsDX = nullptr;    // 0=nullptr=无渲染管线(cs-only)
        ID3D11PixelShader* psDX = nullptr;
        ID3D11ComputeShader* csDX = nullptr;   // 0=无计算
        ID3D11Buffer* bufDX[kMaxBuffers] = {nullptr, nullptr, nullptr, nullptr};
        ID3D11ShaderResourceView* srvDX[kMaxBuffers] = {nullptr, nullptr, nullptr, nullptr};
        ID3D11UnorderedAccessView* uavDX[kMaxBuffers] = {nullptr, nullptr, nullptr, nullptr};
#endif
        int itemSize[kMaxBuffers] = {0, 0, 0, 0};   // floats/条目
        int capacity[kMaxBuffers] = {0, 0, 0, 0};   // 条目容量
        int count[kMaxBuffers] = {0, 0, 0, 0};      // 当前条目数(upload时更新)
        // 网格模式: >0=SSBO[1]为顶点缓冲(每顶点连续floats, itemSize[1]),
        // 渲染 drawArraysInstanced(TRIANGLES, 0, meshVerts, count[0]) —
        // VS按gl_VertexID读顶点+实例(SSBO[0])变换; =0=全屏三角模式
        int meshVerts = 0;
        // uniform声明(键序稳定; float或vec4)
        std::vector<std::string> uOrder;
        std::map<std::string, std::array<float, 4>> uVal;
        std::map<std::string, int> uIsVec;           // 1=vec4, 0=float
#ifdef FCC_USE_DX11
        StageCBs cbsVS, cbsPS, cbsCS;   // 各stage反射cbuffer表(VS/FS共注册)
#endif
    };

    // ---- owner线程GL上下文内调用 ----
    // meshVerts>0: SSBO[1]视为顶点缓冲(itemSize[1]=floats/顶点),
    // 网格实例化渲染(drawArraysInstanced顶点数=meshVerts)
    bool registerPipeline(const std::string& name, const std::string& vsSrc,
                          const std::string& fsSrc, const std::string& csSrc,
                          const std::vector<std::array<int, 2>>& buffers,
                          std::string& err, int meshVerts = 0);
    bool removePipeline(const std::string& name);
    bool uploadBuffer(const std::string& name, int idx,
                      const std::vector<float>& data, std::string& err);
    // 声明SSBO[idx]逻辑条目数(CS产出型管线: 无CPU上传, count只能由此声明;
    // 同名重注册替换后count清零, 亦需重新声明)。owner线程。
    bool setBufferCount(const std::string& name, int idx, int n);
    bool setUniforms(const std::string& name,
                     const std::map<std::string, std::array<float, 4>>& kv,
                     const std::map<std::string, int>& isVec,
                     std::string& err);
    // update末: 各管线CS dispatch(count[0]驱动; 自动uniform)
    void dispatchCS(double timeSec);
    // render末: 各管线VS+FS instanced draw(count[0]驱动; 自动uniform)
    // dummyVAO: GL构建=宿主粒子系统空VAO(实例化绘制绑定用), 0=跳过;
    //   DX构建=激活门控(0=禁用早退 — E的render调用点当前传0, 联调激活改传1)
    // w/h=RT像素尺寸
    void renderVSFS(uint32_t dummyVAO, int rtW, int rtH, double timeSec);
    void shutdown();                            // 删程序/SSBO(glShaderCache forget)
    bool empty() const { return pipes_.empty(); }

    // ---- 跨线程上传队列(任意线程produce/owner帧首consume) ----
    // 逐帧buffer_upload走owner同步会阻塞worker至多1帧; 改为队列: worker
    // 投递(同name+idx覆盖合并, 只留最新 — 全量替换语义), update()帧首drain。
    // 返回false=队列满丢弃(64条上限, 覆盖合并下仅异常洪泛可见)。
    bool queueUpload(const std::string& name, int idx,
                     std::vector<float>&& data);
    void drainUploads();                        // owner线程(update钩子首)
    std::string lastUploadError() {             // 诊断(线程安全快照)
        std::lock_guard<std::mutex> lk(upMtx_);
        return lastUploadErr_;
    }

    // 诊断列表(任意线程, 只读名字)
    std::vector<std::string> names() const;

    // 最近一次CS/render驱动时刻(秒, 粒子系统env时钟) — Lua侧时钟校准用
    // (tick事件是steady_clock纪元, 与uTime不同源; Lua经pipelines op读此值
    //  一次性算δ, 实例t0全部换算到uTime域)。atomic防撕裂。
    double lastGpuTime() const {
        return lastGpuTimeUs_.load(std::memory_order_relaxed) / 1e6;
    }

private:
    Pipeline* find(const std::string& name);
#ifndef FCC_USE_DX11
    void setAutoUniforms(uint32_t prog, const Pipeline& p, double t,
                         int rtW, int rtH);
    void bindBuffers(const Pipeline& p);
    void setUserUniforms(uint32_t prog, const Pipeline& p);
#else
    // DX: 反射blob的cbuffer布局到StageCBs; patch自动/用户uniform;
    // 上传脏cbuffer并绑定到指定stage(0=CS, 1=VS, 2=PS)
    static bool reflectStage(ID3DBlob* blob, StageCBs& out);
    static void patchAutoUniforms(StageCBs& s, const Pipeline& p, double t,
                                  int rtW, int rtH);
    static void patchUserUniforms(StageCBs& s, const Pipeline& p);
    static void uploadAndBindStage(StageCBs& s, int stage);
#endif

    std::vector<Pipeline> pipes_;

    struct PendingUpload {
        std::string name;
        int idx = 0;
        std::vector<float> data;
    };
    std::mutex upMtx_;
    std::vector<PendingUpload> pending_;
    std::string lastUploadErr_;
    std::atomic<int64_t> lastGpuTimeUs_{0};
};

} // namespace particles
