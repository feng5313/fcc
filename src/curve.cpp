#include "curve.h"
#include "config.h"
#include "image_meta.h"
#include "log.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// 访问程序内嵌 icc.jpg 的数据 (定义在 icc_jpg.h, 由 plugin_host.cpp 提供)
// 用于音乐模式下从内嵌默认封面读取线框元数据
namespace icc_embedded {
    const unsigned char* jpgData();
    size_t jpgSize();
}

// 访问当前音乐内嵌封面的原始编码数据 (由 plugin_host.cpp 提供)
// 用于音乐模式下从内嵌封面图片(如ID3v2/FLAC中提取的JPEG/PNG)读取线框元数据
namespace music_cover_meta {
    bool getRawData(const uint8_t** outData, size_t* outSize);
}

namespace fs = std::filesystem;

// ============================================================================
// 全局实例
// ============================================================================

OverlayState g_overlay;

// ============================================================================
// OverlayState 方法
// ============================================================================

void OverlayState::setCurrentImage(const std::string &path) {
  resetInteraction();
  // Normalize path separators for consistent key matching
  std::string normPath = path;
  for (auto &c : normPath)
    if (c == '\\')
      c = '/';
  if (currentImage != normPath) {
    currentImage = normPath;
    load(normPath); // load() 会恢复 undoStack/redoStack
  }
}

bool OverlayState::addCurveFromFreehand(
    const std::vector<ImVec2> &normalizedPoints, int numAnchors) {
  if (normalizedPoints.size() < 3)
    return false;
  std::vector<ImVec2> anchors = fitAnchors(normalizedPoints, numAnchors);
  if (anchors.size() >= 3) {
    pushUndo();
    currentCurves().push_back(BezierCurve{anchors});
    save(currentImage);
    return true;
  }
  return false;
}

void OverlayState::deleteCurrentCurves() {
  auto &curves = currentCurves();
  if (!curves.empty()) {
    pushUndo();
    curves.clear();
    save(currentImage);
  }
}

void OverlayState::deleteCurve(int curveIdx) {
  auto &curves = currentCurves();
  if (curveIdx >= 0 && curveIdx < (int)curves.size()) {
    pushUndo();
    curves.erase(curves.begin() + curveIdx);
    save(currentImage);
  }
}

// ============================================================================
// Undo/Redo
// ============================================================================

void OverlayState::pushUndo() {
  if (currentImage.empty())
    return;
  undoStack.push_back(currentCurves()); // snapshot
  if (undoStack.size() > MAX_UNDO)
    undoStack.erase(undoStack.begin());
  redoStack.clear(); // new action invalidates redo history
}

bool OverlayState::undo() {
  if (undoStack.empty())
    return false;
  // Save current state to redo
  redoStack.push_back(currentCurves());
  // Restore from undo
  currentCurves() = std::move(undoStack.back());
  undoStack.pop_back();
  save(currentImage);
  return true;
}

bool OverlayState::redo() {
  if (redoStack.empty())
    return false;
  // Save current state to undo
  undoStack.push_back(currentCurves());
  // Restore from redo
  currentCurves() = std::move(redoStack.back());
  redoStack.pop_back();
  save(currentImage);
  return true;
}

// ============================================================================
// 复制/粘贴/剪切
// ============================================================================

void OverlayState::copyCurves() {
  // 有悬停曲线 → 复制该曲线；否则复制全部
  if (hoverCurveIdx >= 0 && hoverCurveIdx < (int)currentCurves().size()) {
    clipboard.clear();
    clipboard.push_back(currentCurves()[hoverCurveIdx]);
  } else {
    clipboard = currentCurves();
  }
}

bool OverlayState::pasteCurves(const ImVec2 &mouseNorm) {
  if (clipboard.empty())
    return false;

  // 计算 clipboard 中所有曲线锚点的整体中心
  ImVec2 center(0, 0);
  int count = 0;
  for (const auto &c : clipboard)
    for (const auto &a : c.anchors) {
      center.x += a.x;
      center.y += a.y;
      count++;
    }
  if (count > 0) {
    center.x /= count;
    center.y /= count;
  }

  // 偏移量 = 鼠标位置 - 剪贴板中心
  ImVec2 offset(mouseNorm.x - center.x, mouseNorm.y - center.y);

  pushUndo();
  for (const auto &c : clipboard) {
    BezierCurve nc;
    nc.anchors.reserve(c.anchors.size());
    for (const auto &a : c.anchors)
      nc.anchors.push_back(ImVec2(a.x + offset.x, a.y + offset.y));
    currentCurves().push_back(std::move(nc));
  }
  save(currentImage);
  return true;
}

