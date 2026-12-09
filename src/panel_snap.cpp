// ============================================================================
// panel_snap.cpp — 统一浮动面板吸附管理器实现 (#2603)
// 见 panel_snap.h 头注释: 行为规范与接入方式。
// ============================================================================
#include "panel_snap.h"
#include "viewer.h"
#include "cache_paths.h" // fccExeDir()
#include "log.h"         // LOGW(吸附持久化写盘失败诊断)
#include "photo_editor/editor.h" // (#2957 #15079) 编辑器画布屏幕矩形(旋转/翻转口径)

#include "imgui_internal.h" // GImGui / GetCurrentWindowRead (拖动检测)

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h> // MultiByteToWideChar (UTF-8 路径文件流, 同 curve.cpp 惯例)
#endif

namespace psnap {

// 磁吸/解除阈值: 拖动中面板边缘距图片边缘 ≤ 此值时吸附, 拖离此值解除
static constexpr float kSnapThreshold = 20.0f;
// 打开后精修对齐帧数 (AlwaysAutoResize 需数帧才收敛到真实尺寸)
static constexpr int kSettleFrames = 3;

// ── 吸附边持久化: {exeDir}/panel_snap.json — {"version":1,"面板名":{"x":1,"y":3}} ──
// 记住各面板最后吸附的图片上/下/左/右边缘, 面板隐藏→显示时(含进程重启后)
// 在持久化吸附边显示; 记录为(0,0)=上次自由态 → 回 OpenCfg 默认。
// P7: version 键占位(缺失=v1 历史档); 未来更高版本的文件不被本版降级覆盖。
static constexpr int kPanelSnapVersion = 1;
static std::string persistPath() { return fccExeDir() + "\\panel_snap.json"; }

// Windows UTF-8 路径文件流 (exeDir 可能含非 ASCII 用户名, 同 curve.cpp 惯例)
static std::ifstream openPersistIfstream(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return std::ifstream();
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    return std::ifstream(wpath);
#else
    return std::ifstream(path);
#endif
}

static std::ofstream openPersistOfstream(const std::string& path) {
#ifdef _WIN32
    int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wlen <= 1) return std::ofstream();
    std::wstring wpath(wlen - 1, 0);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wpath.data(), wlen);
    SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
    return std::ofstream(wpath);
#else
    return std::ofstream(path);
#endif
}

static nlohmann::json& persistCache() { // 进程内整份缓存(首读常驻, 写时读改写)
    static nlohmann::json j = [] {
        std::ifstream f = openPersistIfstream(persistPath());
        if (!f) return nlohmann::json::object();
        try { nlohmann::json t; f >> t; return t.is_object() ? t : nlohmann::json::object(); }
        catch (...) { return nlohmann::json::object(); }
    }();
    return j;
}

static bool loadPersistedSnap(const char* name, int& sx, int& sy) {
    auto& j = persistCache();
    auto it = j.find(name);
    if (it == j.end() || !it->is_object()) return false;
    auto x = it->find("x"), y = it->find("y");
    if (x == it->end() || y == it->end() || !x->is_number() || !y->is_number()) return false;
    sx = x->get<int>(); sy = y->get<int>();
    return true;
}

static void savePersistedSnap(const char* name, int sx, int sy) {
    if (!name) return;
    auto& j = persistCache();
    j[name] = { {"x", sx}, {"y", sy} };
    // P7: 落章 version(缺失/损坏才写, 未来更高版本不降级)
    if (!j.contains("version") || !j["version"].is_number_integer() ||
        j["version"].get<int>() < kPanelSnapVersion)
        j["version"] = kPanelSnapVersion;
    try {
        std::ofstream f = openPersistOfstream(persistPath());
        if (f) f << j.dump(1);
    } catch (...) {
        // 写盘失败: 保留内存缓存, 下次吸附变化再试
        LOGW("[panel_snap] savePersistedSnap 写盘失败(%s, 保留内存缓存)\n", name);
    }
}

