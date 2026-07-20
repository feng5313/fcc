// ============================================================================
// test_runner.cpp — 单粒子物理轨迹验证 (--auto-test)
//
// 每种粒子类型: 发射单个粒子, 每帧从GPU SSBO读取位置/速度/旋转,
// 记录完整运动轨迹, 分析物理正确性: 下落/上升方向, 终端速度,
// 间歇性下落(朝向相关阻力), 翻滚(pitch振荡), 横向飘移, 3D深度位移, roll/yaw旋转.
// 输出: D:\work\fcc\temp\particle_physics_log.txt
//
// 粒子SSBO数据布局: 5*vec4 = 20 floats = 80 bytes
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "gl_helpers.h"
#include "log.h"

#ifndef GLFW_INCLUDE_NONE
#define GLFW_INCLUDE_NONE
#endif
#include "imgui_impl_opengl3_loader.h"
#include <GLFW/glfw3.h>

#ifdef _WIN32
#include "dx11_context.h"
#include "platform_win32.h"
#include <windows.h>
#endif

#include "particle/particle_demo.h"
#include "particle/particle_system.h"
#include "particle/particle_textures.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

// ============================================================================
static bool s_autoTest = false;
static GLFWwindow* s_glCtx = nullptr;

void initTestRunner(bool autoTest) { s_autoTest = autoTest; }
void setTestRunnerGLContext(GLFWwindow* ctx) { s_glCtx = ctx; }

static std::string testOutDir() {
    std::string d = "D:\\work\\fcc\\temp";
    CreateDirectoryA(d.c_str(), nullptr);
    return d;
}