void OverlayState::cutCurves() {
  if (currentCurves().empty())
    return;
  copyCurves();
  pushUndo();
  if (hoverCurveIdx >= 0 && hoverCurveIdx < (int)currentCurves().size()) {
    currentCurves().erase(currentCurves().begin() + hoverCurveIdx);
    hoverCurveIdx = -1;
    hoverAnchorIdx = -1;
  } else {
    currentCurves().clear();
  }
  save(currentImage);
}
// ============================================================================
// JSON 持久化 (.icc.json) — 使用 nlohmann/json
// ============================================================================

using json = nlohmann::json;

// 将 float 四舍五入到6位小数（以double精度运算），用于紧凑JSON序列化
// 避免 nlohmann/json 默认输出完整float精度(~18字符)，导致JPEG APP2段超限
static double round6(float v) {
  return std::round((double)v * 1e6) / 1e6;
}

// 提取目录路径（不含文件名）
static std::string getDir(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(0, pos) : "";
}

// 提取文件名
static std::string getFilename(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}

// 构造 icc.json 路径（与图片同目录，不加点前缀避免Windows权限问题）
static std::string getIccJsonPath(const std::string &imagePath) {
  std::string dir = getDir(imagePath);
  if (dir.empty())
    return ".icc.json";
  return dir + "/" + ".icc.json";
}

// 序列化曲线数组
static json curvesToJsonObj(const std::vector<BezierCurve> &curves) {
  json arr = json::array();
  for (const auto &c : curves) {
    json anchors = json::array();
    for (const auto &a : c.anchors)
      anchors.push_back({round6(a.x), round6(a.y)});
    arr.push_back({{"anchors", anchors}});
  }
  return arr;
}

// 反序列化曲线数组
static std::vector<BezierCurve> curvesFromJsonObj(const json &j) {
  std::vector<BezierCurve> curves;
  if (!j.is_array())
    return curves;
  for (const auto &cj : j) {
    BezierCurve curve;
    if (cj.contains("anchors") && cj["anchors"].is_array()) {
      for (const auto &pt : cj["anchors"]) {
        if (pt.is_array() && pt.size() >= 2)
          curve.anchors.push_back(
              ImVec2(pt[0].get<float>(), pt[1].get<float>()));
      }
    }
    if (!curve.anchors.empty())
      curves.push_back(std::move(curve));
  }
  return curves;
}

// 序列化历史快照
static json
historyToJsonObj(const std::vector<std::vector<BezierCurve>> &hist) {
  json arr = json::array();
  for (const auto &snapshot : hist)
    arr.push_back(curvesToJsonObj(snapshot));
  return arr;
}

void OverlayState::saveToJson(const std::string &imagePath) const {
  if (imagePath.empty())
    return;
  std::string jsonPath = getIccJsonPath(imagePath);
  std::string dir = getDir(imagePath);

  // 收集同目录下所有有数据的文件名
  std::set<std::string> allFiles;
  if (rotations) {
    for (const auto &[p, _] : *rotations)
      if (getDir(p) == dir)
        allFiles.insert(getFilename(p));
  }
  for (const auto &[p, _] : imageCurves)
    if (getDir(p) == dir)
      allFiles.insert(getFilename(p));

  json root;
  root["images"] = json::object();

  for (const auto &fname : allFiles) {
    std::string fullImgPath = dir + "/" + fname;

    json imgObj = json::object();
    bool hasData = false;

    // rotation
    if (rotations) {
      auto rit = rotations->find(fullImgPath);
      if (rit != rotations->end()) {
        imgObj["rotation"] = rit->second;
        hasData = true;
      }
    }

    // curves
    auto cit = imageCurves.find(fullImgPath);
    if (cit != imageCurves.end() && !cit->second.empty()) {
      imgObj["curves"] = curvesToJsonObj(cit->second);
      hasData = true;
    }

    // undo/redo (仅当前图片)
    if (fullImgPath == imagePath) {
      if (!undoStack.empty()) {
        imgObj["undo"] = historyToJsonObj(undoStack);
        hasData = true;
      }
      if (!redoStack.empty()) {
        imgObj["redo"] = historyToJsonObj(redoStack);
        hasData = true;
      }
    }

    if (hasData)
      root["images"][fname] = imgObj;
  }

  // 写文件 (fs::u8path 处理中文路径)
  std::ofstream f(fs::u8path(jsonPath));
  if (!f) {
    dbgPrint("[Overlay] saveToJson: FAILED to open %s\n", jsonPath.c_str());
    return;
  }
  f << root.dump(2);
  // 设置隐藏属性，避免在文件管理器中干扰用户
#ifdef _WIN32
  SetFileAttributesW(fs::path(fs::u8path(jsonPath)).wstring().c_str(),
                     FILE_ATTRIBUTE_HIDDEN);
#else
  std::error_code ec;
  fs::permissions(fs::u8path(jsonPath), fs::perms::hidden, fs::perm_options::add, ec);
#endif
  dbgPrint("[Overlay] saveToJson: wrote %s\n", jsonPath.c_str());
}

