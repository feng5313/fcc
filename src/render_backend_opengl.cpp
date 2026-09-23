// ============================================================================
// fcc OpenGL 3.3 渲染后端
// - 1024×1024 细分网格四边形（索引三角形）
// - 基于 FBO 的离屏渲染
// - 着色器：图像纹理 + 高斯圆角阴影
// - 支持变形的顶点管线
// ============================================================================

#include "render_backend.h"
#include "log.h"
#include "shader_manager.h"  // #1632: shader 外部化+热重载
#include "particle/particle_system.h"  // #1632: g_particleSystem (热重载桥接)

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>

// imgui 加载器中未包含的 GL 常量
#ifndef GL_FRAMEBUFFER
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#endif
#ifndef GL_STATIC_DRAW
#define GL_STATIC_DRAW 0x88E4
#endif
#ifndef GL_DYNAMIC_DRAW
#define GL_DYNAMIC_DRAW 0x88E8
#endif
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

// FBO 函数类型定义
typedef void (*PFNGLGENFRAMEBUFFERS)(GLsizei, GLuint *);
typedef void (*PFNGLDELETEFRAMEBUFFERS)(GLsizei, const GLuint *);
typedef void (*PFNGLBINDFRAMEBUFFER)(GLenum, GLuint);
typedef void (*PFNGLFRAMEBUFFERTEXTURE2D)(GLenum, GLenum, GLenum, GLuint,
                                          GLint);
typedef GLenum (*PFNGLCHECKFRAMEBUFFERSTATUS)(GLenum);
typedef void (*PFNGLGENVERTEXARRAYS)(GLsizei, GLuint *);
typedef void (*PFNGLDELETEVERTEXARRAYS)(GLsizei, const GLuint *);
typedef void (*PFNGLBINDVERTEXARRAY)(GLuint);

namespace render {

// 全局后端实例定义
Backend *g_backend = nullptr;

// ============================================================================
// 着色器源码
// ============================================================================

// 顶点着色器：2D网格渲染
// 所有变形来自CPU物理计算的顶点XY位置
// 着色器仅做MVP变换，禁止额外光影/透视效果
// #1632: shader 外部化 — 源码见 res/shaders/glsl/backend/backend_vs.glsl (shaderMgr 加载+热重载)
static const char* kVS() { return shaderMgr::getSource("glsl/backend/backend_vs.glsl", "gl-backend"); }
// #1632: shader 外部化 — 源码见 res/shaders/glsl/backend/backend_fs.glsl (shaderMgr 加载+热重载)
static const char* kFS() { return shaderMgr::getSource("glsl/backend/backend_fs.glsl", "gl-backend"); }
// ============================================================================
// OpenGLBackend
// ============================================================================
class OpenGLBackend : public Backend {
public:
  bool init(void *nativeWindow, const BackendConfig &cfg) override {
    m_window = static_cast<GLFWwindow *>(nativeWindow);
    m_cfg = cfg;
    // 不调用 glfwMakeContextCurrent — 宿主已经做了

    // 加载函数指针
    m_glGenVertexArrays =
        (PFNGLGENVERTEXARRAYS)glfwGetProcAddress("glGenVertexArrays");
    m_glDeleteVertexArrays =
        (PFNGLDELETEVERTEXARRAYS)glfwGetProcAddress("glDeleteVertexArrays");
    m_glBindVertexArray =
        (PFNGLBINDVERTEXARRAY)glfwGetProcAddress("glBindVertexArray");

    if (!compileShaders())
      return false;
    // mesh 由调用方通过 createMesh() 按需创建，不在 init 中预建
    if (cfg.debug)
      dbgPrint("[后端] init: %dx%d 网格划分=%d\n", cfg.screenW,
               cfg.screenH, cfg.meshDivisions);
    return true;
  }

