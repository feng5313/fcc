#pragma once
// ============================================================================
// particle_mesh.h — 程序化粒子3D模型生成器
//
// 为每种粒子类型生成程序化3D网格模型:
//   - 树叶: 弯曲叶片网格 (非平面, 有弧度和厚度)
//   - 花瓣: 卷曲曲面网格
//   - 蒲公英: 球体+辐射线
//   - 纸片: 微弯四边形
//   - 雪花: 双面 billboard 贴图面片 (程序化雪晶贴图, 非 mesh)
//   - 流光/萤火虫: 小球+光晕
//   - 雨滴: 泪滴形
//   - 冰雹: 不规则球体
//
// 每个模型包含: 顶点数组 + UV + 法线 + 索引
// 模型数据上传到GPU SSBO, 渲染时用实例化绘制
// ============================================================================
#include <cmath>
#include <cstdint>
#include <array>
#include <map>      // #2572R2: pending_（v4动态段name键）
#include <string>
#include <vector>

#include "skin_gpu.h"

namespace fbx {
struct FbxSceneData;   // 前置声明(fbx来源构建; 实现见 particle_mesh.cpp)
}

namespace particles {

// ============================================================================
// 3D网格模型
// ============================================================================
struct MeshVertex {
    float x, y, z;    // 位置
    float u, v;       // UV
    float nx, ny, nz; // 法线
};

struct ParticleMesh {
    std::vector<MeshVertex> vertices;
    // uint32索引 — 多变体合并mesh的type内全局索引域(97K+顶点的fbx来源
    // 超 uint16)。indices仅CPU展开flat流消费(setMeshData), 不上GPU零影响。
    std::vector<uint32_t> indices;
    int textureIndex = 0;
    // 多变体合并mesh的每变体起始展开顶点偏移表(indices展开后顶点流中的
    // 绝对偏移, 共N+1项, 末项=本type展开总数)。非空 → 上传端构建
    // variantOffSSBO, VS按表寻址; 空 → 兼容均匀步长模式
    // (meshInfo.z=展开顶点数/变体数)。允许各变体顶点数/tri数完全不同
    // (鳐鞭尾2880 vs 鲨双叶2976 vs 鲸豚3000...)
    std::vector<int> variantOffsets;
    // 原始UV标志 — true=顶点UV是该来源(如fbx)的原生UV, 未经
    // 内置粒子类型的UV分区编码(内置鱼/鸟/昆虫的 [tag, tag+1) 分区语义)。
    // 渲染端(VS/FS)据此跳过内置分区动画/皮肤路径, 由注入端自行消费原生UV
    // (采样槽位rect + 自绘动画)。上传端写入 meshInfo[type].w 供VS读取。
    bool uvRaw = false;
    // 导入模型接触网格: 顶点已按场景VS归一化, 姿态只吃 pitch/yaw, 不吃 roll
    bool sceneContact = false;

    // 蒙皮流, 与 vertices 一一对应 (每顶点 4 索引 + 4 权重)。空=该 mesh 不蒙皮。
    std::vector<uint16_t> skinIdx;
    std::vector<float> skinW;

