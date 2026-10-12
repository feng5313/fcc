// ============================================================================
// lua_pipeline.cpp — Lua自注册渲染/计算管线实现 (xgl域)
// GL构建: 所有GL调用在粒子owner线程(particleRunOnOwner路由)。
//   GL接入: 基础函数经imgui loader符号直调(与particle_system_opengl同模式);
//   扩展函数(dispatch/bindbase/instanced/uniform*)首次调用懒加载。
// DX构建(F#2173): 主线程g_dx11即时context; 编译走dx11CompileShader
//   (FNV-1a磁盘缓存), uniform经D3DReflect逐name反射定位cbuffer。
// ============================================================================
#include "lua_pipeline.h"
#include <cstring>
#include <cstdio>
#include <algorithm>

#ifndef FCC_USE_DX11
#include "../gl_shader_cache.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>
#endif

namespace particles {

#ifndef FCC_USE_DX11
// ---- 扩展GL函数指针(懒加载; owner线程GL上下文内首次使用时载入) ----
typedef void (*PFN_DISPATCHCOMPUTE)(GLuint, GLuint, GLuint);
typedef void (*PFN_MEMORYBARRIER)(GLbitfield);
typedef void (*PFN_BINDBUFFERBASE)(GLenum, GLuint, GLuint);
typedef void (*PFN_DRAWARRAYSINSTANCED)(GLenum, GLint, GLsizei, GLsizei);
typedef void (*PFN_BINDVERTEXARRAY)(GLuint);
typedef GLint (*PFN_GETUNIFORMLOCATION2)(GLuint, const GLchar*);
typedef void (*PFN_UNIFORM1F2)(GLint, GLfloat);
typedef void (*PFN_UNIFORM2F2)(GLint, GLfloat, GLfloat);
typedef void (*PFN_UNIFORM1I2)(GLint, GLint);
typedef void (*PFN_UNIFORM4I2)(GLint, GLint, GLint, GLint, GLint);
typedef void (*PFN_UNIFORM4F2)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_BLENDFUNC2)(GLenum, GLenum);
typedef void (*PFN_DEPTHFUNC2)(GLenum);
typedef void (*PFN_DEPTHMASK2)(GLboolean);

// imgui loader未覆盖的枚举(与particle_system_opengl.cpp同值)
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
#ifndef GL_DYNAMIC_DRAW
#define GL_DYNAMIC_DRAW 0x88E8
#endif
#ifndef GL_SHADER_STORAGE_BARRIER_BIT
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00000200
#endif
#ifndef GL_LEQUAL
#define GL_LEQUAL 0x0203
#endif

static PFN_DISPATCHCOMPUTE s_dispatchCompute = nullptr;
static PFN_MEMORYBARRIER s_memoryBarrier = nullptr;
static PFN_BINDBUFFERBASE s_bindBufferBase = nullptr;
static PFN_DRAWARRAYSINSTANCED s_drawArraysInstanced = nullptr;
static PFN_BINDVERTEXARRAY s_bindVertexArray = nullptr;
static PFN_GETUNIFORMLOCATION2 s_getUniformLocation = nullptr;
static PFN_UNIFORM1F2 s_uniform1f = nullptr;
static PFN_UNIFORM2F2 s_uniform2f = nullptr;
static PFN_UNIFORM1I2 s_uniform1i = nullptr;
static PFN_UNIFORM4I2 s_uniform4i = nullptr;
static PFN_UNIFORM4F2 s_uniform4f = nullptr;
static PFN_BLENDFUNC2 s_blendFunc = nullptr;
static PFN_DEPTHFUNC2 s_depthFunc = nullptr;
static PFN_DEPTHMASK2 s_depthMask = nullptr;
static bool s_glLoaded = false;

static void lazyLoadGL() {
    if (s_glLoaded) return;
    s_glLoaded = true;
    auto g = [](const char* n) { return (void*)glfwGetProcAddress(n); };
    s_dispatchCompute = (PFN_DISPATCHCOMPUTE)g("glDispatchCompute");
    s_memoryBarrier = (PFN_MEMORYBARRIER)g("glMemoryBarrier");
    s_bindBufferBase = (PFN_BINDBUFFERBASE)g("glBindBufferBase");
    s_drawArraysInstanced = (PFN_DRAWARRAYSINSTANCED)g("glDrawArraysInstanced");
    s_bindVertexArray = (PFN_BINDVERTEXARRAY)g("glBindVertexArray");
    s_getUniformLocation = (PFN_GETUNIFORMLOCATION2)g("glGetUniformLocation");
    s_uniform1f = (PFN_UNIFORM1F2)g("glUniform1f");
    s_uniform2f = (PFN_UNIFORM2F2)g("glUniform2f");
    s_uniform1i = (PFN_UNIFORM1I2)g("glUniform1i");
    s_uniform4i = (PFN_UNIFORM4I2)g("glUniform4i");
    s_uniform4f = (PFN_UNIFORM4F2)g("glUniform4f");
    s_blendFunc = (PFN_BLENDFUNC2)g("glBlendFunc");
    s_depthFunc = (PFN_DEPTHFUNC2)g("glDepthFunc");
    s_depthMask = (PFN_DEPTHMASK2)g("glDepthMask");
}
#endif // !FCC_USE_DX11

