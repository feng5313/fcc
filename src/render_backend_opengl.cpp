// ============================================================================
// icc OpenGL 3.3 渲染后端
// - 1024×1024 细分网格四边形（索引三角形）
// - 基于 FBO 的离屏渲染
// - 着色器：图像纹理 + 高斯圆角阴影
// - 支持变形的顶点管线
// ============================================================================

#include "render_backend.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

#include <cstdio>
#include <cstring>
#include <vector>
#include <unordered_map>

// imgui 加载器中未包含的 GL 常量
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER           0x8D40
#define GL_COLOR_ATTACHMENT0     0x8CE0
#define GL_FRAMEBUFFER_COMPLETE  0x8CD5
#endif
#ifndef GL_STATIC_DRAW
#define GL_STATIC_DRAW           0x88E4
#endif
#ifndef GL_DYNAMIC_DRAW
#define GL_DYNAMIC_DRAW          0x88E8
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE         0x812F
#endif

// FBO 函数类型定义
typedef void (*PFNGLGENFRAMEBUFFERS)(GLsizei, GLuint*);
typedef void (*PFNGLDELETEFRAMEBUFFERS)(GLsizei, const GLuint*);
typedef void (*PFNGLBINDFRAMEBUFFER)(GLenum, GLuint);
typedef void (*PFNGLFRAMEBUFFERTEXTURE2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFNGLCHECKFRAMEBUFFERSTATUS)(GLenum);
typedef void (*PFNGLGENVERTEXARRAYS)(GLsizei, GLuint*);
typedef void (*PFNGLDELETEVERTEXARRAYS)(GLsizei, const GLuint*);
typedef void (*PFNGLBINDVERTEXARRAY)(GLuint);

namespace render {

// 全局后端实例定义
Backend* g_backend = nullptr;

// ============================================================================
// 着色器源码
// ============================================================================

// 顶点着色器：网格渲染 + 阴影 + GPU柔体变形
// 曲线数据通过uniform数组传递，GPU计算椭圆区域内的半球凸起+果冻振荡
//
// 核心原理：
//   1. 正交投影下Z无视觉效果 → 通过XY方向的"透视凸起"模拟半球
//   2. 椭圆距离 r = sqrt((du/rx)² + (dv/ry)²)，正确处理图片长宽比
//   3. 边缘(r=1)零位移 → 变形区域精确匹配曲线边界
//   4. 中心(r=0)最大凸起 → 半球形状
static const char* kVS = R"(#version 430 core
#define MAX_CURVES 8
uniform mat4 uMVP;
uniform float uTime;              // 时间（秒）
uniform int uNumCurves;           // 活跃曲线数量
uniform vec4 uCurves[MAX_CURVES]; // xy=中心(uv), z=radiusX(uv), w=radiusY(uv)
uniform vec2 uDragVel;            // 拖拽速度
uniform float uDomeRatio;         // 半球高度比 (domeH = max(rx,ry) * ratio)
uniform float uBulge;             // 透视凸起强度
uniform float uDampRate;          // 振荡阻尼率
uniform float uOmega;             // 振荡角频率
uniform float uGravity;           // 重力下垂
uniform float uWobble;            // XY晃动幅度

layout(location=0) in vec3 aPos;
layout(location=1) in vec2 aUV;
out vec2 vUV;

void main(){
    vec3 p = aPos;

    // 查找影响最强的曲线（椭圆距离最小的）
    float bestR2 = 1e9;
    int bestIdx = -1;

    for (int i = 0; i < MAX_CURVES; i++) {
        if (i >= uNumCurves) break;
        vec4 c = uCurves[i];
        float du = aUV.x - c.x;
        float dv = aUV.y - c.y;
        float rx2 = max(c.z * c.z, 1e-8);
        float ry2 = max(c.w * c.w, 1e-8);
        float r2 = (du*du)/rx2 + (dv*dv)/ry2;
        if (r2 < 1.0 && r2 < bestR2) {
            bestR2 = r2;
            bestIdx = i;
        }
    }

    if (bestIdx >= 0) {
        vec4 c = uCurves[bestIdx];
        float du = aUV.x - c.x;
        float dv = aUV.y - c.y;
        float rx2 = max(c.z * c.z, 1e-8);
        float ry2 = max(c.w * c.w, 1e-8);
        float r = clamp(sqrt((du*du)/rx2 + (dv*dv)/ry2), 0.0, 1.0);

        // 边缘权重: 中心=1(完全自由), 边缘=0(固定不动)
        float w = 1.0 - r;
        float w2 = w * w;

        // 半球高度 (true hemisphere: z = H * sqrt(1-r²))
        float maxR = max(c.z, c.w);
        float domeH = maxR * uDomeRatio;
        float z = domeH * sqrt(max(1.0 - r*r, 0.0));

        // 阻尼振荡（果冻从压平状态弹起）
        float t = uTime;
        float envelope = exp(-uDampRate * t);
        z *= 1.0 - envelope * cos(uOmega * t);
        z = max(z, 0.0);

        // 重力下垂（中心下垂更多）
        z -= uGravity * w2 * envelope * 0.3;
        z = max(z, 0.0);

        // === 透视凸起：顶点向外推 ===
        // 模拟从上方看半球时中心的放大效果
        // 边缘(r=1): z=0, persp=1, 零位移
        // 中心(r=0): z最大, persp最大, 顶点向外推最多
        vec2 centerNDC = vec2(c.x * 2.0 - 1.0, c.y * 2.0 - 1.0);
        vec2 fromCenter = p.xy - centerNDC;
        float persp = 1.0 + z * uBulge;
        p.xy = centerNDC + fromCenter * persp;

        // === 果冻XY晃动（阻尼振荡）===
        p.x += sin(t * uOmega * 0.7 + aUV.y * 6.2832) * uWobble * w2 * envelope;
        p.y += cos(t * uOmega * 0.5 + aUV.x * 6.2832) * uWobble * w2 * envelope;
        // 重力让中心下垂
        p.y -= uGravity * 0.08 * w * envelope;

        // === 拖拽惯性 ===
        p.x -= uDragVel.x * w * 0.05;
        p.y -= uDragVel.y * w * 0.05;
    }

    gl_Position = uMVP * vec4(p.xy, 0.0, 1.0);
    vUV = aUV;
}
)";
static const char* kFS = R"(#version 430 core
uniform sampler2D uTex;
uniform float uAlpha;
uniform vec2 uShadowPad;
uniform float uShadowOpacity;
in vec2 vUV;
out vec4 oColor;

