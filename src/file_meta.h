#pragma once
// ============================================================================
// file_meta — 图片标准元数据(EXIF/XMP/注释/PNG文本块)读取与回写 (#2778)
// 编辑器工具面板"元数据"类别: 打开jpg/png时读取条目到面板, 保存时写回文件。
//
// 条目名前缀路由(对应 FcpMetadataItem.name):
//   "EXIF:<TagName>"     EXIF可编辑条目(IFD0/ExifIFD/GPS, 值=格式化文本)
//   "EXIF-BIN:<TagName>" EXIF二进制条目(MakerNotes等UNDEFINED, 值=原始字节)
//   "XMP"                JPEG XMP整段(XML文本)
//   "Comment"            JPEG COM注释段(文本)
//   "PNG:<Keyword>"      PNG tEXt文本块
//   其他                 fcc自定义条目(不参与文件元数据回写)
//
// JPEG写回: EXIF TIFF以原段为基准就地修改(未编辑条目/IFD1缩略图原样保留,
// SOS后的熵编码流不动, 无重编码损失); XMP/COM段按条目替换/插入/删除。
// PNG写回: tEXt块集合按keyword替换(其余chunk原样保留)。
// ============================================================================
#include <string>
#include <vector>
#include <cstdint>

namespace fcp { struct FcpMetadataItem; }

namespace file_meta {

// 源文件是否支持标准元数据读写(按扩展名: jpg/jpeg/png)
bool supportsFileMeta(const std::string& path);

// 读取文件元数据条目 → items(追加; EXIF文本条目type=text, 二进制条目
// type=binary, XMP/Comment/PNG条目type=text)。
// sourceExifOut=原APP1 EXIF段payload(含"Exif\0\0"前缀, 就地编辑基准;
// 无EXIF时为空)。返回false=不支持/读取失败(调用方保持条目为空)。
bool readFileMeta(const std::string& path,
                  std::vector<fcp::FcpMetadataItem>& items,
                  std::vector<uint8_t>& sourceExifOut);

// 保存图片后写回元数据条目(jpg/png)。
// sourceExif=进入编辑器时的原EXIF段(非空⇔读取解析成功; 条目无EXIF修改时
// 原样回写零损失); items=当前全部条目(按name前缀路由, EXIF条目缺失=
// 用户已删除); loaded=readFileMeta成功过(未读取过时不执行删除语义,
// 防止读取失败导致写回时误删文件原有元数据)。
// 返回false=写回失败(图像文件已保存, 调用方提示)。
bool writeFileMeta(const std::string& path,
                   const std::vector<uint8_t>& sourceExif,
                   const std::vector<fcp::FcpMetadataItem>& items,
                   bool loaded);

// items是否含该格式对应的文件元数据条目(jpg: EXIF/XMP/Comment; png: PNG:)
// — 编辑器保存时的写回触发条件(loaded||itemsHaveFileMeta)
bool itemsHaveFileMeta(const std::string& path,
                       const std::vector<fcp::FcpMetadataItem>& items);

} // namespace file_meta
