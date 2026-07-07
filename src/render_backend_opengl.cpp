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
// 曲线数据通过uniform数组传递，GPU直接计算半球凸起+重力下垂
static const char* kVS = R"(#version 430 core
#define MAX_CURVES 8
uniform mat4 uMVP;
uniform float uTime;              // 时间（秒），用于动画
uniform int uNumCurves;           // 活跃曲线数量
uniform vec4 uCurves[MAX_CURVES]; // xy=中心(uv), z=半径, w=domeHeight
uniform vec2 uDragVel;            // 拖拽速度(xy)，触发果冻惯性晃动

layout(location=0) in vec3 aPos;   // x, y, z (z来自VBO=0, 柔体z由GPU计算)
layout(location=1) in vec2 aUV;
out vec2 vUV;
out float vZ;
out float vInsideCurve;
out vec3 vNormal;

void main(){
    vec3 p = aPos;
    float z = 0.0;
    float insideCurve = 0.0;
    vec2 curveCenter = vec2(0.5);
    float curveRadius = 0.2;
    float edgeWeight = 0.0;  // 0=边缘(固定), 1=中心(自由)

    // 遍历曲线，计算半球凸起
    for (int i = 0; i < MAX_CURVES; i++) {
        if (i >= uNumCurves) break;
        vec4 curve = uCurves[i];
        vec2 center = curve.xy;
        float radius = curve.z;
        float domeH = curve.w;

        float dist = distance(aUV, center);
        if (dist < radius) {
            float r = dist / radius;  // 0=中心, 1=边缘
            // 半球面 z = h * (1 - r²)
            float dome = domeH * (1.0 - r*r);
            z = max(z, dome);
            insideCurve = 1.0;
            curveCenter = center;
            curveRadius = radius;
            // edgeWeight: 边缘=0(固定不动), 中心=1(完全自由)
            edgeWeight = max(edgeWeight, 1.0 - r);
        }
    }

    // ===== 果冻物理变形 =====
    // 输出：位移XY（果冻晃动）、z（凸起高度→光照）、法线（光照方向）
    vec3 normal = vec3(0.0, 0.0, 1.0);  // 默认朝向观察者
    
    if (insideCurve > 0.5) {
        float w = edgeWeight * edgeWeight;  // 中心自由，边缘固定
        float t = uTime;
        float distToCenter = distance(aUV, curveCenter);

        // === Z方向：半球凸起 + 阻尼振荡 ===
        // 初始状态：z=0（被压平），振荡膨胀到rest_z（果冻弹起）
        float damp = 0.4;
        float omega = 4.0;
        float envelope = exp(-damp * t);
        // z(t) = restZ * (1 - envelope * cos(omega*t))
        // t=0: z=0（压平）, t→∞: z=restZ（弹起完成）
        // 中间过程：振荡膨胀，有明显的抖动
        float restZ = z;
        z = restZ * (1.0 - envelope * cos(omega * t));
        z = max(z, 0.0);
        
        // 低频径向波纹（果冻表面涟漪）
        z += sin(distToCenter * 5.0 - t * 2.5) * 0.015 * w * envelope;
        z = max(z, 0.0);

        // === 法线计算：根据z的梯度产生真实的光照效果 ===
        // dz/dx 和 dz/dy 通过相邻UV的z差估算
        float eps = 0.01;
        // 简化：用解析导数。z = domeH*(1-r²), r=dist/radius
        // dz/dr = -2*domeH*r/radius → 法线倾斜
        float r = distToCenter / max(curveRadius, 0.001);
        float dzdr = -2.0 * z * r / max(curveRadius, 0.001);
        vec2 dir = (distToCenter > 0.001) ? (aUV - curveCenter) / distToCenter : vec2(0.0);
        normal = normalize(vec3(-dzdr * dir.x * 2.0, -dzdr * dir.y * 2.0, 1.0));

        // === XY方向：温和的果冻晃动（严格clamp防止尖刺）===
        float wave1 = sin(t * 2.0 + aUV.x * 2.5) * 0.06;
        float wave2 = sin(t * 1.7 + aUV.y * 2.0) * 0.05;
        float xyWave = envelope * (wave1 + wave2);
        p.x += clamp(xyWave * w, -0.08, 0.08);
        p.y += clamp(xyWave * 0.7 * w, -0.08, 0.08);

        // === 拖拽惯性（严格clamp）===
        float dragMag = length(uDragVel);
        if (dragMag > 0.01) {
            p.x -= clamp(uDragVel.x * w * 0.08, -0.1, 0.1);
            p.y -= clamp(uDragVel.y * w * 0.08, -0.1, 0.1);
        }
    }

    p.z = z;
    gl_Position = uMVP * vec4(p.xy, 0.0, 1.0);
    vUV = aUV;
    vZ = z;
    vInsideCurve = insideCurve;
    vNormal = normal;
}
)";
static const char* kFS = R"(#version 430 core
uniform sampler2D uTex;
uniform float uAlpha;
uniform vec2 uShadowPad;
uniform float uShadowOpacity;
in vec2 vUV;
in float vZ;
in vec3 vNormal;
out vec4 oColor;