#ifdef FCC_USE_DX11
// ---- DX: 管线DX资源整体释放(registerPipeline失败路径/removePipeline共用) ----
static void releasePipelineDX(LuaPipelineSet::Pipeline& p) {
    if (p.vsDX) { p.vsDX->Release(); p.vsDX = nullptr; }
    if (p.psDX) { p.psDX->Release(); p.psDX = nullptr; }
    if (p.csDX) { p.csDX->Release(); p.csDX = nullptr; }
    for (int i = 0; i < LuaPipelineSet::kMaxBuffers; i++) {
        if (p.bufDX[i]) { p.bufDX[i]->Release(); p.bufDX[i] = nullptr; }
        if (p.srvDX[i]) { p.srvDX[i]->Release(); p.srvDX[i] = nullptr; }
        if (p.uavDX[i]) { p.uavDX[i]->Release(); p.uavDX[i] = nullptr; }
    }
    p.cbsVS.release();
    p.cbsPS.release();
    p.cbsCS.release();
}

// ---- DX: 反射单stage blob — cbuffer表(name→offset) + StructuredBuffer槽位mask ----
bool LuaPipelineSet::reflectStage(ID3DBlob* blob, StageCBs& out) {
    out.release();
    if (!blob) return false;
    ID3D11ShaderReflection* ref = nullptr;
    // __uuidof: IID符号在dxguid.lib, 本工程未链; d3d11shader.h接口带DECLSPEC_UUID可直接取
    if (FAILED(D3DReflect(blob->GetBufferPointer(), blob->GetBufferSize(),
                          __uuidof(ID3D11ShaderReflection), (void**)&ref)))
        return false;
    bool ok = true;
    do {
        D3D11_SHADER_DESC desc;
        if (FAILED(ref->GetDesc(&desc))) { ok = false; break; }
        // cbuffer: 名字→(索引,大小) + 内部variable→字节偏移
        std::map<std::string, int> cbIndex;   // cbuffer名→本表索引
        for (UINT i = 0; i < desc.ConstantBuffers; i++) {
            ID3D11ShaderReflectionConstantBuffer* cb = ref->GetConstantBufferByIndex(i);
            if (!cb) continue;
            D3D11_SHADER_BUFFER_DESC bd;
            if (FAILED(cb->GetDesc(&bd)) || bd.Size <= 0) continue;
            StageCBs::CB c;
            c.size = (bd.Size + 15) & ~15;   // 16B对齐(=cbuffer寄存器粒度)
            c.shadow.assign((size_t)c.size, 0);
            cbIndex[bd.Name] = (int)out.cbs.size();
            for (UINT v = 0; v < bd.Variables; v++) {
                ID3D11ShaderReflectionVariable* vr = cb->GetVariableByIndex(v);
                if (!vr) continue;
                D3D11_SHADER_VARIABLE_DESC vd;
                if (FAILED(vr->GetDesc(&vd)) || !vd.Name) continue;
                StageCBs::UniRef u;
                u.cb = (int)out.cbs.size();
                u.off = (int)vd.StartOffset;
                u.bytes = (int)vd.Size;
                out.uni[vd.Name] = u;
            }
            out.cbs.push_back(std::move(c));
        }
        // 资源绑定: cbuffer名→b寄存器; StructuredBuffer→t/u槽mask
        for (UINT i = 0; i < desc.BoundResources; i++) {
            D3D11_SHADER_INPUT_BIND_DESC bd;
            if (FAILED(ref->GetResourceBindingDesc(i, &bd)) || !bd.Name)
                continue;
            if (bd.Type == D3D_SIT_CBUFFER) {
                auto it = cbIndex.find(bd.Name);
                if (it != cbIndex.end())
                    out.cbs[it->second].slot = (int)bd.BindPoint;
            } else if (bd.Type == D3D_SIT_STRUCTURED &&
                       bd.BindPoint < LuaPipelineSet::kMaxBuffers) {
                out.srvMask |= 1u << bd.BindPoint;
            } else if (bd.Type == D3D_SIT_UAV_RWSTRUCTURED &&
                       bd.BindPoint < LuaPipelineSet::kMaxBuffers) {
                out.uavMask |= 1u << bd.BindPoint;
            }
        }
    } while (0);
    ref->Release();
    return ok;
}