void main(){
    vec2 imgMin = uShadowPad;
    vec2 imgMax = vec2(1.0) - uShadowPad;

    bool inside = (vUV.x >= imgMin.x && vUV.x <= imgMax.x &&
                   vUV.y >= imgMin.y && vUV.y <= imgMax.y);

    if(inside){
        vec2 texUV = (vUV - imgMin) / max(imgMax - imgMin, vec2(0.0001));
        vec4 c = texture(uTex, texUV);
        float a = c.a * uAlpha;
        oColor = vec4(c.rgb * a, a);
    } else {
        float dx=0.0, dy=0.0;
        if(vUV.x < imgMin.x) dx = (imgMin.x - vUV.x) / max(uShadowPad.x, 0.0001);
        else if(vUV.x > imgMax.x) dx = (vUV.x - imgMax.x) / max(uShadowPad.x, 0.0001);
        if(vUV.y < imgMin.y) dy = (imgMin.y - vUV.y) / max(uShadowPad.y, 0.0001);
        else if(vUV.y > imgMax.y) dy = (vUV.y - imgMax.y) / max(uShadowPad.y, 0.0001);
        float dist = sqrt(dx*dx + dy*dy);
        float shadow = uShadowOpacity * exp(-4.0*dist*dist);
        shadow *= 1.0 - smoothstep(0.85, 1.0, dist);
        oColor = vec4(0.0, 0.0, 0.0, shadow * uAlpha);
    }
}
)";

