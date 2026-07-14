#include "curve.h"
#include "config.h"
#include "image_meta.h"
#include "log.h"
#include <cmath>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <set>
#include <string>

namespace fs = std::filesystem;

// ============================================================================
// 全局实例
// ============================================================================

OverlayState g_overlay;

// ============================================================================
// OverlayState 方法
// ============================================================================

void OverlayState::setCurrentImage(const std::string& path) {
    resetInteraction();
    // Normalize path separators for consistent key matching
    std::string normPath = path;
    for (auto& c : normPath) if (c == '\\') c = '/';
    if (currentImage != normPath) {
        currentImage = normPath;
        load(normPath);  // load() 会恢复 undoStack/redoStack
    }
}

bool OverlayState::addCurveFromFreehand(const std::vector<ImVec2>& normalizedPoints, int numAnchors) {
    if (normalizedPoints.size() < 3) return false;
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
    auto& curves = currentCurves();
    if (!curves.empty()) {
        pushUndo();
        curves.clear();
        save(currentImage);
    }
}

void OverlayState::deleteCurve(int curveIdx) {
    auto& curves = currentCurves();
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
    if (currentImage.empty()) return;
    undoStack.push_back(currentCurves());  // snapshot
    if (undoStack.size() > MAX_UNDO) undoStack.erase(undoStack.begin());
    redoStack.clear();  // new action invalidates redo history
}

bool OverlayState::undo() {
    if (undoStack.empty()) return false;
    // Save current state to redo
    redoStack.push_back(currentCurves());
    // Restore from undo
    currentCurves() = std::move(undoStack.back());
    undoStack.pop_back();
    save(currentImage);
    return true;
}

bool OverlayState::redo() {
    if (redoStack.empty()) return false;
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

bool OverlayState::pasteCurves(const ImVec2& mouseNorm) {
    if (clipboard.empty()) return false;

    // 计算 clipboard 中所有曲线锚点的整体中心
    ImVec2 center(0, 0);
    int count = 0;
    for (const auto& c : clipboard)
        for (const auto& a : c.anchors) { center.x += a.x; center.y += a.y; count++; }
    if (count > 0) { center.x /= count; center.y /= count; }

    // 偏移量 = 鼠标位置 - 剪贴板中心
    ImVec2 offset(mouseNorm.x - center.x, mouseNorm.y - center.y);

    pushUndo();
    for (const auto& c : clipboard) {
        BezierCurve nc;
        nc.anchors.reserve(c.anchors.size());
        for (const auto& a : c.anchors)
            nc.anchors.push_back(ImVec2(a.x + offset.x, a.y + offset.y));
        currentCurves().push_back(std::move(nc));
    }
    save(currentImage);
    return true;
}

void OverlayState::cutCurves() {
    if (currentCurves().empty()) return;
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
// JSON 持久化 (.icc.json) — 纯C++实现，Unicode安全
// ============================================================================

// 序列化曲线数组为JSON字符串: [{"anchors": [[x,y],...]}, ...]
static std::string curvesToJson(const std::vector<BezierCurve>& curves) {
    std::ostringstream oss;
    oss << "[";
    for (size_t ci = 0; ci < curves.size(); ci++) {
        if (ci > 0) oss << ", ";
        oss << "{ \"anchors\": [";
        for (size_t ai = 0; ai < curves[ci].anchors.size(); ai++) {
            if (ai > 0) oss << ", ";
            oss << std::fixed << std::setprecision(6)
                << "[" << curves[ci].anchors[ai].x << ", " << curves[ci].anchors[ai].y << "]";
        }
        oss << "] }";
    }
    oss << "]";
    return oss.str();
}

// 序列化历史快照数组: [curves_array_1, curves_array_2, ...]
static std::string historyToJson(const std::vector<std::vector<BezierCurve>>& hist) {
    if (hist.empty()) return "[]";
    std::ostringstream oss;
    oss << "[";
    for (size_t i = 0; i < hist.size(); i++) {
        if (i > 0) oss << ", ";
        oss << curvesToJson(hist[i]);
    }
    oss << "]";
    return oss.str();
}

// 提取目录路径（不含文件名），纯字符串操作避免 fs::path locale 问题
static std::string getDir(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return (pos != std::string::npos) ? path.substr(0, pos) : "";
}

// 提取文件名
static std::string getFilename(const std::string& path) {
    size_t pos = path.find_last_of("\\/");
    return (pos != std::string::npos) ? path.substr(pos + 1) : path;
}

// 构造 .icc.json 路径（与图片同目录）
static std::string getIccJsonPath(const std::string& imagePath) {
    std::string dir = getDir(imagePath);
    if (dir.empty()) return ".icc.json";
    return dir + "/" + ".icc.json";
}

static std::string jsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out += c;
    }
    return out;
}