void imageRect(float& l, float& t, float& r, float& b) {
    const ViewerState& v = g_viewer;
    float sw = v.screenW > 0 ? v.screenW : 1920.0f;
    float sh = v.screenH > 0 ? v.screenH : 1080.0f;
    // (#2957 #15089) 统一口径 viewerImageAreaScreen(编辑器态=画布屏幕rect含文档
    // 画布旋转/翻转标记, 看图态=viewer旋转包围盒); 未加载图片 → 回退全屏
    if (viewerImageAreaScreen(l, t, r, b)) return;
    l = 0; t = 0; r = sw; b = sh;
}

void clampToScreen(float& x, float& y, float w, float h) {
    const ViewerState& v = g_viewer;
    float sw = v.screenW > 0 ? v.screenW : 1920.0f;
    float sh = v.screenH > 0 ? v.screenH : 1080.0f;
    const float m = 8.0f;
    float maxX = (std::max)(m, sw - w - m);
    float maxY = (std::max)(m, sh - h - m);
    if (x < m) x = m;
    if (y < m) y = m;
    if (x > maxX) x = maxX;
    if (y > maxY) y = maxY;
}

// 吸附对的目标坐标 (相邻对1/2计间隙; 同侧对3/4精确对齐)
static float targetXForSnap(int snap, float w, float gapX,
                            float imgL, float imgR, float freeX) {
    switch (snap) {
    case 1: return imgR + gapX;          // 面板左缘→图片右缘
    case 2: return imgL - gapX - w;      // 面板右缘→图片左缘
    case 3: return imgL;                 // 面板左缘→图片左缘
    case 4: return imgR - w;             // 面板右缘→图片右缘
    default: return freeX;
    }
}
static float targetYForSnap(int snap, float h, float gapY,
                            float imgT, float imgB, float freeY) {
    switch (snap) {
    case 1: return imgB + gapY;          // 面板顶缘→图片底缘
    case 2: return imgT - gapY - h;      // 面板底缘→图片顶缘
    case 3: return imgT;                 // 面板顶缘→图片顶缘
    case 4: return imgB - h;             // 面板底缘→图片底缘
    default: return freeY;
    }
}

// 用户是否正在拖动(移动)指定窗口。标题栏按下时 MovingWindow 即本窗口;
// 空白背景/子区域按下时 ImGui 把被点中的子窗口存入 MovingWindow、由其
// RootWindow 承担移动, 故须按 RootWindow 归一比较(弹窗 RootWindow=自身,
// 不会误判)。漏判会让吸附跟随把窗口钉住、无法从背景拖动 (#2803)。
bool userMovingWindow(ImGuiWindow* win) {
    ImGuiWindow* mw = GImGui->MovingWindow;
    return win && mw && (mw == win || mw->RootWindow == win);
}

// 用户是否正在拖拽 resize 指定窗口 (右下/左下 grip 或四边)。
// ImGui 原生 resize = 鼠标绝对定位 + 对侧固定; 此时本管理器必须让位, 不得干预位置。
bool userResizingWindow(ImGuiWindow* win) {
    if (!win) return false;
    ImGuiContext& g = *GImGui;
    if (win->ResizeBorderHeld != -1) return true; // 边缘拖拽中 (Begin 内已更新)
    ImGuiID grip0 = ImGui::GetWindowResizeCornerID(win, 0);
    ImGuiID grip1 = ImGui::GetWindowResizeCornerID(win, 1);
    ImGuiID bordL = ImGui::GetWindowResizeBorderID(win, ImGuiDir_Left);
    ImGuiID bordR = ImGui::GetWindowResizeBorderID(win, ImGuiDir_Right);
    ImGuiID bordU = ImGui::GetWindowResizeBorderID(win, ImGuiDir_Up);
    ImGuiID bordD = ImGui::GetWindowResizeBorderID(win, ImGuiDir_Down);
    return g.ActiveId == grip0 || g.ActiveId == grip1 ||
           g.ActiveId == bordL || g.ActiveId == bordR ||
           g.ActiveId == bordU || g.ActiveId == bordD;
}