void main(){
    vec2 imgMin = uShadowPad;
    vec2 imgMax = vec2(1.0) - uShadowPad;

    bool inside = (vUV.x >= imgMin.x && vUV.x <= imgMax.x &&
                   vUV.y >= imgMin.y && vUV.y <= imgMax.y);

    if(inside){
        vec2 texUV = (vUV - imgMin) / max(imgMax - imgMin, vec2(0.0001));
        vec4 c = texture(uTex, texUV);
        
        // 3D光照：用法线产生diffuse+specular
        vec3 N = normalize(vNormal);
        vec3 L = normalize(vec3(0.3, -0.3, 1.0));  // 光源方向（左上方）
        float diff = max(dot(N, L), 0.0);
        float ambient = 0.6;
        float lighting = ambient + diff * 0.4;
        
        // specular高光（凸起中心最亮）
        vec3 V = vec3(0.0, 0.0, 1.0);
        vec3 H = normalize(L + V);
        float spec = pow(max(dot(N, H), 0.0), 16.0) * vZ * 3.0;
        
        vec3 lit = clamp(c.rgb * lighting + spec, 0.0, 1.0);
        float a = c.a * uAlpha;
        oColor = vec4(lit * a, a);
    } else {
        // 图像边缘在填充单元中的归一化距离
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

// 柔体专用着色器：3D半球面 + 光照效果
// 顶点格式 [x, y, z, u, v], stride=5*sizeof(float)
static const char* kSoftBodyVS = R"(#version 430 core
uniform mat4 uMVP;
layout(location=0) in vec3 aPos;   // x, y, z（归一化坐标，z=半球高度）
layout(location=1) in vec2 aUV;    // u, v（纹理坐标）
out vec2 vUV;
out float vZ;
void main(){
    // z>0的顶点产生轻微透视收缩（模拟凸起效果）
    vec3 p = aPos;
    float persp = p.z * 0.3;  // 收缩因子
    p.x = 0.5 + (p.x - 0.5) * (1.0 - persp);
    p.y = 0.5 + (p.y - 0.5) * (1.0 - persp);
    gl_Position = uMVP * vec4(p.xy, 0.0, 1.0);
    vUV = aUV;
    vZ = p.z;
}
)";
static const char* kSoftBodyFS = R"(#version 430 core
uniform sampler2D uTex;
uniform float uAlpha;
in vec2 vUV;
in float vZ;
out vec4 oColor;
void main(){
    vec4 c = texture(uTex, vUV);
    // z高度产生亮度变化（凸起部分更亮，模拟光照）
    float brightness = 1.0 + vZ * 1.5;
    vec3 lit = clamp(c.rgb * brightness, 0.0, 1.0);
    float a = c.a * uAlpha;
    oColor = vec4(lit * a, a);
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
        if (m_sbProgram) { glDeleteProgram(m_sbProgram); m_sbProgram = 0; }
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
    float m_sbCurveData[8 * 4] = {};  // MAX_CURVES=8, each=vec4
    int m_sbNumCurves = 0;
    float m_sbTime = 0;
    float m_sbVelX = 0, m_sbVelY = 0;  // 拖拽速度

    void setSoftBodyCurves(const float* curveData, int numCurves, float time, float velX, float velY) override {
        m_sbNumCurves = std::min(numCurves, 8);
        m_sbTime = time;
        m_sbVelX = velX;
        m_sbVelY = velY;
        for (int i = 0; i < m_sbNumCurves * 4; i++)
            m_sbCurveData[i] = curveData[i];
    }

    void renderDynamicMesh(MeshHandle mesh, TexHandle tex,
                           const Mat4& mvp, float alpha) override {
        auto mit = m_meshes.find(mesh);
        if (mit == m_meshes.end()) return;
        renderSoftBodyMesh(mit, tex, mvp, alpha);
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

        // 检查是否为柔体网格（使用简单着色器）
        auto mit = m_meshes.find(mesh);
        if (mit == m_meshes.end()) return;
        if (mit->second.isSoftBody) {
            renderSoftBodyMesh(mit, tex, mvp, alpha);
            return;
        }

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

        // 柔体曲线uniform
        // imgui loader不包含glUniform1f/4fv，需要手动加载
        if (m_uTime >= 0) {
            static auto pfnUniform1f = (void(*)(int, float))glfwGetProcAddress("glUniform1f");
            if (pfnUniform1f) pfnUniform1f(m_uTime, m_sbTime);
        }
        if (m_uNumCurves >= 0) {
            glUniform1i(m_uNumCurves, m_sbNumCurves);
        }
        if (m_uCurves >= 0 && m_sbNumCurves > 0) {
            static auto pfnUniform4fv = (void(*)(int, int, const float*))glfwGetProcAddress("glUniform4fv");
            if (pfnUniform4fv) pfnUniform4fv(m_uCurves, m_sbNumCurves, m_sbCurveData);
        }
        // 拖拽速度
        if (m_uDragVel >= 0) {
            static auto pfnUniform2f = (void(*)(int, float, float))glfwGetProcAddress("glUniform2f");
            if (pfnUniform2f) pfnUniform2f(m_uDragVel, m_sbVelX, m_sbVelY);
        }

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
    GLint m_uTime = -1, m_uNumCurves = -1, m_uCurves = -1, m_uDragVel = -1;  // 柔体GPU uniform
    // 柔体简单着色器
    GLuint m_sbProgram = 0;
    GLint m_sbMVP = -1, m_sbTex = -1, m_sbAlpha = -1;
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

    // 柔体网格渲染（简单纹理着色器）
    void renderSoftBodyMesh(std::unordered_map<MeshHandle, MeshInfo>::iterator mit,
                            TexHandle tex, const Mat4& mvp, float alpha) {
        GLuint glTexId = (GLuint)tex;
        auto tit = m_textures.find(tex);
        if (tit != m_textures.end()) glTexId = tit->second.glId;

        glEnable(GL_BLEND);
        typedef void (*BlendFuncProc)(GLenum, GLenum);
        auto blendFn = (BlendFuncProc)glfwGetProcAddress("glBlendFunc");
        if (blendFn) blendFn(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

        glUseProgram(m_sbProgram);
        loadUniformMatrix4fv(m_sbMVP, 1, mvp);
        loadUniform1fv(m_sbAlpha, 1, &alpha);
        glUniform1i(m_sbTex, 0);

        glBindTexture(GL_TEXTURE_2D, glTexId);
        m_glBindVertexArray(mit->second.vao);
        glDrawElements(GL_TRIANGLES, mit->second.indexCount, GL_UNSIGNED_INT, nullptr);
        m_glBindVertexArray(0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glUseProgram(0);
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

        // 编译柔体简单着色器
        GLuint sbVs = compileShader(GL_VERTEX_SHADER, kSoftBodyVS);
        GLuint sbFs = compileShader(GL_FRAGMENT_SHADER, kSoftBodyFS);
        m_sbProgram = glCreateProgram();
        glAttachShader(m_sbProgram, sbVs);
        glAttachShader(m_sbProgram, sbFs);
        glLinkProgram(m_sbProgram);
        glGetProgramiv(m_sbProgram, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[1024];
            glGetProgramInfoLog(m_sbProgram, sizeof(log), nullptr, log);
            fprintf(stderr, "柔体着色器链接错误: %s\n", log);
            return false;
        }
        glDeleteShader(sbVs);
        glDeleteShader(sbFs);
        m_sbMVP = glGetUniformLocation(m_sbProgram, "uMVP");
        m_sbTex = glGetUniformLocation(m_sbProgram, "uTex");
        m_sbAlpha = glGetUniformLocation(m_sbProgram, "uAlpha");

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