// ---- DX: 自动uniform打补丁(名字同GL: uTime/uScreenSize/uInstanceCount/uBufferCount) ----
void LuaPipelineSet::patchAutoUniforms(StageCBs& s, const Pipeline& p,
                                       double t, int rtW, int rtH) {
    float ft = (float)t;
    s.patch("uTime", &ft, 4);
    if (rtW > 0) {
        float fs[2] = {(float)rtW, (float)rtH};
        s.patch("uScreenSize", fs, 8);
    }
    int ic = p.count[0];
    s.patch("uInstanceCount", &ic, 4);
    int bc[4] = {p.count[0], p.count[1], p.count[2], p.count[3]};
    s.patch("uBufferCount", bc, 16);
}

// ---- DX: 用户uniform(float/vec4同名GL语义; 未声明于shader=忽略) ----
void LuaPipelineSet::patchUserUniforms(StageCBs& s, const Pipeline& p) {
    for (auto& key : p.uOrder) {
        auto it = p.uVal.find(key);
        if (it == p.uVal.end()) continue;
        auto itv = p.uIsVec.find(key);
        int bytes = (itv != p.uIsVec.end() && itv->second) ? 16 : 4;
        s.patch(key, it->second.data(), bytes);
    }
}

// ---- DX: 脏cbuffer上传+绑定到stage(0=CS, 1=VS, 2=PS) ----
void LuaPipelineSet::uploadAndBindStage(StageCBs& s, int stage) {
    if (!g_dx11.device || !g_dx11.context) return;
    auto* ctx = g_dx11.context;
    for (auto& c : s.cbs) {
        if (c.size <= 0) continue;
        if (!c.buf) {
            D3D11_BUFFER_DESC bd = {};
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.ByteWidth = (UINT)c.size;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &c.buf)))
                continue;
            c.dirty = true;   // 新建=整块上传
        }
        if (c.dirty) {
            ctx->UpdateSubresource(c.buf, 0, nullptr, c.shadow.data(), 0, 0);
            c.dirty = false;
        }
        if (stage == 0)
            ctx->CSSetConstantBuffers((UINT)c.slot, 1, &c.buf);
        else if (stage == 1)
            ctx->VSSetConstantBuffers((UINT)c.slot, 1, &c.buf);
        else
            ctx->PSSetConstantBuffers((UINT)c.slot, 1, &c.buf);
    }
}
#endif // FCC_USE_DX11

static LuaPipelineSet::Pipeline* findIn(std::vector<LuaPipelineSet::Pipeline>& v,
                                        const std::string& name) {
    for (auto& p : v)
        if (p.name == name) return &p;
    return nullptr;
}

LuaPipelineSet::Pipeline* LuaPipelineSet::find(const std::string& name) {
    return findIn(pipes_, name);
}