void OverlayState::saveToJson(const std::string& imagePath) const {
    if (imagePath.empty()) return;
    std::string jsonPath = getIccJsonPath(imagePath);
    std::string dir = getDir(imagePath);

    // 收集同目录下所有有数据的文件名
    std::set<std::string> allFiles;
    if (rotations) {
        for (const auto& [p, _] : *rotations)
            if (getDir(p) == dir) allFiles.insert(getFilename(p));
    }
    for (const auto& [p, _] : imageCurves)
        if (getDir(p) == dir) allFiles.insert(getFilename(p));

    // 用 ostringstream 构建 JSON
    std::ostringstream oss;
    oss << "{\n  \"images\": {\n";

    bool firstImage = true;
    for (const auto& fname : allFiles) {
        std::string fullImgPath = dir + "/" + fname;

        int rotation = 0;
        bool hasRotation = false;
        if (rotations) {
            auto rit = rotations->find(fullImgPath);
            if (rit != rotations->end()) {
                rotation = rit->second;
                hasRotation = true;
            }
        }

        const std::vector<BezierCurve>* curvesPtr = nullptr;
        auto cit = imageCurves.find(fullImgPath);
        if (cit != imageCurves.end() && !cit->second.empty())
            curvesPtr = &cit->second;

        if (!hasRotation && !curvesPtr) continue;

        if (!firstImage) oss << ",\n";
        firstImage = false;

        oss << "    \"" << jsonEscape(fname) << "\": {";
        bool firstProp = true;

        if (hasRotation) {
            oss << "\"rotation\": " << rotation;
            firstProp = false;
        }

        if (curvesPtr) {
            if (!firstProp) oss << ", ";
            oss << "\"curves\": " << curvesToJson(*curvesPtr);
        }

        // undo/redo 仅对当前图片持久化
        if (fullImgPath == imagePath) {
            if (!undoStack.empty()) {
                if (!firstProp) oss << ", ";
                oss << "\"undo\": " << historyToJson(undoStack);
                firstProp = false;
            }
            if (!redoStack.empty()) {
                if (!firstProp) oss << ", ";
                oss << "\"redo\": " << historyToJson(redoStack);
                firstProp = false;
            }
        }

        oss << "}";
    }

    oss << "\n  }\n}\n";

    // 用 fs::u8path 包装路径，确保 Windows 下正确处理中文/Unicode 路径
    std::ofstream f(fs::u8path(jsonPath));
    if (!f) return;
    f << oss.str();
}