  void shutdown() override {
    for (auto &[id, tex] : m_textures) {
      if (tex.glId)
        glDeleteTextures(1, &tex.glId);
    }
    m_textures.clear();
    for (auto &[id, m] : m_meshes) {
      if (m.vao)
        m_glDeleteVertexArrays(1, &m.vao);
      if (m.vbo)
        glDeleteBuffers(1, &m.vbo);
      if (m.ibo)
        glDeleteBuffers(1, &m.ibo);
    }
    m_meshes.clear();
    if (m_program) {
      glDeleteProgram(m_program);
      m_program = 0;
    }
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
  void clearCurrentTarget(float r, float g, float b, float a) override {
    // OpenGL: glClear清除当前绑定的FBO, 与clear行为一致
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
  }
  void setForceOpaque(bool v) override { /* TODO: GL shader */ }
  void setNearestFilter(bool v) override { /* TODO: GL */ }
  void setTileMode(bool v) override { /* TODO: GL */ }
  void setCheckerMode(bool v, float sx, float sy) override { /* TODO: GL */ }
  void setBlendMode(int mode) override { m_blendMode = mode; }
  int getBlendMode() override { return m_blendMode; }

  // #1863: VR 立体重投影参数（equirect 贴球 + 透视相机）, renderMesh 时上传 uniform
  void setVrViewParams(int projMode, float yawDeg, float pitchDeg,
                       float tanHalfFov, float eyeHalfRad,
                       float winAspect, float outProj) override {
    m_vrProjMode = projMode;
    m_vrYaw = yawDeg;
    m_vrPitch = pitchDeg;
    m_vrTanHalf = tanHalfFov;
    m_vrEyeHalf = eyeHalfRad;
    m_vrAspect = winAspect;
    m_vrOutProj = outProj;
  }

  TexHandle createTexture(const uint8_t *rgba, int w, int h) override {
    if (w <= 0 || h <= 0)
      return INVALID_TEX;
    GLuint glId;
    glGenTextures(1, &glId);
    glBindTexture(GL_TEXTURE_2D, glId);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 rgba ? rgba : nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
    TexInfo info{glId, w, h};
    m_textures[glId] = info;
    return (TexHandle)glId;
  }
  // GL后端: 流式纹理等同于普通纹理(glTexSubImage2D已足够高效)
  TexHandle createStreamingTexture(int w, int h) override {
    if (w <= 0 || h <= 0) return INVALID_TEX;
    return createTexture(nullptr, w, h); // nullptr → glTexImage2D allocates only
  }
  TexHandle createStagingTexture(int w, int h) override {
    if (w <= 0 || h <= 0) return INVALID_TEX;
    return createTexture(nullptr, w, h); // GL不区分usage
  }

  void destroyTexture(TexHandle id) override {
    if (id == INVALID_TEX)
      return;
    auto it = m_textures.find(id);
    if (it != m_textures.end()) {
      glDeleteTextures(1, &it->second.glId);
      m_textures.erase(it);
    }
  }

  void getTextureSize(TexHandle id, int &w, int &h) override {
    auto it = m_textures.find(id);
    if (it != m_textures.end()) {
      w = it->second.w;
      h = it->second.h;
    } else {
      w = h = 0;
    }
  }
  void updateTextureData(TexHandle id, const uint8_t *rgba, int w,
                         int h) override {
    auto it = m_textures.find(id);
    if (it == m_textures.end())
      return;
    GLuint tex = it->second.glId;
    if (tex == 0)
      return;
    if (it->second.w == w && it->second.h == h) {
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE,
                      rgba);
    } else {
      glBindTexture(GL_TEXTURE_2D, tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, rgba);
      it->second.w = w;
      it->second.h = h;
    }
  }
  void updateTextureSubData(TexHandle id, const uint8_t *rgba,
                            int offsetX, int offsetY, int subW, int subH) override {
    auto it = m_textures.find(id);
    if (it == m_textures.end()) return;
    GLuint tex = it->second.glId;
    if (tex == 0) return;
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, offsetX, offsetY, subW, subH,
                    GL_RGBA, GL_UNSIGNED_BYTE, rgba);
  }

  MeshHandle createMesh() override { return buildMesh(m_cfg.meshDivisions); }
  MeshHandle createMeshDiv(int div) override {
    return buildMesh(div > 1 ? div : m_cfg.meshDivisions);
  }

  MeshHandle createQuadMesh() override {
    // 4顶点 stride=5: x,y,z,u,v (与主网格格式完全一致)
    float verts[] = {
        -1.f, -1.f, 0.f,  0.f, 0.f,
         1.f, -1.f, 0.f,  1.f, 0.f,
         1.f,  1.f, 0.f,  1.f, 1.f,
        -1.f,  1.f, 0.f,  0.f, 1.f,
    };
    unsigned int indices[] = {0, 1, 2, 0, 2, 3};
    GLuint vao, vbo, ibo;
    m_glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    m_glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void*)(3*sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    m_glBindVertexArray(0);
    MeshHandle h = m_nextMeshId++;
    m_meshes[h] = {vao, vbo, ibo, 6, 4, false};
    return h;
  }