void OverlayState::loadFromJson(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  std::string jsonPath = getIccJsonPath(imagePath);
  std::string dir = getDir(imagePath);

  std::ifstream f(fs::u8path(jsonPath));
  if (!f)
    return;

  json root;
  try {
    f >> root;
  } catch (...) {
    return;
  }
  if (!root.is_object() || !root.contains("images"))
    return;

  const auto &images = root["images"];
  if (!images.is_object())
    return;

  for (auto it = images.begin(); it != images.end(); ++it) {
    const std::string &fname = it.key();
    const json &imgObj = it.value();
    if (!imgObj.is_object())
      continue;

    std::string fullImgPath = dir + "/" + fname;

    // rotation
    if (imgObj.contains("rotation") && rotations) {
      (*rotations)[fullImgPath] = imgObj["rotation"].get<int>();
    }

    // curves
    if (imgObj.contains("curves")) {
      auto curves = curvesFromJsonObj(imgObj["curves"]);
      if (!curves.empty())
        imageCurves[fullImgPath] = std::move(curves);
    }

    // undo/redo (仅当前图片)
    if (fullImgPath == imagePath) {
      if (imgObj.contains("undo")) {
        const auto &undoArr = imgObj["undo"];
        if (undoArr.is_array()) {
          for (const auto &snap : undoArr)
            undoStack.push_back(curvesFromJsonObj(snap));
        }
      }
      if (imgObj.contains("redo")) {
        const auto &redoArr = imgObj["redo"];
        if (redoArr.is_array()) {
          for (const auto &snap : redoArr)
            redoStack.push_back(curvesFromJsonObj(snap));
        }
      }
    }
  }
}

// 元数据序列化 (单张图片) — 使用 nlohmann/json
// ============================================================================

static std::string serializeSingleImage(
    int rotation, bool hasRotation, const std::vector<BezierCurve> *curves,
    const std::vector<std::vector<BezierCurve>> *undoHist = nullptr,
    const std::vector<std::vector<BezierCurve>> *redoHist = nullptr) {
  json obj = json::object();
  if (hasRotation)
    obj["rotation"] = rotation;
  if (curves && !curves->empty())
    obj["curves"] = curvesToJsonObj(*curves);
  if (undoHist && !undoHist->empty())
    obj["undo"] = historyToJsonObj(*undoHist);
  if (redoHist && !redoHist->empty())
    obj["redo"] = historyToJsonObj(*redoHist);
  return obj.dump();
}

// 解析单张图片的元数据JSON
static bool
parseSingleImageMeta(const std::string &content, int &outRotation,
                     bool &outHasRotation, std::vector<BezierCurve> &outCurves,
                     std::vector<std::vector<BezierCurve>> *outUndo = nullptr,
                     std::vector<std::vector<BezierCurve>> *outRedo = nullptr) {
  json root;
  try {
    root = json::parse(content);
  } catch (...) {
    return false;
  }
  if (!root.is_object())
    return false;

  if (root.contains("rotation")) {
    outRotation = root["rotation"].get<int>();
    outHasRotation = true;
  }

  if (root.contains("curves")) {
    outCurves = curvesFromJsonObj(root["curves"]);
  }

  if (root.contains("undo") && outUndo && root["undo"].is_array()) {
    for (const auto &snap : root["undo"])
      outUndo->push_back(curvesFromJsonObj(snap));
  }
  if (root.contains("redo") && outRedo && root["redo"].is_array()) {
    for (const auto &snap : root["redo"])
      outRedo->push_back(curvesFromJsonObj(snap));
  }

  return true;
}