// ============================================================================
// OpenGLBackend
// ============================================================================
class OpenGLBackend : public Backend {
public:
    bool init(void* nativeWindow, const BackendConfig& cfg) override {
        m_window = static_cast<GLFWwindow*>(nativeWindow);
        m_cfg = cfg;
        // 不调用 glfwMakeContextCurrent — 宿主已经做了

        // 加载函数指针
        m_glGenVertexArrays      = (PFNGLGENVERTEXARRAYS)glfwGetProcAddress("glGenVertexArrays");
        m_glDeleteVertexArrays   = (PFNGLDELETEVERTEXARRAYS)glfwGetProcAddress("glDeleteVertexArrays");
        m_glBindVertexArray      = (PFNGLBINDVERTEXARRAY)glfwGetProcAddress("glBindVertexArray");

        if (!compileShaders()) return false;
        // 不需要 FBO — 直接渲染到当前绑定的帧缓冲（主应用的 FBO）
        m_mesh = buildMesh(cfg.meshDivisions);
        if (cfg.debug)
            fprintf(stderr, "[后端] init: %dx%d 网格划分=%d\n", cfg.screenW, cfg.screenH, cfg.meshDivisions);
        return true;
    }

    void shutdown() override {
        for (auto& [id, tex] : m_textures) {
            if (tex.glId) glDeleteTextures(1, &tex.glId);
        }
        m_textures.clear();
        if (m_mesh != INVALID_MESH) destroyMesh(m_mesh);
        if (m_program) { glDeleteProgram(m_program); m_program = 0; }
    }

    void resize(int w, int h) override {
        // 无操作：我们渲染到宿主的 FBO
    }

    void beginFrame() override {
        // 无操作：宿主绑定自己的 FBO
    }

    void endFrame() override {
        // 无操作：宿主管理 FBO 绑定
    }