    bool valid() const { return !vertices.empty() && !indices.empty(); }
};

// ============================================================================
// 程序化模型生成函数
// ============================================================================

// 树叶模型: 弯曲椭圆叶片
//   - 叶身弯曲(弧形z位移)
//   - 叶尖收窄
//   - 叶脉凹槽(法线变化)
//   subdivisions: 细分数 (横向×纵向)
ParticleMesh generateLeafMesh(int subdivX = 12, int subdivY = 8,
                              float curl = 0.3f, float aspectRatio = 0.5f,
                              int seed = 1);

// 花瓣模型: 卷曲水滴形曲面
ParticleMesh generatePetalMesh(int subdivX = 10, int subdivY = 8,
                               float curl = 0.4f, int seed = 1);

// 蒲公英种子: superset mesh (core+stem+seed+120 filaments)
// VS根据texIdx变体(0-9)选择性和变形渲染8+种形态
// #2432: 蒲公英家族变体表v0-2直接复用本mesh(3段复制), VS选形态半球/盘形/扇形
ParticleMesh generateDandelionMesh(int seed = 1);

// ============================================================================
// 蒲公英家族 (#2432): 9变体合并变体表 (3蒲公英复用superset+3轻羽毛+3形状气球)
// meshes[2] 变体表模式(variantOffsets), VS fvidx=texIdx-22 直接寻址
// ============================================================================
// 轻羽毛: kind 0=绒羽(down柔软辐射绒丝) 1=小羽(小廓羽羽片+绒毛基) 2=尖翎羽(窄长尖羽片)
// UV编码与蒲公英笔刷截面纹理一致(绒丝quad u=0基→1梢, 羽轴u=0.5)
ParticleMesh generateFeatherMesh(int kind, int seed = 1);
// 形状气球: kind 0=普通(乳胶泪滴旋转体) 1=心形(枕形充气) 2=星形(圆角五角星枕形)
// 全部圆润无棱角(旋转体/平滑厚度场); UV: u∈[0,1]体表, v∈[0,1]环绕; 颜色由FS hue随机
ParticleMesh generateBalloonMesh(int kind, int seed = 1);
// 泡泡 (#2432/#2439): UV球, 平滑法线供薄膜虹彩FS着色 — 现为轻飘物家族v9变体
ParticleMesh generateBubbleMesh(int seed = 1);
// 气球破裂乳胶碎片 (#2503): 弧形新月带+杯形卷曲+撕裂缘 — 轻飘物家族v10变体
// (b2b_pop直生专用, texIdx=32; 取代旧纸片v3 quad)
ParticleMesh generateLatexShardMesh(int seed = 1);

// 器物家族 (#2605): 10种程序化器物mesh — 啤酒瓶/易拉罐/瓷花瓶/瓦罐/
// 木箱/宝箱/油桶/橡木桶/足球/网球; 单位归一化(y∈[-0.5,0.5], 真实长宽比),
// UV: u=经度/横向, v=纵向(0=底) — 原生UV(uvRaw语义), 变体表经commitFbxVariants提交
ParticleMesh generateArtifactMesh(int kind /*0..9*/);

// 器物Voronoi破碎器(#2605风主#12304/#12337: 禁经纬规则剖分):
// 3A标准Cell Fracture — 4~6随机站点(per-kind固定种子, 表面顶点向质心
// 随机收缩=贴壁薄壳cell, 大小天然不均), 每cell被与相邻站点的中分面
// Sutherland-Hodgman三角形级精确切割(断面任意斜向, 绝不贴合原网格
// 经纬边); 断口顶点沿面法线做3D value noise位移=粗糙锯齿茬口(位置哈希
// 确定性 → cap新顶点与墙体顶点位移一致无裂缝); 断面凸包扇形cap
// (UV v≈0.995暗色行)。
// whole=全cell undisplaced三角形流+piece编码(法线×(1+piece*0.125),
// VS length(n)解码还原; dmg=0时各cell共面顶点位移前拷贝=完全缝合),
// cell按质心y降序编号(piece0=最顶片, VS裂缝/缺失档顶部先裂);
// pieces=独立碎片: 断口噪声位移+断面cap+质心化+recalcMeshNormals;
// centroids(可选, #12349碎片对齐)=各piece质心在whole物体坐标系的偏移
// (c2碎裂spawn: 母体位+R·质心×size=拼合复现完整形态; 空片=(99,99,99)哨兵
// — GPU user.yzw通道寻址, 99∉[100,164)哨兵域零递归误触);
// 球类(kind≥8)不切割(whole=拷贝, 泄气形变走VS morph)
void splitArtifactMesh(const ParticleMesh& src, int kind,
                       ParticleMesh& whole, ParticleMesh pieces[6],
                       float centroids[6][3] = nullptr);

// 瘪态morph target增量流(#2605风主#12304): 易拉罐踩瘪(1)/油桶压瘪(6)/
// 球泄气(8/9) — CPU一次性k=1终态形变(局部凹陷/失稳褶皱/椭圆化)+
// recalcMeshNormals精确法线; 返回与base展开流逐顶点对应8f/顶点增量流
// (Δpos.xyz,pad,Δnor.xyz,pad), VS侧vs_morph按vfxB权重GPU混合
std::vector<float> deflateArtifactDelta(int kind);

// 瘪态morph target增量流(#2605风主#12304): 易拉罐踩瘪/油桶压瘪/球泄气 —
// CPU一次性k=1终态形变(局部凹陷/失稳褶皱/椭圆化)+精确法线, 返回与
// generateArtifactMesh(kind)展开流逐顶点对应的增量流(8f/顶点:
// Δpos.xyz,pad,Δnor.xyz,pad) — vs_morph按emitter vfxB权重GPU混合
std::vector<float> deflateArtifactDelta(int kind);

// 纸片模型: 微弯四边形
ParticleMesh generatePaperMesh(float bend = 0.1f, int seed = 1);

// 数值平滑法线: 三角形面法线面积加权逐顶点平均 + 同位置顶点焊接
// (UV参数化mesh的极点/经线接缝/枕形中心存在同位置重复顶点, 各自只平均
// 单侧三角形会产生扇形明暗 — 焊接后共享统一平滑法线)。
// 开放无重复顶点mesh行为与纯逐顶点平均一致。
void recalcMeshNormals(ParticleMesh& m);

// 雪花模型: 六臂分形结构 (3D)
ParticleMesh generateSnowflakeMesh(int branches = 6, int depth = 3,
                                    float radius = 0.5f, int seed = 1);

// 流光/光影模型: 小球
ParticleMesh generateSparkMesh(float radius = 0.3f, int subdiv = 8);

// 雨滴模型: 泪滴形
ParticleMesh generateRaindropMesh(int subdiv = 10);

// 冰雹模型: 不规则球体
ParticleMesh generateHailMesh(float radius = 0.4f, int subdiv = 8, int seed = 1);

// 通用四边形 (天气/体积禁止使用)
ParticleMesh generateQuadMesh(float w = 1.0f, float h = 1.0f);

// === 真3D mesh (天气/体积 — 禁止 billboard / 2D贴图) ===
ParticleMesh generateCapsuleMesh(float radius = 0.12f, float halfLen = 0.55f,
                                 int sides = 10, int rings = 8);
ParticleMesh generateEllipsoidMesh(float rx = 0.5f, float ry = 0.55f, float rz = 0.5f,
                                   int subdiv = 10);
ParticleMesh generateBoltMesh(int segments = 12, float radius = 0.04f, int sides = 6);
ParticleMesh generateSplashCrownMesh(int spokes = 14, float radius = 0.55f);
ParticleMesh generateRippleRingMesh(int rings = 3, int segments = 40);
ParticleMesh generateVolumeBoxMesh(); // 体积 raymarch 包围盒代理
ParticleMesh generateVolumeBoxMeshSubdiv(int subdiv); // 高分辨率体积盒 (水波/水花)
// 体积步进包围盒 (非造型)
ParticleMesh generateUnitBoxMesh();

// 昆虫模型: 身体 + 4个翅膀(可程序化扇动)
// variant: 0-9 对应10种昆虫, 每种生成独立mesh(不同身体比例/翅膀大小)
// UV编码: u∈[0,1)=前翅, u∈[1,2)=后翅, u∈[2,3)=身体
ParticleMesh generateInsectMesh(int variant = 0);
// 每种昆虫variant的顶点数(统一), 用于VS偏移计算
int getInsectVertsPerVariant();

// 飞鸟模型: 10种独立mesh (与昆虫同构, 合并到slot5, VS按texIdx偏移)
// UV编码: u∈[0,1)=翅内段, u∈[1,2)=翅外段, u∈[2,3)=尾羽, u∈[3,4)=头颈, u∈[4,5)=身体
// 翅膀贴图: TEX_FLY_BASE(52)+variant(0..9)
ParticleMesh generateBirdMesh(int variant);

// ============================================================================
// fbx 来源变体构建 — mesh库原生支持外部fbx模型作为变体来源
// ============================================================================
// lua/脚本只声明语义(轴向/归一化/UV身体区/部件清单), 全部几何处理在库层完成:
//   部件收集(geometryToWorld后) → 全件bounds → 绕Y旋转/中心化/全长归一化
//   → UV tile域解码+身体区平移 → MeshVertex直通流(无索引)。
// 动画阈值(可选): 身体=最大包围盒体积部件; 尾鳍枢轴=尾部35%区部件z下界;
//   胸鳍域=中段横向宽部件。输出均归一化域, 供 set_params user 通道消费。
struct FbxMeshVarSpec {
    int variant = -1;             // 变体号(0..kMaxVariantsPerType-1; 动态类型容量内)
    bool placeholder = false;     // true=3顶点占位(渲染不采样的群槽)
    int meshIdx = -1;             // 指定单部件; -1=按texture名聚合
    std::string texture;          // 材质贴图名(短文件名, 同 fbx mesh_groups)
    // 按材质索引聚合(查看器fbx_player材质组同源语义): >=-1生效(-1=无材质mesh组,
    // 反照率取默认灰), kAnyMat=-2=不用。优先级 texture > matIdx > meshIdx。
    // 材质无贴图(纯baseColorFactor纯色)时该组顶点UV取0.5(1x1纯色槽中心)。
    static const int kAnyMat = -2;
    int matIdx = kAnyMat;
    // #2432(风主令): 合并导入 — 多组并集聚合为一个mesh(单变体)。
    // mergeGroups非空时优先于 texture/matIdx/meshIdx: 每项=贴图名或
    // kSolidKeyPrefix纯色键(与model_to_particle groups口径一致)。
    // uvRects与mergeGroups同序: 每组UV重映射子矩形(x,y,w,h归一化图集域;
    // 组内UV先fract再乘加)。纯色组顶点UV恒0.5 → 重映射后=纯色块中心,
    // 合成图集给纯色组分配实心色块即自动正确。空uvRects=不重映射。
    std::vector<std::string> mergeGroups;
    std::vector<std::array<float, 4>> uvRects;
};
struct FbxMeshVarResult {
    int variant = -1;
    std::vector<MeshVertex> verts;  // 直通顶点流(无索引)
    // 动画阈值(wantAnim=true时有效)
    float tailZ = 0, pectZ0 = 0, pectZ1 = 0, pectX = 0, bodyHalfW = 0;
    // 部件名清单(与verts同序的部件分段: [start,len]顶点区间), 供lua侧按部件
    // 名(眼/鳃/背鳍/胸鳍/尾鳍)定位自绘动画域 — 内置语义(bounds启发式)不够用时用。
    // bmin/bmax=归一化几何域AABB; uvmin/uvmax=**最终顶点UV域AABB**(uvRaw=fbx
    // 原始域; 否则含wrap解码与uvBodyU平移) — 注入端可用 uvmin/uvmax 精确圈出
    // 某部件(如胸鳍成对共享UV矩形 → 单矩形即覆盖左右两侧), 与几何AABB互为补充。
    struct PartSpan { std::string name; int start; int count;
                      float bmin[3]; float bmax[3];
                      float uvmin[2]; float uvmax[2]; };
    std::vector<PartSpan> parts;
    bool uvRaw = false;             // 本变体UV=来源原生UV(见 FbxMeshBuildParams::uvRaw)
    std::vector<uint16_t> skinIdx;  // 每顶点 4 骨骼索引, 空=不蒙皮
    std::vector<float> skinW;       // 每顶点 4 权重
};
struct FbxMeshBuildParams {
    int yawQuarters = 0;      // 绕Y轴 90°×k 旋转 (-1 = (x,y,z)→(-z,y,x): 头-X→-Z)
    float fitLength = 0;      // 全长(旋转前X跨度)归一化到该值 (0=不缩放)
    float uvBodyU = 0;        // UV u 平移到 [uvBodyU, uvBodyU+1) 身体区
    bool uvWrap = false;      // tile域UV fract解码 (v∈[1,2)→[0,1))
    // 瓦片域UV按**素材瓦片尺寸**解码 — 真实游戏素材(fish.fbx鱼类图集)UV是
    // 瓦片域(v∈[1,2]=第二个瓦片), 但瓦片≠整张贴图(256×512素材=上下2个256px
    // 瓦片)。uvWrap对整图fract会把v∈[1,2)折到上半区 → 非方形素材上下半区
    // 互换。声明uvTile=[瓦片w,h]px后: uv'=fract(uv×tile/tex)(tex=该变体贴图
    // 原生尺寸, 来自scene.textures) — 通用能力: 任何瓦片布局素材均可用,
    // 非鱼类专属。{0,0}=off(保持uvWrap整图fract行为)。
    float uvTile[2] = {0, 0};
    // 保留来源原生UV(不平移/不wrap/不分区) — UV完全按fbx数据原样写入
    // 顶点流(唯一事实源)。渲染端按自己的贴图上传语义适配采样:
    //   gpuscene链=翻转上传+REPEAT wrap(与fbx查看器逐像素一致);
    //   atlas槽FS注入(row0=图顶直传)= row=(1-fract(v))×H 同公式。
    bool uvRaw = false;
    // 背腹翻转 — fbx来源几何若背部=-Y(与引擎顶点约定背部=+Y相反),
    // camPitch俯仰视图/顶光受光全部反转(俯视见腹)。
    // flipY=true → y=-y(含法线ny), det=-1镜像变换(UV不随动=贴图跟随几何部件)。
    // 通用能力: 任何来源几何背腹向与引擎约定不符时声明。
    bool flipY = false;
    int maxTris = 0;          // 每部件三角形均匀抽样上限 (0=全量)
    bool wantAnim = false;    // 计算并输出动画阈值
    bool skeletal = false;    // GPU 骨骼动画 (默认关, 鱼的程序化摆动不是这条路径)
    // 每fsv体型morph预补偿表(除法; VS端 mpos*=fs3 还原 — 抵消渲染管线对
    // 该type的内置体型缩放, 保持FBX原生体型)。空=不补偿。
    // 变体v取表项 min(v, 表长-1)。法线*fs后归一化。
    std::vector<std::array<float, 3>> fsScale;
    // 内置体型morph是否为单位(1,1,1) — 非单位时渲染端mpos*=fs3。
    // uvRaw来源(fbx)无内置体型语义, 由调用方直接置1(表语义不同: 该表是
    // "内置kFishScale对FBX体型的污染"补偿, uvRaw下应传全1)。
};
// 构建变体顶点流(rpc线程纯CPU; 不触碰库/GPU)。
// 返回false=参数/部件定位失败。单变体须 <65536 顶点(uint16 索引域)。
bool buildFbxVariants(const fbx::FbxSceneData& scene,
                      const FbxMeshBuildParams& p,
                      const std::vector<FbxMeshVarSpec>& specs,
                      std::vector<FbxMeshVarResult>& out,
                      FbxSkinBuild* skinOut = nullptr);
// 将已构建变体序列替换写入type的mesh库 + setMeshData 重传主+FS系统。
// 必须在 owner 路由上下文调用(GL操作)。
bool commitFbxVariants(int type, const std::vector<FbxMeshVarResult>& builds);


// ============================================================================
// 模型库: 所有粒子类型的3D模型
// ============================================================================
class ParticleMeshLibrary {
public:
    bool init();
    void shutdown() { meshes.clear(); }

