// ============================================================================
// file_meta.cpp — 图片标准元数据读写实现 (#2778)
// JPEG: EXIF APP1(TIFF就地编辑) + XMP APP1 + COM注释段替换
// PNG:  tEXt文本块替换
// ============================================================================
#include "file_meta.h"
#include "fcp_format.h"
#include "text_encoding.h"   // EXIF ASCII值编码检测→UTF-8
#include "log.h"
#include "file_write_guard.h"
#include <nlohmann/json.hpp>
#include <fstream>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <filesystem>

namespace fs = std::filesystem;
namespace file_meta {

// ── TIFF 字段类型 ──
enum TiffType : uint16_t {
    TT_BYTE=1, TT_ASCII=2, TT_SHORT=3, TT_LONG=4, TT_RATIONAL=5,
    TT_SBYTE=6, TT_UNDEFINED=7, TT_SSHORT=8, TT_SLONG=9, TT_SRATIONAL=10,
    TT_FLOAT=11, TT_DOUBLE=12,
};
static size_t tiffTypeSize(uint16_t t){
    switch(t){
        case TT_BYTE: case TT_ASCII: case TT_SBYTE: case TT_UNDEFINED: return 1;
        case TT_SHORT: case TT_SSHORT: return 2;
        case TT_LONG: case TT_SLONG: case TT_FLOAT: return 4;
        case TT_RATIONAL: case TT_SRATIONAL: case TT_DOUBLE: return 8;
        default: return 0;
    }
}
static bool isNumericTiffType(uint16_t t){
    return t==TT_BYTE||t==TT_SHORT||t==TT_LONG||t==TT_SBYTE||
           t==TT_SSHORT||t==TT_SLONG||t==TT_RATIONAL||t==TT_SRATIONAL||
           t==TT_FLOAT||t==TT_DOUBLE;
}

// ── EXIF tag 定义表 (ifd: 0=IFD0, 1=ExifIFD, 2=GPS IFD) ──
struct TagDef { uint16_t tag; uint16_t ifd; const char* name; uint16_t defType; };
static const TagDef kTagDefs[] = {
    // IFD0 (图像基础)
    {0x0100,0,"ImageWidth",TT_LONG},       {0x0101,0,"ImageLength",TT_LONG},
    {0x010E,0,"ImageDescription",TT_ASCII},{0x010F,0,"Make",TT_ASCII},
    {0x0110,0,"Model",TT_ASCII},           {0x0112,0,"Orientation",TT_SHORT},
    {0x011A,0,"XResolution",TT_RATIONAL},  {0x011B,0,"YResolution",TT_RATIONAL},
    {0x0128,0,"ResolutionUnit",TT_SHORT},  {0x0131,0,"Software",TT_ASCII},
    {0x0132,0,"DateTime",TT_ASCII},        {0x013B,0,"Artist",TT_ASCII},
    {0x013C,0,"HostComputer",TT_ASCII},    {0x8298,0,"Copyright",TT_ASCII},
    {0x0102,0,"BitsPerSample",TT_SHORT},   {0x0103,0,"Compression",TT_SHORT},
    {0x0106,0,"PhotometricInterpretation",TT_SHORT},
    {0x0115,0,"SamplesPerPixel",TT_SHORT}, {0x011C,0,"PlanarConfiguration",TT_SHORT},
    {0x0213,0,"YCbCrPositioning",TT_SHORT},
    // ExifIFD (拍摄参数)
    {0x829A,1,"ExposureTime",TT_RATIONAL}, {0x829D,1,"FNumber",TT_RATIONAL},
    {0x8822,1,"ExposureProgram",TT_SHORT}, {0x8824,1,"SpectralSensitivity",TT_ASCII},
    {0x8827,1,"ISOSpeedRatings",TT_SHORT}, {0x8830,1,"SensitivityType",TT_SHORT},
    {0x8832,1,"ISOSpeed",TT_LONG},         {0x9000,1,"DateTimeOriginal",TT_ASCII},
    {0x9003,1,"DateTimeDigitized",TT_ASCII},{0x9010,1,"OffsetTime",TT_ASCII},
    {0x9011,1,"OffsetTimeOriginal",TT_ASCII},{0x9101,1,"ComponentsConfiguration",TT_UNDEFINED},
    {0x9102,1,"CompressedBitsPerPixel",TT_RATIONAL},
    {0x9201,1,"ShutterSpeedValue",TT_SRATIONAL},
    {0x9202,1,"ApertureValue",TT_RATIONAL},{0x9203,1,"BrightnessValue",TT_SRATIONAL},
    {0x9204,1,"ExposureBiasValue",TT_SRATIONAL},
    {0x9205,1,"MaxApertureValue",TT_RATIONAL},
    {0x9206,1,"SubjectDistance",TT_RATIONAL},
    {0x9207,1,"MeteringMode",TT_SHORT},    {0x9208,1,"LightSource",TT_SHORT},
    {0x9209,1,"Flash",TT_SHORT},           {0x920A,1,"FocalLength",TT_RATIONAL},
    {0x9214,1,"SubjectArea",TT_SHORT},     {0x927C,1,"MakerNote",TT_UNDEFINED},
    {0x9286,1,"UserComment",TT_UNDEFINED}, {0x9290,1,"SubSecTime",TT_ASCII},
    {0x9291,1,"SubSecTimeOriginal",TT_ASCII},{0x9292,1,"SubSecTimeDigitized",TT_ASCII},
    {0xA000,1,"FlashpixVersion",TT_UNDEFINED},{0xA001,1,"ColorSpace",TT_SHORT},
    {0xA002,1,"PixelXDimension",TT_LONG},  {0xA003,1,"PixelYDimension",TT_LONG},
    {0xA004,1,"RelatedSoundFile",TT_ASCII},
    {0xA005,1,"InteroperabilityIFD",TT_LONG},
    {0xA20B,1,"FlashEnergy",TT_RATIONAL},  {0xA20E,1,"FocalPlaneXResolution",TT_RATIONAL},
    {0xA20F,1,"FocalPlaneYResolution",TT_RATIONAL},{0xA210,1,"FocalPlaneResolutionUnit",TT_SHORT},
    {0xA215,1,"ExposureIndex",TT_RATIONAL},{0xA217,1,"SensingMethod",TT_SHORT},
    {0xA300,1,"FileSource",TT_UNDEFINED},  {0xA301,1,"SceneType",TT_UNDEFINED},
    {0xA302,1,"CFAPattern",TT_UNDEFINED},  {0xA401,1,"CustomRendered",TT_SHORT},
    {0xA402,1,"ExposureMode",TT_SHORT},    {0xA403,1,"WhiteBalance",TT_SHORT},
    {0xA404,1,"DigitalZoomRatio",TT_RATIONAL},
    {0xA405,1,"FocalLengthIn35mmFilm",TT_SHORT},
    {0xA406,1,"SceneCaptureType",TT_SHORT},{0xA407,1,"GainControl",TT_SHORT},
    {0xA408,1,"Contrast",TT_SHORT},        {0xA409,1,"Saturation",TT_SHORT},
    {0xA40A,1,"Sharpness",TT_SHORT},       {0xA40C,1,"SubjectDistanceRange",TT_SHORT},
    {0xA420,1,"ImageUniqueID",TT_ASCII},   {0xA430,1,"OwnerName",TT_ASCII},
    {0xA431,1,"SerialNumber",TT_ASCII},    {0xA432,1,"LensSpecification",TT_RATIONAL},
    {0xA433,1,"LensMake",TT_ASCII},        {0xA434,1,"LensModel",TT_ASCII},
    {0xA435,1,"LensSerialNumber",TT_ASCII},
    // GPS IFD
    {0x0000,2,"GPSVersionID",TT_BYTE},     {0x0001,2,"GPSLatitudeRef",TT_ASCII},
    {0x0002,2,"GPSLatitude",TT_RATIONAL},  {0x0003,2,"GPSLongitudeRef",TT_ASCII},
    {0x0004,2,"GPSLongitude",TT_RATIONAL}, {0x0005,2,"GPSAltitudeRef",TT_BYTE},
    {0x0006,2,"GPSAltitude",TT_RATIONAL},  {0x0007,2,"GPSTimeStamp",TT_RATIONAL},
    {0x0008,2,"GPSSatellites",TT_ASCII},   {0x0009,2,"GPSStatus",TT_ASCII},
    {0x000A,2,"GPSMeasureMode",TT_ASCII},  {0x000B,2,"GPSDOP",TT_RATIONAL},
    {0x000C,2,"GPSSpeedRef",TT_ASCII},     {0x000D,2,"GPSSpeed",TT_RATIONAL},
    {0x000E,2,"GPSTrackRef",TT_ASCII},     {0x000F,2,"GPSTrack",TT_RATIONAL},
    {0x0010,2,"GPSImgDirectionRef",TT_ASCII},{0x0011,2,"GPSImgDirection",TT_RATIONAL},
    {0x0012,2,"GPSMapDatum",TT_ASCII},     {0x0013,2,"GPSDestLatitudeRef",TT_ASCII},
    {0x0014,2,"GPSDestLatitude",TT_RATIONAL},{0x0015,2,"GPSDestLongitudeRef",TT_ASCII},
    {0x0016,2,"GPSDestLongitude",TT_RATIONAL},{0x0017,2,"GPSDestBearingRef",TT_ASCII},
    {0x0018,2,"GPSDestBearing",TT_RATIONAL},{0x0019,2,"GPSDestDistanceRef",TT_ASCII},
    {0x001A,2,"GPSDestDistance",TT_RATIONAL},{0x001B,2,"GPSProcessingMethod",TT_UNDEFINED},
    {0x001C,2,"GPSAreaInformation",TT_UNDEFINED},{0x001D,2,"GPSDateStamp",TT_ASCII},
    {0x001E,2,"GPSDifferential",TT_SHORT},
};
static const TagDef* findTagDef(uint16_t tag, uint16_t ifd){
    for(const auto&d:kTagDefs) if(d.tag==tag&&d.ifd==ifd) return &d;
    return nullptr;
}
static const TagDef* findTagDefByName(const std::string& name){
    for(const auto&d:kTagDefs) if(name==d.name) return &d;
    return nullptr;
}
// tag显示名: 表内→标准名, 表外→"Tag0x1234"
static std::string tagName(uint16_t tag, uint16_t ifd){
    const TagDef*d=findTagDef(tag,ifd);
    if(d) return d->name;
    char buf[16]; snprintf(buf,sizeof buf,"Tag0x%04X",tag); return buf;
}

// ── 大小端读写 ──
static uint16_t rdU16(const uint8_t*p,bool be){ return be?(uint16_t(p[0])<<8|p[1]):(uint16_t(p[1])<<8|p[0]); }
static uint32_t rdU32(const uint8_t*p,bool be){
    return be?((uint32_t)p[0]<<24|(uint32_t)p[1]<<16|(uint32_t)p[2]<<8|p[3])
             :((uint32_t)p[3]<<24|(uint32_t)p[2]<<16|(uint32_t)p[1]<<8|p[0]);
}
static void wrU16(std::vector<uint8_t>&o,uint16_t v,bool be){
    if(be){o.push_back(uint8_t(v>>8));o.push_back(uint8_t(v));}
    else  {o.push_back(uint8_t(v));o.push_back(uint8_t(v>>8));}
}
static void wrU32(std::vector<uint8_t>&o,uint32_t v,bool be){
    if(be){o.push_back(uint8_t(v>>24));o.push_back(uint8_t(v>>16));o.push_back(uint8_t(v>>8));o.push_back(uint8_t(v));}
    else  {o.push_back(uint8_t(v));o.push_back(uint8_t(v>>8));o.push_back(uint8_t(v>>16));o.push_back(uint8_t(v>>24));}
}

// ── TIFF 文档模型 ──
struct TEntry { uint16_t tag=0, type=0; uint32_t count=0; std::vector<uint8_t> val; };
struct TiffDoc {
    bool be=false;
    std::vector<TEntry> ifd0, exif, gps, ifd1;   // ifd1=缩略图(原样保留)
};

// 解析一个IFD条目表(不递归子IFD)。返回false=结构异常。
static bool parseIfdEntries(const uint8_t* base, size_t size, uint32_t ifdOff,
                            bool be, std::vector<TEntry>& out, uint32_t* nextIfd){
    if(ifdOff+2>size) return false;
    uint16_t n=rdU16(base+ifdOff,be);
    if(n>512) return false;   // 异常大的条目数=损坏
    size_t tbl=ifdOff+2+(size_t)n*12;
    if(tbl+4>size) return false;
    out.reserve(n);
    for(uint16_t i=0;i<n;i++){
        const uint8_t*e=base+ifdOff+2+(size_t)i*12;
        TEntry t;
        t.tag=rdU16(e,be); t.type=rdU16(e+2,be); t.count=rdU32(e+4,be);
        size_t es=tiffTypeSize(t.type);
        if(!es||t.count>16u*1024*1024) { out.push_back(t); continue; }  // 未知类型保留骨架
        size_t total=es*t.count;
        const uint8_t* vp=e+8;
        if(total>4){
            uint32_t off=rdU32(e+8,be);
            if((size_t)off+total>size){ out.push_back(t); continue; }   // 悬空值
            vp=base+off;
        }
        t.val.assign(vp,vp+total);
        out.push_back(std::move(t));
    }
    if(nextIfd)*nextIfd=rdU32(base+tbl,be);
    return true;
}

// 解析EXIF APP1 payload的TIFF部分(不含"Exif\0\0"6字节前缀)
static bool parseTiff(const uint8_t* p, size_t n, TiffDoc& doc){
    if(n<8) return false;
    if(p[0]=='I'&&p[1]=='I') doc.be=false;
    else if(p[0]=='M'&&p[1]=='M') doc.be=true;
    else return false;
    uint16_t magic=rdU16(p+2,doc.be);
    if(magic!=42) return false;
    uint32_t ifd0Off=rdU32(p+4,doc.be);
    uint32_t next=0;
    if(!parseIfdEntries(p,n,ifd0Off,doc.be,doc.ifd0,&next)) return false;
    // 子IFD指针(ExifIFD 0x8769 / GPS 0x8825): IFD0内的LONG条目值为偏移
    bool ok=true;
    for(const auto&e:doc.ifd0){
        if(e.tag==0x8769&&e.type==TT_LONG&&e.val.size()>=4){
            uint32_t off=rdU32(e.val.data(),doc.be);
            if(off&&off+2<=n&&!parseIfdEntries(p,n,off,doc.be,doc.exif,nullptr)) ok=false;
        }else if(e.tag==0x8825&&e.type==TT_LONG&&e.val.size()>=4){
            uint32_t off=rdU32(e.val.data(),doc.be);
            if(off&&off+2<=n&&!parseIfdEntries(p,n,off,doc.be,doc.gps,nullptr)) ok=false;
        }
    }
    // IFD1(缩略图): IFD0的next指针链, 原样保留(不展开其子IFD)
    while(next&&next+2<=n){
        uint32_t n2=0;
        if(!parseIfdEntries(p,n,next,doc.be,doc.ifd1,&n2)) break;
        next=n2;
        if(doc.ifd1.size()>1024) break;   // 异常链保护
        break;   // 只保留第一个IFD1(常规相机文件仅一个)
    }
    return ok;
}

// ── 条目值文本化 ──
// ASCII→原文(编码检测转UTF-8); 数值→"v"或"v1,v2"; RATIONAL→"a/b";
// UNDEFINED/BYTE二进制语义→EXIF-BIN条目(返回空文本, 由调用方判type)
static std::string entryToText(const TEntry& e, bool be){
    switch(e.type){
    case TT_ASCII: {
        size_t n=e.val.size();
        while(n>0&&e.val[n-1]==0)n--;   // 去尾NUL
        if(!n) return "";
        std::string raw((const char*)e.val.data(),n);
        return textDetectToUTF8(raw,true);
    }
    case TT_SHORT: case TT_SSHORT: case TT_LONG: case TT_SLONG:
    case TT_RATIONAL: case TT_SRATIONAL: case TT_BYTE: case TT_SBYTE:
    case TT_FLOAT: case TT_DOUBLE: {
        std::string s;
        size_t cnt=e.count;
        if(cnt>64) cnt=64;   // 超长数组截断显示
        size_t es=tiffTypeSize(e.type);
        for(size_t i=0;i<cnt;i++){
            const uint8_t* v=e.val.data()+i*es;
            char buf[64];
            switch(e.type){
            case TT_SHORT:  snprintf(buf,sizeof buf,"%u",rdU16(v,be)); break;
            case TT_SSHORT: snprintf(buf,sizeof buf,"%d",(int16_t)rdU16(v,be)); break;
            case TT_LONG:   snprintf(buf,sizeof buf,"%u",rdU32(v,be)); break;
            case TT_SLONG:  snprintf(buf,sizeof buf,"%d",(int32_t)rdU32(v,be)); break;
            case TT_BYTE:   snprintf(buf,sizeof buf,"%u",v[0]); break;
            case TT_SBYTE:  snprintf(buf,sizeof buf,"%d",(int8_t)v[0]); break;
            case TT_RATIONAL: case TT_SRATIONAL: {
                uint32_t a=rdU32(v,be),b=rdU32(v+4,be);
                if(b) snprintf(buf,sizeof buf,"%u/%u",a,b);
                else  snprintf(buf,sizeof buf,"%u/0",a);
                break;
            }
            case TT_FLOAT: { uint32_t x=rdU32(v,be); float f; memcpy(&f,&x,4); snprintf(buf,sizeof buf,"%.6g",f); break; }
            case TT_DOUBLE: { uint32_t lo=rdU32(v,be),hi=rdU32(v+4,be);
                uint64_t x=be?((uint64_t)hi<<32|lo):((uint64_t)lo<<32|hi);
                double d; memcpy(&d,&x,8); snprintf(buf,sizeof buf,"%.8g",d); break; }
            default: buf[0]=0; break;
            }
            if(i)s+=",";
            s+=buf;
        }
        return s;
    }
    default: return "";   // UNDEFINED等二进制
    }
}

// ── 编辑文本 → 条目值(按原条目类型转回; 失败返回false保留原值) ──
// 数值多值: 逗号分隔; RATIONAL: "a/b"或小数(×10000/10000近似)
static bool textToEntryVal(uint16_t type, const std::string& text,
                           std::vector<uint8_t>& out, bool be){
    out.clear();
    size_t es=tiffTypeSize(type);
    if(!es) return false;
    // 拆分逗号分隔token
    std::vector<std::string> toks;
    {
        size_t start=0;
        while(true){
            size_t c=text.find(',',start);
            if(c==std::string::npos){ toks.push_back(text.substr(start)); break; }
            toks.push_back(text.substr(start,c-start));
            start=c+1;
        }
    }
    if(toks.empty()||toks.size()>4096) return false;
    std::vector<uint8_t> buf;
    buf.reserve(es*toks.size());
    for(const auto&tk:toks){
        const char* s=tk.c_str();
        char* end=nullptr;
        switch(type){
        case TT_ASCII:
            buf.insert(buf.end(),tk.begin(),tk.end());
            buf.push_back(0);
            break;
        case TT_BYTE: case TT_SBYTE: {
            long v=strtol(s,&end,10); if(end==s||v<0||v>255) return false;
            buf.push_back((uint8_t)v); break;
        }
        case TT_SHORT: {
            long v=strtol(s,&end,10); if(end==s||v<0||v>65535) return false;
            wrU16(buf,(uint16_t)v,be); break;
        }
        case TT_SSHORT: {
            long v=strtol(s,&end,10); if(end==s||v<-32768||v>32767) return false;
            wrU16(buf,(uint16_t)(int16_t)v,be); break;
        }
        case TT_LONG: {
            long long v=strtoll(s,&end,10); if(end==s||v<0||v>0xFFFFFFFFLL) return false;
            wrU32(buf,(uint32_t)v,be); break;
        }
        case TT_SLONG: {
            long long v=strtoll(s,&end,10); if(end==s||v<-2147483648LL||v>2147483647LL) return false;
            wrU32(buf,(uint32_t)(int32_t)v,be); break;
        }
        case TT_RATIONAL: case TT_SRATIONAL: {
            uint32_t a,b;
            const char* slash=strchr(s,'/');
            if(slash){
                a=(uint32_t)strtoul(s,&end,10); if(end==s) return false;
                const char* s2=slash+1; char* end2=nullptr;
                b=(uint32_t)strtoul(s2,&end2,10); if(end2==s2||b==0) return false;
            }else{
                double d=strtod(s,&end); if(end==s||d<0) return false;
                a=(uint32_t)llround(d*10000.0); b=10000;
                if(a==0){a=0;b=1;}
            }
            wrU32(buf,a,be); wrU32(buf,b,be);
            break;
        }
        case TT_FLOAT: {
            double d=strtod(s,&end); if(end==s) return false;
            float f=(float)d; uint32_t x; memcpy(&x,&f,4);
            wrU32(buf,x,be); break;
        }
        case TT_DOUBLE: {
            double d=strtod(s,&end); if(end==s) return false;
            uint64_t x; memcpy(&x,&d,8);
            uint32_t lo=(uint32_t)(x&0xFFFFFFFFu),hi=(uint32_t)(x>>32);
            wrU32(buf,lo,be); wrU32(buf,hi,be); break;
        }
        default: return false;
        }
    }
    if(buf.size()!=es*toks.size()) return false;
    out=std::move(buf);
    return true;
}

// ── TIFF 序列化(就地修改后重建; 未编辑条目/IFD1原样) ──
// 布局: [8B header][IFD0][ExifIFD][GPS][IFD1][长值数据区]
// 条目按tag升序(TIFF规范); 长值(>4B)写入数据区, 条目内填绝对偏移;
// 子IFD指针条目(0x8769/0x8825, LONG)与IFD0.next指针最后回填。
static void serializeTiff(const TiffDoc& doc, std::vector<uint8_t>& out){
    out.clear();
    out.push_back(doc.be?'M':'I'); out.push_back(doc.be?'M':'I');
    wrU16(out,42,doc.be);
    wrU32(out,8,doc.be);   // IFD0偏移=8(header后紧接)

    struct SerIfd { const std::vector<TEntry>* entries; size_t tableOff; };
    // 值>4字节的条目先占位, 数据区集中追加后回填
    // (val按值拷贝: sorted是serIfd局部变量, 悬垂引用禁用)
    struct Pending { size_t entryValFieldOff; std::vector<uint8_t> val; };
    std::vector<Pending> pendings;

    auto serIfd=[&](const std::vector<TEntry>& es)->size_t{
        size_t tableOff=out.size();
        // 排序副本(tag升序)
        std::vector<TEntry> sorted=es;
        std::stable_sort(sorted.begin(),sorted.end(),
            [](const TEntry&a,const TEntry&b){return a.tag<b.tag;});
        wrU16(out,(uint16_t)sorted.size(),doc.be);
        for(const auto&e:sorted){
            wrU16(out,e.tag,doc.be);
            wrU16(out,e.type,doc.be);
            wrU32(out,e.count,doc.be);
            if(e.val.size()<=4){
                // 内联值: 左对齐填0
                uint8_t pad[4]={0,0,0,0};
                if(!e.val.empty()) memcpy(pad,e.val.data(),e.val.size());
                out.insert(out.end(),pad,pad+4);
            }else{
                size_t fieldOff=out.size();   // 记录值字段位置
                wrU32(out,0,doc.be);          // 偏移占位
                pendings.push_back({fieldOff,e.val});
            }
        }
        wrU32(out,0,doc.be);                  // next占位
        return tableOff;
    };

    // IFD0条目集 = 原ifd0(剔除悬空子IFD指针) + 子IFD指针条目(按需)
    std::vector<TEntry> ifd0=doc.ifd0;
    auto hasTag=[&](const std::vector<TEntry>& es,uint16_t tag){
        for(const auto&e:es) if(e.tag==tag) return true; return false;
    };
    // 子IFD为空时旧指针条目悬空 → 剔除(序列化后按需重建)
    ifd0.erase(std::remove_if(ifd0.begin(),ifd0.end(),[&](const TEntry& e){
        return (e.tag==0x8769&&doc.exif.empty())||(e.tag==0x8825&&doc.gps.empty());
    }),ifd0.end());
    auto mkPtr=[&](uint16_t tag)->TEntry{
        TEntry t; t.tag=tag; t.type=TT_LONG; t.count=1;
        t.val.assign(4,0); return t;
    };
    if(!doc.exif.empty()&&!hasTag(ifd0,0x8769)) ifd0.push_back(mkPtr(0x8769));
    if(!doc.gps.empty()&&!hasTag(ifd0,0x8825)) ifd0.push_back(mkPtr(0x8825));

    size_t ifd0Off=serIfd(ifd0);
    size_t exifOff=doc.exif.empty()?0:serIfd(doc.exif);
    size_t gpsOff=doc.gps.empty()?0:serIfd(doc.gps);
    size_t ifd1Off=doc.ifd1.empty()?0:serIfd(doc.ifd1);

    // 数据区
    for(auto&pd:pendings){
        uint32_t absOff=(uint32_t)out.size();
        // 回填偏移(按文档字节序写)
        if(doc.be){
            out[pd.entryValFieldOff+0]=uint8_t(absOff>>24);
            out[pd.entryValFieldOff+1]=uint8_t(absOff>>16);
            out[pd.entryValFieldOff+2]=uint8_t(absOff>>8);
            out[pd.entryValFieldOff+3]=uint8_t(absOff);
        }else{
            out[pd.entryValFieldOff+0]=uint8_t(absOff);
            out[pd.entryValFieldOff+1]=uint8_t(absOff>>8);
            out[pd.entryValFieldOff+2]=uint8_t(absOff>>16);
            out[pd.entryValFieldOff+3]=uint8_t(absOff>>24);
        }
        out.insert(out.end(),pd.val.begin(),pd.val.end());
        if(out.size()&1) out.push_back(0);   // 偶对齐
    }

    // 回填子IFD指针值(在ifd0表内找tag对应条目)
    auto writeU32At=[&](size_t off,uint32_t v){
        if(doc.be){
            out[off+0]=uint8_t(v>>24);out[off+1]=uint8_t(v>>16);
            out[off+2]=uint8_t(v>>8);out[off+3]=uint8_t(v);
        }else{
            out[off+0]=uint8_t(v);out[off+1]=uint8_t(v>>8);
            out[off+2]=uint8_t(v>>16);out[off+3]=uint8_t(v>>24);
        }
    };
    if(!doc.exif.empty()||!doc.gps.empty()){
        uint16_t n=rdU16(out.data()+ifd0Off,doc.be);
        for(uint16_t i=0;i<n;i++){
            size_t eo=ifd0Off+2+(size_t)i*12;
            uint16_t tag=rdU16(out.data()+eo,doc.be);
            if(tag==0x8769&&exifOff) writeU32At(eo+8,(uint32_t)exifOff);
            else if(tag==0x8825&&gpsOff) writeU32At(eo+8,(uint32_t)gpsOff);
        }
    }
    // IFD0.next → IFD1
    if(ifd1Off){
        uint16_t n=rdU16(out.data()+ifd0Off,doc.be);
        size_t nextField=ifd0Off+2+(size_t)n*12;
        writeU32At(nextField,(uint32_t)ifd1Off);
    }
}

// ============================================================================
// JPEG 段操作 (EXIF APP1 / XMP APP1 / COM 提取与重建)
// ============================================================================
static const char XMP_SIG[]="http://ns.adobe.com/xap/1.0/";   // +'\0'共29字节
static const size_t XMP_SIG_LEN=29;
// (#2778) fcc自定义条目独立段标识 — 与曲线数据的FCCmeta段(image_meta:
// APP2 "ICCmeta\0"/tEXt "fcc-meta")分开存储, 互不覆盖
static const uint8_t FCCITEM_MAGIC[8]={'F','C','C','i','t','e','m',0};
static const char* FCCITEM_PNG_KW="fcc-meta-items";

// 段描述: SOS前的段(marker≠SOI)
struct JSeg { uint8_t marker; size_t segOff; uint16_t segLen; };  // segOff=长度字段起点
// 扫描SOS前的段; 返回false=非JPEG/结构损坏
static bool scanJpegSegs(const uint8_t* d, size_t n, std::vector<JSeg>& out){
    if(n<4||d[0]!=0xFF||d[1]!=0xD8) return false;
    size_t pos=2;
    while(pos+3<n){
        if(d[pos]!=0xFF){ pos++; continue; }
        while(pos<n&&d[pos]==0xFF) pos++;
        if(pos>=n) return false;
        uint8_t m=d[pos++];
        if(m==0xD9||m==0x01||(m>=0xD0&&m<=0xD7)) continue;   // 独立标记
        if(m==0xDA) return true;   // SOS: 段区结束
        if(pos+1>=n) return false;
        uint16_t len=(uint16_t(d[pos])<<8)|d[pos+1];
        if(len<2||pos+len>n) return false;
        out.push_back({m,pos,len});
        pos+=len;
    }
    return false;
}
static bool isExifApp1(const uint8_t* d,const JSeg& s){
    return s.marker==0xE1&&s.segLen>=2+6&&memcmp(d+s.segOff+2,"Exif\0\0",6)==0;
}
static bool isXmpApp1(const uint8_t* d,const JSeg& s){
    return s.marker==0xE1&&s.segLen>=2+XMP_SIG_LEN&&
           memcmp(d+s.segOff+2,XMP_SIG,XMP_SIG_LEN)==0;
}

// JPEG重建: SOI + [新EXIF段][新XMP段][新COM段][新fcc条目段集(可选)](按需) + 原其余段
// (跳过旧EXIF/XMP/COM/fcc条目段; 曲线FCCmeta段"ICCmeta\0"等其余段原样保留)
// + SOS后熵流原样
static bool rebuildJpeg(const std::vector<uint8_t>& src,
                        const std::vector<uint8_t>* exifSeg,   // 完整段含FF E1+长度
                        const std::vector<uint8_t>* xmpSeg,
                        const std::vector<uint8_t>* comSeg,
                        const std::vector<std::vector<uint8_t>>* fccSegs,
                        std::vector<uint8_t>& out){
    std::vector<JSeg> segs;
    if(!scanJpegSegs(src.data(),src.size(),segs)){
        // 段区异常: 保守原样返回(不动文件)
        out=src;
        return (exifSeg||xmpSeg||comSeg||fccSegs) ? false : true;
    }
    out.clear();
    out.reserve(src.size()+(exifSeg?exifSeg->size():0)+(xmpSeg?xmpSeg->size():0)
                +(comSeg?comSeg->size():0)+64);
    out.push_back(0xFF);out.push_back(0xD8);
    if(exifSeg)out.insert(out.end(),exifSeg->begin(),exifSeg->end());
    if(xmpSeg)out.insert(out.end(),xmpSeg->begin(),xmpSeg->end());
    if(comSeg)out.insert(out.end(),comSeg->begin(),comSeg->end());
    if(fccSegs)for(const auto&s:*fccSegs)out.insert(out.end(),s.begin(),s.end());
    // 复制原段: SOS前的其余段 + SOS起熵流
    size_t pos=2;
    bool sosCopied=false;
    while(pos+1<src.size()){
        if(src[pos]!=0xFF){ out.push_back(src[pos++]); continue; }
        while(pos<src.size()&&src[pos]==0xFF) pos++;
        if(pos>=src.size()) break;
        uint8_t m=src[pos];
        if(m==0xD9||m==0x01||(m>=0xD0&&m<=0xD7)){
            out.push_back(0xFF);out.push_back(m);pos++;continue;
        }
        if(m==0xDA){
            // SOS段+其后全部熵流原样拷贝
            out.insert(out.end(),src.begin()+pos-1,src.end());
            sosCopied=true;
            break;
        }
        if(pos+1>=src.size()) break;
        pos++;   // 跳过marker字节
        uint16_t len=(uint16_t(src[pos])<<8)|src[pos+1];
        if(len<2||pos+len>src.size()) break;
        bool skip=(m==0xFE)||(m==0xE1&&(
            (len>=2+6&&memcmp(src.data()+pos+2,"Exif\0\0",6)==0)||
            (len>=2+XMP_SIG_LEN&&memcmp(src.data()+pos+2,XMP_SIG,XMP_SIG_LEN)==0)));
        if(!skip&&m==0xE2&&len>=2+8&&
           memcmp(src.data()+pos+2,FCCITEM_MAGIC,8)==0) skip=true;   // 旧fcc条目段
        if(!skip){
            out.push_back(0xFF);out.push_back(m);
            out.insert(out.end(),src.begin()+pos,src.begin()+pos+len);
        }
        pos+=len;
    }
    return sosCopied;
}

// 组装完整JPEG段: FF <marker> <len BE> payload...
static void makeJpegSeg(uint8_t marker,const std::vector<uint8_t>& payload,
                        std::vector<uint8_t>& out){
    size_t total=2+payload.size();
    if(total>65535) return;   // 超单段上限: 调用方保证不发生(EXIF超限提示)
    out.push_back(0xFF);out.push_back(marker);
    out.push_back(uint8_t(total>>8));out.push_back(uint8_t(total));
    out.insert(out.end(),payload.begin(),payload.end());
}

// ============================================================================
// 编辑应用: items → TiffDoc (就地修改语义)
// ============================================================================
// 条目名→(bin, tag名): "EXIF:Make"→(false,"Make"); "EXIF-BIN:MakerNote"→(true,…)
static bool parseExifItemName(const std::string& name, bool& bin, std::string& tag){
    if(name.rfind("EXIF-BIN:",0)==0){ bin=true; tag=name.substr(9); return true; }
    if(name.rfind("EXIF:",0)==0){ bin=false; tag=name.substr(5); return true; }
    return false;
}

// items中的EXIF条目应用到doc(就地: 未在items中的条目=用户删除;
// 文本按原类型转回, 失败保留原值; 新增条目用表类型)。
// 返回false=items无任何EXIF前缀条目(调用方跳过EXIF写回, 原段原样)。
static bool applyExifItems(TiffDoc& doc,
                           const std::vector<fcp::FcpMetadataItem>& items){
    struct Edit {
        bool bin=false;
        uint16_t tag=0, ifd=0, defType=TT_ASCII;
        std::string text;             // text条目: 编辑文本
        std::vector<uint8_t> raw;     // bin条目: 原始字节
    };
    std::vector<Edit> edits;
    bool anyExif=false;
    for(const auto&it:items){
        bool bin=false; std::string tn;
        if(!parseExifItemName(it.name,bin,tn)) continue;
        anyExif=true;
        Edit ed;
        ed.bin=bin; ed.text=it.text(); ed.raw=it.data;
        const TagDef* td=findTagDefByName(tn);
        if(td){
            ed.tag=td->tag; ed.ifd=td->ifd; ed.defType=td->defType;
        }else if(tn.rfind("Tag0x",0)==0){
            // 表外tag: "Tag0x1234"形式; IFD归属按tag号段推断
            ed.tag=(uint16_t)strtoul(tn.c_str()+5,nullptr,16);
            if(!ed.tag) continue;
            ed.ifd=(ed.tag<=0x001F)?2:((ed.tag>=0x829A)?1:0);
            ed.defType=TT_ASCII;
        }else{
            continue;   // 无法识别的tag名: 忽略(可能是fcc条目误加前缀)
        }
        edits.push_back(std::move(ed));
    }
    if(!anyExif) return false;

    auto hasEdit=[&](uint16_t ifd,uint16_t tag)->Edit*{
        for(auto&e:edits) if(e.ifd==ifd&&e.tag==tag) return &e;
        return nullptr;
    };
    auto applyIfd=[&](std::vector<TEntry>& es,uint16_t ifd){
        // 删除: 无对应edit的条目(子IFD指针条目由序列化管理)
        es.erase(std::remove_if(es.begin(),es.end(),[&](const TEntry& e){
            if(e.tag==0x8769||e.tag==0x8825) return false;
            return hasEdit(ifd,e.tag)==nullptr;
        }),es.end());
        // 修改
        for(auto&e:es){
            if(e.tag==0x8769||e.tag==0x8825) continue;
            Edit* ed=hasEdit(ifd,e.tag);
            if(!ed) continue;
            size_t es_=tiffTypeSize(e.type);
            if(ed->bin){
                e.val=ed->raw;
                e.count=es_?(uint32_t)(e.val.size()/es_):(uint32_t)e.val.size();
            }else{
                std::vector<uint8_t> nv;
                if(es_&&textToEntryVal(e.type,ed->text,nv,doc.be)){
                    e.val=std::move(nv);
                    e.count=(uint32_t)(e.val.size()/es_);
                }
                // 转换失败: 保留原值(用户输入非法)
            }
        }
        // 新增(items有而doc无)
        for(auto&ed:edits){
            if(ed.ifd!=ifd) continue;
            bool exists=false;
            for(const auto&e:es) if(e.tag==ed.tag){exists=true;break;}
            if(exists) continue;
            TEntry t;
            t.tag=ed.tag;
            t.type=ed.bin?TT_UNDEFINED:ed.defType;
            size_t es_=tiffTypeSize(t.type);
            if(!es_) continue;
            if(ed.bin){
                t.val=ed.raw;
            }else{
                std::vector<uint8_t> nv;
                if(!textToEntryVal(t.type,ed.text,nv,doc.be)) continue;
                t.val=std::move(nv);
            }
            t.count=(uint32_t)(t.val.size()/es_);
            if(t.count) es.push_back(std::move(t));
        }
    };
    applyIfd(doc.ifd0,0);
    applyIfd(doc.exif,1);
    applyIfd(doc.gps,2);
    return true;
}

// ============================================================================
// PNG tEXt 读写 (其余chunk原样保留)
// ============================================================================
static const uint8_t PNG_SIG[8]={137,80,78,71,13,10,26,10};
static uint32_t pngCRC(const uint8_t* d,size_t n){
    static uint32_t tbl[256]; static bool init=false;
    if(!init){
        for(uint32_t i=0;i<256;i++){
            uint32_t c=i;
            for(int k=0;k<8;k++) c=(c&1)?(0xEDB88320u^(c>>1)):(c>>1);
            tbl[i]=c;
        }
        init=true;
    }
    uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c=tbl[(c^d[i])&0xFF]^(c>>8);
    return c^0xFFFFFFFFu;
}

// ============================================================================
// 公共 API
// ============================================================================
// (定义在文件尾FCCmeta桥接区) 条目名是否为文件元数据前缀条目(EXIF:/EXIF-BIN:/XMP/Comment/PNG:)
static bool isFileMetaItem(const std::string& name);
// (定义在文件尾) 无前缀文件级条目→FCCmeta段JSON
static std::string serializeFccItems(const std::vector<fcp::FcpMetadataItem>& items);
// (定义在文件尾) FCCmeta段JSON→无前缀条目(追加)
static void parseFccItems(const std::string& jsonStr,
                          std::vector<fcp::FcpMetadataItem>& items);

static bool readFileAll(const std::string& path, std::vector<uint8_t>& out){
    std::ifstream f(fs::u8path(path),std::ios::binary);
    if(!f) return false;
    f.seekg(0,std::ios::end);
    size_t sz=(size_t)f.tellg();
    if(sz==0||sz>64*1024*1024) return false;
    f.seekg(0);
    out.resize(sz);
    f.read((char*)out.data(),sz);
    return f.good()||f.eof();
}
static bool writeFileAll(const std::string& path, const std::vector<uint8_t>& data){
    std::ofstream f(fs::u8path(path),std::ios::binary|std::ios::trunc);
    if(!f) return false;
    f.write((const char*)data.data(),(std::streamsize)data.size());
    return f.good();
}

bool supportsFileMeta(const std::string& path){
    size_t dot=path.find_last_of('.');
    if(dot==std::string::npos) return false;
    std::string ext=path.substr(dot+1);
    for(auto&c:ext) c=(char)tolower((unsigned char)c);
    return ext=="jpg"||ext=="jpeg"||ext=="png";
}

bool readFileMeta(const std::string& path,
                  std::vector<fcp::FcpMetadataItem>& items,
                  std::vector<uint8_t>& sourceExifOut){
    sourceExifOut.clear();
    std::vector<uint8_t> data;
    if(!readFileAll(path,data)) return false;
    const uint8_t* d=data.data(); size_t n=data.size();

    auto addItem=[&](const char* name,const char* type,
                     const void* p, size_t sz){
        fcp::FcpMetadataItem it;
        it.name=name; it.type=type;
        it.data.assign((const uint8_t*)p,(const uint8_t*)p+sz);
        items.push_back(std::move(it));
    };

    if(n>=4&&d[0]==0xFF&&d[1]==0xD8){
        // ── JPEG: EXIF APP1 + XMP APP1 + COM + fcc条目段(APP2 FCCitem) ──
        std::vector<JSeg> segs;
        if(!scanJpegSegs(d,n,segs)) return false;
        std::string fccItemPayload;   // 多段按文件序拼接
        for(const auto&s:segs){
            const uint8_t* sp=d+s.segOff+2;   // 段payload起点(长度字段后)
            size_t plen=(size_t)s.segLen-2;
            if(isExifApp1(d,s)){
                // payload: "Exif\0\0" + TIFF
                sourceExifOut.assign(sp,sp+plen);
                if(plen>6){
                    TiffDoc doc;
                    if(parseTiff(sp+6,plen-6,doc)){
                        auto pushIfd=[&](const std::vector<TEntry>& es,uint16_t ifd){
                            for(const auto&e:es){
                                // 跳过子IFD偏移指针条目: 改数值会改坏结构
                                // (0x8769 ExifIFD / 0x8825 GPS / 0xA005 Interop /
                                //  0x014A SubIFDs), 序列化时按需重建
                                if(e.tag==0x8769||e.tag==0x8825||
                                   e.tag==0xA005||e.tag==0x014A) continue;
                                std::string tn=tagName(e.tag,ifd);
                                std::string txt=entryToText(e,doc.be);
                                if(e.type==TT_ASCII||isNumericTiffType(e.type)){
                                    std::string nm=std::string("EXIF:")+tn;
                                    addItem(nm.c_str(),"text",txt.data(),txt.size());
                                }else{
                                    // UNDEFINED等二进制 → 不可编辑条目
                                    std::string nm=std::string("EXIF-BIN:")+tn;
                                    addItem(nm.c_str(),"binary",e.val.data(),e.val.size());
                                }
                            }
                        };
                        pushIfd(doc.ifd0,0);
                        pushIfd(doc.exif,1);
                        pushIfd(doc.gps,2);
                        // IFD1(缩略图)不入条目: 序列化时原样保留
                    }else{
                        dbgPrint("[file_meta#2778] EXIF TIFF解析失败(结构异常): %s\n",path.c_str());
                        // 解析失败: 清空sourceExif — 写回时保留旧段原样
                        // (非空 ⇔ 解析成功 ⇔ 条目曾进入items, 删除语义可信)
                        sourceExifOut.clear();
                    }
                }
            }else if(isXmpApp1(d,s)){
                if(plen>XMP_SIG_LEN){
                    std::string xml((const char*)sp+XMP_SIG_LEN,plen-XMP_SIG_LEN);
                    std::string u8=textDetectToUTF8(xml,true);
                    addItem("XMP","text",u8.data(),u8.size());
                }
            }else if(s.marker==0xFE){
                // COM注释
                std::string txt((const char*)sp,plen);
                while(!txt.empty()&&txt.back()==0) txt.pop_back();
                std::string u8=textDetectToUTF8(txt,true);
                addItem("Comment","text",u8.data(),u8.size());
            }else if(s.marker==0xE2&&plen>=8&&
                     memcmp(sp,FCCITEM_MAGIC,8)==0){
                // fcc条目段(APP2 FCCitem, 多段按序拼接)
                fccItemPayload.append((const char*)sp+8,plen-8);
            }
        }
        // fcc条目段JSON → 无前缀条目
        parseFccItems(fccItemPayload,items);
        // 格式支持+文件可读即true(无条目也是有效读取: 保存写回/删除语义可用)
        return true;
    }
    if(n>=8&&!memcmp(d,PNG_SIG,8)){
        // ── PNG: tEXt块 + fcc条目块(fcc-meta-items) ──
        // (iTXt/zTXt/曲线fcc-meta块不动不显示, 写回时原样保留)
        std::string fccItemPayload;
        size_t pos=8;
        while(pos+8<=n){
            uint32_t cl=((uint32_t)d[pos]<<24)|((uint32_t)d[pos+1]<<16)|
                        ((uint32_t)d[pos+2]<<8)|d[pos+3];
            char type[5]={0}; memcpy(type,d+pos+4,4);
            if((size_t)cl>n-pos-12) break;
            if(!strcmp(type,"tEXt")&&cl>0){
                const uint8_t* cd=d+pos+8;
                size_t kw=0;
                while(kw<cl&&cd[kw]!=0) kw++;
                if(kw<cl){
                    std::string keyword((const char*)cd,kw);
                    if(keyword==FCCITEM_PNG_KW){
                        // fcc条目块(单chunk完整JSON)
                        fccItemPayload.assign((const char*)cd+kw+1,cl-kw-1);
                    }else if(keyword!="fcc-meta"){
                        // fcc-meta=曲线数据块(image_meta), 不作普通文本条目暴露
                        std::string val((const char*)cd+kw+1,cl-kw-1);
                        std::string u8=textDetectToUTF8(val,true);
                        std::string nm=std::string("PNG:")+keyword;
                        addItem(nm.c_str(),"text",u8.data(),u8.size());
                    }
                }
            }
            pos+=12+cl;
            if(!strcmp(type,"IEND")) break;
        }
        parseFccItems(fccItemPayload,items);
        return true;
    }
    return false;
}

bool writeFileMeta(const std::string& path,
                   const std::vector<uint8_t>& sourceExif,
                   const std::vector<fcp::FcpMetadataItem>& items,
                   bool loaded){
    FileWriteGuard guard;
    std::vector<uint8_t> data;
    if(!readFileAll(path,data)) return false;
    const uint8_t* d=data.data(); size_t n=data.size();

    // 预扫items: 各类条目
    bool hasExif=false,hasXmp=false,hasCom=false;
    std::vector<std::pair<std::string,std::string>> pngTexts;
    std::string xmpXml,comText;
    bool anyCustom=false;   // 无前缀文件级条目存在(→fcc条目段要写)
    for(const auto&it:items){
        if(it.name=="XMP"){ if(!hasXmp){xmpXml=it.text();hasXmp=true;} }
        else if(it.name=="Comment"){ if(!hasCom){comText=it.text();hasCom=true;} }
        else if(it.name.rfind("PNG:",0)==0){
            pngTexts.push_back({it.name.substr(4),it.text()});
        }else{
            bool bin=false; std::string tn;
            if(parseExifItemName(it.name,bin,tn)) hasExif=true;
            else if(it.frame<0) anyCustom=true;
        }
    }

    if(n>=4&&d[0]==0xFF&&d[1]==0xD8){
        // ── JPEG写回 ──
        // fcc条目段(APP2 FCCitem)构造: 有自定义条目或旧段存在(空集=清段);
        // JSON payload按单段上限拆分多段(与image_meta FCCmeta拆分同规则)
        std::vector<std::vector<uint8_t>> fccSegs;
        std::vector<std::vector<uint8_t>>* fccSegsPtr=nullptr;
        {
            bool oldFccSeg=false;
            std::vector<JSeg> probe;
            if(scanJpegSegs(d,n,probe))
                for(const auto&s:probe)
                    if(s.marker==0xE2&&s.segLen>=2+8&&
                       memcmp(d+s.segOff+2,FCCITEM_MAGIC,8)==0){oldFccSeg=true;break;}
            if(anyCustom||oldFccSeg){
                std::string fccJson=serializeFccItems(items);
                const size_t MAXC=65533-8;
                size_t off=0;
                do{
                    size_t chunk=std::min(fccJson.size()-off,MAXC);
                    std::vector<uint8_t> payload(FCCITEM_MAGIC,FCCITEM_MAGIC+8);
                    payload.insert(payload.end(),fccJson.begin()+off,
                                   fccJson.begin()+off+chunk);
                    std::vector<uint8_t> seg;
                    makeJpegSeg(0xE2,payload,seg);
                    if(seg.empty())return false;   // 不应发生(chunk已限)
                    fccSegs.push_back(std::move(seg));
                    off+=chunk;
                }while(off<fccJson.size());
                fccSegsPtr=&fccSegs;
            }
        }
        std::vector<uint8_t>* exifSeg=nullptr;
        std::vector<uint8_t> exifSegBuf;
        if(hasExif){
            TiffDoc doc;
            bool parsed=false;
            if(sourceExif.size()>6&&!memcmp(sourceExif.data(),"Exif\0\0",6))
                parsed=parseTiff(sourceExif.data()+6,sourceExif.size()-6,doc);
            if(!parsed) doc=TiffDoc();   // 原段无效/缺失: 从条目全新构建(小端)
            if(applyExifItems(doc,items)){
                std::vector<uint8_t> tiff;
                serializeTiff(doc,tiff);
                std::vector<uint8_t> payload;
                payload.reserve(6+tiff.size());
                payload.insert(payload.end(),{'E','x','i','f',0,0});
                payload.insert(payload.end(),tiff.begin(),tiff.end());
                if(payload.size()+2<=65535){
                    makeJpegSeg(0xE1,payload,exifSegBuf);
                    exifSeg=&exifSegBuf;
                }else{
                    dbgPrint("[file_meta#2778] EXIF段超64KB上限, 跳过写回: %s\n",path.c_str());
                }
            }
        }else if(loaded&&!sourceExif.empty()){
            // 读取成功过且条目被用户删光(sourceExif非空⇔解析成功⇔条目曾存在)
            // → 剔除旧段; 未读取过(sourceExif空)不动
            exifSeg=&exifSegBuf;   // 空段=不写, 旧段被跳过
        }
        std::vector<uint8_t>* xmpSeg=nullptr;
        std::vector<uint8_t> xmpSegBuf;
        if(hasXmp&&!xmpXml.empty()){
            std::vector<uint8_t> payload;
            payload.reserve(XMP_SIG_LEN+xmpXml.size());
            payload.insert(payload.end(),XMP_SIG,XMP_SIG+XMP_SIG_LEN);
            payload.insert(payload.end(),xmpXml.begin(),xmpXml.end());
            if(payload.size()+2<=65535){
                makeJpegSeg(0xE1,payload,xmpSegBuf);
                xmpSeg=&xmpSegBuf;
            }
        }
        std::vector<uint8_t>* comSeg=nullptr;
        std::vector<uint8_t> comSegBuf;
        if(hasCom&&!comText.empty()){
            std::vector<uint8_t> payload(comText.begin(),comText.end());
            payload.push_back(0);
            if(payload.size()+2<=65535){
                makeJpegSeg(0xFE,payload,comSegBuf);
                comSeg=&comSegBuf;
            }
        }
        if(!exifSeg&&!xmpSeg&&!comSeg&&!fccSegsPtr) {
            // 无任何段要写: 不动文件
            return true;
        }
        std::vector<uint8_t> out;
        if(!rebuildJpeg(data,exifSeg,xmpSeg,comSeg,fccSegsPtr,out)) return false;
        if(out.size()<4) return false;
        return writeFileAll(path,out);
    }
    if(n>=8&&!memcmp(d,PNG_SIG,8)){
        // ── PNG写回: tEXt集合替换 + fcc条目块 ──
        // items的PNG:条目=最终集合(读取集内被删的keyword在items缺失→剔除);
        // fcc条目块(fcc-meta-items)按自定义条目重建; 曲线数据块(fcc-meta)与
        // iTXt/zTXt等其余chunk原样保留。
        // fcc块构造: 有自定义条目或旧块存在(空集=清块)
        std::vector<uint8_t> fccChunk;
        bool fccDirty=false;
        {
            bool oldFcc=false;
            for(size_t pos=8;pos+8<=n;){
                uint32_t cl=((uint32_t)d[pos]<<24)|((uint32_t)d[pos+1]<<16)|
                            ((uint32_t)d[pos+2]<<8)|d[pos+3];
                char type[5]={0}; memcpy(type,d+pos+4,4);
                if((size_t)cl>n-pos-12) break;
                if(!strcmp(type,"tEXt")&&cl>(strlen(FCCITEM_PNG_KW))){
                    const uint8_t* cd=d+pos+8;
                    if(!memcmp(cd,FCCITEM_PNG_KW,strlen(FCCITEM_PNG_KW))&&
                       cd[strlen(FCCITEM_PNG_KW)]==0){oldFcc=true;break;}
                }
                pos+=12+cl;
                if(!strcmp(type,"IEND")) break;
            }
            if(anyCustom||oldFcc){
                fccDirty=true;
                std::string fccJson=serializeFccItems(items);
                std::string kw=FCCITEM_PNG_KW;
                std::vector<uint8_t> cd(kw.begin(),kw.end());
                cd.push_back(0);
                cd.insert(cd.end(),fccJson.begin(),fccJson.end());
                uint32_t cl=(uint32_t)cd.size();
                fccChunk.reserve(12+cl);
                fccChunk.push_back(uint8_t(cl>>24));fccChunk.push_back(uint8_t(cl>>16));
                fccChunk.push_back(uint8_t(cl>>8));fccChunk.push_back(uint8_t(cl));
                fccChunk.insert(fccChunk.end(),{'t','E','X','t'});
                fccChunk.insert(fccChunk.end(),cd.begin(),cd.end());
                uint32_t crc=pngCRC(fccChunk.data()+4,4+cl);
                fccChunk.push_back(uint8_t(crc>>24));fccChunk.push_back(uint8_t(crc>>16));
                fccChunk.push_back(uint8_t(crc>>8));fccChunk.push_back(uint8_t(crc));
            }
        }
        if(pngTexts.empty()&&!loaded&&!fccDirty) return true;
        std::vector<uint8_t> pngItems;   // 新tEXt块(完整含长度/CRC)
        for(auto&kv:pngTexts){
            std::vector<uint8_t> chunkData;
            chunkData.reserve(kv.first.size()+1+kv.second.size());
            chunkData.insert(chunkData.end(),kv.first.begin(),kv.first.end());
            chunkData.push_back(0);
            chunkData.insert(chunkData.end(),kv.second.begin(),kv.second.end());
            uint32_t cl=(uint32_t)chunkData.size();
            std::vector<uint8_t> chunk;
            chunk.reserve(12+cl);
            chunk.push_back(uint8_t(cl>>24));chunk.push_back(uint8_t(cl>>16));
            chunk.push_back(uint8_t(cl>>8));chunk.push_back(uint8_t(cl));
            chunk.insert(chunk.end(),{'t','E','X','t'});
            chunk.insert(chunk.end(),chunkData.begin(),chunkData.end());
            uint32_t crc=pngCRC(chunk.data()+4,4+cl);
            chunk.push_back(uint8_t(crc>>24));chunk.push_back(uint8_t(crc>>16));
            chunk.push_back(uint8_t(crc>>8));chunk.push_back(uint8_t(crc));
            pngItems.insert(pngItems.end(),chunk.begin(),chunk.end());
        }
        // 重建: 新tEXt+fcc块插IEND前; 旧普通tEXt与旧fcc块跳过(替代/删除),
        // 曲线数据块(fcc-meta)与其余chunk原样保留
        std::vector<uint8_t> out;
        out.reserve(n+pngItems.size()+fccChunk.size()+64);
        out.insert(out.end(),PNG_SIG,PNG_SIG+8);
        size_t pos=8;
        bool sawIend=false;
        while(pos+8<=n){
            uint32_t cl=((uint32_t)d[pos]<<24)|((uint32_t)d[pos+1]<<16)|
                        ((uint32_t)d[pos+2]<<8)|d[pos+3];
            char type[5]={0}; memcpy(type,d+pos+4,4);
            if((size_t)cl>n-pos-12){
                dbgPrint("[file_meta#2778] PNG块长度越界, 放弃写回: %s\n",path.c_str());
                return false;
            }
            if(!strcmp(type,"tEXt")){
                // 判定keyword: fcc-meta(曲线数据)=保留原样;
                // fcc-meta-items(旧fcc条目块)与普通tEXt=跳过(被新集合替代)
                const uint8_t* cd=d+pos+8;
                size_t maxKw=cl;
                bool isCurve=false,isFccItems=false;
                const size_t kwl=strlen("fcc-meta"),kwi=strlen(FCCITEM_PNG_KW);
                if(maxKw>kwl&&!memcmp(cd,"fcc-meta",kwl)&&cd[kwl]==0) isCurve=true;
                else if(maxKw>kwi&&!memcmp(cd,FCCITEM_PNG_KW,kwi)&&cd[kwi]==0) isFccItems=true;
                if(isCurve){
                    out.insert(out.end(),d+pos,d+pos+12+cl);
                }
                pos+=12+cl;
                continue;
            }
            if(!strcmp(type,"IEND")){
                out.insert(out.end(),pngItems.begin(),pngItems.end());
                if(fccDirty)out.insert(out.end(),fccChunk.begin(),fccChunk.end());
                out.insert(out.end(),d+pos,d+pos+12+cl);
                sawIend=true;
                break;
            }
            out.insert(out.end(),d+pos,d+pos+12+cl);
            pos+=12+cl;
        }
        if(!sawIend){
            dbgPrint("[file_meta#2778] PNG无IEND, 放弃写回: %s\n",path.c_str());
            return false;
        }
        return writeFileAll(path,out);
    }
    return false;
}

// items是否含该格式对应的文件元数据条目(jpg: EXIF/XMP/Comment; png: PNG:)
bool itemsHaveFileMeta(const std::string& path,
                       const std::vector<fcp::FcpMetadataItem>& items){
    if(!supportsFileMeta(path)) return false;
    size_t dot=path.find_last_of('.');
    std::string ext=path.substr(dot+1);
    for(auto&c:ext) c=(char)tolower((unsigned char)c);
    bool isPng=(ext=="png");
    for(const auto&it:items){
        if(isPng){ if(it.name.rfind("PNG:",0)==0) return true; }
        else{
            if(it.name=="XMP"||it.name=="Comment") return true;
            bool bin=false; std::string tn;
            if(parseExifItemName(it.name,bin,tn)) return true;
        }
    }
    return false;
}

// ============================================================================
// fcc自定义条目(无前缀)↔独立段读写 (段标识见文件头 FCCITEM_MAGIC/FCCITEM_PNG_KW):
//   JPEG: APP2 magic "FCCitem\0" + JSON payload(多段拆分, 按序拼接)
//   PNG:  tEXt keyword "fcc-meta-items" + JSON payload(单chunk)
// JSON: {"items":[{"name","type","data"(base64)}]} — data二进制安全
// ============================================================================
static const char* B64_CHARS="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static std::string b64Encode(const uint8_t* p,size_t n){
    std::string out;
    out.reserve((n+2)/3*4);
    for(size_t i=0;i<n;i+=3){
        uint32_t v=(uint32_t)p[i]<<16;
        if(i+1<n)v|=(uint32_t)p[i+1]<<8;
        if(i+2<n)v|=p[i+2];
        out.push_back(B64_CHARS[(v>>18)&63]);
        out.push_back(B64_CHARS[(v>>12)&63]);
        out.push_back(i+1<n?B64_CHARS[(v>>6)&63]:'=');
        out.push_back(i+2<n?B64_CHARS[v&63]:'=');
    }
    return out;
}
static bool b64Decode(const std::string& s,std::vector<uint8_t>& out){
    auto val=[&](char c)->int{
        if(c>='A'&&c<='Z')return c-'A';
        if(c>='a'&&c<='z')return c-'a'+26;
        if(c>='0'&&c<='9')return c-'0'+52;
        if(c=='+')return 62;
        if(c=='/')return 63;
        return -1;
    };
    if(s.size()%4)return false;
    out.clear(); out.reserve(s.size()/4*3);
    for(size_t i=0;i<s.size();i+=4){
        int v0=val(s[i]),v1=val(s[i+1]),v2=val(s[i+2]),v3=val(s[i+3]);
        if(v0<0||v1<0)return false;
        uint32_t v=(uint32_t)v0<<18|(uint32_t)v1<<12;
        out.push_back(uint8_t(v>>16));
        if(s[i+2]!='='){ if(v2<0)return false; v|=(uint32_t)v2<<6; out.push_back(uint8_t(v>>8)); }
        if(s[i+3]!='='){ if(v3<0)return false; v|=(uint32_t)v3; out.push_back(uint8_t(v)); }
    }
    return true;
}