void OverlayState::loadFromJson(const std::string& imagePath) {
    if (imagePath.empty()) return;
    std::string jsonPath = getIccJsonPath(imagePath);
    std::string dir = getDir(imagePath);

    // 用 fs::u8path 包装路径，确保 Windows 下正确处理中文/Unicode 路径
    std::ifstream f(fs::u8path(jsonPath));
    if (!f) return;

    // 读取整个文件
    std::string content((std::istreambuf_iterator<char>(f)),
                         std::istreambuf_iterator<char>());
    if (content.empty() || content.size() > 1024 * 1024) return;

    size_t pos = 0;
    auto skipWs = [&]() {
        while (pos < content.size() && (content[pos] == ' ' || content[pos] == '\t' ||
               content[pos] == '\n' || content[pos] == '\r'))
            pos++;
    };
    auto matchChar = [&](char c) -> bool {
        skipWs();
        if (pos < content.size() && content[pos] == c) { pos++; return true; }
        return false;
    };
    auto parseString = [&](std::string& out) -> bool {
        skipWs();
        if (pos >= content.size() || content[pos] != '"') return false;
        pos++;
        out.clear();
        while (pos < content.size() && content[pos] != '"') {
            if (content[pos] == '\\' && pos + 1 < content.size()) {
                char nc = content[pos + 1];
                if (nc == '"') out += '"';
                else if (nc == '\\') out += '\\';
                else if (nc == 'n') out += '\n';
                else if (nc == 'r') out += '\r';
                else if (nc == 't') out += '\t';
                else out += nc;
                pos += 2;
            } else {
                out += content[pos++];
            }
        }
        if (pos < content.size()) pos++;
        return true;
    };
    auto parseNumber = [&](float& out) -> bool {
        skipWs();
        size_t start = pos;
        if (pos < content.size() && (content[pos] == '-' || content[pos] == '+')) pos++;
        while (pos < content.size() && ((content[pos] >= '0' && content[pos] <= '9') ||
               content[pos] == '.' || content[pos] == 'e' || content[pos] == 'E' ||
               content[pos] == '-' || content[pos] == '+'))
            pos++;
        if (pos == start) return false;
        out = (float)atof(content.c_str() + start);
        return true;
    };
    auto skipToClosingBrace = [&]() {
        int depth = 1;
        while (pos < content.size() && depth > 0) {
            if (content[pos] == '{') depth++;
            else if (content[pos] == '}') depth--;
            if (depth > 0) pos++;
        }
    };

    if (!matchChar('{')) return;
    skipWs();
    std::string key;
    if (!parseString(key) || key != "images") return;
    skipWs();
    if (!matchChar(':')) return;
    if (!matchChar('{')) return;

    while (pos < content.size()) {
        skipWs();
        if (content[pos] == '}') { pos++; break; }
        if (!parseString(key)) break;
        skipWs();
        if (!matchChar(':')) break;
        skipWs();
        if (!matchChar('{')) {
            if (content[pos] == '[') {
                int depth = 1; pos++;
                while (pos < content.size() && depth > 0) {
                    if (content[pos] == '[') depth++;
                    else if (content[pos] == ']') depth--;
                    pos++;
                }
            }
            skipWs();
            if (content[pos] == ',') pos++;
            continue;
        }

        std::string fullImgPath = dir + "/" + key;
        int rotation = 0;
        bool hasRotation = false;
        std::vector<BezierCurve> curves;

        while (pos < content.size()) {
            skipWs();
            if (content[pos] == '}') { pos++; break; }

            std::string propKey;
            if (!parseString(propKey)) break;
            skipWs();
            if (!matchChar(':')) break;

            if (propKey == "rotation") {
                float val;
                if (parseNumber(val)) {
                    rotation = (int)val;
                    hasRotation = true;
                }
            } else if (propKey == "curves") {
                skipWs();
                if (!matchChar('[')) break;
                while (pos < content.size()) {
                    skipWs();
                    if (content[pos] == ']') { pos++; break; }
                    if (!matchChar('{')) break;

                    std::string ck;
                    if (parseString(ck) && ck == "anchors") {
                        skipWs();
                        if (!matchChar(':')) break;
                        skipWs();
                        if (!matchChar('[')) break;
                        BezierCurve curve;
                        while (pos < content.size()) {
                            skipWs();
                            if (content[pos] == ']') { pos++; break; }
                            if (!matchChar('[')) break;
                            float x, y;
                            if (!parseNumber(x)) break;
                            if (!matchChar(',')) break;
                            if (!parseNumber(y)) break;
                            if (!matchChar(']')) break;
                            curve.anchors.push_back(ImVec2(x, y));
                            skipWs();
                            if (content[pos] == ',') pos++;
                        }
                        curves.push_back(curve);
                    }
                    skipWs();
                    while (pos < content.size() && content[pos] != '}') pos++;
                    if (pos < content.size()) pos++;
                    skipWs();
                    if (content[pos] == ',') pos++;
                }
            } else if ((propKey == "undo" || propKey == "redo") && fullImgPath == imagePath) {
                // 解析历史快照数组
                skipWs();
                if (!matchChar('[')) break;
                while (pos < content.size()) {
                    skipWs();
                    if (content[pos] == ']') { pos++; break; }
                    if (!matchChar('[')) break;
                    std::vector<BezierCurve> snapshot;
                    while (pos < content.size()) {
                        skipWs();
                        if (content[pos] == ']') { pos++; break; }
                        if (!matchChar('{')) break;
                        std::string ck;
                        if (parseString(ck) && ck == "anchors") {
                            skipWs();
                            if (!matchChar(':')) break;
                            skipWs();
                            if (!matchChar('[')) break;
                            BezierCurve curve;
                            while (pos < content.size()) {
                                skipWs();
                                if (content[pos] == ']') { pos++; break; }
                                if (!matchChar('[')) break;
                                float x, y;
                                if (!parseNumber(x)) break;
                                if (!matchChar(',')) break;
                                if (!parseNumber(y)) break;
                                if (!matchChar(']')) break;
                                curve.anchors.push_back(ImVec2(x, y));
                                skipWs();
                                if (content[pos] == ',') pos++;
                            }
                            snapshot.push_back(curve);
                        }
                        skipWs();
                        while (pos < content.size() && content[pos] != '}') pos++;
                        if (pos < content.size()) pos++;
                        skipWs();
                        if (content[pos] == ',') pos++;
                    }
                    if (propKey == "undo") undoStack.push_back(std::move(snapshot));
                    else redoStack.push_back(std::move(snapshot));
                    skipWs();
                    if (content[pos] == ',') pos++;
                }
            } else {
                skipWs();
                if (content[pos] == '{') {
                    pos++;
                    skipToClosingBrace();
                    if (pos < content.size()) pos++;
                } else if (content[pos] == '[') {
                    int depth = 1; pos++;
                    while (pos < content.size() && depth > 0) {
                        if (content[pos] == '[') depth++;
                        else if (content[pos] == ']') depth--;
                        pos++;
                    }
                } else {
                    if (content[pos] == '"') {
                        std::string dummy;
                        parseString(dummy);
                    } else {
                        float dummy;
                        parseNumber(dummy);
                    }
                }
            }
            skipWs();
            if (content[pos] == ',') pos++;
        }

        if (hasRotation && rotations) {
            (*rotations)[fullImgPath] = rotation;
        }
        if (!curves.empty()) {
            imageCurves[fullImgPath] = std::move(curves);
        }

        skipWs();
        if (content[pos] == ',') pos++;
    }
}