// ============================================================================
// save — 元数据优先, .icc.json回退
// ============================================================================

void OverlayState::save(const std::string &imagePath) const {
  if (imagePath.empty())
    return;

  // 内嵌封面(overlay key含'#'): 文件路径不存在，直接使用 .icc.json
  bool isEmbeddedKey = imagePath.find('#') != std::string::npos;
  if (isEmbeddedKey) {
    saveToJson(imagePath);
    return;
  }

  if (image_meta::supportsMetadata(imagePath)) {
    // 元数据模式: 只保存当前图片的数据
    int rotation = 0;
    bool hasRotation = false;
    if (rotations) {
      // 尝试多种路径分隔符查找
      auto rit = rotations->find(imagePath);
      if (rit == rotations->end()) {
        std::string altKey;
        altKey.reserve(imagePath.size());
        for (char c : imagePath)
          altKey += (c == '/') ? '\\' : (c == '\\' ? '/' : c);
        rit = rotations->find(altKey);
      }
      if (rit != rotations->end()) {
        rotation = rit->second;
        hasRotation = true;
      }
    }
    const std::vector<BezierCurve> *curvesPtr = nullptr;
    auto cit = imageCurves.find(imagePath);
    if (cit != imageCurves.end() && !cit->second.empty())
      curvesPtr = &cit->second;

    std::string json =
        serializeSingleImage(rotation, hasRotation, curvesPtr,
                             imagePath == currentImage ? &undoStack : nullptr,
                             imagePath == currentImage ? &redoStack : nullptr);
    if (!image_meta::writeMeta(imagePath, json)) {
      dbgPrint("[元数据] 写入失败, 回退到 .icc.json: %s\n", imagePath.c_str());
      // 清除图片中残留的旧元数据，避免下次load读到过期数据
      image_meta::writeMeta(imagePath, "{}");
      saveToJson(imagePath);
    }
  } else {
    // 不支持的格式: 使用 .icc.json
    saveToJson(imagePath);
  }
}

// ============================================================================
// load — 元数据优先, .icc.json回退
// ============================================================================