// 拖动中: 按面板当前边缘与图片边缘距离, 每轴取最近一对判定吸附。
// 吸附=面板贴在图片的边段上, 边段仅存在于图片投影范围内:
// X 轴吸附(贴左右缘)要求面板与图片的 Y 投影重叠, Y 轴吸附(贴上下缘)要求 X 投影重叠。
// 面板被拖离图片投影范围后, 残留的另一轴吸附同步解除, 不再跟随图片。
static void detectSnap(float px, float py, float w, float h,
                       float imgL, float imgT, float imgR, float imgB,
                       float gapX, float gapY,
                       int& outSnapX, int& outSnapY,
                       float& outX, float& outY) {
    float pL = px, pR = px + w, pT = py, pB = py + h;
    outSnapX = 0; outSnapY = 0;
    outX = px; outY = py;

    float yTol = kSnapThreshold + gapY;   // Y 投影重叠容差(含吸附间隙)
    float xTol = kSnapThreshold + gapX;
    bool yOverlap = (pB >= imgT - yTol) && (pT <= imgB + yTol);
    bool xOverlap = (pR >= imgL - xTol) && (pL <= imgR + xTol);

    float bestDX = kSnapThreshold + 1.0f;
    if (yOverlap) {
        if (std::abs(pL - (imgR + gapX)) < bestDX) {
            bestDX = std::abs(pL - (imgR + gapX)); outX = imgR + gapX; outSnapX = 1;
        }
        if (std::abs(pR - (imgL - gapX)) < bestDX) {
            bestDX = std::abs(pR - (imgL - gapX)); outX = imgL - gapX - w; outSnapX = 2;
        }
        if (std::abs(pL - imgL) < bestDX) {
            bestDX = std::abs(pL - imgL); outX = imgL; outSnapX = 3;
        }
        if (std::abs(pR - imgR) < bestDX) {
            bestDX = std::abs(pR - imgR); outX = imgR - w; outSnapX = 4;
        }
    }

    float bestDY = kSnapThreshold + 1.0f;
    if (xOverlap) {
        if (std::abs(pT - (imgB + gapY)) < bestDY) {
            bestDY = std::abs(pT - (imgB + gapY)); outY = imgB + gapY; outSnapY = 1;
        }
        if (std::abs(pB - (imgT - gapY)) < bestDY) {
            bestDY = std::abs(pB - (imgT - gapY)); outY = imgT - gapY - h; outSnapY = 2;
        }
        if (std::abs(pT - imgT) < bestDY) {
            bestDY = std::abs(pT - imgT); outY = imgT; outSnapY = 3;
        }
        if (std::abs(pB - imgB) < bestDY) {
            bestDY = std::abs(pB - imgB); outY = imgB - h; outSnapY = 4;
        }
    }
}