// ============================================================================
// 元数据序列化 (单张图片)
// ============================================================================

static std::string serializeSingleImage(int rotation, bool hasRotation,
                                         const std::vector<BezierCurve>* curves,
                                         const std::vector<std::vector<BezierCurve>>* undoHist = nullptr,
                                         const std::vector<std::vector<BezierCurve>>* redoHist = nullptr) {
    std::ostringstream oss;
    oss << "{";
    bool first = true;
    if (hasRotation) {
        oss << "\"rotation\": " << rotation;
        first = false;
    }
    if (curves && !curves->empty()) {
        if (!first) oss << ", ";
        oss << "\"curves\": " << curvesToJson(*curves);
        first = false;
    }
    if (undoHist && !undoHist->empty()) {
        if (!first) oss << ", ";
        oss << "\"undo\": " << historyToJson(*undoHist);
        first = false;
    }
    if (redoHist && !redoHist->empty()) {
        if (!first) oss << ", ";
        oss << "\"redo\": " << historyToJson(*redoHist);
        first = false;
    }
    oss << "}";
    return oss.str();
}

// 解析单张图片的元数据JSON: {"rotation": N, "curves": [...], "undo": [...], "redo": [...]}
static bool parseSingleImageMeta(const std::string& content, int& outRotation,
                                  bool& outHasRotation,
                                  std::vector<BezierCurve>& outCurves,
                                  std::vector<std::vector<BezierCurve>>* outUndo = nullptr,
                                  std::vector<std::vector<BezierCurve>>* outRedo = nullptr) {
    size_t pos = 0;
    auto skipWs = [&]() {
        while (pos < content.size() && (content[pos] == ' ' || content[pos] == '\t' ||
               content[pos] == '\n' || content[pos] == '\r'))
            pos++;
    };
    auto matchChar = [&](char c) -> bool {
        skipWs();
        if (pos < content.size() && content[pos] == c) { pos++; return true; }
        return false;
    };
    auto parseString = [&](std::string& out) -> bool {
        skipWs();
        if (pos >= content.size() || content[pos] != '"') return false;
        pos++;
        out.clear();
        while (pos < content.size() && content[pos] != '"') {
            if (content[pos] == '\\' && pos + 1 < content.size()) {
                char nc = content[pos + 1];
                if (nc == '"') out += '"';
                else if (nc == '\\') out += '\\';
                else if (nc == 'n') out += '\n';
                else if (nc == 'r') out += '\r';
                else if (nc == 't') out += '\t';
                else out += nc;
                pos += 2;
            } else {
                out += content[pos++];
            }
        }
        if (pos < content.size()) pos++;
        return true;
    };
    auto parseNumber = [&](float& out) -> bool {
        skipWs();
        size_t start = pos;
        if (pos < content.size() && (content[pos] == '-' || content[pos] == '+')) pos++;
        while (pos < content.size() && ((content[pos] >= '0' && content[pos] <= '9') ||
               content[pos] == '.' || content[pos] == 'e' || content[pos] == 'E' ||
               content[pos] == '-' || content[pos] == '+'))
            pos++;
        if (pos == start) return false;
        out = (float)atof(content.c_str() + start);
        return true;
    };

    if (!matchChar('{')) return false;

    while (pos < content.size()) {
        skipWs();
        if (content[pos] == '}') break;

        std::string key;
        if (!parseString(key)) break;
        skipWs();
        if (!matchChar(':')) break;

        if (key == "rotation") {
            float val;
            if (parseNumber(val)) {
                outRotation = (int)val;
                outHasRotation = true;
            }
        } else if (key == "curves") {
            skipWs();
            if (!matchChar('[')) break;
            while (pos < content.size()) {
                skipWs();
                if (content[pos] == ']') { pos++; break; }
                if (!matchChar('{')) break;

                std::string ck;
                if (parseString(ck) && ck == "anchors") {
                    skipWs();
                    if (!matchChar(':')) break;
                    skipWs();
                    if (!matchChar('[')) break;
                    BezierCurve curve;
                    while (pos < content.size()) {
                        skipWs();
                        if (content[pos] == ']') { pos++; break; }
                        if (!matchChar('[')) break;
                        float x, y;
                        if (!parseNumber(x)) break;
                        if (!matchChar(',')) break;
                        if (!parseNumber(y)) break;
                        if (!matchChar(']')) break;
                        curve.anchors.push_back(ImVec2(x, y));
                        skipWs();
                        if (content[pos] == ',') pos++;
                    }
                    outCurves.push_back(curve);
                }
                skipWs();
                while (pos < content.size() && content[pos] != '}') pos++;
                if (pos < content.size()) pos++;
                skipWs();
                if (content[pos] == ',') pos++;
            }
        } else if ((key == "undo" || key == "redo") && (outUndo || outRedo)) {
            // 解析历史快照: [curves_array, curves_array, ...]
            auto* target = (key == "undo") ? outUndo : outRedo;
            skipWs();
            if (!matchChar('[')) break;
            while (pos < content.size()) {
                skipWs();
                if (content[pos] == ']') { pos++; break; }
                // 每个快照 = 一个曲线数组 [{"anchors": [[x,y],...]}, ...]
                if (!matchChar('[')) break;
                std::vector<BezierCurve> snapshot;
                while (pos < content.size()) {
                    skipWs();
                    if (content[pos] == ']') { pos++; break; }
                    if (!matchChar('{')) break;
                    std::string ck;
                    if (parseString(ck) && ck == "anchors") {
                        skipWs();
                        if (!matchChar(':')) break;
                        skipWs();
                        if (!matchChar('[')) break;
                        BezierCurve curve;
                        while (pos < content.size()) {
                            skipWs();
                            if (content[pos] == ']') { pos++; break; }
                            if (!matchChar('[')) break;
                            float x, y;
                            if (!parseNumber(x)) break;
                            if (!matchChar(',')) break;
                            if (!parseNumber(y)) break;
                            if (!matchChar(']')) break;
                            curve.anchors.push_back(ImVec2(x, y));
                            skipWs();
                            if (content[pos] == ',') pos++;
                        }
                        snapshot.push_back(curve);
                    }
                    skipWs();
                    while (pos < content.size() && content[pos] != '}') pos++;
                    if (pos < content.size()) pos++;
                    skipWs();
                    if (content[pos] == ',') pos++;
                }
                if (target) target->push_back(std::move(snapshot));
                skipWs();
                if (content[pos] == ',') pos++;
            }
        } else {
            skipWs();
            if (pos < content.size() && content[pos] == '{') {
                pos++;
                int depth = 1;
                while (pos < content.size() && depth > 0) {
                    if (content[pos] == '{') depth++;
                    else if (content[pos] == '}') depth--;
                    if (depth > 0) pos++;
                }
                if (pos < content.size()) pos++;
            } else if (pos < content.size() && content[pos] == '[') {
                pos++;
                int depth = 1;
                while (pos < content.size() && depth > 0) {
                    if (content[pos] == '[') depth++;
                    else if (content[pos] == ']') depth--;
                    pos++;
                }
            } else if (pos < content.size() && content[pos] == '"') {
                std::string dummy;
                parseString(dummy);
            } else {
                float dummy;
                parseNumber(dummy);
            }
        }
        skipWs();
        if (content[pos] == ',') pos++;
    }
    return true;
}

