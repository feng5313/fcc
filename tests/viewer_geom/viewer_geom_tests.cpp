// ============================================================================
// tests/viewer_geom — 帧几何映射纯逻辑单测(#3117 优化15 试点域配套)
// 零依赖(viewer_geom.h 仅 cmath)；断言与 legacy cursor_cross imgToScreen
// 公式等价(平移∘旋转∘缩放, T*R*S 同源)。
// ============================================================================
#include <cmath>
#include <cstdio>

#include "viewer_geom.h"

static int g_pass = 0, g_fail = 0;

static void check(bool cond, const char* what) {
    if (cond) ++g_pass;
    else { ++g_fail; printf("FAIL: %s\n", what); }
}

static bool near(float a, float b, float eps = 1e-4f) {
    return std::fabs(a - b) <= eps;
}

int main() {
    // 1) 图片中心 → 屏幕中心+offset（任意旋转下不变）
    ViewerFrameGeom g;
    g.screenW = 1920; g.screenH = 1080;
    g.baseW = 800; g.baseH = 600;
    g.scale = 1.0f; g.offsetX = 30; g.offsetY = -40;
    for (int rot = 0; rot < 360; rot += 90) {
        g.rotation = rot;
        float sx, sy;
        viewerGeomImageToScreen(g, 400.f, 300.f, sx, sy);
        check(near(sx, 960 + 30) && near(sy, 540 - 40), "center maps to screen center+offset");
    }

    // 2) 无旋转: 图片左上角 → 中心 - base*scale/2
    g.rotation = 0;
    float sx, sy;
    viewerGeomImageToScreen(g, 0.f, 0.f, sx, sy);
    check(near(sx, 990 - 400) && near(sy, 500 - 300), "top-left at rot0");
    viewerGeomImageToScreen(g, 800.f, 600.f, sx, sy);
    check(near(sx, 990 + 400) && near(sy, 500 + 300), "bottom-right at rot0");

    // 3) 旋转90°: 宽高互换(图片左上角落到屏幕上方另一侧)
    g.rotation = 90;
    viewerGeomImageToScreen(g, 0.f, 0.f, sx, sy);
    // u=-0.5,v=-0.5; rot90: ru = u*0 - v*1 = 0.5 ; rv = u*1 + v*0 = -0.5
    check(near(sx, 990 + 0.5 * 800) && near(sy, 500 - 0.5 * 600), "top-left at rot90");

    // 4) 缩放线性: scale=2 → 偏移量翻倍
    g.rotation = 0; g.scale = 2.0f;
    viewerGeomImageToScreen(g, 800.f, 600.f, sx, sy);
    check(near(sx, 990 + 800) && near(sy, 500 + 600), "scale2 doubles extent");

    // 5) base<=0: 该轴归一化取 0 → 落画布中心(不炸、不除零)
    ViewerFrameGeom z;
    z.screenW = 1000; z.screenH = 700; z.baseW = 0; z.baseH = 0;
    viewerGeomImageToScreen(z, 123.f, 456.f, sx, sy);
    check(near(sx, 500) && near(sy, 350), "zero base falls to canvas center");

    // 6) rotated90 判定
    g.rotation = 270;
    check(g.rotated90(), "rotated90 true for 270");
    g.rotation = 180;
    check(!g.rotated90(), "rotated90 false for 180");

    printf("viewer_geom tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