void frame(Ctx& s, const OpenCfg& cfg) {
    float imgL, imgT, imgR, imgB;
    imageRect(imgL, imgT, imgR, imgB);
    // 图片左/上缘本帧位移: 吸附面板自由轴跟随图片用; 首帧无上帧参照视为 0,
    // 避免从未初始化参照跳变
    float imgDL = 0, imgDT = 0;
    if (s.imgRefValid) {
        imgDL = imgL - s.prevImgL;
        imgDT = imgT - s.prevImgT;
    }
    s.imgRefValid = true;
    s.prevImgL = imgL;
    s.prevImgT = imgT;

    // ── 打开首帧: 按吸附对(持久化吸附边 > OpenCfg默认)或自由坐标定位 ──
    if (!s.wasOpen) {
        s.wasOpen = true;
        s.settle = kSettleFrames;
        s.persistKey = cfg.name;
        if (s.keepPosAcrossReopen && s.geomValid)
            return; // 保留用户位置与吸附关系(已吸附时由settle帧重新对齐)
        s.snapX = cfg.snapX;
        s.snapY = cfg.snapY;
        // 持久化吸附边优先于默认: 记住面板最后吸附的图片边缘
        // (记录(0,0)=上次自由态 → 无边可恢复 → 仍用默认)
        if (cfg.name) {
            int px, py;
            if (loadPersistedSnap(cfg.name, px, py) && (px || py)) {
                s.snapX = px; s.snapY = py;
            }
        }
        float w = s.geomValid ? s.size.x : cfg.estW;
        float h = s.geomValid ? s.size.y : cfg.estH;
        float fx = cfg.freeX, fy = cfg.freeY;
        if (fx < -1e8f) fx = imgL; // 自由轴未指定 → 图片左上角兜底
        if (fy < -1e8f) fy = imgT;
        float x = s.snapX ? targetXForSnap(s.snapX, w, s.gapX, imgL, imgR, fx)
                          : fx;
        float y = s.snapY ? targetYForSnap(s.snapY, h, s.gapY, imgT, imgB, fy)
                          : fy;
        clampToScreen(x, y, w, h);
        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
        return;
    }

    float w = s.geomValid ? s.size.x : cfg.estW;
    float h = s.geomValid ? s.size.y : cfg.estH;

    // ── 打开后前N帧: 用实际尺寸精修对齐(自适应高度收敛) ──
    if (s.settle > 0) {
        s.settle--;
        if (s.snapX || s.snapY) {
            float x = s.snapX ? targetXForSnap(s.snapX, w, s.gapX, imgL, imgR, s.pos.x)
                              : s.pos.x;
            float y = s.snapY ? targetYForSnap(s.snapY, h, s.gapY, imgT, imgB, s.pos.y)
                              : s.pos.y;
            clampToScreen(x, y, w, h);
            ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
        }
        return;
    }

    // ── 用户拖拽 resize 中: 让位 ImGui 原生 resize (鼠标侧跟随/对侧固定)。
    //    若仍按吸附边 SetNextWindowPos, 会与 ImGui 的鼠标绝对定位每帧互相覆盖:
    //    尺寸逐帧漂移、对侧持续移动、鼠标抓的角不跟手 (#2651)。
    //    松手后 (resizingLast=false) 下一帧自动恢复吸附对齐(用新尺寸) ──
    if (s.resizingLast)
        return;

    // ── 用户拖动中: 只动面板不动图片; 磁吸/解除每帧重判 ──
    // (ImGui 拖拽=窗口位置跟随鼠标绝对定位, 本帧位置=上帧位置+鼠标增量)
    if (s.movingLast) {
        const ImVec2& md = ImGui::GetIO().MouseDelta;
        // 未吸附基准逐帧累积鼠标位移; 吸附仅决定本帧显示位置。
        // 拖离吸附(位移累积超过阈值)后 snap=0 → 回到自由鼠标跟随位置。
        if (!s.dragActive) {
            s.dragActive = true;
            s.dragBaseX = s.pos.x;
            s.dragBaseY = s.pos.y;
        }
        s.dragBaseX += md.x;
        s.dragBaseY += md.y;
        int nx, ny;
        float sx, sy;
        detectSnap(s.dragBaseX, s.dragBaseY, w, h, imgL, imgT, imgR, imgB,
                   s.gapX, s.gapY, nx, ny, sx, sy);
        s.snapX = nx;
        s.snapY = ny;
        clampToScreen(sx, sy, w, h); // 近边缘→对齐; 拖离→自由(仅夹屏)
        ImGui::SetNextWindowPos(ImVec2(sx, sy), ImGuiCond_Always);
        return;
    }

    // ── 已吸附且未被拖动: 同帧实时跟随图片移动/缩放 (零延迟) ──
    // 吸附轴精确贴边; 自由轴按图片左/上缘本帧位移跟随 — 吸附后与图片
    // 绑定相对位置, 双轴随图片移动, 不再仅吸附轴单轴跟随 (#2803)
    if (s.snapX || s.snapY) {
        float x = s.snapX ? targetXForSnap(s.snapX, w, s.gapX, imgL, imgR, s.pos.x)
                          : s.pos.x + imgDL;
        float y = s.snapY ? targetYForSnap(s.snapY, h, s.gapY, imgT, imgB, s.pos.y)
                          : s.pos.y + imgDT;
        clampToScreen(x, y, w, h); // 不被图片带出屏幕, 保持吸附关系
        ImGui::SetNextWindowPos(ImVec2(x, y), ImGuiCond_Always);
    }
    // 未吸附且未拖动: 自由位置不干预 (底缘锚定/兜底夹屏在 end() 处理)
}