    const ParticleMesh& getMesh(int type) const { return meshes[type]; }
    int getMeshCount() const { return (int)meshes.size(); }
    const ParticleMesh* getAllMeshes() const { return meshes.data(); }
    // Lua set_mesh — 可变访问(整type重建后需重新setMeshData上传GPU)
    ParticleMesh* mutableMesh(int type) {
        return (type >= 0 && type < (int)meshes.size()) ? &meshes[type] : nullptr;
    }
    // set_mesh用: type超出当前容量时扩容(上限64=粒子类型总数上限)
    ParticleMesh* ensureMesh(int type) {
        if (type < 0 || type >= 64) return nullptr;
        if (type >= (int)meshes.size()) meshes.resize(type + 1);
        return &meshes[type];
    }

    // === Mesh Cache (预生成, 避免每次运行时生成82728顶点) ===
    // #2572R2: v4格式条目按name键存储 — 内置段=编译期固定slug(枚举名小写),
    // 动态段=注册原名。老格式(v≤390=id键)拒收直删文件, 不必兼容。
    bool saveCache(const char* path);
    bool loadCache(const char* path);
    // #2572R2: 动态条目在属主注册/提交时按键取回 — loadCache按name存pending,
    // registerType成功后调用(纯CPU数据回写; 调用方负责setMeshData重传)。true=命中
    bool applyPendingMesh(const std::string& name, int type);