bool LuaPipelineSet::registerPipeline(const std::string& name,
                                      const std::string& vsSrc,
                                      const std::string& fsSrc,
                                      const std::string& csSrc,
                                      const std::vector<std::array<int, 2>>& buffers,
                                      std::string& err, int meshVerts) {
    if (name.empty()) { err = "xgl: name required"; return false; }
    if (vsSrc.empty() && fsSrc.empty() && csSrc.empty()) {
        err = "xgl: vs/fs or cs required"; return false;
    }
    if (!vsSrc.empty() && fsSrc.empty()) {
        err = "xgl: fs required with vs"; return false;
    }
    if ((int)buffers.size() > kMaxBuffers) {
        err = "xgl: too many buffers (max 4)"; return false;
    }
    // 同名=替换语义: 先移除旧管线(Lua热重载惯例)
    if (find(name)) removePipeline(name);
    Pipeline p;
    p.name = name;
#ifdef FCC_USE_DX11
    // ---- DX: D3DCompile(dx11CompileShader带FNV-1a磁盘缓存)+Create*Shader ----
    if (!g_dx11.device) {
        err = "xgl: D3D device not ready";
        return false;
    }
    if (!vsSrc.empty()) {
        ID3DBlob* vsB = nullptr;
        ID3DBlob* psB = nullptr;
        bool ok = dx11CompileShader(vsSrc.c_str(), "VSMain", "vs_5_0", &vsB) &&
                  dx11CompileShader(fsSrc.c_str(), "PSMain", "ps_5_0", &psB);
        if (!ok) {
            const char* le = dx11LastShaderError();
            err = std::string("xgl vs/fs build failed: ") + (le && *le ? le : "?");
            if (vsB) vsB->Release();
            if (psB) psB->Release();
            return false;
        }
        ok = SUCCEEDED(g_dx11.device->CreateVertexShader(
                vsB->GetBufferPointer(), vsB->GetBufferSize(), nullptr,
                &p.vsDX)) &&
             SUCCEEDED(g_dx11.device->CreatePixelShader(
                psB->GetBufferPointer(), psB->GetBufferSize(), nullptr,
                &p.psDX));
        if (ok) {
            reflectStage(vsB, p.cbsVS);
            reflectStage(psB, p.cbsPS);
        }
        vsB->Release();
        psB->Release();
        if (!ok) {
            releasePipelineDX(p);
            err = "xgl vs/fs device create failed";
            return false;
        }
    }
    if (!csSrc.empty()) {
        ID3DBlob* csB = nullptr;
        if (!dx11CompileShader(csSrc.c_str(), "CSMain", "cs_5_0", &csB)) {
            const char* le = dx11LastShaderError();
            err = std::string("xgl cs build failed: ") + (le && *le ? le : "?");
            releasePipelineDX(p);
            return false;
        }
        bool ok = SUCCEEDED(g_dx11.device->CreateComputeShader(
            csB->GetBufferPointer(), csB->GetBufferSize(), nullptr, &p.csDX));
        if (ok)
            reflectStage(csB, p.cbsCS);
        csB->Release();
        if (!ok) {
            releasePipelineDX(p);
            err = "xgl cs device create failed";
            return false;
        }
    }
    // StructuredBuffer<float> stride4: SRV(t0..3, VS/FS读)+UAV(u0..3, CS写)双视图
    for (size_t i = 0; i < buffers.size(); i++) {
        int itemSz = buffers[i][0];    // floats/条目
        int cap = buffers[i][1];       // 条目容量
        if (itemSz < 1 || itemSz > 4096) {
            err = "xgl: itemSize out of range [1,4096]";
            releasePipelineDX(p);
            return false;
        }
        if (cap < 1 || cap > 4 * 1024 * 1024) {
            err = "xgl: capacity out of range";
            releasePipelineDX(p);
            return false;
        }
        UINT floats = (UINT)cap * (UINT)itemSz;
        D3D11_BUFFER_DESC bd = {};
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.ByteWidth = floats * 4;
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 4;
        if (FAILED(g_dx11.device->CreateBuffer(&bd, nullptr, &p.bufDX[i]))) {
            err = "xgl: buffer create failed";
            releasePipelineDX(p);
            return false;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_UNKNOWN;          // structured=UNKNOWN
        sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = floats;
        g_dx11.device->CreateShaderResourceView(p.bufDX[i], &sd, &p.srvDX[i]);
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = DXGI_FORMAT_UNKNOWN;
        ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        ud.Buffer.FirstElement = 0;
        ud.Buffer.NumElements = floats;
        ud.Buffer.Flags = 0;
        g_dx11.device->CreateUnorderedAccessView(p.bufDX[i], &ud, &p.uavDX[i]);
        if (!p.srvDX[i] || !p.uavDX[i]) {
            err = "xgl: buffer view create failed";
            releasePipelineDX(p);
            return false;
        }
        p.itemSize[i] = itemSz;
        p.capacity[i] = cap;
        p.count[i] = 0;
    }
    // 网格模式守卫: meshVerts>0 必须声明SSBO[1]顶点缓冲
    if (meshVerts > 0) {
        if (!p.bufDX[1]) {
            err = "xgl: meshVerts>0 requires buffers[1] as vertex buffer";
            releasePipelineDX(p);
            return false;
        }
        p.meshVerts = meshVerts;
    }
    pipes_.push_back(std::move(p));
    return true;
#else
    // 渲染管线
    if (!vsSrc.empty()) {
        p.programVSFS = glShaderCache::buildProgramVSFS(
            ("xgl_" + name).c_str(), vsSrc.c_str(), fsSrc.c_str(),
            ("xgl/" + name + ".vs").c_str(), ("xgl/" + name + ".fs").c_str());
        if (!p.programVSFS) {
            const char* le = glShaderCache::lastBuildError();
            err = std::string("xgl vs/fs build failed: ") + (le ? le : "?");
            return false;
        }
    }
    // 计算管线
    if (!csSrc.empty()) {
        p.programCS = glShaderCache::buildProgramCS(
            ("xgl_" + name + "_cs").c_str(), csSrc.c_str(),
            ("xgl/" + name + ".cs").c_str());
        if (!p.programCS) {
            const char* le = glShaderCache::lastBuildError();
            err = std::string("xgl cs build failed: ") + (le ? le : "?");
            if (p.programVSFS) {
                glShaderCache::forgetProgram(p.programVSFS);
                glDeleteProgram(p.programVSFS);
            }
            return false;
        }
    }
    // SSBO 预分配(binding 20..23)
    for (size_t i = 0; i < buffers.size(); i++) {
        int itemSz = buffers[i][0];    // floats/条目
        int cap = buffers[i][1];       // 条目容量
        if (itemSz < 1 || itemSz > 4096) {
            err = "xgl: itemSize out of range [1,4096]";
            removePipeline(name);
            return false;
        }
        if (cap < 1 || cap > 4 * 1024 * 1024) {
            err = "xgl: capacity out of range";
            removePipeline(name);
            return false;
        }
        glGenBuffers(1, &p.ssbo[i]);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, p.ssbo[i]);
        glBufferData(GL_SHADER_STORAGE_BUFFER,
                     (GLsizeiptr)cap * itemSz * (GLsizeiptr)sizeof(float),
                     nullptr, GL_DYNAMIC_DRAW);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        p.itemSize[i] = itemSz;
        p.capacity[i] = cap;
        p.count[i] = 0;
    }
    // 网格模式守卫: meshVerts>0 必须声明SSBO[1]顶点缓冲
    if (meshVerts > 0) {
        if (!p.ssbo[1]) {
            err = "xgl: meshVerts>0 requires buffers[1] as vertex buffer";
            removePipeline(name);
            return false;
        }
        p.meshVerts = meshVerts;
    }
    pipes_.push_back(std::move(p));
    return true;
#endif // !FCC_USE_DX11
}