void OverlayState::load(const std::string &imagePath) {
  if (imagePath.empty())
    return;
  undoStack.clear();
  redoStack.clear();

  // 检查是否为内嵌封面 (overlay key含'#', 如 musicPath#CoverLabel 或 musicPath#icc.png)
  bool isEmbedded = false;
  std::string embeddedLabel;
  {
    size_t pos = imagePath.find('#');
    if (pos != std::string::npos) {
      isEmbedded = true;
      embeddedLabel = imagePath.substr(pos + 1);
    }
  }

  // 1a. 内嵌封面: .icc.json优先(用户编辑), 内嵌元数据回退(出厂默认)
  if (isEmbedded) {
    // 先检查 .icc.json 是否有当前图片的数据（用户编辑过的数据存这里）
    bool hasJsonData = false;
    {
      std::string jsonPath = getIccJsonPath(imagePath);
      std::string fname = getFilename(imagePath);
      std::ifstream jf(fs::u8path(jsonPath));
      if (jf) {
        json jroot;
        try { jf >> jroot; } catch(...) {}
        if (jroot.is_object() && jroot.contains("images") && jroot["images"].is_object()) {
          // fname 形如 "song.mp3#icc.png"
          hasJsonData = jroot["images"].contains(fname);
        }
      }
    }

    if (hasJsonData) {
      // .icc.json 有数据 → 用户编辑优先
      dbgPrint("[元数据] 内嵌封面'%s': 使用.icc.json(用户编辑)\n", embeddedLabel.c_str());
      loadFromJson(imagePath);
      return;
    }

    // .icc.json 无数据 → 从内嵌元数据读取(出厂默认)
    const uint8_t *data = nullptr;
    size_t size = 0;

    if (embeddedLabel == "icc.png") {
      // 程序内嵌 icc.jpg
      data = icc_embedded::jpgData();
      size = icc_embedded::jpgSize();
      dbgPrint("[元数据] 内嵌icc.png: data=%p size=%zu\n", (void*)data, size);
    } else {
      // 音乐文件内嵌封面 — 通过插件API获取当前封面的原始编码数据
      bool ok = music_cover_meta::getRawData(&data, &size);
      dbgPrint("[元数据] 内嵌封面'%s': getRawData=%d data=%p size=%zu\n",
               embeddedLabel.c_str(), ok, (void*)data, size);
    }

    if (data && size > 0) {
      std::string meta = image_meta::readMetaFromMemory(data, size);
      dbgPrint("[元数据] readMetaFromMemory: meta.size()=%zu%s\n", meta.size(),
               meta.empty() ? " (EMPTY)" : "");
      if (!meta.empty() && meta != "{}") {
        int rotation = 0;
        bool hasRotation = false;
        std::vector<BezierCurve> curves;
        std::vector<std::vector<BezierCurve>> undoHist, redoHist;
        if (parseSingleImageMeta(meta, rotation, hasRotation, curves, &undoHist,
                                 &redoHist)) {
          bool hasData = hasRotation || !curves.empty() || !undoHist.empty() ||
                         !redoHist.empty();
          if (hasData) {
            dbgPrint("[元数据] 内嵌封面'%s': 从元数据加载成功 (curves=%zu undo=%zu)\n",
                     embeddedLabel.c_str(), curves.size(), undoHist.size());
            if (hasRotation && rotations) {
              (*rotations)[imagePath] = rotation;
              std::string rawKey = imagePath;
              for (auto &c : rawKey)
                if (c == '/')
                  c = '\\';
              (*rotations)[rawKey] = rotation;
            }
            if (!curves.empty()) {
              imageCurves[imagePath] = std::move(curves);
            }
            undoStack = std::move(undoHist);
            redoStack = std::move(redoHist);
            return;
          }
        }
      }
    }
    // 内嵌元数据也无数据 → 最后回退到 .icc.json
    loadFromJson(imagePath);
    return;
  }

  // 1b. 普通文件: 尝试从图片元数据读取
  if (image_meta::supportsMetadata(imagePath)) {
    std::string meta = image_meta::readMeta(imagePath);
    if (!meta.empty()) {
      int rotation = 0;
      bool hasRotation = false;
      std::vector<BezierCurve> curves;
      std::vector<std::vector<BezierCurve>> undoHist, redoHist;
      if (parseSingleImageMeta(meta, rotation, hasRotation, curves, &undoHist,
                               &redoHist)) {
        // 元数据为空（如 {}）说明数据已迁移到 .icc.json
        bool hasData = hasRotation || !curves.empty() || !undoHist.empty() ||
                       !redoHist.empty();
        if (hasData) {
          if (hasRotation && rotations) {
            (*rotations)[imagePath] = rotation;
            std::string rawKey = imagePath;
            for (auto &c : rawKey)
              if (c == '/')
                c = '\\';
            (*rotations)[rawKey] = rotation;
          }
          if (!curves.empty()) {
            imageCurves[imagePath] = std::move(curves);
          }
          undoStack = std::move(undoHist);
          redoStack = std::move(redoHist);
          return;
        }
        // 元数据无数据，继续尝试 .icc.json
      }
    }
  }

  // 2. 回退到 .icc.json
  loadFromJson(imagePath);
}

// ============================================================================
// 坐标转换
// ============================================================================

ImVec2 normalizedToScreen(const ImVec2 &npos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg) {
  float lx = (npos.x - 0.5f) * dispW;
  float ly = (npos.y - 0.5f) * dispH;
  float rad = rotationDeg * 3.14159265358979f / 180.0f;
  float rc = cosf(rad), rs = sinf(rad);
  float rx = rc * lx - rs * ly;
  float ry = rs * lx + rc * ly;
  return ImVec2(centerX + rx, centerY + ry);
}

ImVec2 screenToNormalized(const ImVec2 &spos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg) {
  float dx = spos.x - centerX;
  float dy = spos.y - centerY;
  float rad = rotationDeg * 3.14159265358979f / 180.0f;
  float rc = cosf(rad), rs = sinf(rad);
  float lx = rc * dx + rs * dy;
  float ly = -rs * dx + rc * dy;
  float nx = lx / dispW + 0.5f;
  float ny = ly / dispH + 0.5f;
  return ImVec2(nx, ny);
}

// ============================================================================
// 曲线拟合
// ============================================================================