    void clear(float r, float g, float b, float a) override {
        glClearColor(r, g, b, a);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    TexHandle createTexture(const uint8_t* rgba, int w, int h) override {
        if (!rgba || w <= 0 || h <= 0) return INVALID_TEX;
        GLuint glId;
        glGenTextures(1, &glId);
        glBindTexture(GL_TEXTURE_2D, glId);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glBindTexture(GL_TEXTURE_2D, 0);
        TexInfo info{glId, w, h};
        m_textures[glId] = info;
        return (TexHandle)glId;
    }

    void destroyTexture(TexHandle id) override {
        if (id == INVALID_TEX) return;
        auto it = m_textures.find(id);
        if (it != m_textures.end()) {
            glDeleteTextures(1, &it->second.glId);
            m_textures.erase(it);
        }
    }

    void getTextureSize(TexHandle id, int& w, int& h) override {
        auto it = m_textures.find(id);
        if (it != m_textures.end()) { w = it->second.w; h = it->second.h; }
        else { w = h = 0; }
    }

    MeshHandle createMesh() override { return buildMesh(m_cfg.meshDivisions); }

    MeshHandle createDynamicMesh(const float* vertices, int vertexCount,
                                 const unsigned int* indices, int indexCount) override {
        GLuint vao, vbo, ibo;
        m_glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glGenBuffers(1, &ibo);
        m_glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, vertexCount * 4 * sizeof(float),
                     vertices, GL_DYNAMIC_DRAW);
        // 布局：location=0: pos(2f), location=1: uv(2f), stride=4*sizeof(float)
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)(2 * sizeof(float)));
        glEnableVertexAttribArray(1);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexCount * sizeof(unsigned int),
                     indices, GL_STATIC_DRAW);
        m_glBindVertexArray(0);

        MeshHandle h = m_nextMeshId++;
        m_meshes[h] = {vao, vbo, ibo, indexCount, vertexCount, true};
        return h;
    }

    void updateDynamicMesh(MeshHandle mesh, const float* vertices, int vertexCount) override {
        auto it = m_meshes.find(mesh);
        if (it == m_meshes.end()) return;
        auto& m = it->second;
        glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
        if (vertexCount == m.vertexCount) {
            glBufferSubData(GL_ARRAY_BUFFER, 0, vertexCount * 5 * sizeof(float), vertices);
        } else {
            glBufferData(GL_ARRAY_BUFFER, vertexCount * 5 * sizeof(float),
                         vertices, GL_DYNAMIC_DRAW);
            m.vertexCount = vertexCount;
        }
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    void updateMeshVertices(MeshHandle mesh, const float* vertices, int vertexCount) override {
        auto it = m_meshes.find(mesh);
        if (it == m_meshes.end()) return;
        auto& m = it->second;
        glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
        glBufferSubData(GL_ARRAY_BUFFER, 0, vertexCount * 5 * sizeof(float), vertices);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    int getMeshVertexCount(MeshHandle mesh) override {
        auto it = m_meshes.find(mesh);
        return it != m_meshes.end() ? it->second.vertexCount : 0;
    }

    int getMeshDivisions(MeshHandle mesh) override {
        auto it = m_meshDiv.find(mesh);
        return it != m_meshDiv.end() ? it->second : 0;
    }

    // 柔体曲线数据缓存（由setSoftBodyCurves设置，renderMesh中使用）
    float m_sbCurveData[8 * 4] = {};  // MAX_CURVES=8, each=vec4(cx,cy,radiusX,radiusY)
    int m_sbNumCurves = 0;
    float m_sbTime = 0;
    float m_sbVelX = 0, m_sbVelY = 0;  // 拖拽速度
    // 柔体物理参数
    float m_sbDomeRatio = 0.4f, m_sbBulge = 0.6f, m_sbDampRate = 2.0f;
    float m_sbOmega = 8.0f, m_sbGravity = 0.3f, m_sbWobble = 0.03f;

    void setSoftBodyCurves(const float* curveData, int numCurves, float time, float velX, float velY) override {
        m_sbNumCurves = std::min(numCurves, 8);
        m_sbTime = time;
        m_sbVelX = velX;
        m_sbVelY = velY;
        for (int i = 0; i < m_sbNumCurves * 4; i++)
            m_sbCurveData[i] = curveData[i];
    }

    void setSoftBodyParams(float domeRatio, float bulge, float dampRate,
                           float omega, float gravity, float wobble) override {
        m_sbDomeRatio = domeRatio;
        m_sbBulge = bulge;
        m_sbDampRate = dampRate;
        m_sbOmega = omega;
        m_sbGravity = gravity;
        m_sbWobble = wobble;
    }

    void renderDynamicMesh(MeshHandle mesh, TexHandle tex,
                           const Mat4& mvp, float alpha) override {
        // 委托给主渲染管线（统一着色器）
        renderMesh(mesh, tex, mvp, alpha, 0.0f, 0.0f, 0.0f);
    }

    void destroyMesh(MeshHandle id) override {
        if (id == INVALID_MESH) return;
        auto it = m_meshes.find(id);
        if (it != m_meshes.end()) {
            if (it->second.vao) m_glDeleteVertexArrays(1, &it->second.vao);
            if (it->second.vbo) glDeleteBuffers(1, &it->second.vbo);
            if (it->second.ibo) glDeleteBuffers(1, &it->second.ibo);
            m_meshes.erase(it);
        }
    }

    void renderMesh(MeshHandle mesh, TexHandle tex,
                    const Mat4& mvp, float alpha,
                    float shadowPadX, float shadowPadY, float shadowOpacity) override {

        auto mit = m_meshes.find(mesh);
        if (mit == m_meshes.end()) return;
        if (mesh == INVALID_MESH || tex == INVALID_TEX) return;

        GLuint glTexId = (GLuint)tex;
        auto tit = m_textures.find(tex);
        if (tit != m_textures.end()) glTexId = tit->second.glId;

        glEnable(GL_BLEND);
        typedef void (*BlendFuncProc)(GLenum, GLenum);
        auto blendFn = (BlendFuncProc)glfwGetProcAddress("glBlendFunc");
        if (blendFn) blendFn(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        glUseProgram(m_program);
        loadUniformMatrix4fv(m_uMVP, 1, mvp);
        loadUniform1fv(m_uAlpha, 1, &alpha);
        glUniform1i(m_uTex, 0);

        // 柔体曲线 + 物理参数uniform
        static auto pfnUniform1f = (void(*)(int, float))glfwGetProcAddress("glUniform1f");
        static auto pfnUniform4fv = (void(*)(int, int, const float*))glfwGetProcAddress("glUniform4fv");
        static auto pfnUniform2f = (void(*)(int, float, float))glfwGetProcAddress("glUniform2f");

        if (pfnUniform1f) {
            if (m_uTime >= 0) pfnUniform1f(m_uTime, m_sbTime);
            if (m_uDomeRatio >= 0) pfnUniform1f(m_uDomeRatio, m_sbDomeRatio);
            if (m_uBulge >= 0) pfnUniform1f(m_uBulge, m_sbBulge);
            if (m_uDampRate >= 0) pfnUniform1f(m_uDampRate, m_sbDampRate);
            if (m_uOmega >= 0) pfnUniform1f(m_uOmega, m_sbOmega);
            if (m_uGravity >= 0) pfnUniform1f(m_uGravity, m_sbGravity);
            if (m_uWobble >= 0) pfnUniform1f(m_uWobble, m_sbWobble);
        }
        if (m_uNumCurves >= 0) glUniform1i(m_uNumCurves, m_sbNumCurves);
        if (pfnUniform4fv && m_uCurves >= 0 && m_sbNumCurves > 0)
            pfnUniform4fv(m_uCurves, m_sbNumCurves, m_sbCurveData);
        if (pfnUniform2f && m_uDragVel >= 0)
            pfnUniform2f(m_uDragVel, m_sbVelX, m_sbVelY);

        float pad[2] = {shadowPadX, shadowPadY};
        loadUniform2fv(m_uShadowPad, 1, pad);
        loadUniform1fv(m_uShadowOpacity, 1, &shadowOpacity);

        glBindTexture(GL_TEXTURE_2D, glTexId);
        m_glBindVertexArray(mit->second.vao);
        glDrawElements(GL_TRIANGLES, mit->second.indexCount, GL_UNSIGNED_INT, nullptr);
        m_glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glUseProgram(0);
    }

    void readPixels(uint8_t* buffer, int w, int h) override {
        if (!buffer) return;
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buffer);
    }

    void getFramebufferSize(int& w, int& h) override { w = m_cfg.screenW; h = m_cfg.screenH; }
    void imguiNewFrame() override {}
    void imguiRenderDrawData() override {}
private:
    struct TexInfo { GLuint glId = 0; int w = 0, h = 0; };
    struct MeshInfo { GLuint vao = 0, vbo = 0, ibo = 0; int indexCount = 0; int vertexCount = 0; bool isSoftBody = false; };

    GLFWwindow* m_window = nullptr;
    BackendConfig m_cfg;
    GLuint m_program = 0;
    GLint m_uMVP = -1, m_uTex = -1, m_uAlpha = -1;
    GLint m_uShadowPad = -1, m_uShadowOpacity = -1;
    GLint m_uTime = -1, m_uNumCurves = -1, m_uCurves = -1, m_uDragVel = -1;
    GLint m_uDomeRatio = -1, m_uBulge = -1, m_uDampRate = -1;
    GLint m_uOmega = -1, m_uGravity = -1, m_uWobble = -1;
    MeshHandle m_mesh = INVALID_MESH;
    std::unordered_map<TexHandle, TexInfo> m_textures;
    std::unordered_map<MeshHandle, MeshInfo> m_meshes;
    std::unordered_map<MeshHandle, std::vector<float>> m_meshInitVerts;  // 初始顶点数据
    std::unordered_map<MeshHandle, int> m_meshDiv;                       // 网格细分数
    MeshHandle m_nextMeshId = 1;

    // GL 函数指针（仅 VAO，不需要 FBO）
    PFNGLGENVERTEXARRAYS      m_glGenVertexArrays = nullptr;
    PFNGLDELETEVERTEXARRAYS   m_glDeleteVertexArrays = nullptr;
    PFNGLBINDVERTEXARRAY      m_glBindVertexArray = nullptr;

    // Uniform 辅助（使用 imgui 加载器的 glUniformLocation 等）
    typedef void (*UniformMatrix4fvProc)(GLint, GLsizei, GLboolean, const GLfloat*);
    typedef void (*Uniform1fvProc)(GLint, GLsizei, const GLfloat*);
    typedef void (*Uniform2fvProc)(GLint, GLsizei, const GLfloat*);

    void loadUniformMatrix4fv(GLint loc, GLsizei count, const GLfloat* val) {
        auto fn = (UniformMatrix4fvProc)glfwGetProcAddress("glUniformMatrix4fv");
        if (fn) fn(loc, count, GL_FALSE, val);
    }
    void loadUniform1fv(GLint loc, GLsizei count, const GLfloat* val) {
        auto fn = (Uniform1fvProc)glfwGetProcAddress("glUniform1fv");
        if (fn) fn(loc, count, val);
    }
    void loadUniform2fv(GLint loc, GLsizei count, const GLfloat* val) {
        auto fn = (Uniform2fvProc)glfwGetProcAddress("glUniform2fv");
        if (fn) fn(loc, count, val);
    }

    static GLuint compileShader(GLenum type, const char* src) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetShaderInfoLog(s, sizeof(log), nullptr, log);
            fprintf(stderr, "着色器错误: %s\n", log);
        }
        return s;
    }

    bool compileShaders() {
        GLuint vs = compileShader(GL_VERTEX_SHADER, kVS);
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFS);
        m_program = glCreateProgram();
        glAttachShader(m_program, vs);
        glAttachShader(m_program, fs);
        glLinkProgram(m_program);
        GLint ok;
        glGetProgramiv(m_program, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetProgramInfoLog(m_program, sizeof(log), nullptr, log);
            fprintf(stderr, "链接错误: %s\n", log);
            return false;
        }
        glDeleteShader(vs);
        glDeleteShader(fs);
        m_uMVP = glGetUniformLocation(m_program, "uMVP");
        m_uTex = glGetUniformLocation(m_program, "uTex");
        m_uAlpha = glGetUniformLocation(m_program, "uAlpha");
        m_uShadowPad = glGetUniformLocation(m_program, "uShadowPad");
        m_uShadowOpacity = glGetUniformLocation(m_program, "uShadowOpacity");
        m_uTime = glGetUniformLocation(m_program, "uTime");
        m_uNumCurves = glGetUniformLocation(m_program, "uNumCurves");
        m_uCurves = glGetUniformLocation(m_program, "uCurves");
        m_uDragVel = glGetUniformLocation(m_program, "uDragVel");
        m_uDomeRatio = glGetUniformLocation(m_program, "uDomeRatio");
        m_uBulge = glGetUniformLocation(m_program, "uBulge");
        m_uDampRate = glGetUniformLocation(m_program, "uDampRate");
        m_uOmega = glGetUniformLocation(m_program, "uOmega");
        m_uGravity = glGetUniformLocation(m_program, "uGravity");
        m_uWobble = glGetUniformLocation(m_program, "uWobble");

        return true;
    }


    MeshHandle buildMesh(int div) {
        int vc = div * div;
        int ic = (div - 1) * (div - 1) * 6;
        // 顶点格式 [x, y, z, u, v], stride=5*sizeof(float)
        std::vector<float> verts(vc * 5);
        for (int j = 0; j < div; ++j)
            for (int i = 0; i < div; ++i) {
                int o = (j * div + i) * 5;
                verts[o+0] = (float)i / (div-1) * 2.0f - 1.0f;  // x: [-1,1]
                verts[o+1] = (float)j / (div-1) * 2.0f - 1.0f;  // y: [-1,1]
                verts[o+2] = 0.0f;                               // z: 半球高度（柔体变形）
                verts[o+3] = (float)i / (div-1);                 // u: [0,1]
                verts[o+4] = (float)j / (div-1);                 // v: [0,1]
            }
        std::vector<GLuint> idx(ic);
        int n = 0;
        for (int j = 0; j < div-1; ++j)
            for (int i = 0; i < div-1; ++i) {
                GLuint tl = j*div+i, tr = tl+1, bl = (j+1)*div+i, br = bl+1;
                idx[n++]=tl; idx[n++]=bl; idx[n++]=tr;
                idx[n++]=tr; idx[n++]=bl; idx[n++]=br;
            }
        GLuint vao, vbo, ibo;
        m_glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glGenBuffers(1, &ibo);
        m_glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, verts.size()*sizeof(float), verts.data(), GL_DYNAMIC_DRAW);
        // location=0: pos(3f) stride=5
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5*sizeof(float), (void*)0);
        glEnableVertexAttribArray(0);
        // location=1: uv(2f) offset=3*4 stride=5
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5*sizeof(float), (void*)(3*sizeof(float)));
        glEnableVertexAttribArray(1);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, idx.size()*sizeof(GLuint), idx.data(), GL_STATIC_DRAW);
        m_glBindVertexArray(0);
        MeshHandle h = m_nextMeshId++;
        m_meshes[h] = {vao, vbo, ibo, ic, vc, false};
        // 缓存初始顶点数据（用于柔体重置）
        m_meshInitVerts[h] = verts;
        m_meshDiv[h] = div;
        return h;
    }
};

Backend* createBackend() { return new OpenGLBackend(); }
void destroyBackend(Backend* b) { delete b; }

} // namespace render