bool LuaPipelineSet::removePipeline(const std::string& name) {
    for (size_t i = 0; i < pipes_.size(); i++) {
        if (pipes_[i].name != name) continue;
        Pipeline& p = pipes_[i];
#ifdef FCC_USE_DX11
        releasePipelineDX(p);
#else
        if (p.programVSFS) {
            glShaderCache::forgetProgram(p.programVSFS);
            glDeleteProgram(p.programVSFS);
        }
        if (p.programCS) {
            glShaderCache::forgetProgram(p.programCS);
            glDeleteProgram(p.programCS);
        }
        for (int b = 0; b < kMaxBuffers; b++)
            if (p.ssbo[b]) glDeleteBuffers(1, &p.ssbo[b]);
#endif
        pipes_.erase(pipes_.begin() + (long)i);
        return true;
    }
    return false;
}

bool LuaPipelineSet::uploadBuffer(const std::string& name, int idx,
                                  const std::vector<float>& data,
                                  std::string& err) {
    Pipeline* p = find(name);
    if (!p) { err = "xgl: pipeline not found: " + name; return false; }
#ifdef FCC_USE_DX11
    if (idx < 0 || idx >= kMaxBuffers || !p->bufDX[idx]) {
        err = "xgl: buffer index not registered";
        return false;
    }
    int itemSz = p->itemSize[idx];
    if (!data.empty() && (int)data.size() % itemSz != 0) {
        err = "xgl: data size must be multiple of itemSize";
        return false;
    }
    int n = itemSz > 0 ? (int)(data.size() / itemSz) : 0;
    if (n > p->capacity[idx]) {
        err = "xgl: exceeds buffer capacity";
        return false;
    }
    // GL glBufferSubData同语义: 覆盖前N字节, 尾部保留旧内容
    if (!data.empty() && g_dx11.context)
        g_dx11.context->UpdateSubresource(p->bufDX[idx], 0, nullptr,
                                          data.data(),
                                          (UINT)(data.size() * sizeof(float)),
                                          0);
    p->count[idx] = n;
    return true;
#else
    if (idx < 0 || idx >= kMaxBuffers || !p->ssbo[idx]) {
        err = "xgl: buffer index not registered";
        return false;
    }
    int itemSz = p->itemSize[idx];
    if (!data.empty() && (int)data.size() % itemSz != 0) {
        err = "xgl: data size must be multiple of itemSize";
        return false;
    }
    int n = itemSz > 0 ? (int)(data.size() / itemSz) : 0;
    if (n > p->capacity[idx]) {
        err = "xgl: exceeds buffer capacity";
        return false;
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, p->ssbo[idx]);
    if (!data.empty())
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                        (GLsizeiptr)data.size() * sizeof(float),
                        data.data());
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    p->count[idx] = n;
    return true;
#endif
}

bool LuaPipelineSet::setBufferCount(const std::string& name, int idx, int n) {
    Pipeline* p = find(name);
#ifdef FCC_USE_DX11
    if (!p || idx < 0 || idx >= kMaxBuffers || !p->bufDX[idx]) return false;
#else
    if (!p || idx < 0 || idx >= kMaxBuffers || !p->ssbo[idx]) return false;
#endif
    if (n < 0) n = 0;
    if (n > p->capacity[idx]) n = p->capacity[idx];
    p->count[idx] = n;
    return true;
}