std::vector<ImVec2> fitAnchors(const std::vector<ImVec2> &path,
                               int numAnchors) {
  if (path.size() < 3 || numAnchors < 3)
    return {};
  int N = path.size();

  std::vector<float> cumLen(N + 1, 0);
  for (int i = 1; i < N; i++) {
    float dx = path[i].x - path[i - 1].x;
    float dy = path[i].y - path[i - 1].y;
    cumLen[i] = cumLen[i - 1] + sqrtf(dx * dx + dy * dy);
  }
  float dx0 = path[0].x - path[N - 1].x;
  float dy0 = path[0].y - path[N - 1].y;
  cumLen[N] = cumLen[N - 1] + sqrtf(dx0 * dx0 + dy0 * dy0);
  float totalLen = cumLen[N];
  if (totalLen < 1e-6f)
    return {};

  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float targetDist = (float)i / (float)numAnchors * totalLen;
    int lo = 0, hi = N;
    while (lo < hi - 1) {
      int mid = (lo + hi) / 2;
      if (cumLen[mid] <= targetDist)
        lo = mid;
      else
        hi = mid;
    }
    float segLen = cumLen[hi] - cumLen[lo];
    float t = segLen > 1e-6f ? (targetDist - cumLen[lo]) / segLen : 0;
    int nextIdx = hi % N;
    ImVec2 p(path[lo].x + t * (path[nextIdx].x - path[lo].x),
             path[lo].y + t * (path[nextIdx].y - path[lo].y));
    anchors.push_back(p);
  }
  return anchors;
}

// ============================================================================
// 圆形生成
// ============================================================================