  MeshHandle createDynamicMesh(const float *vertices, int vertexCount,
                               const unsigned int *indices,
                               int indexCount) override {
    GLuint vao, vbo, ibo;
    m_glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    m_glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, vertexCount * 4 * sizeof(float), vertices,
                 GL_DYNAMIC_DRAW);
    // 布局：location=0: pos(2f), location=1: uv(2f), stride=4*sizeof(float)
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void *)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void *)(2 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indexCount * sizeof(unsigned int),
                 indices, GL_STATIC_DRAW);
    m_glBindVertexArray(0);

    MeshHandle h = m_nextMeshId++;
    m_meshes[h] = {vao, vbo, ibo, indexCount, vertexCount, true};
    return h;
  }

  void updateDynamicMesh(MeshHandle mesh, const float *vertices,
                         int vertexCount) override {
    auto it = m_meshes.find(mesh);
    if (it == m_meshes.end())
      return;
    auto &m = it->second;
    glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
    if (vertexCount == m.vertexCount) {
      glBufferSubData(GL_ARRAY_BUFFER, 0, vertexCount * 5 * sizeof(float),
                      vertices);
    } else {
      glBufferData(GL_ARRAY_BUFFER, vertexCount * 5 * sizeof(float), vertices,
                   GL_DYNAMIC_DRAW);
      m.vertexCount = vertexCount;
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
  }

  void updateMeshVertices(MeshHandle mesh, const float *vertices,
                          int vertexCount) override {
    auto it = m_meshes.find(mesh);
    if (it == m_meshes.end())
      return;
    auto &m = it->second;
    glBindBuffer(GL_ARRAY_BUFFER, m.vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, vertexCount * 5 * sizeof(float),
                    vertices);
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

  void setSoftBodyCurves(const float *curveData, int numCurves, float time,
                         float velX, float velY) override {
    // No-op: physics is fully on CPU, shader has no curve uniforms
  }

  void setSoftBodyParams(float domeRatio, float bulge, float dampRate,
                         float omega, float gravity, float wobble) override {
    // No-op: all physics params used by CPU only
  }

  void setDeformBuffer(void *srv, int vertexCount) override {
    // No-op: OpenGL path uses CPU vertex upload
  }

  void renderDynamicMesh(MeshHandle mesh, TexHandle tex, const Mat4 &mvp,
                         float alpha) override {
    // 委托给主渲染管线（统一着色器）
    renderMesh(mesh, tex, mvp, alpha, 0.0f, 0.0f, 0.0f);
  }

  void destroyMesh(MeshHandle id) override {
    if (id == INVALID_MESH)
      return;
    auto it = m_meshes.find(id);
    if (it != m_meshes.end()) {
      if (it->second.vao)
        m_glDeleteVertexArrays(1, &it->second.vao);
      if (it->second.vbo)
        glDeleteBuffers(1, &it->second.vbo);
      if (it->second.ibo)
        glDeleteBuffers(1, &it->second.ibo);
      m_meshes.erase(it);
    }
  }

  void renderMesh(MeshHandle mesh, TexHandle tex, const Mat4 &mvp, float alpha,
                  float shadowPadX, float shadowPadY,
                  float shadowOpacity) override {

    auto mit = m_meshes.find(mesh);
    if (mit == m_meshes.end())
      return;
    if (mesh == INVALID_MESH || tex == INVALID_TEX)
      return;

    GLuint glTexId = (GLuint)tex;
    auto tit = m_textures.find(tex);
    if (tit != m_textures.end())
      glTexId = tit->second.glId;

    glEnable(GL_BLEND);
    // 根据混合模式设置blend func
    typedef void (*BlendFuncProc)(GLenum, GLenum);
    auto blendFn = (BlendFuncProc)glfwGetProcAddress("glBlendFunc");
    if (m_blendMode == 1) {
      // Erase: dst *= (1 - srcAlpha)
      if (blendFn) blendFn(GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
    } else {
      if (blendFn) blendFn(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    }

    glUseProgram(m_program);
    loadUniformMatrix4fv(m_uMVP, 1, mvp);
    loadUniform1fv(m_uAlpha, 1, &alpha);
    glUniform1i(m_uTex, 0);

    float pad[2] = {shadowPadX, shadowPadY};
    loadUniform2fv(m_uShadowPad, 1, pad);
    loadUniform1fv(m_uShadowOpacity, 1, &shadowOpacity);

    // #1863: VR 立体重投影参数（与 dx11 PS cbuffer 后 8 floats 同源语义）
    if (m_uVrMode >= 0) {
      float vr[7] = {(float)m_vrProjMode, m_vrYaw, m_vrPitch,
                     m_vrTanHalf, m_vrEyeHalf, m_vrAspect, m_vrOutProj};
      loadUniform1fv(m_uVrMode, 1, vr);
      loadUniform1fv(m_uVrYawU, 1, vr + 1);
      loadUniform1fv(m_uVrPitch, 1, vr + 2);
      loadUniform1fv(m_uVrTanHalf, 1, vr + 3);
      loadUniform1fv(m_uVrEyeHalf, 1, vr + 4);
      loadUniform1fv(m_uVrAspect, 1, vr + 5);
      if (m_uVrOutProj >= 0) loadUniform1fv(m_uVrOutProj, 1, vr + 6);
    }

    glBindTexture(GL_TEXTURE_2D, glTexId);
    m_glBindVertexArray(mit->second.vao);
    glDrawElements(GL_TRIANGLES, mit->second.indexCount, GL_UNSIGNED_INT,
                   nullptr);
    m_glBindVertexArray(0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
  }

  void readPixels(uint8_t *buffer, int w, int h) override {
    if (!buffer)
      return;
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, buffer);
  }

  void getFramebufferSize(int &w, int &h) override {
    w = m_cfg.screenW;
    h = m_cfg.screenH;
  }
  void imguiNewFrame() override {}
  void imguiRenderDrawData() override {}

  // GPU画笔 — OpenGL暂不支持(仅DX11实现), 返回空操作
  bool beginPaintTarget(TexHandle) override { return false; }
  void endPaintTarget() override {}
  void paintDabs(const float*, const float*, int, float, float, float, float, float, float, int, int, int, TexHandle = INVALID_TEX, int = 0, int = 0xF) override {}
  void readbackTexture(TexHandle,uint8_t*,int,int,int,int) override {}

  // GPU调光调色 — OpenGL暂不支持(仅DX11实现), 空操作
  void applyAdjustments(TexHandle, TexHandle, int, int, const AdjustParams&) override {}
  void applyBlurPass(TexHandle, TexHandle, int, int, float, int) override {}
  void copyTexture(TexHandle, TexHandle) override {}
  void applyBeautySmooth(TexHandle, TexHandle, int, int, float) override {}
  void applyBeautyAdjust(TexHandle, TexHandle, int, int, const BeautyParams&) override {}
  void drawInvertCursor(float, float, float, int) override {}

private:
  struct TexInfo {
    GLuint glId = 0;
    int w = 0, h = 0;
  };
  struct MeshInfo {
    GLuint vao = 0, vbo = 0, ibo = 0;
    int indexCount = 0;
    int vertexCount = 0;
    bool isSoftBody = false;
  };

  GLFWwindow *m_window = nullptr;
  BackendConfig m_cfg;
  GLuint m_program = 0;
  GLint m_uMVP = -1, m_uTex = -1, m_uAlpha = -1;
  GLint m_uShadowPad = -1, m_uShadowOpacity = -1;
  // #1863: VR 重投影 uniforms (shader 无声明时 location=-1, 上传自动跳过)
  GLint m_uVrMode = -1, m_uVrYawU = -1, m_uVrPitch = -1;
  GLint m_uVrTanHalf = -1, m_uVrEyeHalf = -1, m_uVrAspect = -1;
  GLint m_uVrOutProj = -1;
  int m_vrProjMode = 0;
  float m_vrYaw = 0.f, m_vrPitch = 0.f, m_vrTanHalf = 1.f;
  float m_vrEyeHalf = 1.5707964f, m_vrAspect = 1.f, m_vrOutProj = 0.f;
  std::unordered_map<TexHandle, TexInfo> m_textures;
  std::unordered_map<MeshHandle, MeshInfo> m_meshes;
  std::unordered_map<MeshHandle, int> m_meshDiv; // 网格细分数
  MeshHandle m_nextMeshId = 1;
  int m_blendMode = 0; // 0=Normal, 1=Erase

  // GL 函数指针（仅 VAO，不需要 FBO）
  PFNGLGENVERTEXARRAYS m_glGenVertexArrays = nullptr;
  PFNGLDELETEVERTEXARRAYS m_glDeleteVertexArrays = nullptr;
  PFNGLBINDVERTEXARRAY m_glBindVertexArray = nullptr;

  // Uniform 辅助（使用 imgui 加载器的 glUniformLocation 等）
  typedef void (*UniformMatrix4fvProc)(GLint, GLsizei, GLboolean,
                                       const GLfloat *);
  typedef void (*Uniform1fvProc)(GLint, GLsizei, const GLfloat *);
  typedef void (*Uniform2fvProc)(GLint, GLsizei, const GLfloat *);

  void loadUniformMatrix4fv(GLint loc, GLsizei count, const GLfloat *val) {
    auto fn = (UniformMatrix4fvProc)glfwGetProcAddress("glUniformMatrix4fv");
    if (fn)
      fn(loc, count, GL_FALSE, val);
  }
  void loadUniform1fv(GLint loc, GLsizei count, const GLfloat *val) {
    auto fn = (Uniform1fvProc)glfwGetProcAddress("glUniform1fv");
    if (fn)
      fn(loc, count, val);
  }
  void loadUniform2fv(GLint loc, GLsizei count, const GLfloat *val) {
    auto fn = (Uniform2fvProc)glfwGetProcAddress("glUniform2fv");
    if (fn)
      fn(loc, count, val);
  }

  static GLuint compileShader(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
      char log[1024];
      glGetShaderInfoLog(s, sizeof(log), nullptr, log);
      dbgPrint("着色器错误: %s\n", log);
    }
    return s;
  }

  bool compileShaders() {
    GLuint vs = compileShader(GL_VERTEX_SHADER, kVS());
    GLuint fs = compileShader(GL_FRAGMENT_SHADER, kFS());
    m_program = glCreateProgram();
    glAttachShader(m_program, vs);
    glAttachShader(m_program, fs);
    glLinkProgram(m_program);
    GLint ok;
    glGetProgramiv(m_program, GL_LINK_STATUS, &ok);
    if (!ok) {
      char log[1024];
      glGetProgramInfoLog(m_program, sizeof(log), nullptr, log);
      dbgPrint("链接错误: %s\n", log);
      return false;
    }
    glDeleteShader(vs);
    glDeleteShader(fs);
    m_uMVP = glGetUniformLocation(m_program, "uMVP");
    m_uTex = glGetUniformLocation(m_program, "uTex");
    m_uAlpha = glGetUniformLocation(m_program, "uAlpha");
    m_uShadowPad = glGetUniformLocation(m_program, "uShadowPad");
    m_uShadowOpacity = glGetUniformLocation(m_program, "uShadowOpacity");
    // #1863: VR 重投影 uniforms
    m_uVrMode = glGetUniformLocation(m_program, "uVrMode");
    m_uVrYawU = glGetUniformLocation(m_program, "uVrYaw");
    m_uVrPitch = glGetUniformLocation(m_program, "uVrPitch");
    m_uVrTanHalf = glGetUniformLocation(m_program, "uVrTanHalf");
    m_uVrEyeHalf = glGetUniformLocation(m_program, "uVrEyeHalf");
    m_uVrAspect = glGetUniformLocation(m_program, "uVrAspect");
    m_uVrOutProj = glGetUniformLocation(m_program, "uVrOutProj");

    return true;
  }

  // #1632: 热重载 — 先建新 program, 成功后删旧换新; uniform 位置重取。
  void reloadShaders() {
    GLuint oldProgram = m_program;
    m_program = 0;
    if (!compileShaders()) {
      // 新编译失败: 恢复旧 program (uniform 位置不变)
      dbgPrint("[GL后端] 热重载失败, 保留旧 shader\n");
      if (m_program) glDeleteProgram(m_program);
      m_program = oldProgram;
      if (m_program) {
        m_uMVP = glGetUniformLocation(m_program, "uMVP");
        m_uTex = glGetUniformLocation(m_program, "uTex");
        m_uAlpha = glGetUniformLocation(m_program, "uAlpha");
        m_uShadowPad = glGetUniformLocation(m_program, "uShadowPad");
        m_uShadowOpacity = glGetUniformLocation(m_program, "uShadowOpacity");
        m_uVrMode = glGetUniformLocation(m_program, "uVrMode");
        m_uVrYawU = glGetUniformLocation(m_program, "uVrYaw");
        m_uVrPitch = glGetUniformLocation(m_program, "uVrPitch");
        m_uVrTanHalf = glGetUniformLocation(m_program, "uVrTanHalf");
        m_uVrEyeHalf = glGetUniformLocation(m_program, "uVrEyeHalf");
        m_uVrAspect = glGetUniformLocation(m_program, "uVrAspect");
        m_uVrOutProj = glGetUniformLocation(m_program, "uVrOutProj");
      }
      return;
    }
    if (oldProgram) glDeleteProgram(oldProgram);
    dbgPrint("[GL后端] 热重载成功\n");
  }

  MeshHandle buildMesh(int div) {
    int vc = div * div;
    int ic = (div - 1) * (div - 1) * 6;
    // 顶点格式 [x, y, z, u, v], stride=5*sizeof(float)
    std::vector<float> verts(vc * 5);
    for (int j = 0; j < div; ++j)
      for (int i = 0; i < div; ++i) {
        int o = (j * div + i) * 5;
        verts[o + 0] = (float)i / (div - 1) * 2.0f - 1.0f; // x: [-1,1]
        verts[o + 1] = (float)j / (div - 1) * 2.0f - 1.0f; // y: [-1,1]
        verts[o + 2] = 0.0f;                 // z: 半球高度（布料变形）
        verts[o + 3] = (float)i / (div - 1); // u: [0,1]
        verts[o + 4] = (float)j / (div - 1); // v: [0,1]
      }
    std::vector<GLuint> idx(ic);
    int n = 0;
    for (int j = 0; j < div - 1; ++j)
      for (int i = 0; i < div - 1; ++i) {
        GLuint tl = j * div + i, tr = tl + 1, bl = (j + 1) * div + i,
               br = bl + 1;
        if (((i + j) & 1) == 0) {
          // / diagonal
          idx[n++] = tl;
          idx[n++] = bl;
          idx[n++] = tr;
          idx[n++] = tr;
          idx[n++] = bl;
          idx[n++] = br;
        } else {
          // \ diagonal
          idx[n++] = tl;
          idx[n++] = tr;
          idx[n++] = br;
          idx[n++] = tl;
          idx[n++] = br;
          idx[n++] = bl;
        }
      }
    GLuint vao, vbo, ibo;
    m_glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenBuffers(1, &ibo);
    m_glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, verts.size() * sizeof(float), verts.data(),
                 GL_DYNAMIC_DRAW);
    // location=0: pos(3f) stride=5
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          (void *)0);
    glEnableVertexAttribArray(0);
    // location=1: uv(2f) offset=3*4 stride=5
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float),
                          (void *)(3 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, idx.size() * sizeof(GLuint),
                 idx.data(), GL_STATIC_DRAW);
    m_glBindVertexArray(0);
    MeshHandle h = m_nextMeshId++;
    m_meshes[h] = {vao, vbo, ibo, ic, vc, false};
    m_meshDiv[h] = div;
    return h;
  }
};

Backend *createBackend() { return new OpenGLBackend(); }
void destroyBackend(Backend *b) { delete b; }

// #1632: 热重载桥接 — main.cpp GL 模式主循环回调 (已持 GL context)
void glBackendReloadShadersForHotReload() {
  // OpenGLBackend 是本文件私有类型; 通过 createBackend 产物的虚接口不行
  // (reload 非 Backend 虚方法), 用后端实例直转
  OpenGLBackend* b = dynamic_cast<OpenGLBackend*>(g_backend);
  if (b) b->reloadShaders();
}

// #1632: 粒子系统 program 热重载桥接 (GL后端模式: 粒子系统与主窗口共用
// 同一 GL context — main.cpp:380 initParticleUI 在主线程 context 上初始化,
// 无需 MakeCurrent 切换)
void glParticlesReloadForHotReload() {
  if (particles::g_particleSystem)
    particles::g_particleSystem->reloadPrograms();
}

} // namespace render