bool LuaPipelineSet::setUniforms(
        const std::string& name,
        const std::map<std::string, std::array<float, 4>>& kv,
        const std::map<std::string, int>& isVec,
        std::string& err) {
    Pipeline* p = find(name);
    if (!p) { err = "xgl: pipeline not found: " + name; return false; }
    for (auto& e : kv) {
        if (!p->uVal.count(e.first)) p->uOrder.push_back(e.first);
        p->uVal[e.first] = e.second;
        auto it = isVec.find(e.first);
        p->uIsVec[e.first] = (it != isVec.end()) ? it->second : 0;
    }
    return true;
}

#ifndef FCC_USE_DX11
void LuaPipelineSet::bindBuffers(const Pipeline& p) {
    for (int i = 0; i < kMaxBuffers; i++)
        if (p.ssbo[i])
            s_bindBufferBase(GL_SHADER_STORAGE_BUFFER, kBindingBase + i,
                             p.ssbo[i]);
}

void LuaPipelineSet::setAutoUniforms(uint32_t prog, const Pipeline& p,
                                      double t, int rtW, int rtH) {
    GLint loc;
    loc = s_getUniformLocation(prog, "uTime");
    if (loc >= 0) s_uniform1f(loc, (float)t);
    if (rtW > 0) {
        loc = s_getUniformLocation(prog, "uScreenSize");
        if (loc >= 0) s_uniform2f(loc, (float)rtW, (float)rtH);
    }
    loc = s_getUniformLocation(prog, "uInstanceCount");
    if (loc >= 0) s_uniform1i(loc, p.count[0]);
    loc = s_getUniformLocation(prog, "uBufferCount");
    if (loc >= 0)
        s_uniform4i(loc, p.count[0], p.count[1], p.count[2], p.count[3]);
}

void LuaPipelineSet::setUserUniforms(uint32_t prog, const Pipeline& p) {
    for (auto& key : p.uOrder) {
        auto it = p.uVal.find(key);
        if (it == p.uVal.end()) continue;
        GLint loc = s_getUniformLocation(prog, key.c_str());
        if (loc < 0) continue;
        auto itv = p.uIsVec.find(key);
        if (itv != p.uIsVec.end() && itv->second) {
            const std::array<float, 4>& v = it->second;
            s_uniform4f(loc, v[0], v[1], v[2], v[3]);
        } else {
            s_uniform1f(loc, it->second[0]);
        }
    }
}
#endif // !FCC_USE_DX11

void LuaPipelineSet::dispatchCS(double timeSec) {
    lastGpuTimeUs_.store((int64_t)(timeSec * 1e6), std::memory_order_relaxed);
#ifdef FCC_USE_DX11
    // DX: 主线程即时context; 缓冲绑定=UAV u0..3(写)+SRV t0..3(按声明, 禁
    // 同资源双挂); dispatch后清UAV槽(规范§5防SRV/UAV冲突)
    if (!g_dx11.context) return;
    auto* ctx = g_dx11.context;
    ID3D11ShaderResourceView* nullSrv[kMaxBuffers] = {};
    ID3D11UnorderedAccessView* nullUav[kMaxBuffers] = {};
    static const UINT kKeepCount[kMaxBuffers] = {(UINT)-1, (UINT)-1,
                                                 (UINT)-1, (UINT)-1};
    for (auto& p : pipes_) {
        if (!p.csDX || p.count[0] <= 0) continue;
        patchAutoUniforms(p.cbsCS, p, timeSec, 0, 0);
        patchUserUniforms(p.cbsCS, p);
        uploadAndBindStage(p.cbsCS, 0);
        ctx->CSSetShader(p.csDX, nullptr, 0);
        ID3D11ShaderResourceView* srvs[kMaxBuffers] = {};
        ID3D11UnorderedAccessView* uavs[kMaxBuffers] = {};
        for (int i = 0; i < kMaxBuffers; i++) {
            if (p.cbsCS.srvMask & (1u << i)) srvs[i] = p.srvDX[i];
            if (p.cbsCS.uavMask & (1u << i)) uavs[i] = p.uavDX[i];
        }
        ctx->CSSetShaderResources(0, kMaxBuffers, srvs);
        ctx->CSSetUnorderedAccessViews(0, kMaxBuffers, uavs, kKeepCount);
        int groups = (p.count[0] + 63) / 64;
        ctx->Dispatch(groups, 1, 1);
        ctx->CSSetUnorderedAccessViews(0, kMaxBuffers, nullUav, nullptr);
        ctx->CSSetShaderResources(0, kMaxBuffers, nullSrv);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }
#else
    lazyLoadGL();
    for (auto& p : pipes_) {
        if (!p.programCS || p.count[0] <= 0) continue;
        glUseProgram(p.programCS);
        bindBuffers(p);
        setAutoUniforms(p.programCS, p, timeSec, 0, 0);
        setUserUniforms(p.programCS, p);
        int groups = (p.count[0] + 63) / 64;
        s_dispatchCompute(groups, 1, 1);
        s_memoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        glUseProgram(0);
    }
#endif
}