// 判断条目名是否为文件元数据前缀条目(EXIF:/EXIF-BIN:/XMP/Comment/PNG:)
static bool isFileMetaItem(const std::string& name){
    if(name=="XMP"||name=="Comment") return true;
    if(name.rfind("PNG:",0)==0) return true;
    bool bin=false; std::string tn;
    return parseExifItemName(name,bin,tn);
}

// 无前缀文件级条目 → FCCmeta段JSON(空items也输出, 用于段删除语义)
static std::string serializeFccItems(const std::vector<fcp::FcpMetadataItem>& items){
    nlohmann::json j=nlohmann::json::array();
    for(const auto&it:items){
        if(it.frame>=0||isFileMetaItem(it.name)) continue;
        j.push_back({{"name",it.name},{"type",it.type},
                     {"data",b64Encode(it.data.data(),it.data.size())}});
    }
    return nlohmann::json({{"items",std::move(j)}}).dump();
}

// FCCmeta段JSON → 无前缀条目(追加; 解析失败静默忽略)
static void parseFccItems(const std::string& jsonStr,
                          std::vector<fcp::FcpMetadataItem>& items){
    if(jsonStr.empty()) return;
    try{
        auto j=nlohmann::json::parse(jsonStr);
        if(!j.contains("items")||!j["items"].is_array()) return;
        for(const auto& e:j["items"]){
            if(!e.contains("name")||!e.contains("type")||!e.contains("data")) continue;
            fcp::FcpMetadataItem it;
            it.name=e["name"].get<std::string>();
            it.type=e["type"].get<std::string>();
            if(!b64Decode(e["data"].get<std::string>(),it.data)) continue;
            if(isFileMetaItem(it.name)) continue;   // 防前缀条目混入
            items.push_back(std::move(it));
        }
    }catch(const nlohmann::json::exception& e){
        LOGW("[file_meta] parseFccItems JSON损坏(条目跳过): %s\n", e.what());
    }catch(const std::exception& e){
        LOGW("[file_meta] parseFccItems 异常: %s\n", e.what());
    }catch(...){
        LOGW("[file_meta] parseFccItems 未知异常(条目跳过)\n");
    }
}

} // namespace file_meta