    // 恢复指定type的内置程序mesh — 撤销 set_mesh 的整type替换
    // (restore_mesh rpc op 后端; 关闭扩展时还原内置粒子特效观感)。
    // 返回false=该type无内置生成器。调用方负责随后 setMeshData 重传GPU。
    bool restoreBuiltin(int type);

private:
    std::vector<ParticleMesh> meshes;
    // #2572R2: v4动态段条目 — 启动期无法解析name→id, 按name存pending,
    // 属主注册/提交时applyPendingMesh按键取回
    std::map<std::string, ParticleMesh> pending_;
    bool initFromScratch();
};

// 全局模型库
extern ParticleMeshLibrary* g_particleMeshes;

// === mesh库GPU重传的让路/合并单源入口 (#2654) ===
// 实测: 视频播放期 mesh 库全量重传(915k顶点展开→~29MB VB×主+FS两遍)在主线程
// 造成 part/3d 段 22-41ms 尖峰并挤占GPU带宽(Present节奏掉到23fps)。
// requestMeshLibraryUpload: 媒体前台期只置dirty排队; 否则owner线程立即重传。
// flushDeferredMeshUpload: 主循环每帧泵, 媒体空闲时把排队的多次请求合并成
// 一次全量重传(去重, 消除同轮多次重复上传)。
void requestMeshLibraryUpload();
void flushDeferredMeshUpload();
bool meshLibraryUploadDeferred();   // 诊断: 排队未付账

bool initParticleMeshes();
void shutdownParticleMeshes();
bool saveParticleMeshCache(const char* path);

} // namespace particles