void LuaPipelineSet::renderVSFS(uint32_t dummyVAO, int rtW, int rtH,
                                double timeSec) {
    lastGpuTimeUs_.store((int64_t)(timeSec * 1e6), std::memory_order_relaxed);
#ifdef FCC_USE_DX11
    // dummyVAO=DX构建激活门控: 0=禁用早退(E的render调用点联调前传0;
    // 父令"先做安全空实现", 激活=调用点改传1)
    if (!dummyVAO) return;
    if (!g_dx11.device || !g_dx11.context) return;
    bool any = false;
    for (auto& p : pipes_)
        if (p.vsDX && p.count[0] > 0) { any = true; break; }
    if (!any) return;
    auto* ctx = g_dx11.context;

    // 自管状态对象(GL同语义: 预乘over + LEQUAL不写 + 无剔除; 一次性懒建)
    static ID3D11BlendState* s_bsOver = nullptr;
    static ID3D11DepthStencilState* s_dsLeq = nullptr;
    static ID3D11RasterizerState* s_rsNone = nullptr;
    if (!s_bsOver || !s_dsLeq || !s_rsNone) {
        D3D11_BLEND_DESC bld = {};
        bld.RenderTarget[0].BlendEnable = TRUE;
        bld.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;             // 预乘
        bld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        g_dx11.device->CreateBlendState(&bld, &s_bsOver);
        D3D11_DEPTH_STENCIL_DESC dsd = {};
        dsd.DepthEnable = TRUE;
        dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;   // 不写深
        dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;        // LEQUAL
        g_dx11.device->CreateDepthStencilState(&dsd, &s_dsLeq);
        D3D11_RASTERIZER_DESC rd = {};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = TRUE;
        g_dx11.device->CreateRasterizerState(&rd, &s_rsNone);
        if (!s_bsOver || !s_dsLeq || !s_rsNone) return;
    }

    // 保存调用方(E的render)OM/深度/栅格/拓扑状态, 尾部还原
    ID3D11BlendState* prevBs = nullptr;
    FLOAT prevBf[4] = {1.f, 1.f, 1.f, 1.f};   // OM blend factor(FLOAT[4])
    UINT prevMsk = 0xFFFFFFFF;                // sample mask
    ctx->OMGetBlendState(&prevBs, prevBf, &prevMsk);
    ID3D11DepthStencilState* prevDs = nullptr;
    UINT prevDsRef = 0;
    ctx->OMGetDepthStencilState(&prevDs, &prevDsRef);
    ID3D11RasterizerState* prevRs = nullptr;
    ctx->RSGetState(&prevRs);
    D3D11_PRIMITIVE_TOPOLOGY prevTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ctx->IAGetPrimitiveTopology(&prevTopo);

    // 无输入装配(VS=SV_VertexID/SV_InstanceID直读, E的render同款)
    ctx->IASetInputLayout(nullptr);
    ID3D11Buffer* nullVb = nullptr;
    UINT zero = 0;
    ctx->IASetVertexBuffers(0, 1, &nullVb, &zero, &zero);
    ctx->OMSetBlendState(s_bsOver, nullptr, 0xFFFFFFFF);
    ctx->OMSetDepthStencilState(s_dsLeq, 0);
    ctx->RSSetState(s_rsNone);

    ID3D11ShaderResourceView* nullSrv[kMaxBuffers] = {};
    for (auto& p : pipes_) {
        if (!p.vsDX || p.count[0] <= 0) continue;
        // cbuffer: 自动+用户uniform打补丁(VS/PS各自反射表)后上传绑定
        patchAutoUniforms(p.cbsVS, p, timeSec, rtW, rtH);
        patchUserUniforms(p.cbsVS, p);
        patchAutoUniforms(p.cbsPS, p, timeSec, rtW, rtH);
        patchUserUniforms(p.cbsPS, p);
        uploadAndBindStage(p.cbsVS, 1);
        uploadAndBindStage(p.cbsPS, 2);
        // SRV t0..t3: VS/PS双stage按各自声明槽位绑(未声明=保持null)
        ID3D11ShaderResourceView* vSrv[kMaxBuffers] = {};
        ID3D11ShaderResourceView* pSrv[kMaxBuffers] = {};
        for (int i = 0; i < kMaxBuffers; i++) {
            if (p.cbsVS.srvMask & (1u << i)) vSrv[i] = p.srvDX[i];
            if (p.cbsPS.srvMask & (1u << i)) pSrv[i] = p.srvDX[i];
        }
        ctx->VSSetShader(p.vsDX, nullptr, 0);
        ctx->PSSetShader(p.psDX, nullptr, 0);
        ctx->VSSetShaderResources(0, kMaxBuffers, vSrv);
        ctx->PSSetShaderResources(0, kMaxBuffers, pSrv);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        // 网格模式: SSBO[1]顶点×实例; 否则全屏三角(SV_VertexID展开)
        ctx->DrawInstanced(p.meshVerts > 0 ? (UINT)p.meshVerts : 3u,
                           (UINT)p.count[0], 0, 0);
    }

    // 解绑+还原(防SRV残留与调用方状态污染)
    ctx->VSSetShaderResources(0, kMaxBuffers, nullSrv);
    ctx->PSSetShaderResources(0, kMaxBuffers, nullSrv);
    ctx->VSSetShader(nullptr, nullptr, 0);
    ctx->PSSetShader(nullptr, nullptr, 0);
    ctx->OMSetBlendState(prevBs, prevBf, prevMsk);
    if (prevBs) prevBs->Release();
    ctx->OMSetDepthStencilState(prevDs, prevDsRef);
    if (prevDs) prevDs->Release();
    ctx->RSSetState(prevRs);
    if (prevRs) prevRs->Release();
    if (prevTopo != D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED)
        ctx->IASetPrimitiveTopology(prevTopo);
#else
    lazyLoadGL();
    bool any = false;
    for (auto& p : pipes_)
        if (p.programVSFS && p.count[0] > 0) { any = true; break; }
    if (!any || !dummyVAO) return;
    // 状态: 预乘alpha混合 + 深度测试LEQUAL不写(与粒子billboard同款;
    // FBO深度由renderToPixels帧首清过, mesh pass深度自然遮挡)
    glEnable(GL_BLEND);
    s_blendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    s_depthFunc(GL_LEQUAL);
    s_depthMask(GL_FALSE);
    glDisable(GL_CULL_FACE);
    s_bindVertexArray(dummyVAO);
    for (auto& p : pipes_) {
        if (!p.programVSFS || p.count[0] <= 0) continue;
        glUseProgram(p.programVSFS);
        bindBuffers(p);
        setAutoUniforms(p.programVSFS, p, timeSec, rtW, rtH);
        setUserUniforms(p.programVSFS, p);
        // 网格模式: SSBO[1]顶点×实例; 否则全屏三角(gl_VertexID展开)
        s_drawArraysInstanced(GL_TRIANGLES, 0,
                              p.meshVerts > 0 ? p.meshVerts : 3,
                              p.count[0]);
    }
    s_bindVertexArray(0);
    s_depthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glUseProgram(0);
#endif
}