// ============================================================================
// save — 元数据优先, .icc.json回退
// ============================================================================

void OverlayState::save(const std::string& imagePath) const {
    if (imagePath.empty()) return;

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
                for (char c : imagePath) altKey += (c == '/') ? '\\' : (c == '\\' ? '/' : c);
                rit = rotations->find(altKey);
            }
            if (rit != rotations->end()) {
                rotation = rit->second;
                hasRotation = true;
            }
        }
        const std::vector<BezierCurve>* curvesPtr = nullptr;
        auto cit = imageCurves.find(imagePath);
        if (cit != imageCurves.end() && !cit->second.empty())
            curvesPtr = &cit->second;

        std::string json = serializeSingleImage(rotation, hasRotation, curvesPtr,
                                                  imagePath == currentImage ? &undoStack : nullptr,
                                                  imagePath == currentImage ? &redoStack : nullptr);
        if (!image_meta::writeMeta(imagePath, json)) {
            dbgPrint("[元数据] 写入失败, 回退到 .icc.json: %s\n", imagePath.c_str());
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

void OverlayState::load(const std::string& imagePath) {
    if (imagePath.empty()) return;
    undoStack.clear();
    redoStack.clear();

    // 1. 尝试从图片元数据读取
    if (image_meta::supportsMetadata(imagePath)) {
        std::string meta = image_meta::readMeta(imagePath);
        if (!meta.empty()) {
            int rotation = 0;
            bool hasRotation = false;
            std::vector<BezierCurve> curves;
            std::vector<std::vector<BezierCurve>> undoHist, redoHist;
            if (parseSingleImageMeta(meta, rotation, hasRotation, curves, &undoHist, &redoHist)) {
                if (hasRotation && rotations) {
                    (*rotations)[imagePath] = rotation;
                    std::string rawKey = imagePath;
                    for (auto& c : rawKey) if (c == '/') c = '\\';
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

    // 2. 回退到 .icc.json
    loadFromJson(imagePath);
}

// ============================================================================
// 坐标转换
// ============================================================================

ImVec2 normalizedToScreen(const ImVec2& npos, float centerX, float centerY,
                          float dispW, float dispH, float rotationDeg) {
    float lx = (npos.x - 0.5f) * dispW;
    float ly = (npos.y - 0.5f) * dispH;
    float rad = rotationDeg * 3.14159265358979f / 180.0f;
    float rc = cosf(rad), rs = sinf(rad);
    float rx = rc * lx - rs * ly;
    float ry = rs * lx + rc * ly;
    return ImVec2(centerX + rx, centerY + ry);
}

ImVec2 screenToNormalized(const ImVec2& spos, float centerX, float centerY,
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

std::vector<ImVec2> fitAnchors(const std::vector<ImVec2>& path, int numAnchors) {
    if (path.size() < 3 || numAnchors < 3) return {};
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
    if (totalLen < 1e-6f) return {};

    std::vector<ImVec2> anchors;
    anchors.reserve(numAnchors);
    for (int i = 0; i < numAnchors; i++) {
        float targetDist = (float)i / (float)numAnchors * totalLen;
        int lo = 0, hi = N;
        while (lo < hi - 1) {
            int mid = (lo + hi) / 2;
            if (cumLen[mid] <= targetDist) lo = mid;
            else hi = mid;
        }
        float segLen = cumLen[hi] - cumLen[lo];
        float t = segLen > 1e-6f ? (targetDist - cumLen[lo]) / segLen : 0;
        int nextIdx = hi % N;
        ImVec2 p(
            path[lo].x + t * (path[nextIdx].x - path[lo].x),
            path[lo].y + t * (path[nextIdx].y - path[lo].y)
        );
        anchors.push_back(p);
    }
    return anchors;
}

// ============================================================================
// 圆形生成
// ============================================================================

std::vector<ImVec2> circleAnchors(const ImVec2& p0, const ImVec2& p1, int numAnchors,
                                   float dispW, float dispH) {
    float cx = (p0.x + p1.x) * 0.5f;
    float cy = (p0.y + p1.y) * 0.5f;

    float dx_scr = (p1.x - p0.x) * dispW;
    float dy_scr = (p1.y - p0.y) * dispH;
    float r_scr = sqrtf(dx_scr * dx_scr + dy_scr * dy_scr) * 0.5f;

    float baseAngle = atan2f(dy_scr, dx_scr);

    std::vector<ImVec2> anchors;
    anchors.reserve(numAnchors);
    for (int i = 0; i < numAnchors; i++) {
        float angle = baseAngle + (float)i / (float)numAnchors * 2.0f * 3.14159265358979f;
        float sx = r_scr * cosf(angle);
        float sy = r_scr * sinf(angle);
        anchors.push_back(ImVec2(cx + sx / dispW, cy + sy / dispH));
    }
    return anchors;
}

// ============================================================================
// 直线检测
// ============================================================================

bool isApproximatelyLinear(const std::vector<ImVec2>& path, float aspectThreshold,
                           ImVec2& outStart, ImVec2& outEnd) {
    if (path.size() < 2) return false;

    float minX = path[0].x, maxX = path[0].x;
    float minY = path[0].y, maxY = path[0].y;
    for (const auto& p : path) {
        if (p.x < minX) minX = p.x;
        if (p.x > maxX) maxX = p.x;
        if (p.y < minY) minY = p.y;
        if (p.y > maxY) maxY = p.y;
    }
    float bw = maxX - minX;
    float bh = maxY - minY;
    float major = std::max(bw, bh);
    float minor = std::min(bw, bh);
    if (major < 1e-6f) return false;

    float aspect = major / std::max(minor, 1e-6f);
    if (aspect < aspectThreshold) return false;

    outStart = path.front();
    outEnd = path.back();
    return true;
}

// ============================================================================
// Catmull-Rom 样条
// ============================================================================

ImVec2 catmullRom(const ImVec2& p0, const ImVec2& p1, const ImVec2& p2, const ImVec2& p3, float t) {
    float t2 = t * t;
    float t3 = t2 * t;
    float x = 0.5f * ((2.0f * p1.x) +
                       (-p0.x + p2.x) * t +
                       (2.0f * p0.x - 5.0f * p1.x + 4.0f * p2.x - p3.x) * t2 +
                       (-p0.x + 3.0f * p1.x - 3.0f * p2.x + p3.x) * t3);
    float y = 0.5f * ((2.0f * p1.y) +
                       (-p0.y + p2.y) * t +
                       (2.0f * p0.y - 5.0f * p1.y + 4.0f * p2.y - p3.y) * t2 +
                       (-p0.y + 3.0f * p1.y - 3.0f * p2.y + p3.y) * t3);
    return ImVec2(x, y);
}

std::vector<ImVec2> sampleClosedCurve(const std::vector<ImVec2>& anchors, int segmentsPerArc) {
    std::vector<ImVec2> points;
    int n = (int)anchors.size();
    if (n < 3) return points;

    points.reserve(n * segmentsPerArc);
    for (int i = 0; i < n; i++) {
        const ImVec2& p0 = anchors[(i - 1 + n) % n];
        const ImVec2& p1 = anchors[i];
        const ImVec2& p2 = anchors[(i + 1) % n];
        const ImVec2& p3 = anchors[(i + 2) % n];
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

void drawOverlay(ImDrawList* dl, float centerX, float centerY,
                 float dispW, float dispH, float rotationDeg,
                 float mouseX, float mouseY, float grabRadius) {
    if (!g_overlay.visible) return;
    const auto& curves = g_overlay.currentCurves();
    if (curves.empty() && !g_overlay.isDrawing) return;

    ImU32 curveColor = IM_COL32(33, 150, 243, 255);
    ImU32 handleColor = IM_COL32(255, 255, 255, 220);
    ImU32 handleBorderColor = IM_COL32(33, 150, 243, 255);
    ImU32 hoverColor = IM_COL32(255, 193, 7, 255);
    int segmentsPerArc = 24;

    for (size_t ci = 0; ci < curves.size(); ci++) {
        const auto& curve = curves[ci];
        if (curve.anchors.size() < 3) continue;

        auto samples = sampleClosedCurve(curve.anchors, segmentsPerArc);
        for (auto& p : samples) {
            p = normalizedToScreen(p, centerX, centerY, dispW, dispH, rotationDeg);
        }

        for (size_t i = 0; i < samples.size(); i++) {
            size_t next = (i + 1) % samples.size();
            dl->AddLine(samples[i], samples[next], curveColor, 2.5f);
        }

        for (size_t ai = 0; ai < curve.anchors.size(); ai++) {
            ImVec2 sp = normalizedToScreen(curve.anchors[ai], centerX, centerY,
                                           dispW, dispH, rotationDeg);
            bool isActive = ((int)ci == g_overlay.dragCurveIdx && (int)ai == g_overlay.dragAnchorIdx) ||
                            ((int)ci == g_overlay.hoverCurveIdx && (int)ai == g_overlay.hoverAnchorIdx);
            float r = isActive ? grabRadius : 4.5f;
            ImU32 fillColor = isActive ? hoverColor : handleColor;
            dl->AddCircleFilled(sp, r, fillColor);
            dl->AddCircle(sp, r, handleBorderColor, 0, 2.0f);
        }
    }

    if (g_overlay.isDrawing && g_overlay.drawPoints.size() > 1) {
        ImU32 drawColor = IM_COL32(33, 150, 243, 180);
        for (size_t i = 1; i < g_overlay.drawPoints.size(); i++) {
            dl->AddLine(g_overlay.drawPoints[i - 1], g_overlay.drawPoints[i], drawColor, 2.0f);
        }
        if (g_overlay.drawPoints.size() > 2) {
            dl->AddLine(g_overlay.drawPoints.back(), g_overlay.drawPoints[0],
                       IM_COL32(33, 150, 243, 80), 1.0f);
        }
    }
}

bool findNearestAnchor(float mouseX, float mouseY, float centerX, float centerY,
                       float dispW, float dispH, float rotationDeg, float grabRadius,
                       int& outCurveIdx, int& outAnchorIdx) {
    const auto& curves = g_overlay.currentCurves();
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