void end(Ctx& s) {
    // 用户是否正在拖动本面板 (NewFrame 已定 MovingWindow, 任意时点可查)
    ImGuiWindow* win = ImGui::GetCurrentWindowRead();
    s.movingLast = userMovingWindow(win);
    if (!s.movingLast) s.dragActive = false; // 松手: 下帧拖动重新以实际位置为基准
    s.resizingLast = userResizingWindow(win); // 供下帧 frame() 让位原生 resize

    ImVec2 pos = ImGui::GetWindowPos();
    ImVec2 size = ImGui::GetWindowSize();

    // 未吸附时内容高度变化(展开/折叠): 底缘锚定不遮下方。
    // 用户拖拽 resize 改高度不属于内容自适应 — 拖动侧须跟随鼠标, 不得反转锚定 (#2651)
    if (!s.movingLast && !s.resizingLast && !s.snapX && !s.snapY && s.anchorBottom && s.geomValid &&
        std::abs(size.y - s.lastH) > 0.5f) {
        float x = pos.x;
        float y = s.lastBottom - size.y;
        clampToScreen(x, y, size.x, size.y);
        ImGui::SetWindowPos(ImVec2(x, y));
        pos = ImGui::GetWindowPos();
    }

    // 兜底: 任何路径面板都完整落在屏幕内
    {
        float x = pos.x, y = pos.y;
        clampToScreen(x, y, size.x, size.y);
        if (std::abs(x - pos.x) > 0.5f || std::abs(y - pos.y) > 0.5f)
            ImGui::SetWindowPos(ImVec2(x, y));
    }

    s.pos = ImGui::GetWindowPos();
    s.size = ImGui::GetWindowSize();
    s.geomValid = true;
    s.lastH = s.size.y;
    s.lastBottom = s.pos.y + s.size.y;

    // 吸附边持久化: 吸附对变化即落盘(默认吸附/拖动磁吸/解除都算, 极低频)
    if (s.persistKey && (s.snapX != s.persistedSX || s.snapY != s.persistedSY)) {
        s.persistedSX = s.snapX;
        s.persistedSY = s.snapY;
        savePersistedSnap(s.persistKey, s.snapX, s.snapY);
    }
}

void close(Ctx& s) {
    // 会话状态清零; 配置字段(间隙/锚定/记忆开关)始终保留,
    // keepPosAcrossReopen=true 时几何与吸附关系一并保留(重开继续跟随)。
    const bool keep = s.keepPosAcrossReopen;
    Ctx fresh;
    fresh.gapX = s.gapX;
    fresh.gapY = s.gapY;
    fresh.anchorBottom = s.anchorBottom;
    fresh.keepPosAcrossReopen = s.keepPosAcrossReopen;
    if (keep) {
        fresh.pos = s.pos; fresh.size = s.size; fresh.geomValid = s.geomValid;
        fresh.snapX = s.snapX; fresh.snapY = s.snapY;
        fresh.lastH = s.lastH; fresh.lastBottom = s.lastBottom;
    }
    s = fresh;
}

// ── (#3070 F7) 单向宽度模式: 行内在需求宽累加器(见 panel_snap.h 模式说明) ────────
namespace {
struct DemandBucket { float prev = 0.f, cur = 0.f; };
std::map<std::string, DemandBucket> g_demand;   // 窗口名 → 内在需求宽(逐帧换桶)
}  // namespace

void noteDemand(float w) {
    if (!(w > 0.f)) return;
    ImGuiWindow* win = ImGui::GetCurrentWindowRead();
    if (!win) return;
    // 行可能在 child 窗口内渲染, 但撑宽的是根面板 → 归到 RootWindow
    ImGuiWindow* root = win->RootWindow ? win->RootWindow : win;
    float& cur = g_demand[root->Name].cur;
    if (w > cur) cur = w;
}

float demandPrev(const char* winName) {
    if (!winName) return 0.f;
    auto it = g_demand.find(winName);
    return it == g_demand.end() ? 0.f : it->second.prev;
}

// 需求桶换帧(prev=cur, cur=0)挂在通用 UI 自动化每帧快照里(uia::snapshotWindows 之后
// 由 snapshotAdvance 调用): 本帧各行登记的 cur 到下一帧才可被 demandPrev 读到 →
// 面板宽与需求互不牵引(单向), 且需求变化单帧收敛(不像 ε 那样逐帧累加)。
void advanceDemand() {
    for (auto& kv : g_demand) { kv.second.prev = kv.second.cur; kv.second.cur = 0.f; }
}


} // namespace psnap
