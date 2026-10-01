// ============================================================================
// lua_pipeline.cpp — Lua自注册渲染/计算管线实现 (xgl域)
// 所有GL调用在粒子owner线程(particleRunOnOwner路由)。
// GL接入: 基础函数经imgui loader符号直调(与particle_system_opengl同模式);
// 扩展函数(dispatch/bindbase/instanced/uniform*)首次调用懒加载。
// ============================================================================
#include "lua_pipeline.h"
#include "../gl_shader_cache.h"
#include <cstring>
#include <cstdio>
#include <algorithm>

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

namespace particles {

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
}

bool LuaPipelineSet::removePipeline(const std::string& name) {
    for (size_t i = 0; i < pipes_.size(); i++) {
        if (pipes_[i].name != name) continue;
        Pipeline& p = pipes_[i];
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
}

bool LuaPipelineSet::setBufferCount(const std::string& name, int idx, int n) {
    Pipeline* p = find(name);
    if (!p || idx < 0 || idx >= kMaxBuffers || !p->ssbo[idx]) return false;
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

void LuaPipelineSet::dispatchCS(double timeSec) {
    lazyLoadGL();
    lastGpuTimeUs_.store((int64_t)(timeSec * 1e6), std::memory_order_relaxed);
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
}

void LuaPipelineSet::renderVSFS(uint32_t dummyVAO, int rtW, int rtH,
                                double timeSec) {
    lazyLoadGL();
    lastGpuTimeUs_.store((int64_t)(timeSec * 1e6), std::memory_order_relaxed);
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