std::vector<ImVec2> circleAnchors(const ImVec2 &p0, const ImVec2 &p1,
                                  int numAnchors, float dispW, float dispH) {
  float cx = (p0.x + p1.x) * 0.5f;
  float cy = (p0.y + p1.y) * 0.5f;

  float dx_scr = (p1.x - p0.x) * dispW;
  float dy_scr = (p1.y - p0.y) * dispH;
  float r_scr = sqrtf(dx_scr * dx_scr + dy_scr * dy_scr) * 0.5f;

  float baseAngle = atan2f(dy_scr, dx_scr);

  std::vector<ImVec2> anchors;
  anchors.reserve(numAnchors);
  for (int i = 0; i < numAnchors; i++) {
    float angle =
        baseAngle + (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
    float sx = r_scr * cosf(angle);
    float sy = r_scr * sinf(angle);
    anchors.push_back(ImVec2(cx + sx / dispW, cy + sy / dispH));
  }
  return anchors;
}

// ============================================================================
// 直线检测
// ============================================================================

bool isApproximatelyLinear(const std::vector<ImVec2> &path,
                           float aspectThreshold, ImVec2 &outStart,
                           ImVec2 &outEnd) {
  if (path.size() < 2)
    return false;

  float minX = path[0].x, maxX = path[0].x;
  float minY = path[0].y, maxY = path[0].y;
  for (const auto &p : path) {
    if (p.x < minX)
      minX = p.x;
    if (p.x > maxX)
      maxX = p.x;
    if (p.y < minY)
      minY = p.y;
    if (p.y > maxY)
      maxY = p.y;
  }
  float bw = maxX - minX;
  float bh = maxY - minY;
  float major = std::max(bw, bh);
  float minor = std::min(bw, bh);
  if (major < 1e-6f)
    return false;

  float aspect = major / std::max(minor, 1e-6f);
  if (aspect < aspectThreshold)
    return false;

  outStart = path.front();
  outEnd = path.back();
  return true;
}

// ============================================================================
// Catmull-Rom 样条
// ============================================================================

ImVec2 catmullRom(const ImVec2 &p0, const ImVec2 &p1, const ImVec2 &p2,
                  const ImVec2 &p3, float t) {
  float t2 = t * t;
  float t3 = t2 * t;
  float x = 0.5f * ((2.0f * p1.x) + (-p0.x + p2.x) * t +
                    (2.0f * p0.x - 5.0f * p1.x + 4.0f * p2.x - p3.x) * t2 +
                    (-p0.x + 3.0f * p1.x - 3.0f * p2.x + p3.x) * t3);
  float y = 0.5f * ((2.0f * p1.y) + (-p0.y + p2.y) * t +
                    (2.0f * p0.y - 5.0f * p1.y + 4.0f * p2.y - p3.y) * t2 +
                    (-p0.y + 3.0f * p1.y - 3.0f * p2.y + p3.y) * t3);
  return ImVec2(x, y);
}

std::vector<ImVec2> sampleClosedCurve(const std::vector<ImVec2> &anchors,
                                      int segmentsPerArc) {
  std::vector<ImVec2> points;
  int n = (int)anchors.size();
  if (n < 3)
    return points;

  points.reserve(n * segmentsPerArc);
  for (int i = 0; i < n; i++) {
    const ImVec2 &p0 = anchors[(i - 1 + n) % n];
    const ImVec2 &p1 = anchors[i];
    const ImVec2 &p2 = anchors[(i + 1) % n];
    const ImVec2 &p3 = anchors[(i + 2) % n];
    for (int j = 0; j < segmentsPerArc; j++) {
      float t = (float)j / (float)segmentsPerArc;
      points.push_back(catmullRom(p0, p1, p2, p3, t));
    }
  }
  return points;
}

// ============================================================================
// 渲染
// ============================================================================

void drawOverlay(ImDrawList *dl, float centerX, float centerY, float dispW,
                 float dispH, float rotationDeg, float mouseX, float mouseY,
                 float grabRadius) {
  if (!g_overlay.visible)
    return;
  const auto &curves = g_overlay.currentCurves();
  if (curves.empty() && !g_overlay.isDrawing)
    return;

  ImU32 curveColor = IM_COL32(33, 150, 243, 255);
  ImU32 handleColor = IM_COL32(255, 255, 255, 220);
  ImU32 handleBorderColor = IM_COL32(33, 150, 243, 255);
  ImU32 hoverColor = IM_COL32(255, 193, 7, 255);
  int segmentsPerArc = 24;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    const auto &curve = curves[ci];
    if (curve.anchors.size() < 3)
      continue;

    auto samples = sampleClosedCurve(curve.anchors, segmentsPerArc);
    for (auto &p : samples) {
      p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg);
    }

    for (size_t i = 0; i < samples.size(); i++) {
      size_t next = (i + 1) % samples.size();
      dl->AddLine(samples[i], samples[next], curveColor, 2.5f);
    }

    for (size_t ai = 0; ai < curve.anchors.size(); ai++) {
      ImVec2 sp = normalizedToScreen(curve.anchors[ai], centerX, centerY, dispW,
                                     dispH, rotationDeg);
      bool isActive = ((int)ci == g_overlay.dragCurveIdx &&
                       (int)ai == g_overlay.dragAnchorIdx) ||
                      ((int)ci == g_overlay.hoverCurveIdx &&
                       (int)ai == g_overlay.hoverAnchorIdx);
      float r = isActive ? grabRadius : 4.5f;
      ImU32 fillColor = isActive ? hoverColor : handleColor;
      dl->AddCircleFilled(sp, r, fillColor);
      dl->AddCircle(sp, r, handleBorderColor, 0, 2.0f);
    }
  }

  if (g_overlay.isDrawing && g_overlay.drawPoints.size() > 1) {
    ImU32 drawColor = IM_COL32(33, 150, 243, 180);
    for (size_t i = 1; i < g_overlay.drawPoints.size(); i++) {
      dl->AddLine(g_overlay.drawPoints[i - 1], g_overlay.drawPoints[i],
                  drawColor, 2.0f);
    }
    if (g_overlay.drawPoints.size() > 2) {
      dl->AddLine(g_overlay.drawPoints.back(), g_overlay.drawPoints[0],
                  IM_COL32(33, 150, 243, 80), 1.0f);
    }
  }
}

bool findNearestAnchor(float mouseX, float mouseY, float centerX, float centerY,
                       float dispW, float dispH, float rotationDeg,
                       float grabRadius, int &outCurveIdx, int &outAnchorIdx) {
  const auto &curves = g_overlay.currentCurves();
  float bestDist = grabRadius;
  bool found = false;

  for (size_t ci = 0; ci < curves.size(); ci++) {
    for (size_t ai = 0; ai < curves[ci].anchors.size(); ai++) {
      ImVec2 sp = normalizedToScreen(curves[ci].anchors[ai], centerX, centerY,
                                     dispW, dispH, rotationDeg);
      float dx = sp.x - mouseX;
      float dy = sp.y - mouseY;
      float dist = sqrtf(dx * dx + dy * dy);
      if (dist < bestDist) {
        bestDist = dist;
        outCurveIdx = (int)ci;
        outAnchorIdx = (int)ai;
        found = true;
      }
    }
  }
  return found;
}

// ============================================================================