// --- shotMode保留(被main_dx11.cpp调用) ---
static void saveBMP(const char* path, const uint8_t* bgra, int w, int h) {
    FILE* fp = fopen(path, "wb"); if (!fp) return;
    int rowSize = ((w * 3 + 3) / 4) * 4;
    uint8_t hdr[54] = {};
    hdr[0]='B'; hdr[1]='M';
    *(int*)(hdr+2)=54+rowSize*h; *(int*)(hdr+10)=54;
    *(int*)(hdr+14)=40; *(int*)(hdr+18)=w; *(int*)(hdr+22)=h;
    *(short*)(hdr+26)=1; *(short*)(hdr+28)=24;
    fwrite(hdr,1,54,fp);
    std::vector<uint8_t> row(rowSize,0);
    for (int y=h-1;y>=0;y--) {
        for (int x=0;x<w;x++) {
            const uint8_t* px = bgra+(y*w+x)*4;
            row[x*3]=px[0]; row[x*3+1]=px[1]; row[x*3+2]=px[2];
        }
        fwrite(row.data(),1,rowSize,fp);
    }
    fclose(fp);
}
static int s_shotWaitFrames = 0;
bool runShotMode(const std::string& shotOut) {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    int maxWait = (g_viewer.isVideo || g_viewer.isAnimatedGif) ? 30 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h);
    dbgPrint("[截图] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}

// ============================================================================
// 单粒子轨迹测试
// ============================================================================
static int s_phase = 0;

struct TrajPt {
    float px, py, pz;
    float vx, vy, vz;
    float life;
    float roll, pitch;
    float pitchVel, yawVel;
};

struct PhysTest {
    int type;
    const char* name;
    float gravity, drag, expectedVt;
    bool shouldFall, shouldRise, hasAero;
    const char* desc;
};

static const PhysTest s_tests[] = {
    {0,  "Leaf",      400.0f,  0.015f, 163.0f, true,  false, true,  "落叶: 翻滚+飘移+间歇性下落"},
    {1,  "Petal",     250.0f,  0.040f,  79.0f, true,  false, true,  "花瓣: 翻滚+大幅飘移"},
    {2,  "Dandelion",  80.0f,  0.030f,  52.0f, true,  false, true,  "蒲公英: 极轻+随风飘"},
    {3,  "Paper",     600.0f,  0.010f, 245.0f, true,  false, true,  "纸片: 翻滚+快速下落"},
    {4,  "Spark",    1200.0f,  0.005f, 490.0f, true,  false, false, "火星: 高速下落+短命"},
    {5,  "Firefly",     0.0f,  0.010f,   0.0f, false, false, false, "萤火虫: 无重力悬浮"},
    {6,  "Snow",      150.0f,  0.025f,  77.0f, true,  false, true,  "雪花: 缓慢翻转+飘落"},
    {7,  "Rain",     2000.0f,  0.002f,1000.0f, true,  false, false, "雨: 直线快速下落"},
    {8,  "Hail",     3000.0f,  0.0015f,1414.0f,true,  false, false, "冰雹: 极快下落+反弹"},
    {9,  "Lightning",   0.0f,  0.0f,     0.0f, false, false, false, "闪电: 瞬时闪灭"},
    {10, "Fire",     -800.0f,  0.010f,   0.0f, false, false, false, "火焰: 上升+湍流扩散"},
    {11, "Steam",    -300.0f,  0.015f,   0.0f, false, false, false, "蒸汽: 上升+扩散"},
    {12, "Smoke",    -150.0f,  0.020f,   0.0f, false, false, false, "烟雾: 缓慢上升+扩散"},
    {13, "Firework", 1200.0f,  0.005f, 490.0f, true,  false, false, "烟花: 爆炸下落+闪烁"},
};
static const int s_numTests = sizeof(s_tests) / sizeof(s_tests[0]);

// 计算角度差（处理±π回绕），返回 [-π, π]
static float angleDiff(float a, float b) {
    float d = a - b;
    while (d > 3.14159265f) d -= 6.2831853f;
    while (d < -3.14159265f) d += 6.2831853f;
    return d;
}

void runAutoTest(double curTime) {
    if (!s_autoTest) return;
    if (s_glCtx) glfwMakeContextCurrent(s_glCtx);
    auto& v = g_viewer;

    if (s_phase == 0) {
        if (!particles::g_particleSystem || !particles::g_particleTextures) return;
        if (!particles::g_particleSystem->isReady()) return;
        s_phase = 1;
    }
    if (s_phase != 1) return;

    std::string logPath = testOutDir() + "\\particle_physics_log.txt";
    FILE* f = fopen(logPath.c_str(), "w");
    if (!f) { dbgPrint("[physics-test] Cannot open: %s\n", logPath.c_str()); v.shouldExit = true; return; }

    const int SCREEN_W = 512, SCREEN_H = 512;
    const int STEPS = 300;
    const float DT = 1.0f / 60.0f;

    fprintf(f, "========== 单粒子物理轨迹测试 ==========\n");
    fprintf(f, "方法: 发射单粒子, 每帧从GPU SSBO读取完整状态(pos/vel/rotation)\n");
    fprintf(f, "世界: +Y=上, -Y=下. 下落=posY减小, 上升=posY增大.\n");
    fprintf(f, "步数: %d (%.1fs @ 60fps)\n\n", STEPS, STEPS*DT);

    int totalPass = 0, totalFail = 0;

    for (int ti = 0; ti < s_numTests; ti++) {
        const PhysTest& pt = s_tests[ti];

        // 环境设置
        particles::g_particleSystem->setScreenSize(SCREEN_W, SCREEN_H);
        particles::g_particleSystem->clearEmitters();
        particles::Environment& env = particles::g_particleSystem->getEnvironment();
        env.windBaseX = 0; env.windBaseY = 0; env.windBaseZ = 0;
        env.windTurbulence = 0.5f;
        env.windScale = 0.1f; env.windTimeScale = 0.3f;
        env.groundY = -(float)SCREEN_H; env.groundBounce = 0.0f;
        env.boundMinX = -(float)SCREEN_W*3; env.boundMaxX = (float)SCREEN_W*3;
        env.boundMinY = -(float)SCREEN_H*3; env.boundMaxY = (float)SCREEN_H*3;
        env.boundMinZ = -2000; env.boundMaxZ = 2000;
        env.time = 0; env.viewDeltaX = 0; env.viewDeltaY = 0;

        particles::g_particleSystem->killAllParticles();

        // 发射粒子
        float startY = SCREEN_H * 0.3f;
        particles::EmitterConfig e;
        e.type = (particles::ParticleType)pt.type;
        e.shape = particles::EmitterShape::Point;
        e.posX = 0; e.posY = startY; e.posZ = 0;
        e.emitRate = 120.0f; e.maxParticles = 2;
        e.dirY = -1.0f;
        particles::g_particleSystem->addEmitter(e);
        particles::g_particleSystem->update(DT);
        particles::g_particleSystem->clearEmitters();

        // 追踪
        std::vector<TrajPt> traj;
        for (int step = 0; step < STEPS; step++) {
            float pd[20] = {};
            int pidx = particles::g_particleSystem->readFirstAliveParticle(pd, 0);
            TrajPt t;
            if (pidx >= 0 && pd[7] > 0.0f) {
                t.px=pd[0]; t.py=pd[1]; t.pz=pd[2];
                t.vx=pd[4]; t.vy=pd[5]; t.vz=pd[6];
                t.life=pd[7]; t.roll=pd[8]; t.pitch=pd[9];
                t.pitchVel=pd[12]; t.yawVel=pd[15]; // angVel.x=pitchVel, angVel.w=yawVel
            } else {
                t.px=t.py=t.pz=9999.f; t.vx=t.vy=t.vz=0;
                t.life=0; t.roll=0; t.pitch=0; t.pitchVel=0; t.yawVel=0;
            }
            traj.push_back(t);
            particles::g_particleSystem->update(DT);
        }

        // ========== 分析 ==========
        fprintf(f, "\n--- [%02d] %s: %s ---\n", ti, pt.name, pt.desc);
        fprintf(f, "    gravity=%.0f drag=%.4f Vt=%.0f\n", pt.gravity, pt.drag, pt.expectedVt);

        int firstAlive = -1, lastAlive = -1, aliveCount = 0;
        for (int i = 0; i < (int)traj.size(); i++) {
            if (traj[i].life > 0) {
                if (firstAlive < 0) firstAlive = i;
                lastAlive = i; aliveCount++;
            }
        }

        // 打印轨迹(每0.5s)
        fprintf(f, "    轨迹(每0.5s):\n");
        for (int i = 0; i < (int)traj.size(); i += 30) {
            auto& t = traj[i];
            if (t.life > 0) {
                fprintf(f, "      t=%4.1f  pos=(%7.1f,%7.1f,%6.1f)  vel=(%7.1f,%7.1f,%6.1f)  pitch=%+5.2f(pv=%+5.1f)  roll=%+5.2f(yv=%+5.1f)  life=%.1f\n",
                        i*DT, t.px, t.py, t.pz, t.vx, t.vy, t.vz,
                        t.pitch, t.pitchVel, t.roll, t.yawVel, t.life);
            } else {
                fprintf(f, "      t=%4.1f  DEAD\n", i*DT);
            }
        }

        bool pass = true;
        std::string failReason;

        if (firstAlive < 0) {
            pass = false; failReason = "粒子从未存活";
        } else {
            float earlyY = traj[firstAlive].py, lateY = traj[lastAlive].py;
            float duration = (lastAlive - firstAlive) * DT;
            fprintf(f, "    存活: %d帧 (%.1fs), Y: %.1f→%.1f\n", aliveCount, duration, earlyY, lateY);

            // --- 下落/上升方向 ---
            if (pt.shouldFall) {
                float fall = earlyY - lateY;
                fprintf(f, "    下落: %.1f px", fall);
                if (fall < 5.0f) { pass = false; failReason += "未下落 "; }
                else fprintf(f, " ✓");
                fprintf(f, "\n");
            }
            if (pt.shouldRise) {
                float rise = lateY - earlyY;
                fprintf(f, "    上升: %.1f px", rise);
                if (rise < 5.0f) { pass = false; failReason += "未上升 "; }
                else fprintf(f, " ✓");
                fprintf(f, "\n");
            }

            // --- 终端速度估算 ---
            if (pt.shouldFall && pt.expectedVt > 0) {
                // 只取粒子真正在下落的阶段(vy < -5), 排除地面停止阶段
                std::vector<float> fallVys;
                for (int i = firstAlive; i <= lastAlive; i++) {
                    if (traj[i].life > 0 && traj[i].vy < -5.0f)
                        fallVys.push_back(fabsf(traj[i].vy));
                }
                if (fallVys.size() > 5) {
                    // 取中位数(排除加速阶段和碰撞后噪声)
                    std::sort(fallVys.begin(), fallVys.end());
                    float estVt = fallVys[fallVys.size() / 2];
                    fprintf(f, "    终端速度: 估算=%.0f px/s (理论Vt=%.0f, 采样%d帧)", estVt, pt.expectedVt, (int)fallVys.size());
                    if (estVt < pt.expectedVt * 0.2f) {
                        pass = false;
                        char b[128]; snprintf(b,sizeof(b),"终端速度过低(%.0f vs %.0f) ",estVt,pt.expectedVt);
                        failReason += b;
                    } else fprintf(f, " ✓");
                    fprintf(f, "\n");
                }
            }

            // --- 空气动力学: pitch翻滚 ---
            if (pt.hasAero && aliveCount > 20) {
                float pMin=1e9f, pMax=-1e9f;
                int crossZero=0, crossPi=0;
                float prev=traj[firstAlive].pitch;
                for (int i=firstAlive+1; i<=lastAlive; i++) {
                    if (traj[i].life<=0) continue;
                    pMin=std::min(pMin,traj[i].pitch);
                    pMax=std::max(pMax,traj[i].pitch);
                    // 过零(符号翻转)
                    if ((prev>0.2f&&traj[i].pitch<-0.2f)||(prev<-0.2f&&traj[i].pitch>0.2f)) crossZero++;
                    // 过π(翻面)
                    float ad = angleDiff(traj[i].pitch, prev);
                    if (fabsf(ad) > 2.0f) crossPi++;
                    prev = traj[i].pitch;
                }
                float pRange = pMax - pMin;
                fprintf(f, "    翻滚: pitch=[%+.2f,%+.2f] Δ=%.2f 过零%d次 过π%d次",
                        pMin,pMax,pRange,crossZero,crossPi);
                if (crossZero > 0 || crossPi > 0) fprintf(f, " ✓");
                else if (pRange < 1.5f) { pass = false; failReason += "无翻滚 "; }
                fprintf(f, "\n");

                // --- roll旋转(yaw投影到roll) ---
                float rMin=1e9f, rMax=-1e9f;
                for (int i=firstAlive; i<=lastAlive; i++) {
                    if (traj[i].life<=0) continue;
                    rMin=std::min(rMin,traj[i].roll);
                    rMax=std::max(rMax,traj[i].roll);
                }
                float rRange = rMax - rMin;
                fprintf(f, "    Roll旋转: roll=[%+.2f,%+.2f] Δ=%.2f", rMin,rMax,rRange);
                if (rRange > 1.0f) fprintf(f, " ✓");
                fprintf(f, "\n");
            }

            // --- 横向飘移 (湍流drift) ---
            if (pt.hasAero && aliveCount > 20) {
                float startX=traj[firstAlive].px;
                float maxX=0;
                for (int i=firstAlive; i<=lastAlive; i++) {
                    if (traj[i].life>0) maxX=std::max(maxX, fabsf(traj[i].px-startX));
                }
                fprintf(f, "    飘移: |ΔX|max=%.1f px", maxX);
                if (maxX > 3.0f) fprintf(f, " ✓");
                else if (maxX < 0.5f) fprintf(f, " ⚠弱");
                fprintf(f, "\n");

                // --- Z轴3D位移 ---
                float startZ=traj[firstAlive].pz;
                float maxZ=0;
                for (int i=firstAlive; i<=lastAlive; i++) {
                    if (traj[i].life>0) maxZ=std::max(maxZ, fabsf(traj[i].pz-startZ));
                }
                fprintf(f, "    3D深度: |ΔZ|max=%.1f px\n", maxZ);
            }

            // --- 间歇性下落检测 (朝向相关阻力产生快-慢-快-慢) ---
            if (pt.hasAero && pt.shouldFall && aliveCount > 40) {
                // 只取真正在下落的帧(vy < -10)
                std::vector<float> fallVys;
                for (int i = firstAlive; i <= lastAlive; i++) {
                    if (traj[i].life > 0 && traj[i].vy < -10.0f)
                        fallVys.push_back(fabsf(traj[i].vy));
                }
                if (fallVys.size() > 10) {
                    float meanVy=0; for(float v:fallVys) meanVy+=v; meanVy/=fallVys.size();
                    float varVy=0; for(float v:fallVys){float d=v-meanVy;varVy+=d*d;} 
                    float stdVy = sqrtf(varVy/fallVys.size());
                    float cv = meanVy > 0.1f ? stdVy/meanVy : 0;
                    fprintf(f, "    间歇性: |vy|均值=%.0f std=%.0f CV=%.2f", meanVy, stdVy, cv);
                    // CV>0.15说明速度有明显波动=间歇性下落
                    if (cv > 0.1f) fprintf(f, " ✓间歇性下落");
                    fprintf(f, "\n");
                }
            }

            // --- pitchVel振荡频率分析 ---
            if (pt.hasAero && aliveCount > 30) {
                int posCnt=0, negCnt=0;
                for (int i=firstAlive; i<=lastAlive; i++) {
                    if (traj[i].life<=0) continue;
                    if (traj[i].pitchVel > 0.5f) posCnt++;
                    else if (traj[i].pitchVel < -0.5f) negCnt++;
                }
                fprintf(f, "    pitchVel: 正方向%d帧 负方向%d帧", posCnt, negCnt);
                if (posCnt > 3 && negCnt > 3) fprintf(f, " ✓双向旋转");
                else if (posCnt + negCnt < 3) fprintf(f, " ⚠旋转太弱");
                fprintf(f, "\n");
            }
        }

        fprintf(f, "    结果: %s%s\n", pass?"✓PASS":"✗FAIL", pass?"":(" — "+failReason).c_str());
        if (pass) totalPass++; else totalFail++;

        particles::g_particleSystem->clearEmitters();
        particles::g_particleSystem->killAllParticles();
    }

    fprintf(f, "\n========== 总结 ==========\n");
    fprintf(f, "通过: %d/%d  失败: %d\n", totalPass, s_numTests, totalFail);
    fclose(f);

    dbgPrint("[physics-test] %s  %d PASS, %d FAIL\n", logPath.c_str(), totalPass, totalFail);
    fflush(stderr);
    v.shouldExit = true;
    s_phase = 99;
}