void LuaPipelineSet::shutdown() {
    while (!pipes_.empty())
        removePipeline(pipes_.front().name);
}

// ---- 跨线程上传队列: worker produce(覆盖合并) / owner帧首 consume ----
bool LuaPipelineSet::queueUpload(const std::string& name, int idx,
                                 std::vector<float>&& data) {
    std::lock_guard<std::mutex> lk(upMtx_);
    for (auto& u : pending_)              // 同name+idx只留最新(全量替换语义)
        if (u.name == name && u.idx == idx) {
            u.data = std::move(data);
            return true;
        }
    if (pending_.size() >= 64) return false;
    PendingUpload u;
    u.name = name;
    u.idx = idx;
    u.data = std::move(data);
    pending_.push_back(std::move(u));
    return true;
}

void LuaPipelineSet::drainUploads() {
    std::vector<PendingUpload> take;
    {
        std::lock_guard<std::mutex> lk(upMtx_);
        if (pending_.empty()) return;
        take.swap(pending_);
    }
    std::string firstErr;
    for (auto& u : take) {
        std::string err;
        if (!uploadBuffer(u.name, u.idx, u.data, err) && firstErr.empty())
            firstErr = err;
    }
    std::lock_guard<std::mutex> lk(upMtx_);
    lastUploadErr_ = firstErr;
}

std::vector<std::string> LuaPipelineSet::names() const {
    std::vector<std::string> out;
    out.reserve(pipes_.size());
    for (auto& p : pipes_) out.push_back(p.name);
    return out;
}

} // namespace particles
